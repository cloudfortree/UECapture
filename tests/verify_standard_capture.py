#!/usr/bin/env python3
"""Offline unit tests for examples/standard_capture.py."""

from __future__ import annotations

import dataclasses
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "examples"))
sys.path.insert(0, str(REPO_ROOT / "host"))

import standard_capture as sc  # noqa: E402
import uecap_agent as host  # noqa: E402


def _make_res(args: list[str], rc: int = 0, payload: dict | None = None, stderr: str = "") -> sc.AgentCallResult:
    stdout = json.dumps(payload) if (payload is not None and rc == 0) else ""
    if payload is not None and rc != 0 and not stderr:
        stderr = json.dumps(payload)
    return sc.AgentCallResult(argv=args, returncode=rc, stdout=stdout, stderr=stderr, payload=payload)


class StandardCaptureTests(unittest.TestCase):
    def _parse(self, argv: list[str]) -> sc.CaptureConfig:
        ns = sc.build_parser().parse_args(argv)
        return sc.validate_and_build_config(ns)

    def test_mutual_exclusions_and_preflight_errors(self) -> None:
        bad_cases = [
            ["--exe", "game.exe", "--pid", "123", "-o", "a.mp4"],
            ["--pid", "123"],  # missing -o for record
            ["--workflow", "keepalive", "--pid", "123"],  # keepalive needs --exe
            ["--pid", "123", "-o", "a.mp4", "--close-on-exit"],  # attach cannot close
            ["--exe", "g.exe", "-o", "a.mp4", "--close-on-exit", "--restore-window-on-exit"],
            ["--exe", "g.exe", "-o", "a.mp4", "--close-on-exit", "--keep-mute-on-exit", "--mute-mode", "wasapi"],
            ["--pid", "123", "-o", "a.mp4", "--mute-mode", "nosound"],
            ["--exe", "g.exe", "-o", "a.mp4", "--mute-mode", "nosound", "--capture-audio"],
            ["--pid", "123", "-o", "a.mp4", "--trigger-cmd", "echo hi"],
            ["--pid", "123", "-o", "a.mp4", "--pacing", "realtime", "--capture-audio", "--audio-mode", "deterministic"],
            ["--pid", "123", "-o", "a.mp4", "--capture-audio", "--audio-delivery", "mux"],
            ["--pid", "123", "-o", "a.mp4", "--pacing", "realtime", "--capture-audio", "--audio-delivery", "mux", "--audio-codec", "aac"],
            ["--pid", "123", "-o", "a.mp4", "--engine-opts-json", "{broken"],
            ["--pid", "123", "-o", "a.mp4", "--engine-opts-json", "[1,2]"],
        ]
        for argv in bad_cases:
            with self.subTest(argv=argv):
                with self.assertRaises(sc.RunnerError):
                    self._parse(argv)

    def test_recipe_fps_sync_and_json_file_merge(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            f = Path(td) / "opts.json"
            f.write_text('{"strict_cvars": false, "max_fps": 0}', encoding="utf-8")
            cfg = self._parse([
                "--pid", "99", "-o", "out.mp4", "--recipe", "slow-render", "--fps", "30",
                "--engine-opts-file", str(f), "--engine-opts-json", '{"vsync": 1}',
            ])
        self.assertEqual(cfg.pacing, "game_tick")
        self.assertEqual(cfg.fps, 30.0)
        assert cfg.engine_opts is not None
        self.assertEqual(cfg.engine_opts["fixed_fps"], 30.0)
        self.assertIs(cfg.engine_opts["strict_cvars"], False)
        self.assertEqual(cfg.engine_opts["vsync"], 1)

        # Explicit fixed_fps in JSON is NOT overwritten by --fps.
        cfg2 = self._parse([
            "--pid", "99", "-o", "out.mp4", "--recipe", "slow-render", "--fps", "30",
            "--engine-opts-json", '{"fixed_fps": 60}',
        ])
        assert cfg2.engine_opts is not None
        self.assertEqual(cfg2.engine_opts["fixed_fps"], 60)

    def test_generated_args_parse_in_uecap_agent(self) -> None:
        """Every planned flag for all 5 recipes must be accepted by host/uecap_agent.py."""
        for recipe in sc.RECIPES:
            with self.subTest(recipe=recipe):
                argv = [
                    "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                    "--launch-args", "-Windowed -ResX=1920 -ResY=1080",
                    "--launch-env", "FOO=bar",
                    "--launch-unset-env", "BAZ",
                    "--steam-app-id", "123456",
                    "--recipe", recipe,
                    "--duration", "5",
                    "-o", "out.mp4",
                    "--mute-mode", "wasapi",
                ]
                cfg = self._parse(argv)
                launch_args = sc.build_launch_status_args(cfg)
                rec_args = ["--pid", "4242"] + sc.build_capture_subcommand_args(cfg, "record")
                start_args = ["--pid", "4242"] + sc.build_capture_subcommand_args(cfg, "start")
                # Validate via host.main with mocked IO to exercise real LaunchParser + preflight.
                stop_err = host.CaptureError("stop_before_rpc")
                stop_err.rpc_sent = False
                with tempfile.TemporaryDirectory() as td, \
                     mock.patch.dict(os.environ, {"TEMP": td, "TMP": td}), \
                     mock.patch.object(host, "_is_pid_alive", return_value=False):
                    with mock.patch.object(host, "launch_ue_game", return_value=(r"\\.\pipe\ue4ss_capture_4242", 4242)), \
                         mock.patch.object(host, "pipe_rpc", return_value={"ok": True, "pid": 4242, "state": "idle"}), \
                         mock.patch("sys.stdout", new_callable=io.StringIO):
                        self.assertEqual(host.main(launch_args), 0)
                    with mock.patch.object(host, "resolve_pipe", return_value=(r"\\.\pipe\ue4ss_capture_4242", {"pid": 4242})), \
                         mock.patch.object(host, "pipe_rpc", side_effect=stop_err), \
                         mock.patch.object(host, "_before_window_rpc", return_value={}), \
                         mock.patch.object(host, "_get_foreground_hwnd", return_value=0), \
                         mock.patch.object(host, "_load_mute_snapshot_file", return_value={}), \
                         mock.patch("sys.stderr", new_callable=io.StringIO) as err_buf:
                        for cmd_args in (rec_args, start_args):
                            err_buf.truncate(0)
                            err_buf.seek(0)
                            rc = host.main(cmd_args)
                            self.assertEqual(rc, 1, err_buf.getvalue())
                            self.assertIn("stop_before_rpc", err_buf.getvalue())

    def test_dry_run_and_create_no_window(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            summary = Path(td) / "sum.json"
            buf = io.StringIO()
            with mock.patch("sys.stdout", buf):
                rc = sc.main([
                    "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                    "--recipe", "preview", "-o", str(Path(td) / "p.mp4"),
                    "--mute-mode", "wasapi", "--close-on-exit",
                    "--summary-json", str(summary), "--dry-run",
                ])
            self.assertEqual(rc, 0)
            data = json.loads(summary.read_text(encoding="utf-8"))
            self.assertTrue(data["ok"] and data["dry_run"] and data["close_on_exit"])
            if os.name == "nt":
                self.assertEqual(data["mute_restore_strategy"], "post_exit_held_com")
                self.assertTrue(any(s.get("phase") == "launch" for s in data.get("in_process_steps", [])))
                self.assertTrue(any(s.get("phase") == "shutdown" for s in data.get("in_process_steps", [])))
                self.assertTrue(any("--keep-boot-mute" in c for c in data.get("conditional_fallback_commands", [])))
                self.assertTrue(any("mute-process --mode restore" in c for c in data.get("conditional_fallback_commands", [])))
                self.assertFalse(any("mute-process --mode restore" in c for c in data["commands"]))
            else:
                self.assertTrue(any("--keep-boot-mute" in c for c in data["commands"]))
                self.assertTrue(any("mute-process --mode restore" in c for c in data["commands"]))
            self.assertFalse(any("window-ctl --mode restore" in c for c in data["commands"]))

        with mock.patch.object(subprocess, "run", return_value=subprocess.CompletedProcess([], 0, '{"ok":true}', "")) as mrun:
            res = sc.run_agent_cli(sc.DEFAULT_AGENT_PATH, ["status"], timeout=5.0)
        self.assertEqual(res.returncode, 0)
        _, kwargs = mrun.call_args
        self.assertFalse(kwargs["shell"])
        if os.name == "nt":
            self.assertEqual(kwargs["creationflags"], sc.CREATE_NO_WINDOW)

    def test_background_audit_corewindow_vs_real_leak(self) -> None:
        # Windows 11 shell-cloaked SearchHost CoreWindow: fg_z == -1, all target windows cloaked.
        ok_shell = sc.evaluate_background_snapshot({
            "tree_pids": [100],
            "fg_hwnd": 131790,
            "fg_pid": 999,
            "fg_class": "Windows.UI.Core.CoreWindow",
            "fg_cloaked": sc.DWM_CLOAKED_SHELL,
            "fg_z": -1,
            "target_windows": [
                {"hwnd": 1, "pid": 100, "z_index": 25, "iconic": False, "cloaked": sc.DWM_CLOAKED_APP},
                {"hwnd": 2, "pid": 100, "z_index": 26, "iconic": False, "cloaked": sc.DWM_CLOAKED_APP},
            ],
            "grid_hits": 0,
        })
        self.assertTrue(ok_shell["ok"], ok_shell)
        self.assertTrue(ok_shell["unranked_shell_foreground"])

        # Target owns foreground -> MUST fail.
        fg_leak = sc.evaluate_background_snapshot({
            "tree_pids": [100],
            "fg_hwnd": 2,
            "fg_pid": 100,
            "fg_class": "UnrealWindow",
            "fg_cloaked": 0,
            "fg_z": 0,
            "target_windows": [{"hwnd": 2, "pid": 100, "z_index": 0, "iconic": False, "cloaked": 0}],
            "grid_hits": 0,
        })
        self.assertFalse(fg_leak["ok"])
        self.assertTrue(any("target_owns_foreground" in r for r in fg_leak["reasons"]))

        # Uncloaked target above foreground -> MUST fail.
        above_leak = sc.evaluate_background_snapshot({
            "tree_pids": [100],
            "fg_hwnd": 500,
            "fg_pid": 888,
            "fg_class": "Chrome_WidgetWin_1",
            "fg_cloaked": 0,
            "fg_z": 5,
            "target_windows": [{"hwnd": 2, "pid": 100, "z_index": 2, "iconic": False, "cloaked": 0}],
            "grid_hits": 10,
        })
        self.assertFalse(above_leak["ok"])
        self.assertTrue(any("uncloaked_target_visible" in r for r in above_leak["reasons"]))

    def test_duplicate_exe_guard_and_fail_fast_launch(self) -> None:
        cfg = self._parse(["--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe", "-o", "a.mp4"])
        calls: list[list[str]] = []
        rc, rec = sc.execute_workflow(
            cfg,
            runner=lambda _p, a, **_k: (calls.append(a) or _make_res(a, 0, {})),
            find_procs_fn=lambda _name: [7777],
            sleep_fn=lambda _s: None,
        )
        self.assertEqual(rc, 1)
        self.assertEqual(calls, [])
        self.assertIn("7777", rec["error"])

        # Launch returns rc=1 -> must stop without chaining status/window-ctl.
        calls.clear()
        rc2, rec2 = sc.execute_workflow(
            cfg,
            runner=lambda _p, a, **_k: (calls.append(a) or _make_res(a, 1, {"ok": False, "error": "boom"})),
            find_procs_fn=lambda _name: [],
            sleep_fn=lambda _s: None,
        )
        self.assertEqual(rc2, 1)
        self.assertEqual(len(calls), 1)
        self.assertIn("Launch failed", rec2["error"])

    def test_close_on_exit_restores_mute_without_window_restore(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = Path(td) / "clip.mp4"
            cfg = self._parse([
                "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                "--recipe", "preview", "--duration", "5", "-o", str(out_mp4),
                "--mute-mode", "wasapi", "--close-on-exit", "--audit-background",
            ])
            order: list[str] = []

            def fake_runner(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "status" in args:
                    order.append("status")
                    return _make_res(args, 0, {
                        "ok": True, "service_ok": True, "capture_ready": True, "pid": 5555,
                        "bridge_level": 2, "swapchain_width": 1920, "swapchain_height": 1080,
                    })
                if "mute-process" in args:
                    mode = args[args.index("--mode") + 1]
                    order.append(f"mute:{mode}")
                    return _make_res(args, 0, {"ok": True})
                if "window-ctl" in args:
                    mode = args[args.index("--mode") + 1]
                    order.append(f"win:{mode}")
                    return _make_res(args, 0, {"ok": True, "sticky_bottom": True, "cloaked": True})
                if "record" in args:
                    order.append("record")
                    return _make_res(args, 0, {"ok": True, "state": "completed", "deliverable_ready": True, "encoded_frames": 300})
                raise AssertionError(f"unexpected args: {args}")

            def fake_close(pid: int, **_k: object) -> dict:
                order.append(f"close:{pid}")
                return {"ok": True, "wm_close_posted": 1}

            rc, rec = sc.execute_workflow(
                cfg,
                runner=fake_runner,
                audit_fn=lambda _pid: {"ok": True, "unranked_shell_foreground": True},
                close_fn=fake_close,
                find_procs_fn=lambda _n: [],
                sleep_fn=lambda _s: None,
            )
            self.assertEqual(rc, 0, rec)
            self.assertNotIn("win:restore", order)
            self.assertIn("mute:restore", order)
            self.assertIn("close:5555", order)
            self.assertLess(order.index("mute:restore"), order.index("close:5555"))

    def test_start_wait_sync_complete_and_record_deadline_rc2(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = Path(td) / "one.mp4"
            cfg = self._parse([
                "--pid", "88", "--workflow", "start-wait", "--max-frames", "1", "-o", str(out_mp4),
            ])
            seen: list[str] = []

            def fake_runner(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "status" in args:
                    seen.append("status")
                    return _make_res(args, 0, {"ok": True, "service_ok": True, "capture_ready": True, "pid": 88, "bridge_level": 2})
                if "start" in args:
                    seen.append("start")
                    return _make_res(args, 0, {"ok": True, "state": "completed", "session_id": 7, "request_id": "r", "output_path": str(out_mp4), "recording": False})
                if "wait" in args:
                    seen.append("wait")
                    return _make_res(args, 0, {"ok": True, "state": "completed", "session_id": 7, "request_id": "r", "output_path": str(out_mp4), "deliverable_ready": True})
                raise AssertionError(args)

            rc, rec = sc.execute_workflow(cfg, runner=fake_runner, sleep_fn=lambda _s: None)
            self.assertEqual(rc, 0, rec)
            self.assertIn("wait", seen)  # verified even when start finished synchronously

            # Synchronous completion must be rejected when --trigger-cmd was required.
            cfg_trig = self._parse([
                "--pid", "88", "--workflow", "start-wait", "--max-frames", "1",
                "--trigger-cmd", "echo should_not_skip", "-o", str(out_mp4),
            ])
            rc_t, rec_t = sc.execute_workflow(cfg_trig, runner=fake_runner, sleep_fn=lambda _s: None)
            self.assertNotEqual(rc_t, 0, rec_t)
            self.assertIn("trigger_not_executed", rec_t.get("error", ""), rec_t)
            self.assertIs(rec_t.get("trigger_executed"), False, rec_t)

            # record exit code 2 with host_deadline_reached surfaces guidance.
            cfg_rec = self._parse(["--pid", "88", "--workflow", "record", "--duration", "10", "-o", str(out_mp4)])
            def fake_rec(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "status" in args:
                    return _make_res(args, 0, {"ok": True, "service_ok": True, "capture_ready": True, "pid": 88, "bridge_level": 2})
                if "record" in args:
                    return _make_res(args, 2, {"ok": True, "state": "completed", "host_deadline_reached": True, "verification_error": "truncated"})
                raise AssertionError(args)
            rc2, rec2 = sc.execute_workflow(cfg_rec, runner=fake_rec, sleep_fn=lambda _s: None)
            self.assertEqual(rc2, 2)
            self.assertIn("start-wait", rec2["error"])

    def test_keepalive_workflow_stop_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            pid_file = Path(td) / "g.pid"
            stop_file = Path(td) / "g.stop"
            ready_json = Path(td) / "ready.json"
            cfg = self._parse([
                "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                "--workflow", "keepalive", "--close-on-exit",
                "--pid-file", str(pid_file), "--stop-file", str(stop_file), "--ready-json", str(ready_json),
            ])
            closed: list[int] = []

            def trigger_stop() -> None:
                stop_file.write_text("stop", encoding="utf-8")

            sleep_calls = 0
            def fake_sleep(_s: float) -> None:
                nonlocal sleep_calls
                sleep_calls += 1
                if sleep_calls == 2:
                    trigger_stop()

            with mock.patch("sys.stdout", new_callable=io.StringIO):
                rc, rec = sc.execute_workflow(
                    cfg,
                    runner=lambda _p, a, **_k: _make_res(a, 0, {"ok": True, "service_ok": True, "capture_ready": True, "pid": 6161}),
                    close_fn=lambda pid, **_k: (closed.append(pid) or {"ok": True}),
                    find_procs_fn=lambda _n: [],
                    is_alive_fn=lambda _pid: True,
                    sleep_fn=fake_sleep,
                )
            self.assertEqual(rc, 0, rec)
            self.assertEqual(rec["keepalive_stop_reason"], "stop_file")
            self.assertEqual(pid_file.read_text(encoding="utf-8").strip(), "6161")
            self.assertEqual(json.loads(ready_json.read_text(encoding="utf-8"))["pid"], 6161)
            self.assertEqual(closed, [6161])


    def _split_case(self, *, waits=(), stop=None, start=None, extra=(), wall=False, trigger_error=False):
        with tempfile.TemporaryDirectory() as td:
            cfg = self._parse(["--pid", "11", "--workflow", "start-wait", "-o", str(Path(td) / "clip.mp4"),
                               "--start-timeout", ".02", "--max-wall-sec", "20", "--wait-chunk-sec", "5", *extra])
            clock = [1.]
            pending = iter(waits)
            calls = []

            def runner(_, args, timeout=None):
                op = next(k for k in ("status", "start", "wait", "stop") if k in args)
                calls.append(op)
                if op == "status":
                    return _make_res(args, 0, dict(ok=True, pid=11, capture_ready=True, bridge_level=2))
                owner = dict(ok=True, session_id=7, request_id="original", output_path=cfg.output)
                active = dict(owner, recording=True, state="recording")
                done = dict(owner, recording=False, state="completed", encoded_frames=12, stop_reason="manual_stop")
                if op == "start":
                    self.assertAlmostEqual(timeout, 180.02)
                    return _make_res(args, 0, {**active, **(start or {})})
                if op == "wait":
                    self.assertEqual(timeout, 185)
                    rc, data = next(pending)
                    if wall:
                        clock[0] += 21
                    if data is None:
                        return _make_res(args, rc, None, "invalid response")
                    return _make_res(args, rc, {**(active if data.get("recording") else done), **data})
                self.assertEqual(timeout, cfg.stop_timeout + 180)
                self.assertEqual(args[args.index("--expected-session-id") + 1], "7")
                self.assertEqual(args[args.index("--expected-request-id") + 1], "original")
                return _make_res(args, 0, {**done, **(stop or {})})

            with mock.patch.object(sc.time, "monotonic", side_effect=lambda: clock[0]), \
                 mock.patch.object(sc, "run_hook_command", side_effect=sc.RunnerError("trigger failed") if trigger_error else None):
                rc, rec = sc.execute_workflow(cfg, runner=runner)
            return rc, rec, calls

    def test_replaced_owners_including_sync_and_deadline(self):
        for wrong in (dict(session_id=8), dict(request_id="new"), dict(output_path="different.mp4")):
            for sync in (False, True):
                with self.subTest(wrong=wrong, sync=sync):
                    rc, rec, calls = self._split_case(
                        start=dict(state="completed", recording=False) if sync else None,
                        waits=[(0, wrong) if sync else (2, dict(wrong, recording=True))])
                    self.assertEqual(rc, 1)
                    self.assertTrue(rec["owner_mismatch"])
                    self.assertNotIn("stop", calls)
            rc, rec, calls = self._split_case(waits=[(2, dict(recording=True))], wall=True, stop=wrong)
            self.assertEqual(rc, 1)
            self.assertTrue(rec["owner_mismatch"])
            self.assertEqual(calls.count("stop"), 1)

    def test_deadline_target_and_pure_timer(self):
        for target in (["--duration", "10"], ["--max-frames", "1800"], ["--stop-on-idle", "30"], []):
            rc, rec, calls = self._split_case(waits=[(2, dict(recording=True))], wall=True, extra=target)
            self.assertEqual(rc, 2 if target else 0)
            self.assertEqual(rec["capture_ok"], not target)
            self.assertEqual(rec["capture"].get("host_deadline_reached", False), bool(target))
            self.assertEqual(calls.count("stop"), 1)
        for reason in ("max_frames_reached", "max_duration_reached", "auto_idle_detected"):
            rc, _, _ = self._split_case(waits=[(2, dict(recording=True))], wall=True,
                                        extra=["--duration", "10"], stop=dict(stop_reason=reason))
            self.assertEqual(rc, 0)

    def test_wait_rcs_and_guarded_emergency_stop(self):
        for terminal in (0, 2):
            rc, _, calls = self._split_case(waits=[(2, dict(recording=True)), (terminal, dict(
                verification_error="bad video" if terminal else ""))])
            self.assertEqual(rc, terminal)
            self.assertEqual(calls.count("wait"), 2)
            self.assertNotIn("stop", calls)
        for failure in ((1, None), (2, None), (1, dict(error="busy")), (0, dict(recording=True)),
                        (2, dict(state="unknown")), (2, dict(recording=True, last_error="device lost"))):
            rc, _, calls = self._split_case(waits=[failure])
            self.assertEqual(rc, 1)
            self.assertEqual(calls.count("wait"), 1)
            self.assertEqual(calls.count("stop"), 1)
        rc, rec, calls = self._split_case(extra=["--trigger-cmd", "fixture"], trigger_error=True)
        self.assertEqual(rc, 1)
        self.assertEqual(calls, ["status", "start", "stop"])
        self.assertEqual(rec["cleanup"]["emergency_stop_rc"], 0)

    def test_sensitive_receipts_and_parser(self):
        secret = "test-only-marker"
        args = ["--exe", "fixture.exe", "--workflow", "launch-only",
                "--launch-env", "X=" + secret, "--launch-env=Y=" + secret]
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "summary.json"
            for dry in (False, True):
                out = io.StringIO()
                original = sc.execute_workflow
                def run(cfg):
                    def launch(_, argv, **kw):
                        self.assertIn("Y=" + secret, argv)
                        return _make_res(argv, 0, dict(pid=12, ok=True, capture_ready=True))
                    return original(cfg, runner=launch, find_procs_fn=lambda _: [])
                with mock.patch.object(sc, "execute_workflow", side_effect=run), mock.patch("sys.stdout", out):
                    self.assertEqual(sc.main([*args, "--summary-json", str(path)] + (["--dry-run"] if dry else [])), 0)
                self.assertEqual(json.loads(out.getvalue()), json.loads(path.read_text(encoding="utf-8")))
                self.assertNotIn(secret, out.getvalue())
                self.assertIn("X=<REDACTED>", out.getvalue())
                self.assertIn("Y=<REDACTED>", out.getvalue())
        self.assertEqual(sc.display_args(["--launch-env=X=" + secret]), ["--launch-env=X=<REDACTED>"])
        with mock.patch("sys.stderr", new_callable=io.StringIO) as err, self.assertRaises(SystemExit):
            sc.main([*args, "Z=" + secret])
        self.assertNotIn(secret, err.getvalue())

    def test_rules_audio_numeric_and_target_validation(self):
        base = ["--pid", "11", "-o", "clip.mp4"]
        for flags in [
            ["--capture-audio", "--allow-session-mute", "--recipe", "realtime"],
            ["--capture-audio", "--audio-mode", "calibration", "--audio-max-tier", "tier2"],
            ["--capture-audio", "--audio-mode", "realtime", "--audio-delivery", "mux", "--audio-codec", "aac"],
            ["--capture-audio", "--audio-mode", "calibration", "--allow-session-mute"],
            ["--capture-audio", "--recipe", "fast-render"],
            ["--capture-audio", "--audio-delivery", "both", "--audio-codec", "pcm_f32le"],
            ["--capture-audio", "--mute-mode", "wasapi", "--keep-mute-on-exit"],
            ["--fps", "300"], ["--fps", "nan"], ["--fps", "0"], ["--start-timeout", "inf"],
            ["--wait-chunk-sec", "0"], ["--duration", "-1"],
        ]:
            with self.subTest(flags=flags), self.assertRaises(sc.RunnerError):
                self._parse([*base, *flags, "--dry-run"])
        with self.assertRaises(sc.RunnerError):
            self._parse(["--exe", "fixture.exe", "--pipe", "other", "--workflow", "launch-only"])
        rule = dict(sequence_filter="Intro", start_frame=0, end_frame=10)
        for shape in (rule, [rule], dict(ranges=[rule]), dict(rules=[rule])):
            with self.assertRaisesRegex(sc.RunnerError, "sequence_filter"):
                self._parse([*base, "--sequence-ranges-json", json.dumps(shape)])
        with tempfile.TemporaryDirectory() as td:
            f = Path(td) / "rule.json"
            f.write_text(json.dumps([rule]), encoding="utf-8")
            with self.assertRaisesRegex(sc.RunnerError, "sequence_filter"):
                self._parse([*base, "--sequence-ranges-file", str(f)])
        self._parse([*base, "--camera-ctl-json", '{"sequence_filter":"Intro"}',
                     "--sequence-ranges-json", '[{"filter":"Intro","start_frame":0,"end_frame":10}]'])
        for allowed in (False, True):
            flags = ["--allow-session-mute", "--keep-mute-on-exit"] if allowed else []
            cfg = self._parse([*base, "--mute-mode", "wasapi", "--capture-audio", "--dry-run", *flags])
            _, rec = sc.execute_workflow(cfg)
            self.assertEqual("--mute-until-record" in str(rec["commands"]), not allowed)

    def test_cleanup_codes_retries_and_close_order(self):
        cfg = self._parse(["--exe", "game.exe", "--mute-mode", "wasapi", "--close-on-exit", "-o", "clip.mp4"])
        for failures, close_ok in ((1, True), (3, True), (0, False)):
            calls = []
            def run(_, args, timeout=None):
                if "status" in args:
                    return _make_res(args, 0, dict(pid=12, ok=True, capture_ready=True))
                if "record" in args:
                    self.assertIsNone(timeout)
                    return _make_res(args, 0, dict(ok=True, state="completed"))
                self.assertIn("restore", args)
                calls.append("restore")
                ok = len(calls) > failures
                return _make_res(args, int(not ok), dict(ok=ok))
            def close(*args, **kwargs):
                calls.append("close")
                return dict(ok=close_ok)
            with mock.patch.object(sc.WasapiMuteKeeper, "start"):
                rc, rec = sc.execute_workflow(cfg, runner=run, close_fn=close,
                                              sleep_fn=lambda _: None, find_procs_fn=lambda _: [])
            self.assertTrue(rec["capture_ok"])
            self.assertEqual(rec["cleanup_ok"], close_ok and failures < 3)
            self.assertEqual(rc == 0, rec["cleanup_ok"])
            self.assertEqual(calls, ["restore"] * min(3, failures + 1) + ([] if failures == 3 else ["close"]))

    def test_keepalive_streams_and_signals(self):
        with tempfile.TemporaryDirectory() as td:
            pid, ready, stop, summary = [Path(td) / name for name in ("pid", "ready", "stop", "summary")]
            argv = ["--exe", "fixture.exe", "--workflow", "keepalive", "--ready-json", str(ready),
                    "--stop-file", str(stop), "--pid-file", str(pid), "--summary-json", str(summary)]
            original, write, previous = sc.execute_workflow, Path.write_text, sc.signal.getsignal(sc.signal.SIGINT)
            def publish(path, *args, **kwargs):
                if path in (pid, ready):
                    handler = sc.signal.getsignal(sc.signal.SIGINT)
                    self.assertIsNot(handler, previous)
                    if path == ready:
                        handler(sc.signal.SIGINT, None)
                return write(path, *args, **kwargs)
            def workflow(cfg):
                return original(cfg, runner=lambda _, args, **kw: _make_res(args, 0, dict(
                    pid=21, capture_ready=True, ok=True)), find_procs_fn=lambda _: [],
                    is_alive_fn=lambda _: self.fail("signal was dropped"))
            with mock.patch.object(sc, "execute_workflow", side_effect=workflow), \
                 mock.patch.object(Path, "write_text", publish), \
                 mock.patch("sys.stdout", new_callable=io.StringIO) as out, \
                 mock.patch("sys.stderr", new_callable=io.StringIO) as err:
                self.assertEqual(sc.main(argv), 0)
            self.assertIs(sc.signal.getsignal(sc.signal.SIGINT), previous)
            rec = json.loads(out.getvalue())
            self.assertEqual(rec["keepalive_stop_reason"], "signal")
            self.assertEqual(rec, json.loads(summary.read_text(encoding="utf-8")))
            self.assertEqual(json.loads(err.getvalue()), json.loads(ready.read_text(encoding="utf-8")))
            stop.touch()
            with self.assertRaisesRegex(sc.RunnerError, "Stale"):
                self._parse(argv)

    def test_busy_attach_settle_prep_and_cloak(self):
        base = ["--pid", "11", "--workflow", "launch-only"]
        st = dict(ok=True, pid=11, capture_ready=True, swapchain_width=1920, bridge_level=0)
        for flags, replies in (
            (["--wait-ready-sec", "0", "--mute-mode", "wasapi", "--restore-window-on-exit"],
             [dict(st, capture_ready=False, recording=True)]),
            (["--settle-sec", ".01"], [st, None]),
            (["--prep-cmd", "fixture", "--expect-width", "1920"], [st, dict(st, swapchain_width=1280)]),
            (["--prep-cmd", "fixture"], [st, dict(st, capture_ready=False)]),
            (["--audit-background"], [st, dict(ok=True, cloaked=True, sticky_bottom=False)]),
        ):
            pending = iter(replies)
            def runner(_, args, **kw):
                self.assertNotIn("mute-process", args)
                self.assertNotIn("restore", args)
                payload = next(pending)
                return _make_res(args, int(not payload), payload)
            with mock.patch.object(sc, "run_hook_command", return_value={}):
                rc, rec = sc.execute_workflow(self._parse(base + flags), runner=runner, sleep_fn=lambda _: None,
                                               audit_fn=lambda _: dict(ok=True))
            self.assertNotEqual(rc, 0, rec)
        rc, rec = sc.execute_workflow(self._parse(base + ["--pacing", "game_tick"]),
                                      runner=lambda _, args, **kw: _make_res(args, 0, st))
        self.assertEqual(rc, 0)
        self.assertIn("uecap_notify_game_tick", str(rec["warnings"]))
        snap = dict(tree_pids=[11], fg_z=0, fg_pid=22, fg_hwnd=1, grid_hits=0,
                    target_windows=[dict(pid=11, z_index=8, iconic=False, cloaked=0)])
        self.assertFalse(sc.evaluate_background_snapshot(snap)["ok"])

    @unittest.skipUnless(os.name == "nt", "Win32")
    def test_tree_close_and_query_failure(self):
        api = mock.Mock()
        api.OpenProcess.return_value = 0
        api.GetWindow.side_effect = lambda hwnd, _: 1 if hwnd == 3 else 0
        def enum(cb, lp):
            for hwnd in (1, 2, 3):
                cb(hwnd, lp)
        def pid(hwnd, ptr):
            ptr._obj.value = {1: 11, 2: 12, 3: 12}[hwnd]
        api.EnumWindows.side_effect = enum
        api.GetWindowThreadProcessId.side_effect = pid
        with mock.patch.object(sc.ctypes, "WinDLL", return_value=api):
            self.assertIsNone(sc._win32_is_process_alive(11))
            for force, survives in ((False, True), (True, True), (True, False)):
                api.PostMessageW.reset_mock()
                states = {11: True, 12: True, 13: None}
                def kill(p):
                    states[p] = survives
                    return True
                with mock.patch.object(sc, "_win32_process_tree_pids", return_value={11, 12, 13}), \
                     mock.patch.object(sc, "_win32_is_process_alive", side_effect=states.get), \
                     mock.patch.object(sc, "_win32_terminate_process", side_effect=kill), \
                     mock.patch.object(sc.time, "monotonic", side_effect=[0, 1, 2, 10]):
                    result = sc.close_process_gracefully(11, timeout_s=.1, force_kill_on_timeout=force)
                self.assertEqual(result["ok"], not survives)
                self.assertEqual(result["wm_close_posted"], 2)
                self.assertEqual(result["remaining_pids"], [11, 12, 13] if survives else [])

    def test_hook_launch_and_argparse(self):
        if os.name == "nt":
            text = r'"My Tools\hook.exe" --path="My Data\scene.json" --json "{\"pid\":{pid}}" "{pipe}"'
            self.assertEqual(sc.split_hook_command(text, pid=11, pipe="named pipe"),
                             [r"My Tools\hook.exe", r"--path=My Data\scene.json", "--json", '{"pid":11}', "named pipe"])
        cfg = self._parse(["--exe", "fixture.exe", "--launch-args=-Windowed", "-o", "clip.mp4"])
        self.assertIn("--launch-args=-Windowed", sc.build_launch_status_args(cfg))
        def run(_, args, **kwargs):
            if "status" in args:
                return _make_res(args, 0, dict(ok=True, pid=11, capture_ready=True))
            return _make_res(args, 2, None, "usage: invalid option")
        rc, rec = sc.execute_workflow(cfg, runner=run, find_procs_fn=lambda _: [])
        self.assertEqual(rc, 2)
        self.assertIn("argument parsing", rec["error"])
        self.assertNotIn("verification_failed", rec["error"])

    def test_canonical_fps_and_pre_ack_request_id_ownership(self) -> None:
        # slow-render auto-derived fixed_fps aligns with native rational 24000/1001.
        cfg_fps = self._parse(["--pid", "99", "--recipe", "slow-render", "--fps", "23.977", "-o", "clip.mp4"])
        self.assertAlmostEqual(cfg_fps.engine_opts["fixed_fps"], 24000.0 / 1001.0, places=9)

        # Pre-ack interruption must not stop a foreign session sharing the same output path,
        # and must stop only a session matching this caller's pre-bound `--request-id`.
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = Path(td) / "shared.mp4"
            cfg = self._parse(["--pid", "99", "--workflow", "start-wait", "-o", str(out_mp4)])
            # Case A: foreign client active with same output_path -> NO stop call!
            stops_foreign: list[list[str]] = []
            def runner_foreign(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "status" in args:
                    return _make_res(args, 0, {
                        "ok": True, "service_ok": True, "capture_ready": True, "pid": 99,
                        "state": "recording", "session_id": 55, "request_id": "foreign-other-req",
                        "output_path": str(out_mp4),
                    })
                if "start" in args:
                    self.assertIn("--request-id", args)
                    raise KeyboardInterrupt("user_cancel_before_ack")
                if "stop" in args:
                    stops_foreign.append(args)
                    return _make_res(args, 0, {"ok": True, "state": "completed"})
                raise AssertionError(args)

            receipt_a: dict = {"pre_status": {"session_id": 10}, "cleanup": {}, "cleanup_ok": True}
            with self.assertRaises(KeyboardInterrupt):
                sc._start_and_wait(
                    cfg, receipt_a,
                    lambda a, **k: runner_foreign(Path("agent"), a, **k),
                    ["--pid", "99"], ["--pid", "99", "start", "-o", str(out_mp4)],
                )
            self.assertEqual(stops_foreign, [], "pre-ack reconciliation stopped foreign client session!")
            self.assertTrue(receipt_a.get("owner_mismatch"), "foreign active session must set owner_mismatch")
            self.assertFalse(receipt_a.get("cleanup_ok"), "foreign active session must mark cleanup_ok=False")

            # Case B: active session matches caller's pre-bound --request-id -> MUST stop with matching id!
            seen_req_id: list[str] = []
            stops_own: list[list[str]] = []
            def runner_own(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "start" in args:
                    idx = args.index("--request-id")
                    seen_req_id.append(args[idx + 1])
                    raise KeyboardInterrupt("user_cancel_after_send")
                if "status" in args:
                    return _make_res(args, 0, {
                        "ok": True, "service_ok": True, "capture_ready": True, "pid": 99,
                        "state": "recording", "session_id": 56, "request_id": seen_req_id[0],
                        "output_path": str(out_mp4),
                    })
                if "stop" in args:
                    stops_own.append(args)
                    return _make_res(args, 0, {"ok": True, "state": "completed", "recording": False})
                raise AssertionError(args)

            receipt_b: dict = {"pre_status": {"session_id": 10}, "cleanup": {}, "cleanup_ok": True}
            with self.assertRaises(KeyboardInterrupt):
                sc._start_and_wait(
                    cfg, receipt_b,
                    lambda a, **k: runner_own(Path("agent"), a, **k),
                    ["--pid", "99"], ["--pid", "99", "start", "-o", str(out_mp4)],
                )
            self.assertEqual(len(stops_own), 1)
            self.assertIn(seen_req_id[0], stops_own[0])
            self.assertTrue(receipt_b["cleanup_ok"])

            # Case C: Synchronous native `start` still running after parent KeyboardInterrupt ->
            # initial status probes fail/timeout, later status returns matching active session -> MUST retry & stop!
            seen_req_c: list[str] = []
            stops_c: list[list[str]] = []
            status_calls_c = {"n": 0}
            def runner_delayed(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "start" in args:
                    idx = args.index("--request-id")
                    seen_req_c.append(args[idx + 1])
                    raise KeyboardInterrupt("user_cancel_while_native_start_busy")
                if "status" in args:
                    status_calls_c["n"] += 1
                    if status_calls_c["n"] <= 2:
                        return _make_res(args, 1, None, "pipe_busy_timeout")
                    return _make_res(args, 0, {
                        "ok": True, "service_ok": True, "capture_ready": True, "pid": 99,
                        "state": "recording", "session_id": 57, "request_id": seen_req_c[0],
                        "output_path": str(out_mp4),
                    })
                if "stop" in args:
                    stops_c.append(args)
                    return _make_res(args, 0, {"ok": True, "state": "completed", "recording": False})
                raise AssertionError(args)

            receipt_c: dict = {"pre_status": {"session_id": 10}, "cleanup": {}, "cleanup_ok": True}
            with self.assertRaises(KeyboardInterrupt):
                sc._start_and_wait(
                    cfg, receipt_c,
                    lambda a, **k: runner_delayed(Path("agent"), a, **k),
                    ["--pid", "99"], ["--pid", "99", "start", "-o", str(out_mp4)],
                    _reconcile_timeout_s=5.0, _reconcile_poll_s=0.01,
                )
            self.assertEqual(status_calls_c["n"], 3)
            self.assertEqual(len(stops_c), 1)
            self.assertIn(seen_req_c[0], stops_c[0])
            self.assertTrue(receipt_c["cleanup_ok"])

            # Case D: Healthy pipe status reporting valid failed terminal state (`state="failed", ok=False, service_ok=True`)
            # MUST finish reconciliation immediately in 1 poll with cleanup_ok=True (no 45-60s spin)!
            status_calls_d = {"n": 0}
            def runner_failed_terminal(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "start" in args:
                    raise KeyboardInterrupt("user_cancel_after_failed_start")
                if "status" in args:
                    status_calls_d["n"] += 1
                    return _make_res(args, 0, {
                        "ok": False, "service_ok": True, "capture_ready": True, "pid": 99,
                        "state": "failed", "session_id": 58, "request_id": "",
                        "host_restored": True, "output_path": str(out_mp4),
                    })
                raise AssertionError(args)

            receipt_d: dict = {"pre_status": {"session_id": 10}, "cleanup": {}, "cleanup_ok": True}
            with self.assertRaises(KeyboardInterrupt):
                sc._start_and_wait(
                    cfg, receipt_d,
                    lambda a, **k: runner_failed_terminal(Path("agent"), a, **k),
                    ["--pid", "99"], ["--pid", "99", "start", "-o", str(out_mp4)],
                    _reconcile_timeout_s=5.0, _reconcile_poll_s=0.01,
                )
            self.assertEqual(status_calls_d["n"], 1)
            self.assertTrue(receipt_d["cleanup_ok"])
            self.assertFalse(receipt_d.get("owner_mismatch"))

    def test_post_exit_held_com_mute_order_early_start_and_edge_cases(self) -> None:
        """Verify event-driven watcher starts before wait_ready/settle and closes BEFORE post-exit restore."""
        class _FakeComWatcher:
            def __init__(self, pid: int, events: list[str], *, fail_prepare: bool = False, fail_restore: bool = False) -> None:
                self.pid = pid
                self.events = events
                self.fail_prepare = fail_prepare
                self.fail_restore = fail_restore
                self.running = False
                self.apply_count = 1
                self.callback_mutes = 2
                self.paused_count = 0
                self.held_session_count = 1
                self.last_error = ""

            def start(self) -> None:
                self.running = True
                self.events.append(f"watcher.start:{self.pid}")

            def prepare_for_close(self, timeout_s: float = 5.0) -> dict:
                self.events.append(f"watcher.prepare_for_close:{self.pid}")
                if self.fail_prepare:
                    raise RuntimeError("injected_prepare_failure")
                return {"ok": True, "held_sessions": 1}

            def stop(self, timeout_s: float = 12.0) -> None:
                self.running = False
                self.events.append(f"watcher.stop:{self.pid}")

            def restore_and_stop(self, timeout_s: float = 12.0) -> dict:
                self.running = False
                self.events.append(f"watcher.restore_and_stop:{self.pid}")
                if self.fail_restore:
                    raise RuntimeError("injected_restore_failure")
                return {"ok": True, "restored": 1, "held_restored": 1}

        # 1. Early start (before wait_ready_sec & settle_sec) + prepare_for_close -> close -> post-exit restore_and_stop.
        events: list[str] = []
        status_n = {"n": 0}
        cfg = self._parse([
            "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
            "--workflow", "keepalive", "--keepalive-max-sec", "0.01",
            "--mute-mode", "wasapi", "--close-on-exit",
            "--wait-ready-sec", "5", "--settle-sec", "0.01",
        ])

        def runner_keepalive(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
            if "status" in args:
                status_n["n"] += 1
                events.append(f"status:{status_n['n']}")
                ready = status_n["n"] >= 2
                return _make_res(args, 0, {"ok": True, "service_ok": True, "capture_ready": ready, "pid": 4401})
            raise AssertionError(f"unexpected CLI call (should not call CLI mute-process restore): {args}")

        def sleep_log(sec: float) -> None:
            events.append(f"sleep:{sec}")

        def close_ok(pid: int, **_k: object) -> dict:
            events.append(f"close:{pid}")
            return {"ok": True, "wm_close_posted": 1}

        with mock.patch("sys.stdout", new_callable=io.StringIO):
            rc, rec = sc.execute_workflow(
                cfg,
                runner=runner_keepalive,
                close_fn=close_ok,
                find_procs_fn=lambda _n: [],
                is_alive_fn=lambda _pid: True,
                sleep_fn=sleep_log,
                mute_watcher_factory=lambda _ap, pid: _FakeComWatcher(pid, events),
            )
        self.assertEqual(rc, 0, rec)
        self.assertEqual(rec["cleanup"]["mute_restore_mode"], "post_exit_held_com")
        self.assertEqual(rec["cleanup"]["mute_keeper_mode"], "com_event")
        self.assertEqual(rec["cleanup"]["mute_keeper_callback_mutes"], 2)
        # Watcher MUST start right after launch status:1 and BEFORE wait_ready sleep / settle status!
        self.assertLess(events.index("watcher.start:4401"), events.index("sleep:0.5"))
        # Shutdown order MUST be: prepare_for_close -> close -> restore_and_stop!
        self.assertLess(events.index("watcher.prepare_for_close:4401"), events.index("close:4401"))
        self.assertLess(events.index("close:4401"), events.index("watcher.restore_and_stop:4401"))

        # 2. close_fn timeout/exception MUST STILL invoke restore_and_stop, fail cleanup_ok,
        # AND report close_failed_rollback_held_com (distinct from confirmed post_exit_held_com)!
        for close_behavior in ("timeout", "raise"):
            ev2: list[str] = []
            def _close_bad(pid: int, _b: str = close_behavior, **_k: object) -> dict:
                ev2.append(f"close:{pid}")
                if _b == "raise":
                    raise OSError("close_boom")
                return {"ok": False, "error": "timeout"}
            cfg2 = self._parse(["--exe", "g.exe", "--workflow", "launch-only", "--mute-mode", "wasapi", "--close-on-exit"])
            rc2, rec2 = sc.execute_workflow(
                cfg2,
                runner=lambda _p, a, **_k: _make_res(a, 0, {"ok": True, "capture_ready": True, "pid": 4402}),
                close_fn=_close_bad,
                find_procs_fn=lambda _n: [],
                sleep_fn=lambda _s: None,
                mute_watcher_factory=lambda _ap, pid: _FakeComWatcher(pid, ev2),
            )
            self.assertEqual(rc2, 1)
            self.assertFalse(rec2["cleanup_ok"])
            self.assertEqual(rec2["cleanup"]["mute_restore_mode"], "close_failed_rollback_held_com")
            self.assertEqual(ev2, [
                "watcher.start:4402",
                "watcher.prepare_for_close:4402",
                "close:4402",
                "watcher.restore_and_stop:4402",
            ])

        # 3. Post-exit restore_and_stop failure MUST set cleanup_ok=False and rc=1!
        ev3: list[str] = []
        rc3, rec3 = sc.execute_workflow(
            self._parse(["--exe", "g.exe", "--workflow", "launch-only", "--mute-mode", "wasapi", "--close-on-exit"]),
            runner=lambda _p, a, **_k: _make_res(a, 0, {"ok": True, "capture_ready": True, "pid": 4403}),
            close_fn=lambda pid, **_k: (ev3.append(f"close:{pid}") or {"ok": True}),
            find_procs_fn=lambda _n: [],
            sleep_fn=lambda _s: None,
            mute_watcher_factory=lambda _ap, pid: _FakeComWatcher(pid, ev3, fail_restore=True),
        )
        self.assertEqual(rc3, 1)
        self.assertFalse(rec3["cleanup_ok"])
        self.assertIn("injected_restore_failure", rec3["cleanup"].get("mute_restore_error", ""))

        # 4. prepare_for_close failure falls back safely to stop -> CLI restore -> close!
        ev4: list[str] = []
        def runner_fb(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
            if "status" in args:
                return _make_res(args, 0, {"ok": True, "capture_ready": True, "pid": 4404})
            if "mute-process" in args and "restore" in args:
                ev4.append("cli.restore")
                return _make_res(args, 0, {"ok": True})
            raise AssertionError(args)
        rc4, rec4 = sc.execute_workflow(
            self._parse(["--exe", "g.exe", "--workflow", "launch-only", "--mute-mode", "wasapi", "--close-on-exit"]),
            runner=runner_fb,
            close_fn=lambda pid, **_k: (ev4.append(f"close:{pid}") or {"ok": True}),
            find_procs_fn=lambda _n: [],
            sleep_fn=lambda _s: None,
            mute_watcher_factory=lambda _ap, pid: _FakeComWatcher(pid, ev4, fail_prepare=True),
        )
        self.assertEqual(rc4, 0, rec4)
        self.assertEqual(rec4["cleanup"]["mute_restore_mode"], "pre_close_cli_fallback")
        self.assertEqual(ev4, [
            "watcher.start:4404",
            "watcher.prepare_for_close:4404",
            "watcher.stop:4404",
            "cli.restore",
            "close:4404",
        ])

        # 5. unmute_for_audio + --close-on-exit restores held boot sessions via watcher.restore_and_stop
        # BEFORE record (covering retired boot sessions), then re-arms closing watcher!
        ev5: list[str] = []
        def runner_aud(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
            if "status" in args:
                ev5.append("status")
                return _make_res(args, 0, {"ok": True, "capture_ready": True, "pid": 4405, "bridge_level": 2})
            if "record" in args:
                ev5.append("record")
                return _make_res(args, 0, {"ok": True, "state": "completed"})
            raise AssertionError(args)
        rc5, rec5 = sc.execute_workflow(
            self._parse([
                "--exe", "g.exe", "--recipe", "realtime", "-o", "a.mp4",
                "--capture-audio", "--mute-mode", "wasapi", "--close-on-exit",
            ]),
            runner=runner_aud,
            close_fn=lambda pid, **_k: (ev5.append(f"close:{pid}") or {"ok": True}),
            find_procs_fn=lambda _n: [],
            sleep_fn=lambda _s: None,
            mute_watcher_factory=lambda _ap, pid: _FakeComWatcher(pid, ev5),
        )
        self.assertEqual(rc5, 0, rec5)
        self.assertEqual(rec5["cleanup"]["mute_restore_mode"], "post_exit_held_com")
        self.assertEqual(ev5, [
            "status",
            "watcher.start:4405",
            "watcher.restore_and_stop:4405",
            "record",
            "watcher.start:4405",
            "status",
            "watcher.prepare_for_close:4405",
            "close:4405",
            "watcher.restore_and_stop:4405",
        ])

        # 6. Attach mode (no close) uses live_held_com restore_and_stop directly!
        ev6: list[str] = []
        def runner_att(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
            if "status" in args:
                return _make_res(args, 0, {"ok": True, "capture_ready": True, "pid": 4406})
            if "mute-process" in args and "mute" in args:
                ev6.append("cli.mute")
                return _make_res(args, 0, {"ok": True})
            raise AssertionError(args)
        rc6, rec6 = sc.execute_workflow(
            self._parse(["--pid", "4406", "--workflow", "launch-only", "--mute-mode", "wasapi"]),
            runner=runner_att,
            sleep_fn=lambda _s: None,
            mute_watcher_factory=lambda _ap, pid: _FakeComWatcher(pid, ev6),
        )
        self.assertEqual(rc6, 0, rec6)
        self.assertEqual(rec6["cleanup"]["mute_restore_mode"], "live_held_com")
        self.assertEqual(ev6, ["cli.mute", "watcher.start:4406", "watcher.restore_and_stop:4406"])

        # 7. prepare_for_close() returning {"ok": False} (without raising) triggers explicit degraded fallback!
        class _FalsePrepWatcher(_FakeComWatcher):
            def prepare_for_close(self, timeout_s: float = 5.0) -> dict:
                self.events.append(f"watcher.prepare_for_close:{self.pid}")
                return {"ok": False, "errors": ["enum_failed"]}

        ev7: list[str] = []
        def runner_fb7(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
            if "status" in args:
                return _make_res(args, 0, {"ok": True, "capture_ready": True, "pid": 4407})
            if "mute-process" in args and "restore" in args:
                ev7.append("cli.restore")
                return _make_res(args, 0, {"ok": True})
            raise AssertionError(args)
        rc7, rec7 = sc.execute_workflow(
            self._parse(["--exe", "g.exe", "--workflow", "launch-only", "--mute-mode", "wasapi", "--close-on-exit"]),
            runner=runner_fb7,
            close_fn=lambda pid, **_k: (ev7.append(f"close:{pid}") or {"ok": True}),
            find_procs_fn=lambda _n: [],
            sleep_fn=lambda _s: None,
            mute_watcher_factory=lambda _ap, pid: _FalsePrepWatcher(pid, ev7),
        )
        self.assertEqual(rc7, 0, rec7)
        self.assertEqual(rec7["cleanup"]["mute_restore_mode"], "pre_close_cli_fallback")
        self.assertTrue(rec7["cleanup"].get("mute_degraded_pre_close_fallback"))
        self.assertIn("enum_failed", rec7["cleanup"].get("mute_prepare_for_close_error", ""))

        # 8. Default Windows runner uses ONE continuous in-process WasapiMuteWatcher across launch -> close -> restore!
        if os.name == "nt":
            ev8: list[str] = []
            class _InProcWatcher:
                def __init__(self, **_kw: object) -> None:
                    self.is_running = False
                    self.apply_count = 1
                    self.callback_mutes = 1
                    self.paused_count = 0
                    self.held_session_count = 1
                    self.last_error = ""
                    ev8.append("inproc.init")
                def prepare_for_close(self, timeout_s: float = 5.0) -> dict:
                    ev8.append("inproc.prepare_for_close")
                    return {"ok": True, "held_sessions": 1}
                def restore_and_stop(self, timeout_s: float = 12.0) -> dict:
                    self.is_running = False
                    ev8.append("inproc.restore_and_stop")
                    return {"ok": True, "restored": 1, "held_restored": 1}
                def stop(self, timeout_s: float = 12.0) -> None:
                    self.is_running = False
                    ev8.append("inproc.stop")

            fake_agent_mod = mock.Mock()
            fake_agent_mod.WasapiMuteWatcher.side_effect = lambda **kw: _InProcWatcher(**kw)
            def _fake_inproc_launch(*a, mute_watcher=None, **kw):
                assert mute_watcher is not None
                mute_watcher.is_running = True
                ev8.append("inproc.launch")
                return r"\\.\pipe\ue4ss_capture_4408", 4408
            fake_agent_mod.launch_ue_game.side_effect = _fake_inproc_launch
            fake_agent_mod.pipe_rpc.side_effect = lambda pipe, req, **kw: (
                ev8.append("inproc.pipe_status") or {"ok": True, "pid": 4408, "capture_ready": True}
            )
            cfg8 = self._parse(["--exe", "g.exe", "--workflow", "launch-only", "--mute-mode", "wasapi", "--close-on-exit"])
            with mock.patch.object(sc, "_load_uecap_agent_module", return_value=fake_agent_mod):
                rc8, rec8 = sc.execute_workflow(
                    cfg8,
                    close_fn=lambda pid, **_k: (ev8.append(f"close:{pid}") or {"ok": True}),
                    find_procs_fn=lambda _n: [],
                    sleep_fn=lambda _s: None,
                )
            self.assertEqual(rc8, 0, rec8)
            self.assertEqual(rec8["cleanup"]["mute_restore_mode"], "post_exit_held_com")
            self.assertEqual(ev8, [
                "inproc.init",
                "inproc.launch",
                "inproc.pipe_status",
                "inproc.prepare_for_close",
                "close:4408",
                "inproc.restore_and_stop",
            ])

            # 9. Keep-alive/attach without --close-on-exit: COM restore failure MUST NOT be masked by 0-session CLI retry!
            ev9: list[str] = []
            def runner_zero_cli(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "status" in args:
                    return _make_res(args, 0, {"ok": True, "capture_ready": True, "pid": 4409})
                if "mute-process" in args and "mute" in args:
                    return _make_res(args, 0, {"ok": True})
                if "mute-process" in args and "restore" in args:
                    ev9.append("cli.restore_zero")
                    return _make_res(args, 0, {"ok": True, "restored": 0, "preserved_muted": 0, "sessions": []})
                raise AssertionError(args)
            rc9, rec9 = sc.execute_workflow(
                self._parse(["--pid", "4409", "--workflow", "launch-only", "--mute-mode", "wasapi"]),
                runner=runner_zero_cli,
                sleep_fn=lambda _s: None,
                mute_watcher_factory=lambda _ap, pid: _FakeComWatcher(pid, ev9, fail_restore=True),
            )
            self.assertEqual(rc9, 1, rec9)
            self.assertFalse(rec9["cleanup_ok"], rec9)
            self.assertIn("restored 0 session", rec9["cleanup"].get("mute_restore_error", ""))

            # 10. In-process launch KeyboardInterrupt with --close-on-exit defers cleanly to prepare_for_close -> close -> restore!
            ev10: list[str] = []
            class _DeferredWatcher(_InProcWatcher):
                def prepare_for_close(self, timeout_s: float = 5.0) -> dict:
                    ev10.append("def.prepare_for_close")
                    return {"ok": True, "held_sessions": 1}
                def restore_and_stop(self, timeout_s: float = 12.0) -> dict:
                    self.is_running = False
                    ev10.append("def.restore_and_stop")
                    return {"ok": True, "restored": 1}

            fake_agent_intr = mock.Mock()
            fake_agent_intr.WasapiMuteWatcher.side_effect = lambda **kw: _DeferredWatcher(**kw)
            def _fake_intr_launch(*a, mute_watcher=None, launch_info=None, defer_rollback_on_failure=False, **kw):
                assert defer_rollback_on_failure is True
                mute_watcher.is_running = True
                if launch_info is not None:
                    launch_info.update({
                        "root_pid": 4410,
                        "restore_pid": 4410,
                        "pipe": r"\\.\pipe\ue4ss_capture_4410",
                        "deferred_to_caller_close": True,
                    })
                ev10.append("def.launch_kbint")
                raise KeyboardInterrupt()
            fake_agent_intr.launch_ue_game.side_effect = _fake_intr_launch
            with mock.patch.object(sc, "_load_uecap_agent_module", return_value=fake_agent_intr):
                rc10, rec10 = sc.execute_workflow(
                    self._parse(["--exe", "g.exe", "--workflow", "keepalive", "--mute-mode", "wasapi", "--close-on-exit"]),
                    close_fn=lambda pid, **_k: (ev10.append(f"def.close:{pid}") or {"ok": True}),
                    find_procs_fn=lambda _n: [],
                    is_alive_fn=lambda _pid: True,
                    sleep_fn=lambda _s: None,
                )
            self.assertEqual(rc10, 1, rec10)
            self.assertTrue(rec10["cleanup_ok"], rec10)
            self.assertEqual(rec10["cleanup"]["mute_restore_mode"], "post_exit_held_com")
            self.assertEqual(ev10, ["def.launch_kbint", "def.prepare_for_close", "def.close:4410", "def.restore_and_stop"])

    def test_source_size_monitor_and_ack_timeout_validation_and_forwarding(self) -> None:
        """Verify validation, forwarding to record/start, host parser compatibility, and dry-run planning."""
        # Valid normalization and forwarding.
        cfg = self._parse([
            "--pid", "4242", "-o", "out.mp4",
            "--source-size", "3840X2160",
            "--monitor", "m2",
            "--engine-ack-timeout-ms", "20000",
        ])
        self.assertEqual(cfg.source_size, "3840x2160")
        self.assertEqual(cfg.monitor, "m2")
        self.assertEqual(cfg.engine_ack_timeout_ms, 20000)

        for subcmd in ("record", "start"):
            built = sc.build_capture_subcommand_args(cfg, subcmd)
            self.assertIn("--source-size", built)
            self.assertEqual(built[built.index("--source-size") + 1], "3840x2160")
            self.assertIn("--monitor", built)
            self.assertEqual(built[built.index("--monitor") + 1], "m2")
            self.assertIn("--engine-ack-timeout-ms", built)
            self.assertEqual(built[built.index("--engine-ack-timeout-ms") + 1], "20000")

        # Default --monitor auto is omitted from child args.
        cfg_auto = self._parse(["--pid", "4242", "-o", "out.mp4", "--source-size", "5120x2880", "--monitor", "AUTO"])
        self.assertEqual(cfg_auto.monitor, "auto")
        self.assertNotIn("--monitor", sc.build_capture_subcommand_args(cfg_auto, "record"))
        self.assertNotIn("--monitor", sc.build_capture_subcommand_args(cfg_auto, "start"))

        # Validation rejects invalid source-size, empty monitor, and out-of-range engine-ack-timeout-ms.
        for bad in (
            ["--source-size", "3840"],
            ["--source-size", "3841x2160"],
            ["--source-size", "32x32"],
            ["--source-size", "8192x4322"],
            ["--source-size", "   "],
            ["--source-size", "abc"],
            ["--monitor", "   "],
            ["--engine-ack-timeout-ms", "0"],
            ["--engine-ack-timeout-ms", "-100"],
            ["--engine-ack-timeout-ms", "99"],
            ["--engine-ack-timeout-ms", "60001"],
        ):
            with self.subTest(bad=bad), self.assertRaises(sc.RunnerError):
                self._parse(["--pid", "4242", "-o", "out.mp4", *bad])

        # Generated record/start args parse cleanly through real host/uecap_agent.py LaunchParser.
        stop_err = host.CaptureError("stop_before_rpc")
        stop_err.rpc_sent = False
        for subcmd in ("record", "start"):
            cmd_args = ["--pid", "4242"] + sc.build_capture_subcommand_args(cfg, subcmd)
            with mock.patch.object(host, "resolve_pipe", return_value=(r"\\.\pipe\ue4ss_capture_4242", {"pid": 4242})), \
                 mock.patch.object(host, "pipe_rpc", side_effect=[
                     {"ok": True, "pid": 4242, "state": "idle", "capabilities": {"source_size": True, "monitor_routing": True}},
                     stop_err,
                 ]), \
                 mock.patch("sys.stderr", new_callable=io.StringIO) as err_buf:
                rc = host.main(cmd_args)
            self.assertEqual(rc, 1, err_buf.getvalue())
            self.assertIn("stop_before_rpc", err_buf.getvalue())

        # --dry-run renders --source-size, --monitor (when non-auto), and --engine-ack-timeout-ms for record and start-wait.
        for wf in ("record", "start-wait"):
            cfg_dry = self._parse([
                "--pid", "4242", "--workflow", wf, "-o", "clip.mp4",
                "--source-size", "3840x2160", "--monitor", r"\\.\DISPLAY2",
                "--engine-ack-timeout-ms", "18000", "--dry-run",
            ])
            rc_d, rec_d = sc.execute_workflow(cfg_dry)
            self.assertEqual(rc_d, 0, rec_d)
            joined = "\n".join(rec_d["commands"])
            self.assertIn("--source-size 3840x2160", joined)
            self.assertIn(r"--monitor \\.\DISPLAY2", joined)
            self.assertIn("--engine-ack-timeout-ms 18000", joined)

    def test_source_size_expect_coordination_2k_to_4k_and_fail_closed(self) -> None:
        """Verify 2K->4K pre_status allowance, capabilities fast-fail, post-capture fail-closed checks, and summary fields."""
        # 1. _summarize_status preserves compact source & capabilities summary fields.
        summ = sc._summarize_status({
            "ok": True,
            "state": "completed",
            "capabilities": {"source_size": True, "monitor_routing": True, "two_stage_startup": True},
            "source": {
                "requested": [3840, 2160],
                "actual": [3840, 2160],
                "route": "oversized_windowed",
                "source_size_verified": True,
                "source_size_mismatch_count": 0,
                "requested_monitor": "m2",
                "monitor": "m2",
                "monitor_verified": True,
                "monitor_matched": True,
                "restore_pending": False,
                "dpi": 96,
                "extra_unused_field": "dropped",
            },
        })
        self.assertEqual(summ["capabilities"], {"source_size": True, "monitor_routing": True})
        self.assertEqual(summ["source"], {
            "requested": [3840, 2160],
            "actual": [3840, 2160],
            "route": "oversized_windowed",
            "source_size_verified": True,
            "source_size_mismatch_count": 0,
            "requested_monitor": "m2",
            "monitor": "m2",
            "monitor_verified": True,
            "monitor_matched": True,
            "restore_pending": False,
            "dpi": 96,
        })

        # 2. Without --source-size, --expect-width/height still fails pre-capture on 2560x1600 desktop.
        cfg_no_ss = self._parse(["--pid", "55", "-o", "clip.mp4", "--expect-width", "3840", "--expect-height", "2160"])
        seen_no_ss: list[list[str]] = []
        rc_no_ss, rec_no_ss = sc.execute_workflow(
            cfg_no_ss,
            runner=lambda _p, a, **_k: (seen_no_ss.append(a) or _make_res(a, 0, {
                "ok": True, "service_ok": True, "capture_ready": True, "pid": 55,
                "bridge_level": 2, "swapchain_width": 2560, "swapchain_height": 1600,
            })),
            sleep_fn=lambda _s: None,
        )
        self.assertEqual(rc_no_ss, 1)
        self.assertIn("SwapChain width mismatch", rec_no_ss["error"])
        self.assertEqual(len(seen_no_ss), 1)

        # 3. With --source-size, explicit capabilities.source_size=False (or monitor_routing=False) fails fast pre-capture.
        for extra_flags, cap_obj, err_sub in (
            (["--source-size", "3840x2160"], {"source_size": False}, "capabilities.source_size=false"),
            (["--monitor", "m2"], {"source_size": True, "monitor_routing": False}, "capabilities.monitor_routing=false"),
        ):
            cfg_cap = self._parse(["--pid", "55", "-o", "clip.mp4", *extra_flags])
            calls_cap: list[list[str]] = []
            rc_cap, rec_cap = sc.execute_workflow(
                cfg_cap,
                runner=lambda _p, a, _caps=cap_obj, **_k: (calls_cap.append(a) or _make_res(a, 0, {
                    "ok": True, "service_ok": True, "capture_ready": True, "pid": 55,
                    "bridge_level": 2, "swapchain_width": 2560, "swapchain_height": 1600,
                    "capabilities": _caps,
                })),
                sleep_fn=lambda _s: None,
            )
            self.assertEqual(rc_cap, 1, rec_cap)
            self.assertIn(err_sub, rec_cap["error"])
            self.assertEqual(len(calls_cap), 1)

        # 4. 2K desktop pre_status (2560x1600) + --source-size 3840x2160 + --expect-width 3840 --expect-height 2160
        # succeeds on both `record` and `start-wait` when final payload verifies 3840x2160.
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = Path(td) / "native_4k.mp4"

            def _ok_final(out_w: int = 3840, out_h: int = 2160, req_id: str = "r-4k") -> dict:
                return {
                    "ok": True,
                    "state": "completed",
                    "recording": False,
                    "session_id": 77,
                    "request_id": req_id,
                    "output_path": str(out_mp4),
                    "encoded_frames": 60,
                    "output_width": out_w,
                    "output_height": out_h,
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
                    "ffprobe": {"streams": [{"width": out_w, "height": out_h, "nb_read_frames": "60"}]},
                }

            for wf in ("record", "start-wait"):
                cfg_4k = self._parse([
                    "--pid", "55", "--workflow", wf, "-o", str(out_mp4),
                    "--source-size", "3840x2160", "--expect-width", "3840", "--expect-height", "2160",
                ])
                bound_req = [""]

                def _runner_ok(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                    if "status" in args:
                        return _make_res(args, 0, {
                            "ok": True, "service_ok": True, "capture_ready": True, "pid": 55,
                            "bridge_level": 2, "swapchain_width": 2560, "swapchain_height": 1600,
                            "capabilities": {"source_size": True, "monitor_routing": True},
                        })
                    if "record" in args:
                        self.assertIn("--source-size", args)
                        return _make_res(args, 0, _ok_final())
                    if "start" in args:
                        self.assertIn("--source-size", args)
                        bound_req[0] = args[args.index("--request-id") + 1]
                        return _make_res(args, 0, {
                            "ok": True, "state": "recording", "recording": True,
                            "session_id": 77, "request_id": bound_req[0], "output_path": str(out_mp4),
                        })
                    if "wait" in args:
                        return _make_res(args, 0, _ok_final(req_id=bound_req[0]))
                    raise AssertionError(args)

                rc_4k, rec_4k = sc.execute_workflow(cfg_4k, runner=_runner_ok, sleep_fn=lambda _s: None)
                self.assertEqual(rc_4k, 0, (wf, rec_4k))
                self.assertTrue(rec_4k["capture_ok"])
                self.assertEqual(rec_4k["pre_status"]["capabilities"]["source_size"], True)
                self.assertEqual(rec_4k["capture"]["source"]["source_size_verified"], True)

            # 5. Post-capture fail-closed verification catches unverified / mismatched source or output dimensions.
            fail_variants: list[tuple[str, list[str], dict]] = []
            for label, extra_f, mut in (
                ("missing_source", [], lambda d: d.pop("source")),
                ("source_unverified", [], lambda d: d["source"].__setitem__("source_size_verified", False)),
                ("mismatch_count_nonzero", [], lambda d: d["source"].__setitem__("source_size_mismatch_count", 1)),
                ("first_dim_wrong", [], lambda d: d["source"].__setitem__("first_source_width", 2560)),
                ("last_dim_wrong", [], lambda d: d["source"].__setitem__("last_source_height", 1600)),
                ("restore_pending", [], lambda d: d["source"].__setitem__("restore_pending", True)),
                ("expect_ffprobe_wrong", ["--expect-width", "3840", "--expect-height", "2160"],
                 lambda d: (d.update(output_width=2560, output_height=1600), d["ffprobe"]["streams"][0].update(width=2560, height=1600))),
                ("expect_missing_output_dims", ["--expect-width", "3840", "--expect-height", "2160"],
                 lambda d: (d.pop("output_width"), d.pop("output_height"), d.pop("ffprobe"))),
                ("ffprobe_vs_output_drift", [], lambda d: d["ffprobe"]["streams"][0].update(width=2560, height=1600)),
            ):
                p = _ok_final()
                mut(p)
                fail_variants.append((label, extra_f, p))

            for label, extra_f, bad_payload in fail_variants:
                with self.subTest(case=label):
                    cfg_bad = self._parse([
                        "--pid", "55", "-o", str(out_mp4), "--source-size", "3840x2160", *extra_f,
                    ])

                    def _runner_bad(_p: Path, args: list[str], _bp: dict = bad_payload, **_k: object) -> sc.AgentCallResult:
                        if "status" in args:
                            return _make_res(args, 0, {
                                "ok": True, "service_ok": True, "capture_ready": True, "pid": 55,
                                "bridge_level": 2, "swapchain_width": 2560, "swapchain_height": 1600,
                                "capabilities": {"source_size": True},
                            })
                        if "record" in args:
                            return _make_res(args, 0, _bp)
                        raise AssertionError(args)

                    rc_b, rec_b = sc.execute_workflow(cfg_bad, runner=_runner_bad, sleep_fn=lambda _s: None)
                    self.assertEqual(rc_b, 2, (label, rec_b))
                    self.assertFalse(rec_b["capture_ok"], (label, rec_b))
                    self.assertFalse(rec_b["ok"], (label, rec_b))

            # 6. --source-size 3840x2160 --downscale 2 passes on 1920x1080 and rejects 3840x2160.
            for extra_exp in ([], ["--expect-width", "1920", "--expect-height", "1080"]):
                cfg_ds = self._parse([
                    "--pid", "55", "-o", str(out_mp4), "--source-size", "3840x2160", "--downscale", "2", *extra_exp,
                ])
                rc_ds_ok, rec_ds_ok = sc.execute_workflow(
                    cfg_ds,
                    runner=lambda _p, a, **_k: _make_res(a, 0, (
                        {"ok": True, "service_ok": True, "capture_ready": True, "pid": 55,
                         "bridge_level": 2, "swapchain_width": 2560, "swapchain_height": 1600,
                         "capabilities": {"source_size": True}}
                        if "status" in a else _ok_final(1920, 1080)
                    )),
                    sleep_fn=lambda _s: None,
                )
                self.assertEqual(rc_ds_ok, 0, (extra_exp, rec_ds_ok))
                self.assertTrue(rec_ds_ok["capture_ok"])

                rc_ds_bad, rec_ds_bad = sc.execute_workflow(
                    cfg_ds,
                    runner=lambda _p, a, **_k: _make_res(a, 0, (
                        {"ok": True, "service_ok": True, "capture_ready": True, "pid": 55,
                         "bridge_level": 2, "swapchain_width": 2560, "swapchain_height": 1600,
                         "capabilities": {"source_size": True}}
                        if "status" in a else _ok_final(3840, 2160)
                    )),
                    sleep_fn=lambda _s: None,
                )
                self.assertEqual(rc_ds_bad, 2, (extra_exp, rec_ds_bad))
                self.assertFalse(rec_ds_bad["capture_ok"])

    def test_audio_failure_close_rearm_attach_early_mute_and_workflow_option_guards(self) -> None:
        """Verify audio start-wait failure re-arms closing mute, attach mutes before wait_ready/settle, and empty/non-capture options fail closed."""
        class _TrackComWatcher:
            def __init__(self, pid: int, events: list[str], *, fail_on_call: int | None = None, call_counter: list[int] | None = None) -> None:
                self.pid = pid
                self.events = events
                self.fail_on_call = fail_on_call
                self.call_counter = call_counter if call_counter is not None else [0]
                self.apply_count = 1
                self.callback_mutes = 0
                self.paused_count = 0
                self.last_error = ""

            def start(self, timeout_s: float = 5.0) -> None:
                self.call_counter[0] += 1
                self.events.append(f"watcher.start:{self.pid}#{self.call_counter[0]}")
                if self.fail_on_call is not None and self.call_counter[0] == self.fail_on_call:
                    raise RuntimeError("injected_rearm_start_failure")

            def stop(self, timeout_s: float = 5.0) -> None:
                self.events.append(f"watcher.stop:{self.pid}")

            def prepare_for_close(self, timeout_s: float = 5.0) -> dict:
                self.events.append(f"watcher.prepare_for_close:{self.pid}")
                return {"ok": True, "held_sessions": 1}

            def restore_and_stop(self, timeout_s: float = 5.0) -> dict:
                self.events.append(f"watcher.restore_and_stop:{self.pid}")
                return {"ok": True, "restored": 1, "held_restored": 1}

        # 1a. Audio start-wait rejected by host precheck still re-arms closing mute before WM_CLOSE.
        with tempfile.TemporaryDirectory() as td:
            out_mp4 = Path(td) / "sw_reject.mp4"
            ev_rej: list[str] = []
            cnt_rej = [0]
            cfg_rej = self._parse([
                "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                "--workflow", "start-wait", "-o", str(out_mp4),
                "--capture-audio", "--mute-mode", "wasapi", "--close-on-exit",
            ])

            def _runner_rej(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "status" in args:
                    ev_rej.append("status")
                    return _make_res(args, 0, {"ok": True, "service_ok": True, "capture_ready": True, "pid": 4501})
                if "start" in args:
                    ev_rej.append("start_rejected")
                    return _make_res(args, 1, {"ok": False, "error": "unsupported_audio_mix_channels"})
                raise AssertionError(args)

            rc_rej, rec_rej = sc.execute_workflow(
                cfg_rej,
                runner=_runner_rej,
                close_fn=lambda pid, **_k: (ev_rej.append(f"close:{pid}") or {"ok": True}),
                find_procs_fn=lambda _n: [],
                sleep_fn=lambda _s: None,
                mute_watcher_factory=lambda _ap, pid: _TrackComWatcher(pid, ev_rej, call_counter=cnt_rej),
            )
            self.assertEqual(rc_rej, 1, rec_rej)
            self.assertTrue(rec_rej["cleanup_ok"], rec_rej)
            self.assertEqual(rec_rej["cleanup"]["mute_restore_mode"], "post_exit_held_com")
            self.assertEqual(ev_rej, [
                "status",
                "watcher.start:4501#1",
                "watcher.restore_and_stop:4501",
                "start_rejected",
                "watcher.start:4501#2",
                "watcher.prepare_for_close:4501",
                "close:4501",
                "watcher.restore_and_stop:4501",
            ])

            # 1b. Audio start-wait trigger-cmd failure (after emergency stop succeeds) re-arms closing mute before WM_CLOSE.
            ev_trg: list[str] = []
            cnt_trg = [0]
            cfg_trg = self._parse([
                "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                "--workflow", "start-wait", "-o", str(out_mp4),
                "--capture-audio", "--mute-mode", "wasapi", "--close-on-exit",
                "--trigger-cmd", "failing-hook",
            ])

            def _runner_trg(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "status" in args:
                    return _make_res(args, 0, {"ok": True, "service_ok": True, "capture_ready": True, "pid": 4502})
                if "start" in args:
                    ev_trg.append("start")
                    rid = args[args.index("--request-id") + 1]
                    return _make_res(args, 0, {
                        "ok": True, "recording": True, "state": "recording",
                        "session_id": 88, "request_id": rid, "output_path": str(out_mp4),
                    })
                if "stop" in args:
                    ev_trg.append("emergency_stop")
                    rid = args[args.index("--expected-request-id") + 1]
                    return _make_res(args, 0, {
                        "ok": True, "recording": False, "state": "completed",
                        "session_id": 88, "request_id": rid, "output_path": str(out_mp4),
                    })
                raise AssertionError(args)

            with mock.patch.object(sc, "run_hook_command", side_effect=sc.RunnerError("trigger failed")):
                rc_trg, rec_trg = sc.execute_workflow(
                    cfg_trg,
                    runner=_runner_trg,
                    close_fn=lambda pid, **_k: (ev_trg.append(f"close:{pid}") or {"ok": True}),
                    find_procs_fn=lambda _n: [],
                    sleep_fn=lambda _s: None,
                    mute_watcher_factory=lambda _ap, pid: _TrackComWatcher(pid, ev_trg, call_counter=cnt_trg),
                )
            self.assertEqual(rc_trg, 1, rec_trg)
            self.assertTrue(rec_trg["cleanup_ok"], rec_trg)
            self.assertEqual(rec_trg["cleanup"]["mute_restore_mode"], "post_exit_held_com")
            self.assertEqual(ev_trg, [
                "watcher.start:4502#1",
                "watcher.restore_and_stop:4502",
                "start",
                "emergency_stop",
                "watcher.start:4502#2",
                "watcher.prepare_for_close:4502",
                "close:4502",
                "watcher.restore_and_stop:4502",
            ])

            # 1c. Closing re-arm failure marks cleanup_ok=False with explicit mute_restore_mode="closing_rearm_failed".
            ev_rf: list[str] = []
            cnt_rf = [0]
            rc_rf, rec_rf = sc.execute_workflow(
                cfg_rej,
                runner=_runner_rej,
                close_fn=lambda pid, **_k: (ev_rf.append(f"close:{pid}") or {"ok": True}),
                find_procs_fn=lambda _n: [],
                sleep_fn=lambda _s: None,
                mute_watcher_factory=lambda _ap, pid: _TrackComWatcher(pid, ev_rf, fail_on_call=2, call_counter=cnt_rf),
            )
            self.assertEqual(rc_rf, 1, rec_rf)
            self.assertFalse(rec_rf["cleanup_ok"], rec_rf)
            self.assertEqual(rec_rf["cleanup"]["mute_restore_mode"], "closing_rearm_failed")
            self.assertIn("injected_rearm_start_failure", rec_rf["cleanup"]["closing_mute_rearm_error"])

            # 2. Attach mode (--pid) mutes BEFORE wait_ready sleep and BEFORE settle_sec sleep.
            for wf in ("record", "start-wait"):
                ev_att: list[str] = []
                st_calls = {"n": 0}
                cfg_att = self._parse([
                    "--pid", "4503", "--workflow", wf, "-o", str(out_mp4),
                    "--mute-mode", "wasapi", "--wait-ready-sec", "5", "--settle-sec", "0.25",
                ])

                def _runner_att(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                    if "status" in args:
                        st_calls["n"] += 1
                        ev_att.append(f"status:{st_calls['n']}")
                        return _make_res(args, 0, {
                            "ok": True, "service_ok": True, "capture_ready": st_calls["n"] >= 2,
                            "pid": 4503, "recording": False, "state": "idle",
                        })
                    if "mute-process" in args and "mute" in args:
                        ev_att.append("cli.mute")
                        return _make_res(args, 0, {"ok": True})
                    if "record" in args:
                        ev_att.append("record")
                        return _make_res(args, 0, {"ok": True, "state": "completed", "recording": False})
                    if "start" in args:
                        ev_att.append("start")
                        rid = args[args.index("--request-id") + 1]
                        return _make_res(args, 0, {
                            "ok": True, "recording": True, "state": "recording",
                            "session_id": 91, "request_id": rid, "output_path": str(out_mp4),
                        })
                    if "wait" in args:
                        ev_att.append("wait")
                        return _make_res(args, 0, {
                            "ok": True, "recording": False, "state": "completed",
                            "session_id": 91, "request_id": rec_req_id[0], "output_path": str(out_mp4),
                        })
                    raise AssertionError(args)

                rec_req_id = [""]
                def _runner_att_wrap(p: Path, args: list[str], **k: object) -> sc.AgentCallResult:
                    if "start" in args and "--request-id" in args:
                        rec_req_id[0] = args[args.index("--request-id") + 1]
                    return _runner_att(p, args, **k)

                rc_att, rec_att = sc.execute_workflow(
                    cfg_att,
                    runner=_runner_att_wrap,
                    sleep_fn=lambda s: ev_att.append(f"sleep:{s}"),
                    mute_watcher_factory=lambda _ap, pid: _TrackComWatcher(pid, ev_att),
                )
                self.assertEqual(rc_att, 0, (wf, rec_att))
                self.assertLess(ev_att.index("cli.mute"), ev_att.index("sleep:0.5"), (wf, ev_att))
                self.assertLess(ev_att.index("watcher.start:4503#1"), ev_att.index("sleep:0.5"), (wf, ev_att))
                self.assertLess(ev_att.index("watcher.start:4503#1"), ev_att.index("sleep:0.25"), (wf, ev_att))

            # 3. Explicit empty --source-size= and --monitor= fail closed; dry-run also rejects them.
            for bad_flag in ("--source-size=", "--monitor="):
                with self.assertRaises(sc.RunnerError):
                    self._parse(["--pid", "55", "-o", str(out_mp4), bad_flag])

            # 4. keepalive and launch-only reject --source-size / non-auto --monitor and never bypass --expect-width/height.
            for non_cap_wf in ("keepalive", "launch-only"):
                base_args = ["--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe", "--workflow", non_cap_wf]
                with self.assertRaises(sc.RunnerError):
                    self._parse(base_args + ["--source-size", "3840x2160"])
                with self.assertRaises(sc.RunnerError):
                    self._parse(base_args + ["--monitor", "m2"])
                # Defense-in-depth: direct CaptureConfig with source_size on non-capture workflow still enforces --expect-width.
                cfg_nc = self._parse(base_args + ["--expect-width", "3840", "--expect-height", "2160"])
                cfg_nc = dataclasses.replace(cfg_nc, source_size="3840x2160")
                rc_nc, rec_nc = sc.execute_workflow(
                    cfg_nc,
                    runner=lambda _p, a, **_k: _make_res(a, 0, {
                        "ok": True, "service_ok": True, "capture_ready": True, "pid": 4504,
                        "swapchain_width": 2560, "swapchain_height": 1600,
                        "capabilities": {"source_size": True},
                    }),
                    find_procs_fn=lambda _n: [],
                    sleep_fn=lambda _s: None,
                )
                self.assertEqual(rc_nc, 1, (non_cap_wf, rec_nc))
                self.assertIn("SwapChain width mismatch", rec_nc["error"])

            # 5. Dry-run mute_plan_note distinguishes stop-and-rearm for audio capture + close-on-exit.
            cfg_dr_aud = self._parse([
                "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                "-o", str(out_mp4), "--capture-audio", "--mute-mode", "wasapi", "--close-on-exit", "--dry-run",
            ])
            rc_dr, rec_dr = sc.execute_workflow(cfg_dr_aud)
            self.assertEqual(rc_dr, 0, rec_dr)
            if os.name == "nt":
                self.assertIn("re-armed", rec_dr.get("mute_plan_note", ""))

            # 6a. Pre-ack interrupt where status saw our session but guarded stop returns owner_mismatch=true:
            #     must propagate owner_mismatch, skip closing mute re-arm, and refuse to close foreign session.
            ev_om1: list[str] = []
            cnt_om1 = [0]
            seen_req_id = [""]
            st_n_om1 = {"n": 0}
            cfg_om1 = self._parse([
                "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                "--workflow", "start-wait", "-o", str(out_mp4),
                "--capture-audio", "--mute-mode", "wasapi", "--close-on-exit",
            ])

            def _runner_om1(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                if "status" in args:
                    st_n_om1["n"] += 1
                    if st_n_om1["n"] == 1:
                        return _make_res(args, 0, {"ok": True, "service_ok": True, "capture_ready": True, "pid": 4505})
                    return _make_res(args, 0, {
                        "ok": True, "service_ok": True, "capture_ready": True, "pid": 4505,
                        "recording": True, "state": "recording", "session_id": 8,
                        "request_id": seen_req_id[0], "output_path": str(out_mp4),
                    })
                if "start" in args:
                    seen_req_id[0] = args[args.index("--request-id") + 1]
                    raise KeyboardInterrupt("interrupted before start ack")
                if "stop" in args:
                    ev_om1.append("guarded_stop_owner_mismatch")
                    return _make_res(args, 1, {
                        "ok": False, "owner_mismatch": True, "error": "active_session_owner_mismatch",
                        "session_id": 9, "request_id": "foreign-req", "recording": True, "state": "recording",
                    })
                raise AssertionError(args)

            rc_om1, rec_om1 = sc.execute_workflow(
                cfg_om1,
                runner=_runner_om1,
                close_fn=lambda pid, **_k: (ev_om1.append(f"close:{pid}") or {"ok": True}),
                find_procs_fn=lambda _n: [],
                sleep_fn=lambda _s: None,
                mute_watcher_factory=lambda _ap, pid: _TrackComWatcher(pid, ev_om1, call_counter=cnt_om1),
            )
            self.assertEqual(rc_om1, 1, rec_om1)
            self.assertTrue(rec_om1.get("owner_mismatch"), rec_om1)
            self.assertFalse(rec_om1["cleanup_ok"], rec_om1)
            self.assertEqual(cnt_om1[0], 1, ev_om1)
            self.assertNotIn("close:4505", ev_om1)
            self.assertEqual(rec_om1["cleanup"]["close"]["error"], "close_skipped_after_owner_or_mute_failure")

            # 6b. Foreign active session rejection on `start` or `record` must set owner_mismatch,
            #     skip closing mute re-arm, and refuse to close the target process.
            for wf_f in ("start-wait", "record"):
                ev_om2: list[str] = []
                cnt_om2 = [0]
                cfg_om2 = self._parse([
                    "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                    "--workflow", wf_f, "-o", str(out_mp4),
                    "--capture-audio", "--mute-mode", "wasapi", "--close-on-exit",
                ])

                def _runner_om2(_p: Path, args: list[str], **_k: object) -> sc.AgentCallResult:
                    if "status" in args:
                        return _make_res(args, 0, {"ok": True, "service_ok": True, "capture_ready": True, "pid": 4506})
                    if "start" in args or "record" in args:
                        ev_om2.append("foreign_reject")
                        return _make_res(args, 1, {
                            "ok": False, "recording": True, "capture_audio_active": True,
                            "state": "recording", "session_id": 12,
                            "error": "A recording session is still active or draining; wait for completion first.",
                        })
                    raise AssertionError(args)

                rc_om2, rec_om2 = sc.execute_workflow(
                    cfg_om2,
                    runner=_runner_om2,
                    close_fn=lambda pid, **_k: (ev_om2.append(f"close:{pid}") or {"ok": True}),
                    find_procs_fn=lambda _n: [],
                    sleep_fn=lambda _s: None,
                    mute_watcher_factory=lambda _ap, pid: _TrackComWatcher(pid, ev_om2, call_counter=cnt_om2),
                )
                self.assertEqual(rc_om2, 1, (wf_f, rec_om2))
                self.assertTrue(rec_om2.get("owner_mismatch"), (wf_f, rec_om2))
                self.assertFalse(rec_om2["cleanup_ok"], (wf_f, rec_om2))
                self.assertEqual(cnt_om2[0], 1, (wf_f, ev_om2))
                self.assertNotIn("close:4506", ev_om2)
                self.assertEqual(rec_om2["cleanup"]["close"]["error"], "close_skipped_after_owner_or_mute_failure")

            # 6c. Host timeout reconciliation (`foreign_active` / `owner_mismatch` or legacy text) and nested
            #     `cleanup.owner_mismatch=true` (even with matching top-level request_id) must protect foreign
            #     sessions across both `record` and `start-wait`, for both `--close-on-exit` and `--restore-window-on-exit`.
            for wf_h in ("start-wait", "record"):
                for case_name, make_reject_payload in (
                    ("timeout_structured_foreign", lambda _rid: {
                        "ok": False, "owner_mismatch": True, "foreign_active": True, "session_id": 77,
                        "error": "Pipe RPC start timed out (active session 77 belongs to another request; left untouched)",
                    }),
                    ("timeout_text_only_foreign", lambda _rid: {
                        "ok": False,
                        "error": "Pipe RPC start timed out (active session 77 belongs to another request; left untouched)",
                    }),
                    ("nested_cleanup_owner_mismatch", lambda rid: {
                        "ok": False, "error": "host_window_verification_failed",
                        "request_id": rid,
                        "cleanup": {"stopped": False, "owner_mismatch": True},
                    }),
                ):
                    for mode_flags, expect_close in (
                        (["--close-on-exit"], True),
                        (["--restore-window-on-exit"], False),
                    ):
                        ev_h: list[str] = []
                        cnt_h = [0]
                        cfg_h = self._parse([
                            "--exe", r"C:\Games\Sample\Sample-Win64-Shipping.exe",
                            "--workflow", wf_h, "-o", str(out_mp4),
                            "--capture-audio", "--mute-mode", "wasapi", *mode_flags,
                        ])

                        def _runner_h(_p: Path, args: list[str], _mk=make_reject_payload, **_k: object) -> sc.AgentCallResult:
                            if "status" in args:
                                return _make_res(args, 0, {"ok": True, "service_ok": True, "capture_ready": True, "pid": 4507})
                            if "window-ctl" in args:
                                ev_h.append("window_restore")
                                return _make_res(args, 0, {"ok": True})
                            if "start" in args or "record" in args:
                                rid = args[args.index("--request-id") + 1] if "--request-id" in args else "req-record"
                                ev_h.append("host_reject")
                                return _make_res(args, 1, _mk(rid))
                            raise AssertionError(args)

                        rc_h, rec_h = sc.execute_workflow(
                            cfg_h,
                            runner=_runner_h,
                            close_fn=lambda pid, **_k: (ev_h.append(f"close:{pid}") or {"ok": True}),
                            find_procs_fn=lambda _n: [],
                            sleep_fn=lambda _s: None,
                            mute_watcher_factory=lambda _ap, pid: _TrackComWatcher(pid, ev_h, call_counter=cnt_h),
                        )
                        tag = (wf_h, case_name, mode_flags)
                        self.assertEqual(rc_h, 1, (tag, rec_h))
                        self.assertTrue(rec_h.get("owner_mismatch"), (tag, rec_h))
                        self.assertFalse(rec_h["cleanup_ok"], (tag, rec_h))
                        self.assertEqual(cnt_h[0], 1, (tag, ev_h))
                        self.assertNotIn("window_restore", ev_h, tag)
                        self.assertNotIn("close:4507", ev_h, tag)
                        if expect_close:
                            self.assertEqual(
                                rec_h["cleanup"]["close"]["error"],
                                "close_skipped_after_owner_or_mute_failure",
                                tag,
                            )


if __name__ == "__main__":
    unittest.main(verbosity=2)

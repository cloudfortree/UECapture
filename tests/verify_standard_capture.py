#!/usr/bin/env python3
"""Offline unit tests for examples/standard_capture.py."""

from __future__ import annotations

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

            # F-P2-18: sync-complete MUST be rejected when --trigger-cmd was required.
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

    def test_r7_replaced_owners_including_sync_and_deadline(self):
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

    def test_r7_deadline_target_and_pure_timer(self):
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

    def test_r7_wait_rcs_and_guarded_emergency_stop(self):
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

    def test_r7_sensitive_receipts_and_parser(self):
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

    def test_r7_rules_audio_numeric_and_target_validation(self):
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

    def test_r7_cleanup_codes_retries_and_close_order(self):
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

    def test_r7_keepalive_streams_and_signals(self):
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

    def test_r7_busy_attach_settle_prep_and_cloak(self):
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
    def test_r7_tree_close_and_query_failure(self):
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

    def test_r7_hook_launch_and_argparse(self):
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

    def test_r2_canonical_fps_and_pre_ack_request_id_ownership(self) -> None:
        # F-P2-13: slow-render auto-derived fixed_fps aligns with native rational 24000/1001.
        cfg_fps = self._parse(["--pid", "99", "--recipe", "slow-render", "--fps", "23.977", "-o", "clip.mp4"])
        self.assertAlmostEqual(cfg_fps.engine_opts["fixed_fps"], 24000.0 / 1001.0, places=9)

        # F-P2-17: Pre-ack interruption MUST NOT stop a foreign session sharing the same output path,
        # and MUST stop ONLY a session matching this caller's pre-bound `--request-id`.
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

            # Case C (F-P2-17 R3): Synchronous native `start` still running after parent KeyboardInterrupt ->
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

            # Case D (F-P2-17 R4): Healthy pipe status reporting valid failed terminal state (`state="failed", ok=False, service_ok=True`)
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


if __name__ == "__main__":
    unittest.main(verbosity=2)

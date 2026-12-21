#!/usr/bin/env python3
"""Canonical reference capture runner for UECapture (UE 4.7 - 5.8).

This script wraps ``host/uecap_agent.py`` using standard-library Python 3.10+ only
and encodes the repository's background-automation guardrails so callers and AI
agents do not have to re-implement error-prone wrapper boilerplate:

1. Passes JSON options via argv lists or files (avoids PowerShell 5.1 quote stripping).
2. Spawns every child process with ``CREATE_NO_WINDOW`` and ``shell=False``.
3. Places global flags (``--pid``, ``--launch-mode``, ``--exe``, ...) before subcommands.
4. Verifies ``capture_ready``, ``bridge_level``, and actual SwapChain dimensions,
   and fails fast on non-zero launch exit instead of chaining 15 s RPC timeouts.
5. Keeps audio muting strictly opt-in (``--mute-mode {none,wasapi,nosound}``):
   - ``wasapi`` launches with a continuous in-process CoreAudio ``WasapiMuteWatcher``
     (when using the default Windows runner and compatible ``uecap_agent.py``) so a
     single event-driven watcher covers boot, ``wait_ready_sec``/``settle_sec``,
     late/recreated streams, and shutdown without a cross-process handoff gap.
     Stops & restores mute before recording when ``--capture-audio`` is requested
     (unless ``--allow-session-mute`` is passed with deterministic audio). When
     ``--close-on-exit`` is enabled, holds the session COM handles across
     ``WM_CLOSE`` and restores Windows Volume Mixer state *after* confirmed exit
     (falling back to pre-close CLI restore with explicit telemetry only if COM
     is unavailable).
   - ``nosound`` passes ``-nosound`` at launch (rejected with ``--capture-audio``).
6. Never calls ``window-ctl --mode restore`` right before ``WM_CLOSE`` (avoids
   brief window/console flashes on shutdown). Only restores when handing a
   still-running window back via ``--restore-window-on-exit``.
7. Provides a reusable ``audit_background_isolation()`` helper that checks
   foreground ownership, ``DWMWA_CLOAKED``, visibility, and a desktop hit-test
   grid while handling Windows 11 shell-cloaked ``Windows.UI.Core.CoreWindow``
   foreground shells (where ``EnumWindows`` returns ``fg_z == -1``) without false
   positives.
8. Supports ``record`` (single shot, up to ~15x target-duration wait budget),
   ``start-wait`` (for long/heavy slow-render takes or external ``--trigger-cmd``
   scripts), and ``launch-only`` (start, wait ready, run optional prep, and exit), and
   ``keepalive`` (stay alive until a stop signal, file, or timeout).

See ``docs/CLI_REFERENCE.md`` (or ``docs/CLI_REFERENCE.zh-CN.md``) for the full
parameter reference.
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
from dataclasses import dataclass, field
import importlib.util
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import subprocess
import sys
import threading
import time
from typing import Any, Callable, Sequence
import uuid

CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0x08000000)
DEFAULT_AGENT_PATH = Path(__file__).resolve().parent.parent / "host" / "uecap_agent.py"

DWMWA_CLOAKED = 14
DWM_CLOAKED_APP = 1
DWM_CLOAKED_SHELL = 2
DWM_CLOAKED_INHERITED = 4
WM_CLOSE = 0x0010
TH32CS_SNAPPROCESS = 0x00000002
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
PROCESS_TERMINATE = 0x0001
STILL_ACTIVE = 259
IGNORED_SYSTEM_FOREGROUND_CLASSES = frozenset({
    "Windows.UI.Core.CoreWindow",
    "Shell_TrayWnd",
    "Shell_SecondaryTrayWnd",
    "NotifyIconOverflowWindow",
    "Progman",
    "WorkerW",
})

# Built-in explicit recipes. Explicit CLI flags always override recipe fields.
RECIPES: dict[str, dict[str, Any]] = {
    "preview": {
        "pacing": "every_present",
        "fps": 60.0,
        "codec": "hevc",
        "quality_mode": "balanced",
        "qp": 22,
        "faststart": True,
    },
    "slow-render": {
        "pacing": "game_tick",
        "fps": 60.0,
        "codec": "hevc",
        "quality_mode": "master_uhq",
        "qp": 18,
        "faststart": True,
        "engine_opts": {
            "fixed_fps": 60.0,
            "max_fps": 0,
            "vsync": 0,
            "unfocused_fps_limit": 0,
        },
    },
    "fast-render": {
        "pacing": "game_tick",
        "fps": 60.0,
        "codec": "hevc",
        "quality_mode": "turbo_ull",
        "qp": 22,
        "engine_opts": {
            "fixed_fps": 60.0,
            "super_realtime": "on",
            "super_realtime_mult": 3.0,
            "max_fps": 0,
            "vsync": 0,
            "unfocused_fps_limit": 0,
        },
    },
    "realtime": {
        "pacing": "realtime",
        "fps": 60.0,
        "codec": "av1",
        "quality_mode": "balanced",
        "qp": 22,
    },
    "hdr10-realtime": {
        "pacing": "realtime",
        "fps": 60.0,
        "codec": "hevc",
        "quality_mode": "balanced",
        "qp": 20,
        "preserve_hdr10": True,
    },
}


class RunnerError(RuntimeError):
    """Raised when preflight, RPC execution, audit, or verification fails."""


@dataclass
class AgentCallResult:
    argv: list[str]
    returncode: int
    stdout: str
    stderr: str
    payload: dict[str, Any] | None


def _parse_json_output(stdout: str, stderr: str) -> dict[str, Any] | None:
    for stream in (stdout, stderr):
        text = stream.strip()
        if not text:
            continue
        try:
            obj = json.loads(text)
            if isinstance(obj, dict):
                return obj
        except ValueError:
            # Fall back to the last JSON object if diagnostic text preceded it.
            start = text.rfind("\n{")
            if start >= 0:
                try:
                    obj = json.loads(text[start + 1 :])
                    if isinstance(obj, dict):
                        return obj
                except ValueError:
                    pass
    return None


def _subprocess_kwargs(timeout: float | None = None) -> dict[str, Any]:
    kw: dict[str, Any] = {
        "capture_output": True,
        "text": True,
        "encoding": "utf-8",
        "errors": "replace",
        "check": False,
        "shell": False,
    }
    if os.name == "nt":
        kw["creationflags"] = CREATE_NO_WINDOW
    if timeout is not None:
        kw["timeout"] = timeout
    return kw


def display_args(argv: Sequence[str]) -> list[str]:
    result = list(argv)
    for i, arg in enumerate(argv):
        if arg.startswith("--launch-env="):
            value = arg.split("=", 1)[1]
            result[i] = "--launch-env=" + (value.partition("=")[0] + "=" if "=" in value else "") + "<REDACTED>"
        elif i and argv[i - 1] == "--launch-env":
            result[i] = (arg.partition("=")[0] + "=" if "=" in arg else "") + "<REDACTED>"
    return result


def run_agent_cli(
    agent_path: Path,
    args: Sequence[str],
    *,
    timeout: float | None = None,
    python_exe: str = sys.executable,
) -> AgentCallResult:
    """Invoke ``host/uecap_agent.py`` without creating a console window."""
    argv = [python_exe, "-B", "-X", "utf8", str(agent_path), *args]
    try:
        proc = subprocess.run(argv, **_subprocess_kwargs(timeout=timeout))
    except subprocess.TimeoutExpired as exc:
        raise RunnerError(f"uecap_agent timed out after {timeout}s: {' '.join(display_args(args)[:4])}") from exc
    return AgentCallResult(
        argv=display_args(argv),
        returncode=proc.returncode,
        stdout=proc.stdout,
        stderr=proc.stderr,
        payload=_parse_json_output(proc.stdout, proc.stderr),
    )


def format_command(argv: Sequence[str]) -> str:
    argv = display_args(argv)
    if os.name == "nt":
        return subprocess.list2cmdline(list(argv))
    return shlex.join(argv)


def split_hook_command(cmd_text: str, *, pid: int, pipe: str) -> list[str]:
    rendered = cmd_text.replace("{pid}", str(pid)).replace("{pipe}", pipe).strip()
    if not rendered:
        raise RunnerError("Hook command is empty after parsing")
    if os.name == "nt":
        parse = ctypes.WinDLL("shell32", use_last_error=True).CommandLineToArgvW
        parse.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int)]
        parse.restype = ctypes.POINTER(wintypes.LPWSTR)
        free = ctypes.WinDLL("kernel32", use_last_error=True).LocalFree
        free.argtypes = [wintypes.LPVOID]
        free.restype = wintypes.LPVOID
        count = ctypes.c_int()
        parts = parse(rendered, ctypes.byref(count))
        if not parts:
            raise RunnerError("Cannot parse Windows hook command")
        try:
            cleaned = list(parts[:count.value])
        finally:
            free(parts)
    else:
        cleaned = shlex.split(rendered)
    if not cleaned:
        raise RunnerError("Hook command is empty after parsing")
    return cleaned


def run_hook_command(cmd_text: str, *, label: str, pid: int, pipe: str, timeout: float = 300.0) -> dict[str, Any]:
    argv = split_hook_command(cmd_text, pid=pid, pipe=pipe)
    proc = subprocess.run(argv, **_subprocess_kwargs(timeout=timeout))
    rec = {
        "label": label,
        "argv": display_args(argv),
        "returncode": proc.returncode,
        "stdout_tail": proc.stdout[-1000:],
        "stderr_tail": proc.stderr[-1000:],
    }
    if proc.returncode != 0:
        raise RunnerError(f"{label} exited with code {proc.returncode}: {proc.stderr.strip() or proc.stdout.strip()}")
    return rec


def load_json_arg(inline_text: str, file_path: str, *, label: str, allow_list: bool = False) -> Any:
    raw: Any = None
    if file_path:
        p = Path(file_path)
        try:
            raw = json.loads(p.read_text(encoding="utf-8-sig"))
        except (OSError, ValueError) as exc:
            raise RunnerError(f"Failed to load {label} file '{file_path}': {exc}") from exc
    if inline_text:
        try:
            inline_obj = json.loads(inline_text)
        except ValueError as exc:
            raise RunnerError(
                f"Invalid JSON for {label}: {exc}. "
                "If using PowerShell 5.1, pass a file via --*-file or switch to PowerShell 7+."
            ) from exc
        if isinstance(raw, dict) and isinstance(inline_obj, dict):
            merged = dict(raw)
            merged.update(inline_obj)
            raw = merged
        else:
            raw = inline_obj
    if raw is None:
        return None
    if allow_list:
        if not isinstance(raw, (dict, list)):
            raise RunnerError(f"{label} must be a JSON object or array")
    elif not isinstance(raw, dict):
        raise RunnerError(f"{label} must be a JSON object")
    return raw


def _load_uecap_agent_module(agent_path: Path) -> Any:
    if os.name != "nt":
        return None
    try:
        resolved = agent_path.resolve()
    except OSError:
        return None
    existing = sys.modules.get("uecap_agent")
    if existing is not None:
        existing_file = getattr(existing, "__file__", "")
        try:
            if existing_file and Path(existing_file).resolve() == resolved:
                return existing
        except OSError:
            pass
    if not resolved.is_file():
        return None
    try:
        mod_name = "uecap_agent" if existing is None else f"_uecap_agent_wasapi_{abs(hash(str(resolved)))}"
        spec = importlib.util.spec_from_file_location(mod_name, str(resolved))
        if spec is None or spec.loader is None:
            return None
        mod = importlib.util.module_from_spec(spec)
        sys.modules[mod_name] = mod
        spec.loader.exec_module(mod)
        return mod
    except Exception:
        return None


def _load_wasapi_watcher_class(agent_path: Path) -> Any:
    mod = _load_uecap_agent_module(agent_path)
    return getattr(mod, "WasapiMuteWatcher", None) if mod is not None else None


def _default_wasapi_watcher_factory(
    agent_path: Path,
    pid: int,
    *,
    runner: Callable[..., AgentCallResult],
) -> Any:
    if os.name != "nt" or runner is not run_agent_cli:
        return None
    watcher_cls = _load_wasapi_watcher_class(agent_path)
    if watcher_cls is None:
        return None
    return watcher_cls(root_pid=pid, snapshot_pid=pid, persist_snapshot_file=True, sweep_interval_s=0.5)


class WasapiMuteKeeper:
    """Keeps lazily created or recreated WASAPI render streams muted for ``pid``.

    On Windows with the default ``run_agent_cli`` runner (or an injected
    ``watcher_factory`` / pre-armed ``watcher``), delegates to
    ``uecap_agent.WasapiMuteWatcher`` (event-driven ``IAudioSessionNotification``
    + ``IMMNotificationClient``) so newly created/recreated sessions are muted on
    notification and COM handles stay held across ``WM_CLOSE`` for post-exit
    Volume Mixer restoration. Falls back to periodic ``mute-process`` polling
    when no COM watcher is available.
    """

    def __init__(
        self,
        agent_path: Path,
        pid: int,
        *,
        fast_interval_s: float = 0.5,
        fast_window_s: float = 40.0,
        slow_interval_s: float = 2.0,
        runner: Callable[..., AgentCallResult] = run_agent_cli,
        watcher_factory: Callable[[Path, int], Any] | None = None,
        watcher: Any = None,
    ) -> None:
        self.agent_path = agent_path
        self.pid = pid
        self.fast_interval_s = fast_interval_s
        self.fast_window_s = fast_window_s
        self.slow_interval_s = slow_interval_s
        self._runner = runner
        if watcher is not None:
            self._watcher: Any = watcher
        else:
            self._watcher = (
                watcher_factory(agent_path, pid)
                if watcher_factory is not None
                else _default_wasapi_watcher_factory(agent_path, pid, runner=runner)
            )
        self._stop_evt = threading.Event()
        self._thread: threading.Thread | None = None
        self._cli_apply_count = 0
        self._cli_paused_count = 0
        self._cli_last_error: str = ""

    @property
    def mode(self) -> str:
        return "com_event" if self._watcher is not None else "cli_poll"

    @property
    def supports_post_exit_restore(self) -> bool:
        return self._watcher is not None

    @property
    def held_session_count(self) -> int:
        if self._watcher is not None:
            return int(getattr(self._watcher, "held_session_count", 0))
        return 0

    @property
    def callback_mutes(self) -> int:
        if self._watcher is not None:
            return int(getattr(self._watcher, "callback_mutes", 0))
        return 0

    @property
    def apply_count(self) -> int:
        if self._watcher is not None:
            return int(getattr(self._watcher, "apply_count", 0))
        return self._cli_apply_count

    @property
    def paused_count(self) -> int:
        if self._watcher is not None:
            return int(getattr(self._watcher, "paused_count", 0))
        return self._cli_paused_count

    @property
    def last_error(self) -> str:
        if self._watcher is not None:
            return str(getattr(self._watcher, "last_error", "") or "")
        return self._cli_last_error

    def start(self) -> None:
        if self._watcher is not None:
            try:
                self._watcher.start()
            except Exception as exc:
                raise RunnerError(f"WASAPI mute watcher failed to start: {exc}") from exc
            return
        if self._thread is not None and self._thread.is_alive():
            return
        self._stop_evt.clear()
        self._thread = threading.Thread(target=self._loop, name=f"uecap-mute-{self.pid}", daemon=True)
        self._thread.start()

    def _loop(self) -> None:
        started = time.monotonic()
        while not self._stop_evt.is_set():
            try:
                res = self._runner(
                    self.agent_path,
                    ["--pid", str(self.pid), "mute-process", "--mode", "mute"],
                    timeout=10.0,
                )
                if res.returncode == 0 and (res.payload or {}).get("skipped_audio_capture_active"):
                    self._cli_paused_count += 1
                elif res.returncode == 0:
                    self._cli_apply_count += 1
                else:
                    self._cli_last_error = (res.payload or {}).get("error") or res.stderr.strip() or f"rc={res.returncode}"
            except Exception as exc:  # pragma: no cover - defensive daemon guard
                self._cli_last_error = str(exc)
            interval = self.fast_interval_s if (time.monotonic() - started) < self.fast_window_s else self.slow_interval_s
            self._stop_evt.wait(interval)

    def prepare_for_close(self, timeout_s: float = 5.0) -> dict[str, Any]:
        if self._watcher is None:
            return {"ok": False, "mode": "cli_poll"}
        try:
            res = self._watcher.prepare_for_close(timeout_s=timeout_s)
            return dict(res) if isinstance(res, dict) else {"ok": True}
        except Exception as exc:
            raise RunnerError(f"WASAPI keeper prepare_for_close failed: {exc}") from exc

    def stop(self, timeout_s: float = 12.0) -> None:
        if self._watcher is not None:
            try:
                self._watcher.stop(timeout_s=timeout_s)
            except Exception as exc:
                raise RunnerError(f"WASAPI keeper did not stop cleanly: {exc}") from exc
            return
        self._stop_evt.set()
        if self._thread is not None and self._thread.is_alive():
            self._thread.join(timeout=timeout_s)
            if self._thread.is_alive():
                raise RunnerError("WASAPI keeper did not stop before the restore deadline")

    def restore_and_stop(self, timeout_s: float = 12.0) -> dict[str, Any]:
        if self._watcher is None:
            raise RunnerError("restore_and_stop requires an active COM WasapiMuteWatcher")
        try:
            res = self._watcher.restore_and_stop(timeout_s=timeout_s)
            return dict(res) if isinstance(res, dict) else {"ok": True}
        except Exception as exc:
            raise RunnerError(f"WASAPI post-exit restore failed: {exc}") from exc


def _win32_process_tree_pids(root_pid: int | None) -> set[int]:
    if os.name != "nt":
        return {root_pid} if root_pid is not None else set()

    class PROCESSENTRY32W(ctypes.Structure):
        _fields_ = [
            ("dwSize", wintypes.DWORD),
            ("cntUsage", wintypes.DWORD),
            ("th32ProcessID", wintypes.DWORD),
            ("th32DefaultHeapID", ctypes.c_size_t),
            ("th32ModuleID", wintypes.DWORD),
            ("cntThreads", wintypes.DWORD),
            ("th32ParentProcessID", wintypes.DWORD),
            ("pcPriClassBase", ctypes.c_long),
            ("dwFlags", wintypes.DWORD),
            ("szExeFile", wintypes.WCHAR * 260),
        ]

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    k32.Process32FirstW.argtypes = k32.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snap == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    children: dict[int, list[int]] = {}
    try:
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(PROCESSENTRY32W)
        ok = k32.Process32FirstW(snap, ctypes.byref(entry))
        while ok:
            children.setdefault(int(entry.th32ParentProcessID), []).append(int(entry.th32ProcessID))
            ok = k32.Process32NextW(snap, ctypes.byref(entry))
        if ctypes.get_last_error() != 18:  # ERROR_NO_MORE_FILES
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        k32.CloseHandle(snap)
    if root_pid is None:
        return {pid for group in children.values() for pid in group}
    tree = {root_pid}
    queue = [root_pid]
    while queue:
        cur = queue.pop()
        for child in children.get(cur, ()):
            if child not in tree:
                tree.add(child)
                queue.append(child)
    return tree


def _win32_find_processes_by_name(exe_name: str) -> list[int]:
    if os.name != "nt" or not exe_name:
        return []
    target = exe_name.lower()

    class PROCESSENTRY32W(ctypes.Structure):
        _fields_ = [
            ("dwSize", wintypes.DWORD),
            ("cntUsage", wintypes.DWORD),
            ("th32ProcessID", wintypes.DWORD),
            ("th32DefaultHeapID", ctypes.c_size_t),
            ("th32ModuleID", wintypes.DWORD),
            ("cntThreads", wintypes.DWORD),
            ("th32ParentProcessID", wintypes.DWORD),
            ("pcPriClassBase", ctypes.c_long),
            ("dwFlags", wintypes.DWORD),
            ("szExeFile", wintypes.WCHAR * 260),
        ]

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    k32.Process32FirstW.argtypes = k32.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snap == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    found: list[int] = []
    try:
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(PROCESSENTRY32W)
        ok = k32.Process32FirstW(snap, ctypes.byref(entry))
        while ok:
            if entry.szExeFile.lower() == target and int(entry.th32ProcessID) != os.getpid():
                found.append(int(entry.th32ProcessID))
            ok = k32.Process32NextW(snap, ctypes.byref(entry))
        if ctypes.get_last_error() != 18:  # ERROR_NO_MORE_FILES
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        k32.CloseHandle(snap)
    return sorted(found)


def _win32_is_process_alive(pid: int) -> bool | None:
    if os.name != "nt":
        return None
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.restype = wintypes.HANDLE
    handle = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
    if not handle:
        return None
    try:
        code = wintypes.DWORD()
        if not k32.GetExitCodeProcess(wintypes.HANDLE(handle), ctypes.byref(code)):
            return None
        return code.value == STILL_ACTIVE
    finally:
        k32.CloseHandle(wintypes.HANDLE(handle))


def _win32_terminate_process(pid: int) -> bool:
    if os.name != "nt":
        return False
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.restype = wintypes.HANDLE
    handle = k32.OpenProcess(PROCESS_TERMINATE, False, int(pid))
    if not handle:
        return False
    try:
        return bool(k32.TerminateProcess(wintypes.HANDLE(handle), 1))
    finally:
        k32.CloseHandle(wintypes.HANDLE(handle))


def _win32_capture_desktop_snapshot(root_pid: int) -> dict[str, Any]:
    if os.name != "nt":
        raise RunnerError("audit_background_isolation requires Windows")
    u = ctypes.WinDLL("user32", use_last_error=True)
    dwm = ctypes.WinDLL("dwmapi", use_last_error=True)
    u.GetForegroundWindow.restype = wintypes.HWND
    u.GetWindowTextW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    u.GetClassNameW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    u.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    u.WindowFromPoint.argtypes = [wintypes.POINT]
    u.WindowFromPoint.restype = wintypes.HWND

    def get_cloaked(hwnd: int) -> int:
        val = wintypes.DWORD(0)
        rc = dwm.DwmGetWindowAttribute(wintypes.HWND(hwnd), DWMWA_CLOAKED, ctypes.byref(val), ctypes.sizeof(val))
        return int(val.value) if rc == 0 else 0

    def get_pid(hwnd: int) -> int:
        p = wintypes.DWORD(0)
        u.GetWindowThreadProcessId(wintypes.HWND(hwnd), ctypes.byref(p))
        return int(p.value)

    def get_class(hwnd: int) -> str:
        buf = ctypes.create_unicode_buffer(256)
        u.GetClassNameW(wintypes.HWND(hwnd), buf, 256)
        return buf.value

    def get_title(hwnd: int) -> str:
        buf = ctypes.create_unicode_buffer(256)
        u.GetWindowTextW(wintypes.HWND(hwnd), buf, 256)
        return buf.value

    tree_pids = _win32_process_tree_pids(root_pid)
    fg_hwnd = int(u.GetForegroundWindow() or 0)
    fg_pid = get_pid(fg_hwnd) if fg_hwnd else 0
    fg_class = get_class(fg_hwnd) if fg_hwnd else ""
    fg_title = get_title(fg_hwnd) if fg_hwnd else ""
    fg_cloaked = get_cloaked(fg_hwnd) if fg_hwnd else 0

    enum_order: list[int] = []
    enum_proc_t = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def _cb(hwnd: int, _lp: int) -> bool:
        if u.IsWindowVisible(hwnd):
            enum_order.append(int(hwnd))
        return True

    u.EnumWindows(enum_proc_t(_cb), 0)
    z_map = {h: idx for idx, h in enumerate(enum_order)}
    fg_z = z_map.get(fg_hwnd, -1) if fg_hwnd else -1

    target_windows: list[dict[str, Any]] = []
    for h in enum_order:
        wpid = get_pid(h)
        if wpid not in tree_pids:
            continue
        target_windows.append({
            "hwnd": h,
            "pid": wpid,
            "class": get_class(h),
            "title": get_title(h),
            "z_index": z_map[h],
            "iconic": bool(u.IsIconic(h)),
            "cloaked": get_cloaked(h),
        })

    vx = int(u.GetSystemMetrics(76) or 0)
    vy = int(u.GetSystemMetrics(77) or 0)
    desk_w = int(u.GetSystemMetrics(78) or u.GetSystemMetrics(0) or 1920)
    desk_h = int(u.GetSystemMetrics(79) or u.GetSystemMetrics(1) or 1080)
    grid_hits = 0
    for ix in range(1, 20):
        for iy in range(1, 12):
            hit = int(u.WindowFromPoint(wintypes.POINT(vx + desk_w * ix // 20, vy + desk_h * iy // 12)) or 0)
            if hit and get_pid(hit) in tree_pids and get_cloaked(hit) == 0:
                grid_hits += 1

    return {
        "root_pid": root_pid,
        "tree_pids": sorted(tree_pids),
        "fg_hwnd": fg_hwnd,
        "fg_pid": fg_pid,
        "fg_class": fg_class,
        "fg_title": fg_title,
        "fg_cloaked": fg_cloaked,
        "fg_z": fg_z,
        "target_windows": target_windows,
        "grid_hits": grid_hits,
    }


def evaluate_background_snapshot(snap: dict[str, Any]) -> dict[str, Any]:
    """Evaluate a desktop snapshot without false positives on cloaked shell CoreWindows.

    On Windows 11, idle system hosts such as ``SearchHost.exe`` or
    ``StartMenuExperienceHost.exe`` can keep ``GetForegroundWindow()`` on an
    invisible, shell-cloaked ``Windows.UI.Core.CoreWindow`` (``cloaked == 2``)
    that sits outside the standard ``EnumWindows`` band (``fg_z == -1``).
    When ``fg_z < 0`` solely because of such a non-target system shell window
    (or ``fg_hwnd == 0``), and every visible target-tree window is confirmed
    DWM-cloaked with ``grid_hits == 0`` and ``fg_is_target == False``, the
    background isolation check passes and records ``unranked_shell_foreground=True``.
    """
    tree_pids = set(snap.get("tree_pids") or ())
    fg_hwnd = int(snap.get("fg_hwnd") or 0)
    fg_pid = int(snap.get("fg_pid") or 0)
    fg_class = str(snap.get("fg_class") or "")
    fg_cloaked = int(snap.get("fg_cloaked") or 0)
    fg_z = int(snap.get("fg_z", -1))
    windows = list(snap.get("target_windows") or ())
    grid_hits = int(snap.get("grid_hits") or 0)

    fg_is_target = bool(fg_pid and fg_pid in tree_pids)
    uncloaked_windows = [w for w in windows if not w.get("iconic") and int(w.get("cloaked") or 0) == 0]
    all_cloaked_or_iconic = len(uncloaked_windows) == 0

    is_unranked_shell_fg = (
        not fg_is_target
        and fg_z < 0
        and (
            fg_hwnd == 0
            or (fg_cloaked & DWM_CLOAKED_SHELL) != 0
            or fg_class in IGNORED_SYSTEM_FOREGROUND_CLASSES
        )
    )

    uncloaked_above_fg = [
        w for w in uncloaked_windows
        if fg_z < 0 or int(w.get("z_index", 10**9)) < fg_z
    ]

    reasons: list[str] = []
    if fg_is_target:
        reasons.append(f"target_owns_foreground(pid={fg_pid}, hwnd={fg_hwnd})")
    if grid_hits > 0:
        reasons.append(f"uncloaked_target_visible_on_desktop(grid_hits={grid_hits})")
    if uncloaked_windows:
        reasons.append(f"uncloaked_target_window(count={len(uncloaked_windows)})")
    if uncloaked_above_fg:
        reasons.append(f"uncloaked_target_above_foreground(count={len(uncloaked_above_fg)})")
    if fg_z < 0 and not is_unranked_shell_fg and not all_cloaked_or_iconic:
        reasons.append(f"foreground_unranked_and_target_uncloaked(cls={fg_class!r})")

    return {
        "ok": len(reasons) == 0,
        "reasons": reasons,
        "fg_is_target": fg_is_target,
        "fg_hwnd": fg_hwnd,
        "fg_pid": fg_pid,
        "fg_class": fg_class,
        "fg_cloaked": fg_cloaked,
        "fg_z": fg_z,
        "unranked_shell_foreground": is_unranked_shell_fg,
        "all_target_cloaked_or_iconic": all_cloaked_or_iconic,
        "uncloaked_target_count": len(uncloaked_windows),
        "target_window_count": len(windows),
        "grid_hits": grid_hits,
    }


def audit_background_isolation(
    root_pid: int,
    *,
    snapshot_fn: Callable[[int], dict[str, Any]] = _win32_capture_desktop_snapshot,
    retries: int = 3,
    retry_delay_s: float = 0.25,
) -> dict[str, Any]:
    last: dict[str, Any] = {}
    for attempt in range(max(1, retries)):
        last = evaluate_background_snapshot(snapshot_fn(root_pid))
        last["attempts"] = attempt + 1
        if last["ok"]:
            return last
        if attempt + 1 < retries:
            time.sleep(retry_delay_s)
    return last


def close_process_gracefully(
    root_pid: int,
    *,
    timeout_s: float = 20.0,
    force_kill_on_timeout: bool = False,
) -> dict[str, Any]:
    """Send WM_CLOSE to unowned top-level windows and verify the whole observed tree."""
    if os.name != "nt":
        return {"ok": False, "error": "close_process_gracefully requires Windows"}
    tree = _win32_process_tree_pids(root_pid)
    tree.discard(os.getpid())
    u = ctypes.WinDLL("user32", use_last_error=True)
    u.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    u.GetWindow.argtypes = [wintypes.HWND, wintypes.UINT]
    u.GetWindow.restype = wintypes.HWND
    posted: set[int] = set()
    enum_proc_t = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def remaining() -> set[int]:
        states = {pid: _win32_is_process_alive(pid) for pid in tree}
        # A closed process may no longer have an openable handle. Require independent
        # snapshot evidence before treating a failed query as an exit.
        live = _win32_process_tree_pids(None) if None in states.values() else set()
        return {pid for pid, state in states.items() if state or (state is None and pid in live)}

    alive = remaining()
    if not alive:
        return {"ok": True, "already_exited": True, "wm_close_posted": 0, "remaining_pids": []}

    @enum_proc_t
    def close_window(hwnd: int, _lp: int) -> bool:
        p = wintypes.DWORD()
        u.GetWindowThreadProcessId(hwnd, ctypes.byref(p))
        if p.value in alive and hwnd not in posted and not u.GetWindow(hwnd, 4):  # GW_OWNER
            if u.PostMessageW(wintypes.HWND(hwnd), WM_CLOSE, 0, 0):
                posted.add(hwnd)
        return True

    deadline = time.monotonic() + timeout_s
    while alive:
        u.EnumWindows(close_window, 0)
        if time.monotonic() >= deadline:
            break
        time.sleep(min(.25, max(0.0, deadline - time.monotonic())))
        if root_pid in alive:
            tree.update(_win32_process_tree_pids(root_pid) - {os.getpid()})
        alive = remaining()

    forced = []
    if alive and force_kill_on_timeout:
        for pid in sorted(alive, key=lambda p: p == root_pid):
            if _win32_terminate_process(pid):
                forced.append(pid)
        deadline = time.monotonic() + 3.0
        alive = remaining()
        while alive and time.monotonic() < deadline:
            time.sleep(.1)
            alive = remaining()
    return {"ok": not alive, "wm_close_posted": len(posted), "force_killed": bool(forced) and not alive,
            "remaining_pids": sorted(alive), "forced_pids": forced,
            **({"error": "graceful_close_timeout"} if alive else {})}


@dataclass
class CaptureConfig:
    agent_path: Path
    workflow: str
    exe: str | None
    pid: int | None
    pipe: str | None
    launch_mode: str
    launch_args: str
    launch_env: list[str]
    launch_unset_env: list[str]
    steam_app_id: str
    wait_pipe: float
    wait_ready_sec: float
    settle_sec: float
    output: str | None
    pacing: str | None
    fps: float | None
    duration: float | None
    max_frames: int | None
    codec: str | None
    chroma: str | None
    quality_mode: str | None
    encoder: str | None
    qp: int | None
    cq: int | None
    preset: str | None
    rc: str | None
    bitrate_kbps: int | None
    maxrate_kbps: int | None
    multipass: str | None
    bframes: int | None
    spatial_aq: bool | None
    temporal_aq: bool
    no_zero_copy: bool
    split_strips: int | None
    downscale: int | None
    low_vram: bool
    no_10bit: bool
    preserve_hdr10: bool
    source_color_space: str | None
    faststart: bool
    skip_initial: int | None
    trigger_on_motion: bool
    stop_on_idle: int | None
    window_mode: str
    engine_opts: dict[str, Any] | None
    camera_ctl: dict[str, Any] | None
    sequence_ranges: Any
    clear_camera_fade: str | None
    capture_audio: bool
    audio_mode: str | None
    audio_max_tier: str | None
    audio_delivery: str | None
    audio_codec: str | None
    audio_wav: str | None
    audio_mix_policy: str | None
    audio_mix_rate: int | None
    audio_mix_channels: int | None
    no_suppress_speakers: bool
    allow_video_only_on_audio_unavailable: bool
    allow_session_mute: bool
    allow_unverified_audio_mux: bool
    mute_mode: str
    keep_mute_on_exit: bool
    start_timeout: float | None
    max_wall_sec: float
    wait_chunk_sec: float
    stop_timeout: float
    contact_sheet: bool
    audit_background: bool
    expect_width: int | None
    expect_height: int | None
    prep_cmd: str
    trigger_cmd: str
    restore_window_on_exit: bool
    close_on_exit: bool
    close_timeout: float
    force_kill_on_timeout: bool
    allow_duplicate_exe: bool
    pid_file: str
    stop_file: str
    ready_json: str
    keepalive_max_sec: float
    summary_json: str
    dry_run: bool
    source_size: str = ""
    monitor: str = "auto"
    engine_ack_timeout_ms: int | None = None
    extra_warnings: list[str] = field(default_factory=list)


def _parse_source_size_arg(text: str) -> tuple[int, int]:
    raw = (text or "").strip()
    m = re.fullmatch(r"(\d+)\s*[xX]\s*(\d+)", raw)
    if not m:
        raise RunnerError(f"invalid_source_size: expected WxH (e.g. 3840x2160), got '{text}'")
    w, h = int(m.group(1)), int(m.group(2))
    if w < 64 or h < 64 or w > 8192 or h > 8192 or (w & 1) != 0 or (h & 1) != 0 or (w * h > 8192 * 4320):
        raise RunnerError(
            f"invalid_source_size: {w}x{h} must be positive even dimensions within 8192x4320"
        )
    return w, h


def _parse_positive_dim(val: Any, min_dim: int = 16) -> int | None:
    if isinstance(val, bool) or val is None:
        return None
    if isinstance(val, int):
        return val if val >= min_dim else None
    if isinstance(val, str):
        s = val.strip()
        if s.isdigit():
            iv = int(s)
            return iv if iv >= min_dim else None
    return None


def _verify_post_capture_dimensions(cfg: CaptureConfig, payload: dict[str, Any]) -> str | None:
    out_w = _parse_positive_dim(payload.get("output_width"), min_dim=16)
    out_h = _parse_positive_dim(payload.get("output_height"), min_dim=16)
    streams = (payload.get("ffprobe") or {}).get("streams") or []
    first_stream = streams[0] if (isinstance(streams, list) and streams and isinstance(streams[0], dict)) else {}
    probe_w = _parse_positive_dim(first_stream.get("width"), min_dim=1)
    probe_h = _parse_positive_dim(first_stream.get("height"), min_dim=1)

    if out_w is not None and out_h is not None and probe_w is not None and probe_h is not None:
        if (probe_w, probe_h) != (out_w, out_h):
            return f"Output video dimensions ({probe_w}x{probe_h}) != reported output ({out_w}x{out_h})"

    if not cfg.source_size:
        return None

    req_w, req_h = _parse_source_size_arg(cfg.source_size)
    if payload.get("stop_reason") == "source_size_mismatch":
        return f"Capture stopped due to source_size_mismatch ({payload.get('last_error')})"
    src = payload.get("source")
    if not isinstance(src, dict):
        return "Missing source verification block in final capture payload for --source-size"
    if src.get("restore_pending") is True:
        return "Window session restore still pending after capture completion"
    if src.get("source_size_verified") is not True:
        return f"Requested --source-size {req_w}x{req_h} was not verified (source={src})"
    mm_raw = src.get("source_size_mismatch_count", 0)
    if isinstance(mm_raw, bool) or not isinstance(mm_raw, int) or mm_raw != 0:
        return (
            f"Detected source_size_mismatch_count={mm_raw!r} for --source-size {req_w}x{req_h} "
            f"(first_mismatch_frame={src.get('first_mismatch_frame')})"
        )
    fw = _parse_positive_dim(src.get("first_source_width"), min_dim=1)
    fh = _parse_positive_dim(src.get("first_source_height"), min_dim=1)
    lw = _parse_positive_dim(src.get("last_source_width"), min_dim=1)
    lh = _parse_positive_dim(src.get("last_source_height"), min_dim=1)
    if (fw, fh) != (req_w, req_h) or (lw, lh) != (req_w, req_h):
        return f"Observed source size first={fw}x{fh}, last={lw}x{lh} != requested --source-size {req_w}x{req_h}"

    ds = cfg.downscale if (cfg.downscale is not None and cfg.downscale > 1) else 1
    exp_ow = cfg.expect_width if cfg.expect_width is not None else ((req_w // ds) & ~1)
    exp_oh = cfg.expect_height if cfg.expect_height is not None else ((req_h // ds) & ~1)
    has_ffprobe = isinstance(payload.get("ffprobe"), dict)

    if cfg.expect_width is not None and probe_w is None and out_w is None:
        return f"Missing final output width in capture payload to verify --expect-width {cfg.expect_width}"
    if cfg.expect_height is not None and probe_h is None and out_h is None:
        return f"Missing final output height in capture payload to verify --expect-height {cfg.expect_height}"
    if has_ffprobe and (probe_w is None or probe_h is None):
        return f"Missing video stream width/height in ffprobe payload for --source-size {req_w}x{req_h}"
    if probe_w is not None and probe_w != exp_ow:
        return f"Final ffprobe video width ({probe_w}) != expected ({exp_ow})"
    if probe_h is not None and probe_h != exp_oh:
        return f"Final ffprobe video height ({probe_h}) != expected ({exp_oh})"
    if out_w is not None and out_w != exp_ow:
        return f"Final output_width ({out_w}) != expected ({exp_ow})"
    if out_h is not None and out_h != exp_oh:
        return f"Final output_height ({out_h}) != expected ({exp_oh})"
    return None


def validate_and_build_config(ns: argparse.Namespace) -> CaptureConfig:
    if ns.exe and ns.pipe:
        raise RunnerError("--exe and --pipe cannot be combined")
    if ns.pid is not None and ns.pid <= 0:
        raise RunnerError("--pid must be positive")
    if ns.workflow == "keepalive" and ns.stop_file and Path(ns.stop_file).exists():
        raise RunnerError("Stale --stop-file already exists. Use a fresh path for this run.")
    for key in ("wait_pipe", "wait_ready_sec", "settle_sec", "keepalive_max_sec", "duration",
                "max_frames", "stop_on_idle", "skip_initial", "start_timeout", "stop_timeout",
                "max_wall_sec", "wait_chunk_sec", "close_timeout", "expect_width", "expect_height"):
        value = getattr(ns, key)
        zero_allowed = key in ("wait_ready_sec", "settle_sec", "keepalive_max_sec", "duration",
                               "max_frames", "stop_on_idle", "skip_initial")
        if value is not None and (not math.isfinite(value) or value < 0 or (value == 0 and not zero_allowed)):
            raise RunnerError(f"Invalid --{key.replace('_', '-')}: expected a finite "
                              f"{'nonnegative' if zero_allowed else 'positive'} number")
    if ns.fps is not None and not 1 <= ns.fps <= 240:
        raise RunnerError("--fps must be finite and in 1..240")
    source_size_norm = ""
    raw_source_size = getattr(ns, "source_size", None)
    if raw_source_size is not None:
        sw, sh = _parse_source_size_arg(raw_source_size)
        source_size_norm = f"{sw}x{sh}"
    raw_monitor = getattr(ns, "monitor", None)
    if raw_monitor is None:
        monitor_norm = "auto"
    else:
        monitor_norm = str(raw_monitor).strip()
        if not monitor_norm:
            raise RunnerError("Invalid --monitor: expected auto, current, <monitor_id>, or \\\\.\\DISPLAYx")
        if monitor_norm.lower() == "auto":
            monitor_norm = "auto"
    ack_timeout_ms = getattr(ns, "engine_ack_timeout_ms", None)
    if ack_timeout_ms is not None:
        if isinstance(ack_timeout_ms, bool) or not isinstance(ack_timeout_ms, int) or not (100 <= ack_timeout_ms <= 60000):
            raise RunnerError("Invalid --engine-ack-timeout-ms: expected an integer in 100..60000")
    if ns.exe and ns.pid is not None:
        raise RunnerError("Specify either --exe (launch) or --pid (attach), not both")
    if ns.workflow == "keepalive" and not ns.exe:
        raise RunnerError("--workflow keepalive requires --exe (it keeps a launched process alive across a host Job Object)")
    if ns.workflow in ("launch-only", "keepalive"):
        if source_size_norm:
            raise RunnerError(f"--source-size requires a capture workflow (record or start-wait), not --workflow {ns.workflow}")
        if monitor_norm.lower() != "auto":
            raise RunnerError(f"--monitor requires a capture workflow (record or start-wait), not --workflow {ns.workflow}")
    if ns.workflow not in ("launch-only", "keepalive") and not ns.output:
        raise RunnerError("-o/--output is required unless --workflow is launch-only or keepalive")
    if ns.close_on_exit and not ns.exe:
        raise RunnerError("--close-on-exit is only permitted for a process launched by this script (--exe)")
    if ns.close_on_exit and ns.restore_window_on_exit:
        raise RunnerError(
            "--restore-window-on-exit cannot be combined with --close-on-exit: "
            "restoring a background window right before WM_CLOSE causes a brief flash"
        )
    if ns.close_on_exit and ns.keep_mute_on_exit:
        raise RunnerError(
            "--keep-mute-on-exit cannot be combined with --close-on-exit: "
            "exiting while muted can cause Windows Volume Mixer to persist the muted state"
        )
    if ns.mute_mode == "nosound" and not ns.exe:
        raise RunnerError("--mute-mode nosound requires --exe (it passes -nosound at launch)")
    if ns.mute_mode == "nosound" and ns.capture_audio:
        raise RunnerError("--mute-mode nosound cannot be combined with --capture-audio")
    if ns.trigger_cmd and ns.workflow != "start-wait":
        raise RunnerError("--trigger-cmd requires --workflow start-wait")

    recipe = RECIPES.get(ns.recipe, {}) if ns.recipe else {}
    engine_opts = dict(recipe.get("engine_opts", {}))
    user_engine_opts = load_json_arg(ns.engine_opts_json, ns.engine_opts_file, label="--engine-opts")
    if user_engine_opts:
        engine_opts.update(user_engine_opts)
    camera_ctl = load_json_arg(ns.camera_ctl_json, ns.camera_ctl_file, label="--camera-ctl")
    sequence_ranges = load_json_arg(
        ns.sequence_ranges_json, ns.sequence_ranges_file, label="--sequence-ranges", allow_list=True
    )

    if sequence_ranges is not None:
        rules = sequence_ranges if isinstance(sequence_ranges, list) else [sequence_ranges]
        if isinstance(sequence_ranges, dict):
            for container in ("ranges", "rules"):
                if isinstance(sequence_ranges.get(container), list):
                    rules.extend(sequence_ranges[container])
        if any(isinstance(rule, dict) and "sequence_filter" in rule for rule in rules):
            raise RunnerError("sequence_filter belongs to camera_ctl. Use filter, sequence, actor_name or asset_name for ranges.")

    pacing = ns.pacing or recipe.get("pacing")
    fps = ns.fps if ns.fps is not None else recipe.get("fps")
    if ns.fps is not None and ns.recipe in ("slow-render", "fast-render") and "fixed_fps" not in (user_engine_opts or {}):
        engine_opts["fixed_fps"] = _canonicalize_fps(float(ns.fps))
    for key in ("fixed_fps", "super_realtime_mult"):
        if key in engine_opts:
            try:
                value = float(engine_opts[key])
            except (TypeError, ValueError, OverflowError):
                raise RunnerError(f"{key} must be finite and positive") from None
            if not math.isfinite(value) or value <= 0:
                raise RunnerError(f"{key} must be finite and positive")
    audio_mode = ns.audio_mode
    if ns.capture_audio and pacing == "realtime" and audio_mode == "deterministic":
        raise RunnerError(
            "Invalid combination: --pacing realtime cannot be combined with --audio-mode deterministic "
            "(use --audio-mode realtime or --audio-mode auto for realtime VFR capture)"
        )
    deterministic = audio_mode == "deterministic" or (audio_mode in (None, "auto") and pacing != "realtime")
    if ns.keep_mute_on_exit and ns.mute_mode != "wasapi":
        raise RunnerError("--keep-mute-on-exit requires --mute-mode wasapi")
    if ns.capture_audio:
        if ns.keep_mute_on_exit and not (ns.allow_session_mute and deterministic):
            raise RunnerError("--keep-mute-on-exit conflicts with pre-record unmute")
        if ns.exe and any(token.lower() == "-nosound" for token in
                          split_hook_command("game " + ns.launch_args, pid=0, pipe="")[1:]):
            raise RunnerError("-nosound cannot be combined with --capture-audio")
        if not deterministic:
            if ns.allow_session_mute:
                raise RunnerError("--allow-session-mute requires deterministic upstream audio")
            if ns.audio_max_tier in ("tier1", "tier2"):
                raise RunnerError("Loopback and calibration require tier3")
        if ns.audio_wav and ns.output:
            out_path = Path(ns.output).resolve()
            if Path(ns.audio_wav).resolve() in (out_path, Path(str(out_path) + ".audio.json")):
                raise RunnerError("--audio-wav conflicts with the video or sidecar path")
        if ns.audio_delivery in ("mux", "both"):
            codec = (ns.audio_codec or "").strip().lower()
            if not codec or codec == "copy" or not all(c.isalnum() or c == "_" for c in codec):
                raise RunnerError("An explicit encoding --audio-codec is required for mux or both")
            if codec.startswith("pcm_") and Path(ns.output or "").suffix.lower() in (".mp4", ".m4v"):
                raise RunnerError("PCM audio requires a compatible container such as MKV")
            if not deterministic and not ns.allow_unverified_audio_mux:
                raise RunnerError("Tier 3 loopback mux requires --allow-unverified-audio-mux")
        mult = engine_opts.get("super_realtime_mult", 1)
        if deterministic and (str(engine_opts.get("super_realtime", "")).lower() in ("on", "true", "force")
                              or float(mult) > 1.0 + 1e-9):
            raise RunnerError("Deterministic audio conflicts with super_realtime dilation")

    warnings: list[str] = []
    if ns.exe and "-usefixedtimestep" in ns.launch_args.lower():
        warnings.append("Avoid -UseFixedTimeStep in --launch-args; it can override FixedFrameRate with 1/30s.")
    if pacing == "game_tick" and "fixed_fps" not in engine_opts and "profile" not in engine_opts:
        warnings.append(
            "--pacing game_tick is set without fixed_fps or profile in --engine-opts-json; "
            "UECapture will pace by GameTick without locking GEngine->FixedFrameRate."
        )
    if engine_opts.get("profile") and "disable_frame_gen" not in engine_opts:
        warnings.append(
            "Selected engine profile defaults to disable_frame_gen=true and overrides r.ScreenPercentage; "
            "omit profile for untouched perf runs or set disable_frame_gen=false if frame-gen CVars are locked."
        )
    if ns.workflow in ("record", "start-wait") and not (os.environ.get("UECAP_FFMPEG_PATH") or shutil.which("ffmpeg")):
        warnings.append("ffmpeg not found on PATH and UECAP_FFMPEG_PATH is unset; ensure the game process can locate ffmpeg.exe.")

    if ns.window_mode:
        window_mode = ns.window_mode
    elif ns.exe and ns.launch_mode == "background":
        window_mode = "unocclude_bottom"
    else:
        window_mode = "keep"

    return CaptureConfig(
        agent_path=Path(ns.agent).resolve(),
        workflow=ns.workflow,
        exe=ns.exe,
        pid=ns.pid,
        pipe=ns.pipe,
        launch_mode=ns.launch_mode,
        launch_args=ns.launch_args,
        launch_env=list(ns.launch_env or ()),
        launch_unset_env=list(ns.launch_unset_env or ()),
        steam_app_id=ns.steam_app_id,
        wait_pipe=ns.wait_pipe,
        wait_ready_sec=ns.wait_ready_sec,
        settle_sec=ns.settle_sec,
        output=str(Path(ns.output).resolve()) if ns.output else None,
        pacing=pacing,
        fps=fps,
        duration=ns.duration,
        max_frames=ns.max_frames,
        codec=ns.codec or recipe.get("codec"),
        chroma=ns.chroma,
        quality_mode=ns.quality_mode or recipe.get("quality_mode"),
        encoder=ns.encoder,
        qp=ns.qp if ns.qp is not None else recipe.get("qp"),
        cq=ns.cq,
        preset=ns.preset,
        rc=ns.rc,
        bitrate_kbps=ns.bitrate_kbps,
        maxrate_kbps=ns.maxrate_kbps,
        multipass=ns.multipass,
        bframes=ns.bframes,
        spatial_aq=ns.spatial_aq,
        temporal_aq=ns.temporal_aq,
        no_zero_copy=ns.no_zero_copy,
        split_strips=ns.split_strips,
        downscale=ns.downscale,
        low_vram=ns.low_vram,
        no_10bit=ns.no_10bit,
        preserve_hdr10=bool(ns.preserve_hdr10 or recipe.get("preserve_hdr10")),
        source_color_space=ns.source_color_space,
        faststart=bool(ns.faststart or recipe.get("faststart")),
        skip_initial=ns.skip_initial,
        trigger_on_motion=ns.trigger_on_motion,
        stop_on_idle=ns.stop_on_idle,
        window_mode=window_mode,
        engine_opts=engine_opts or None,
        camera_ctl=camera_ctl,
        sequence_ranges=sequence_ranges,
        clear_camera_fade=ns.clear_camera_fade,
        capture_audio=ns.capture_audio,
        audio_mode=audio_mode,
        audio_max_tier=ns.audio_max_tier,
        audio_delivery=ns.audio_delivery,
        audio_codec=ns.audio_codec,
        audio_wav=ns.audio_wav,
        audio_mix_policy=ns.audio_mix_policy,
        audio_mix_rate=ns.audio_mix_rate,
        audio_mix_channels=ns.audio_mix_channels,
        no_suppress_speakers=ns.no_suppress_speakers,
        allow_video_only_on_audio_unavailable=ns.allow_video_only_on_audio_unavailable,
        allow_session_mute=ns.allow_session_mute,
        allow_unverified_audio_mux=ns.allow_unverified_audio_mux,
        mute_mode=ns.mute_mode,
        keep_mute_on_exit=ns.keep_mute_on_exit,
        start_timeout=ns.start_timeout,
        max_wall_sec=ns.max_wall_sec,
        wait_chunk_sec=ns.wait_chunk_sec,
        stop_timeout=ns.stop_timeout,
        contact_sheet=ns.contact_sheet,
        audit_background=ns.audit_background,
        expect_width=ns.expect_width,
        expect_height=ns.expect_height,
        prep_cmd=ns.prep_cmd,
        trigger_cmd=ns.trigger_cmd,
        restore_window_on_exit=ns.restore_window_on_exit,
        close_on_exit=ns.close_on_exit,
        close_timeout=ns.close_timeout,
        force_kill_on_timeout=ns.force_kill_on_timeout,
        allow_duplicate_exe=ns.allow_duplicate_exe,
        pid_file=ns.pid_file,
        stop_file=ns.stop_file,
        ready_json=ns.ready_json,
        keepalive_max_sec=ns.keepalive_max_sec,
        summary_json=ns.summary_json,
        dry_run=ns.dry_run,
        source_size=source_size_norm,
        monitor=monitor_norm,
        engine_ack_timeout_ms=ack_timeout_ms,
        extra_warnings=warnings,
    )


def build_target_globals(pid: int | None, pipe: str | None) -> list[str]:
    args: list[str] = []
    if pid is not None:
        args += ["--pid", str(pid)]
    if pipe:
        args += ["--pipe", pipe]
    return args


def build_launch_status_args(cfg: CaptureConfig) -> list[str]:
    assert cfg.exe
    args = [
        "--launch-mode", cfg.launch_mode,
        "--exe", cfg.exe,
        "--wait-pipe", str(cfg.wait_pipe),
    ]
    if cfg.launch_args:
        args.append(f"--launch-args={cfg.launch_args}")
    for item in cfg.launch_unset_env:
        args += ["--launch-unset-env", item]
    for item in cfg.launch_env:
        args += ["--launch-env", item]
    if cfg.steam_app_id:
        args += ["--steam-app-id", cfg.steam_app_id]
    if cfg.mute_mode == "nosound":
        args.append("--no-sound")
    elif cfg.mute_mode == "wasapi":
        # Persist mute baseline past the initial status probe; on Windows with the
        # default runner, execute_workflow holds a single in-process WasapiMuteWatcher
        # across launch -> run -> WM_CLOSE and restores post-exit.
        args += ["--mute-boot", "--keep-boot-mute"]
    args.append("status")
    return args


def build_capture_subcommand_args(cfg: CaptureConfig, subcmd: str) -> list[str]:
    assert cfg.output
    args = [subcmd, "-o", cfg.output]
    if cfg.fps is not None:
        args += ["--fps", str(cfg.fps)]
    if cfg.codec:
        args += ["--codec", cfg.codec]
    if cfg.chroma:
        args += ["--chroma", cfg.chroma]
    if cfg.quality_mode:
        args += ["--quality-mode", cfg.quality_mode]
    if cfg.encoder:
        args += ["--encoder", cfg.encoder]
    if cfg.no_zero_copy:
        args.append("--no-zero-copy")
    if cfg.split_strips is not None:
        args += ["--split-strips", str(cfg.split_strips)]
    if cfg.pacing:
        args += ["--pacing", cfg.pacing]
    if cfg.duration is not None:
        args += ["--duration", str(cfg.duration)]
    if cfg.max_frames is not None:
        args += ["--max-frames", str(cfg.max_frames)]
    if cfg.skip_initial is not None:
        args += ["--skip-initial", str(cfg.skip_initial)]
    if cfg.trigger_on_motion:
        args.append("--trigger-on-motion")
    if cfg.stop_on_idle is not None:
        args += ["--stop-on-idle", str(cfg.stop_on_idle)]
    if cfg.downscale is not None:
        args += ["--downscale", str(cfg.downscale)]
    if cfg.source_size:
        args += ["--source-size", cfg.source_size]
    if cfg.monitor and cfg.monitor.lower() != "auto":
        args += ["--monitor", cfg.monitor]
    if cfg.engine_ack_timeout_ms is not None:
        args += ["--engine-ack-timeout-ms", str(cfg.engine_ack_timeout_ms)]
    if cfg.qp is not None:
        args += ["--qp", str(cfg.qp)]
    if cfg.cq is not None:
        args += ["--cq", str(cfg.cq)]
    if cfg.preset:
        args += ["--preset", cfg.preset]
    if cfg.rc:
        args += ["--rc", cfg.rc]
    if cfg.bitrate_kbps is not None:
        args += ["--bitrate-kbps", str(cfg.bitrate_kbps)]
    if cfg.maxrate_kbps is not None:
        args += ["--maxrate-kbps", str(cfg.maxrate_kbps)]
    if cfg.multipass:
        args += ["--multipass", cfg.multipass]
    if cfg.bframes is not None:
        args += ["--bframes", str(cfg.bframes)]
    if cfg.spatial_aq is True:
        args.append("--spatial-aq")
    elif cfg.spatial_aq is False:
        args.append("--no-spatial-aq")
    if cfg.temporal_aq:
        args.append("--temporal-aq")
    if cfg.faststart:
        args.append("--faststart")
    if cfg.window_mode:
        args += ["--window-mode", cfg.window_mode]
    if cfg.low_vram:
        args.append("--low-vram")
    if cfg.no_10bit:
        args.append("--no-10bit")
    if cfg.preserve_hdr10:
        args.append("--preserve-hdr10")
    if cfg.source_color_space:
        args += ["--source-color-space", cfg.source_color_space]
    if cfg.engine_opts:
        args += ["--engine-opts-json", json.dumps(cfg.engine_opts, separators=(",", ":"))]
    if cfg.clear_camera_fade:
        args += ["--clear-camera-fade", cfg.clear_camera_fade]
    if cfg.camera_ctl:
        args += ["--camera-ctl-json", json.dumps(cfg.camera_ctl, separators=(",", ":"))]
    if cfg.sequence_ranges is not None:
        args += ["--sequence-ranges-json", json.dumps(cfg.sequence_ranges, separators=(",", ":"))]
    if cfg.capture_audio:
        args.append("--capture-audio")
        if cfg.audio_wav:
            args += ["--audio-wav", cfg.audio_wav]
        if cfg.audio_mode:
            args += ["--audio-mode", cfg.audio_mode]
        if cfg.audio_max_tier:
            args += ["--audio-max-tier", cfg.audio_max_tier]
        if cfg.audio_delivery:
            args += ["--audio-delivery", cfg.audio_delivery]
        if cfg.audio_codec:
            args += ["--audio-codec", cfg.audio_codec]
        if cfg.audio_mix_policy:
            args += ["--audio-mix-policy", cfg.audio_mix_policy]
        if cfg.audio_mix_rate is not None:
            args += ["--audio-mix-rate", str(cfg.audio_mix_rate)]
        if cfg.audio_mix_channels is not None:
            args += ["--audio-mix-channels", str(cfg.audio_mix_channels)]
        if cfg.no_suppress_speakers:
            args.append("--no-suppress-speakers")
        if cfg.allow_video_only_on_audio_unavailable:
            args.append("--allow-video-only-on-audio-unavailable")
        if cfg.allow_session_mute:
            args.append("--allow-session-mute")
        if cfg.allow_unverified_audio_mux:
            args.append("--allow-unverified-audio-mux")
    if cfg.start_timeout is not None:
        args += ["--start-timeout", str(cfg.start_timeout)]
    if cfg.contact_sheet and subcmd == "record":
        args.append("--contact-sheet")
    return args


def _summarize_status(st: dict[str, Any] | None) -> dict[str, Any]:
    if not st:
        return {}
    keys = (
        "ok", "service_ok", "capture_ready", "state", "recording", "session_id",
        "pid", "request_id", "output_path", "bridge_level", "rhi", "swapchain_width", "swapchain_height",
        "swapchain_colorspace", "output_width", "output_height", "output_pix_fmt",
        "active_encoder", "zero_copy_active", "active_ring_slots",
        "requested_chroma", "effective_chroma", "chroma_fallback_reason",
        "pacing_mode", "pacing_degraded", "encoded_frames", "dropped_frames",
        "ring_skips", "tick_delta_mismatches", "present_hook_cost_avg_us",
        "present_hook_cost_max_us", "orig_present_total_us", "orig_present_max_us",
        "split_encode_mode", "split_reconfig_attempts", "split_reconfig_successes",
        "deliverable_ready", "host_restored", "engine_restore_pending",
        "host_deadline_reached", "stop_reason", "last_error", "verification_error",
    )
    out = {k: st[k] for k in keys if k in st}
    if isinstance(st.get("audio"), dict):
        aud = st["audio"]
        out["audio"] = {
            k: aud[k]
            for k in ("ok", "backend", "tier", "silent_due_to_session_mute", "output_path", "sidecar_path", "last_error")
            if k in aud
        }
    if isinstance(st.get("source"), dict):
        src = st["source"]
        src_summary = {
            k: src[k]
            for k in (
                "requested", "actual", "route", "source_size_verified", "source_size_mismatch_count",
                "requested_monitor", "monitor", "monitor_verified", "monitor_matched", "restore_pending", "dpi",
            )
            if k in src
        }
        if src_summary:
            out["source"] = src_summary
    if isinstance(st.get("capabilities"), dict):
        caps = st["capabilities"]
        caps_summary = {
            k: caps[k]
            for k in ("source_size", "monitor_routing")
            if k in caps
        }
        if caps_summary:
            out["capabilities"] = caps_summary
    return out


def _write_pid(cfg: CaptureConfig, pid: int) -> None:
    if cfg.pid_file:
        path = Path(cfg.pid_file)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(str(pid), encoding="utf-8")


def _keepalive(cfg: CaptureConfig, receipt: dict, pid: int, pipe: str,
               is_alive: Callable[[int], bool | None], sleep: Callable[[float], None]) -> None:
    stopped = threading.Event()
    previous = {}

    def handle_signal(_signum: int, _frame: Any) -> None:
        stopped.set()

    try:
        if threading.current_thread() is threading.main_thread():
            for sig in (signal.SIGTERM, signal.SIGINT):
                previous[sig] = signal.signal(sig, handle_signal)
        ready = dict(event="keepalive_ready", ok=True, workflow="keepalive", pid=pid,
                     pipe=pipe, pre_status=receipt["pre_status"])
        _write_pid(cfg, pid)
        if cfg.ready_json:
            path = Path(cfg.ready_json)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(json.dumps(ready, indent=2, ensure_ascii=False), encoding="utf-8")
        print(json.dumps(ready, ensure_ascii=False), file=sys.stderr, flush=True)
        deadline = time.monotonic() + cfg.keepalive_max_sec if cfg.keepalive_max_sec else None
        reason = "signal"
        while not stopped.is_set():
            if cfg.stop_file and Path(cfg.stop_file).exists():
                reason = "stop_file"
                break
            alive = is_alive(pid)
            if alive is None and pid in _win32_process_tree_pids(None):
                raise RunnerError("Cannot query the live keepalive target")
            if not alive:
                reason = "target_exited"
                break
            if deadline is not None and time.monotonic() >= deadline:
                reason = "keepalive_max_sec"
                break
            sleep(.25)
        receipt["keepalive_stop_reason"] = reason
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)


def _canonicalize_fps(fps: float) -> float:
    """Mirror native NormalizeFpsToRational so auto-derived GT fixed_fps matches CFR/audio timebase."""
    if not math.isfinite(fps) or fps <= 0.0:
        return 60.0
    for approx, num, den in (
        (23.976023976, 24000, 1001),
        (29.970029970, 30000, 1001),
        (47.952047952, 48000, 1001),
        (59.940059940, 60000, 1001),
        (119.88011988, 120000, 1001),
    ):
        if abs(fps - approx) < 0.002:
            return num / den
    rounded = round(fps)
    if abs(fps - rounded) < 1e-4 and 1 <= rounded <= 1000:
        return float(rounded)
    n = int(fps * 1000.0 + 0.5)
    if 1 <= n <= 4_000_000_000:
        return n / 1000.0
    return 60.0


def _norm_path_key(path: str) -> str:
    try:
        resolved = os.path.realpath(path)
    except OSError:
        resolved = os.path.abspath(path)
    return os.path.normcase(os.path.abspath(resolved))


def _is_foreign_active_session_rejection(payload: dict[str, Any] | None, expected_request_id: str | None = None) -> bool:
    """Return True when a rejected start/record/stop reply signals another active session owns the target."""
    if not isinstance(payload, dict) or not payload:
        return False
    cleanup_blk = payload.get("cleanup")
    if (
        payload.get("owner_mismatch") is True
        or payload.get("foreign_active") is True
        or (isinstance(cleanup_blk, dict) and (
            cleanup_blk.get("owner_mismatch") is True
            or cleanup_blk.get("foreign_active") is True
        ))
    ):
        return True
    if payload.get("ok") is True:
        return False
    err_low = str(payload.get("error") or "").lower()
    if (
        "active_session_owner_mismatch" in err_low
        or "video_session_owns_audio" in err_low
        or "belongs to another request" in err_low
        or "newer session was left untouched" in err_low
    ):
        return True
    if expected_request_id and payload.get("request_id") == expected_request_id:
        return False
    if (
        payload.get("recording") is True
        or payload.get("capture_audio_active") is True
        or payload.get("state") in ("starting", "recording", "draining")
    ):
        return True
    return (
        "still active" in err_low
        or ("already" in err_low and ("recording" in err_low or "session" in err_low))
    )


def _start_and_wait(cfg: CaptureConfig, receipt: dict, call: Callable[..., AgentCallResult],
                    target: list[str], start: list[str],
                    *, _reconcile_timeout_s: float | None = None,
                    _reconcile_poll_s: float = 0.25) -> AgentCallResult:
    pre_sid = (receipt.get("pre_status") or {}).get("session_id")
    output = _norm_path_key(cfg.output)
    active_states = ("starting", "recording", "draining")
    # Bind caller-owned request_id BEFORE spawning start so pre-ack reconciliation
    # can NEVER mistakenly stop a concurrent client sharing the same output path.
    my_request_id = uuid.uuid4().hex
    start_with_id = list(start)
    if "--request-id" not in start_with_id:
        start_with_id.extend(["--request-id", my_request_id])
    receipt["request_id"] = my_request_id
    try:
        response = call(start_with_id, timeout=(cfg.start_timeout or 60.0) + 180.0)
    except BaseException:
        # Native pipe handles `start` synchronously; on KeyboardInterrupt the child is
        # terminated by subprocess.run while the native start may still be running for up to ~45s+.
        # Poll status across the full bounded reconciliation window instead of a single 5s probe.
        budget_s = (
            float(_reconcile_timeout_s)
            if _reconcile_timeout_s is not None
            else max(45.0, float(cfg.start_timeout or 60.0))
        )
        deadline = time.monotonic() + max(1.0, budget_s)
        reconciled = False
        last_err = ""
        try:
            while True:
                rem = deadline - time.monotonic()
                if rem <= 0.0:
                    break
                try:
                    st_res = call(target + ["status"], timeout=min(5.0, max(1.0, rem)))
                except BaseException as probe_exc:
                    last_err = str(probe_exc)
                    if time.monotonic() >= deadline:
                        break
                    time.sleep(min(float(_reconcile_poll_s), max(0.0, deadline - time.monotonic())))
                    continue
                st_p = (st_res.payload or {}) if (st_res and st_res.returncode == 0) else {}
                # Native `status` sets `service_ok=True` even on valid failed terminal states
                # (`state="failed", ok=False`); accept healthy status payloads rather than spinning 45-60s.
                healthy_status = bool(
                    isinstance(st_p, dict)
                    and st_p
                    and (st_p.get("service_ok") is True or (st_p.get("ok") is True and "state" in st_p))
                )
                if not healthy_status:
                    last_err = (
                        (st_res.stderr.strip() if st_res and st_res.stderr else "")
                        or str((st_res.payload or {}).get("error") if st_res and st_res.payload else "")
                        or f"status_rc_{st_res.returncode if st_res else 'none'}"
                    )
                    if time.monotonic() >= deadline:
                        break
                    time.sleep(min(float(_reconcile_poll_s), max(0.0, deadline - time.monotonic())))
                    continue
                st_state = st_p.get("state")
                st_sid = st_p.get("session_id")
                st_req = st_p.get("request_id")
                st_out = st_p.get("output_path")
                if (st_state in active_states
                        and type(st_sid) is int and st_sid > 0 and st_sid != pre_sid
                        and st_req == my_request_id
                        and st_out and _norm_path_key(st_out) == output):
                    stop_lim = min(float(cfg.stop_timeout), 15.0)
                    aborted = call(
                        target + ["stop", "--timeout", str(stop_lim),
                                  "--expected-session-id", str(st_sid), "--expected-request-id", my_request_id],
                        timeout=stop_lim + 20.0,
                    )
                    receipt["cleanup"]["pre_ack_emergency_stop_rc"] = aborted.returncode
                    ab_p = (aborted.payload or {}) if aborted else {}
                    if (
                        ab_p.get("owner_mismatch") is True
                        or (ab_p.get("session_id") not in (None, st_sid))
                        or (ab_p.get("request_id") not in (None, my_request_id))
                    ):
                        receipt["owner_mismatch"] = True
                        receipt["cleanup"]["foreign_session_active"] = True
                        receipt["cleanup_ok"] = False
                    elif aborted.returncode or ab_p.get("recording") or ab_p.get("state") in active_states:
                        receipt["cleanup_ok"] = False
                    reconciled = True
                    break
                if st_state in active_states:
                    # Foreign active session detected: refuse to stop it AND mark owner_mismatch so
                    # outer cleanup does not restore window or close a game owned by another client!
                    receipt["owner_mismatch"] = True
                    receipt["cleanup"]["foreign_session_active"] = True
                    receipt["cleanup_ok"] = False
                    reconciled = True
                    break
                # Pipe answered healthy non-active status (idle / completed / failed): synchronous `start`
                # on the single-threaded pipe has already completed or never reached the pipe.
                reconciled = True
                break
            if not reconciled:
                receipt["cleanup"]["pre_ack_reconcile_error"] = last_err or "status_unreachable_timeout"
                receipt["cleanup_ok"] = False
        except BaseException as rec_exc:
            receipt["cleanup"]["pre_ack_reconcile_error"] = str(rec_exc)
            receipt["cleanup_ok"] = False
        raise
    data = response.payload or {}
    receipt["start"] = _summarize_status(data)
    if response.returncode or data.get("ok") is not True:
        if _is_foreign_active_session_rejection(data, my_request_id):
            receipt["owner_mismatch"] = True
            receipt["cleanup"]["foreign_session_active"] = True
            receipt["cleanup_ok"] = False
        raise RunnerError(data.get("error") or response.stderr.strip() or "Invalid start response")
    sid, request_id = data.get("session_id"), data.get("request_id")
    if type(sid) is not int or sid <= 0 or not isinstance(request_id, str) or not request_id:
        raise RunnerError("Missing start session_id or request_id")
    active_started = data.get("state") in active_states
    extra = ["--contact-sheet"] if cfg.contact_sheet else []
    stop = target + ["stop", "--timeout", str(cfg.stop_timeout),
                     "--expected-session-id", str(sid), "--expected-request-id", request_id]

    def verify_owner(reply: dict) -> None:
        nonlocal active_started
        path = reply.get("output_path")
        if (reply.get("owner_mismatch") or reply.get("session_id", sid) != sid
                or reply.get("request_id", request_id) != request_id
                or (path and _norm_path_key(path) != output)):
            active_started = False
            receipt["owner_mismatch"] = True
            raise RunnerError(f"Session {sid} replaced or output path changed. Leaving the current session untouched.")
        if not path or not reply.get("session_id") or not reply.get("request_id"):
            raise RunnerError("Incomplete session identity in agent response")

    def checked_terminal(result: AgentCallResult) -> bool:
        nonlocal active_started
        reply = result.payload or {}
        if reply.get("owner_mismatch") or any(k in reply for k in ("session_id", "request_id", "output_path")):
            verify_owner(reply)
        else:
            raise RunnerError(reply.get("error") or result.stderr.strip() or "Missing wait/stop response identity")
        if result.returncode not in (0, 2):
            raise RunnerError(reply.get("error") or result.stderr.strip() or f"Invalid wait/stop response (rc={result.returncode})")
        state = reply.get("state")
        if state in ("completed", "failed", "idle") and not reply.get("recording"):
            active_started = False
            if result.returncode == 0 and (state != "completed" or reply.get("ok") is not True):
                raise RunnerError("Invalid successful wait/stop response")
            return True
        if (result.returncode == 2 and state in active_states and reply.get("ok") is True
                and (state == "starting" or reply.get("recording") is True)
                and not reply.get("error") and not reply.get("last_error")):
            return False
        raise RunnerError(reply.get("verification_error") or "Invalid wait/stop state")

    try:
        verify_owner(data)
        if not active_started:
            if data.get("state") != "completed":
                raise RunnerError("Unexpected start state")
            if cfg.trigger_cmd:
                receipt["trigger_executed"] = False
                raise RunnerError("trigger_not_executed: capture completed synchronously before --trigger-cmd could run")
            final = call(target + ["wait", "--timeout", "5.0"] + extra, timeout=185.0)
            if not checked_terminal(final):
                raise RunnerError("Synchronous start did not remain completed")
            return final

        deadline = time.monotonic() + cfg.max_wall_sec
        if cfg.trigger_cmd:
            receipt["trigger"] = run_hook_command(cfg.trigger_cmd, label="trigger-cmd",
                                                  pid=receipt["pid"], pipe=receipt["pipe"])
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            chunk = min(cfg.wait_chunk_sec, remaining)
            result = call(target + ["wait", "--timeout", str(chunk)] + extra, timeout=chunk + 180.0)
            if checked_terminal(result):
                return result

        receipt["warnings"].append(f"Reached --max-wall-sec ({cfg.max_wall_sec}s). Issued guarded stop.")
        final = call(stop + extra, timeout=cfg.stop_timeout + 180.0)
        if not checked_terminal(final):
            raise RunnerError("Stop did not reach a terminal state")
        payload = final.payload
        if (cfg.max_frames or cfg.duration or cfg.stop_on_idle) and payload.get("stop_reason") not in (
            "max_frames_reached", "max_duration_reached", "auto_idle_detected"
        ):
            payload["host_deadline_reached"] = True
            payload.setdefault("verification_error", "Wall deadline reached before automatic stop. Partial output retained.")
            final.returncode = 2
        return final
    finally:
        if active_started:
            try:
                aborted = call(stop, timeout=cfg.stop_timeout + 180.0)
                receipt["cleanup"]["emergency_stop_rc"] = aborted.returncode
                verify_owner(aborted.payload or {})
                if aborted.returncode or aborted.payload.get("state") != "completed" or aborted.payload.get("recording"):
                    receipt["cleanup_ok"] = False
            except Exception as exc:
                receipt["cleanup"]["emergency_stop_error"] = str(exc)
                receipt["cleanup_ok"] = False


def execute_workflow(
    cfg: CaptureConfig,
    *,
    runner: Callable[..., AgentCallResult] = run_agent_cli,
    audit_fn: Callable[[int], dict[str, Any]] = audit_background_isolation,
    close_fn: Callable[..., dict[str, Any]] = close_process_gracefully,
    find_procs_fn: Callable[[str], list[int]] = _win32_find_processes_by_name,
    is_alive_fn: Callable[[int], bool | None] = _win32_is_process_alive,
    sleep_fn: Callable[[float], None] = time.sleep,
    mute_watcher_factory: Callable[[Path, int], Any] | None = None,
) -> tuple[int, dict[str, Any]]:
    receipt: dict[str, Any] = {
        "ok": False,
        "workflow": cfg.workflow,
        "warnings": list(cfg.extra_warnings),
        "commands": [],
        "cleanup": {},
        "cleanup_ok": True,
        "capture_ok": False if cfg.workflow in ("record", "start-wait") else None,
    }
    unmute_for_audio = cfg.capture_audio and cfg.mute_mode == "wasapi" and not cfg.allow_session_mute
    audio_globals = ["--mute-until-record"] if unmute_for_audio else []
    if cfg.workflow == "keepalive" and cfg.stop_file and Path(cfg.stop_file).exists():
        raise RunnerError("Stale --stop-file already exists")
    if cfg.dry_run:
        plan: list[list[str]] = []
        fallback_plan: list[list[str]] = []
        in_process_steps: list[dict[str, Any]] = []
        uses_win_com_wasapi = bool(cfg.mute_mode == "wasapi" and os.name == "nt")
        uses_inproc_launch = bool(uses_win_com_wasapi and cfg.exe)
        t_globals = ["--pid", "<launched-pid>"] if cfg.exe else build_target_globals(cfg.pid, cfg.pipe)
        if cfg.exe:
            if uses_inproc_launch:
                in_process_steps.append({
                    "phase": "launch",
                    "action": "in_process_launch_ue_game_with_wasapi_watcher",
                    "detail": (
                        "Launch via uecap_agent.launch_ue_game(..., mute_boot=True, mute_watcher=WasapiMuteWatcher) "
                        "and query initial pipe_rpc(status) in-process so one COM watcher stays armed across boot."
                    ),
                })
                fallback_plan.append(build_launch_status_args(cfg))
            else:
                plan.append(build_launch_status_args(cfg))
        if not cfg.exe:
            plan.append(t_globals + ["status"])
        if cfg.mute_mode == "wasapi":
            if uses_inproc_launch:
                fallback_plan.append(t_globals + ["mute-process", "--mode", "mute"])
            elif uses_win_com_wasapi:
                plan.append(t_globals + ["mute-process", "--mode", "mute"])
                in_process_steps.append({
                    "phase": "monitor",
                    "action": "in_process_wasapi_watcher",
                    "detail": "Attach event-driven WasapiMuteWatcher before wait_ready/settle for late/recreated render sessions.",
                })
            else:
                plan.append(t_globals + ["mute-process", "--mode", "mute"])
        if cfg.settle_sec:
            plan.append(t_globals + ["status"])
        if cfg.prep_cmd:
            plan.append(t_globals + ["status"])
        if cfg.audit_background:
            plan.append(t_globals + ["window-ctl", "--mode", "query"])
        if cfg.workflow in ("record", "start-wait"):
            if unmute_for_audio and uses_win_com_wasapi:
                in_process_steps.append({
                    "phase": "pre_audio_unmute",
                    "action": "pause_lease_and_watcher_restore_and_stop",
                    "detail": (
                        "Acquire mute pause lease, restore all held/live boot sessions via WasapiMuteWatcher.restore_and_stop(), "
                        "run audio capture, then release pause lease"
                        + (" and re-arm closing WasapiMuteWatcher." if cfg.close_on_exit else ".")
                    ),
                })
            subcmd = "record" if cfg.workflow == "record" else "start"
            plan.append(t_globals + audio_globals + build_capture_subcommand_args(cfg, subcmd))
            if subcmd == "start":
                plan.append(t_globals + ["wait", "--timeout", str(cfg.wait_chunk_sec)] +
                            (["--contact-sheet"] if cfg.contact_sheet else []))
                receipt["conditional_stop"] = t_globals + [
                    "stop", "--timeout", str(cfg.stop_timeout),
                    "--expected-session-id", "<session_id>", "--expected-request-id", "<request_id>",
                ] + (["--contact-sheet"] if cfg.contact_sheet else [])
            if cfg.audit_background:
                plan.append(t_globals + ["window-ctl", "--mode", "query"])
            plan.append(t_globals + ["status"])
        receipt["capture_ok"] = None
        if cfg.mute_mode == "wasapi" and not cfg.keep_mute_on_exit:
            if uses_win_com_wasapi:
                if cfg.close_on_exit and cfg.exe:
                    in_process_steps.append({
                        "phase": "shutdown",
                        "action": "prepare_for_close_then_wm_close_then_post_exit_restore",
                        "detail": (
                            "Run WasapiMuteWatcher.prepare_for_close(), send WM_CLOSE via close_process_gracefully(), "
                            "then call WasapiMuteWatcher.restore_and_stop() after confirmed exit."
                        ),
                    })
                else:
                    in_process_steps.append({
                        "phase": "shutdown",
                        "action": "live_held_com_restore_and_stop",
                        "detail": "Restore held/live sessions via WasapiMuteWatcher.restore_and_stop() while target remains running.",
                    })
                fallback_plan.append(t_globals + ["mute-process", "--mode", "restore"])
            else:
                plan.append(t_globals + ["mute-process", "--mode", "restore"])
        if cfg.restore_window_on_exit:
            plan.append(t_globals + ["window-ctl", "--mode", "restore"])
        receipt["ok"] = True
        receipt["dry_run"] = True
        receipt["commands"] = [format_command(["python", "-B", "-X", "utf8", str(cfg.agent_path), *c]) for c in plan]
        if in_process_steps:
            receipt["in_process_steps"] = in_process_steps
        if fallback_plan:
            receipt["conditional_fallback_commands"] = [
                format_command(["python", "-B", "-X", "utf8", str(cfg.agent_path), *c]) for c in fallback_plan
            ]
        receipt["close_on_exit"] = cfg.close_on_exit
        if cfg.mute_mode == "wasapi" and not cfg.keep_mute_on_exit:
            if cfg.close_on_exit and cfg.exe and os.name == "nt":
                receipt["mute_restore_strategy"] = "post_exit_held_com"
                if unmute_for_audio and cfg.workflow in ("record", "start-wait"):
                    receipt["mute_plan_note"] = (
                        "On Windows with the default runner, the launch WasapiMuteWatcher is restored and stopped under "
                        "a pause lease before audio capture, and a closing WasapiMuteWatcher is re-armed before WM_CLOSE "
                        "(on both normal and failed capture exits) so shutdown stays silent and restores Volume Mixer after "
                        "confirmed exit (conditional_fallback_commands are used only when COM watching is unavailable or degraded)."
                    )
                else:
                    receipt["mute_plan_note"] = (
                        "On Windows with the default runner, launch and shutdown share one in-process "
                        "WasapiMuteWatcher that holds COM handles across WM_CLOSE and restores Volume Mixer "
                        "after confirmed exit (conditional_fallback_commands are used only when COM watching is unavailable or degraded)."
                    )
            else:
                receipt["mute_restore_strategy"] = "live_held_com" if os.name == "nt" else "live_cli"
        return 0, receipt

    if not cfg.agent_path.is_file():
        raise RunnerError(f"uecap_agent.py not found at {cfg.agent_path}")

    def call_agent(args: list[str], *, timeout: float | None = None) -> AgentCallResult:
        res = runner(cfg.agent_path, args, timeout=timeout)
        receipt["commands"].append({
            "args": display_args(args),
            "returncode": res.returncode,
            "ok": (res.payload or {}).get("ok"),
            "state": (res.payload or {}).get("state"),
        })
        return res

    def _make_keeper(pid: int) -> WasapiMuteKeeper:
        wf = mute_watcher_factory
        if wf is None:
            wf = lambda ap, p: _default_wasapi_watcher_factory(ap, p, runner=runner)
        return WasapiMuteKeeper(cfg.agent_path, pid, runner=runner, watcher_factory=wf)

    target_pid: int | None = cfg.pid
    target_pipe: str | None = cfg.pipe
    launched_by_us = False
    keeper: WasapiMuteKeeper | None = None
    mute_needs_restore = False
    audio_unmuted_pending_close_rearm = False
    managed = False
    exit_code = 1
    inproc_agent: Any = None
    inproc_launch_info: dict[str, Any] = {}
    deferred_launch_close = False

    def _record_keeper_stats(k: WasapiMuteKeeper) -> None:
        cl = receipt["cleanup"]
        cl["mute_keeper_mode"] = k.mode
        cl["mute_keeper_applies"] = k.apply_count
        cl["mute_keeper_callback_mutes"] = k.callback_mutes
        cl["mute_keeper_paused"] = k.paused_count
        if k.last_error:
            cl["mute_keeper_last_error"] = k.last_error

    try:
        # 1. Launch (if --exe) or attach via status.
        if cfg.exe:
            if not cfg.allow_duplicate_exe:
                existing = find_procs_fn(Path(cfg.exe).name)
                if existing:
                    raise RunnerError(
                        f"Refusing to launch {Path(cfg.exe).name}: existing PID(s) already running: {existing}. "
                        "Pass --allow-duplicate-exe to override or --pid to attach."
                    )
            launch_args = build_launch_status_args(cfg)
            inproc_agent = (
                _load_uecap_agent_module(cfg.agent_path)
                if (
                    cfg.mute_mode == "wasapi"
                    and os.name == "nt"
                    and runner is run_agent_cli
                    and mute_watcher_factory is None
                )
                else None
            )
            use_inproc_wasapi_launch = bool(
                inproc_agent is not None
                and hasattr(inproc_agent, "WasapiMuteWatcher")
                and hasattr(inproc_agent, "launch_ue_game")
                and hasattr(inproc_agent, "pipe_rpc")
            )
            if use_inproc_wasapi_launch:
                # Hold ONE continuous WasapiMuteWatcher from before ResumeThread through
                # wait_ready, settle, capture/keepalive, WM_CLOSE, and post-exit restore
                # so no cross-process handoff gap or dropped boot COM handles can occur.
                inproc_watcher = inproc_agent.WasapiMuteWatcher(
                    persist_snapshot_file=True,
                    sweep_interval_s=0.25,
                )
                try:
                    l_pipe, l_pid = inproc_agent.launch_ue_game(
                        cfg.exe,
                        cfg.launch_args,
                        cfg.launch_mode,
                        wait_pipe_s=cfg.wait_pipe,
                        steam_app_id=cfg.steam_app_id or None,
                        no_sound=False,
                        mute_boot=True,
                        mute_watcher=inproc_watcher,
                        launch_env=cfg.launch_env,
                        launch_unset_env=cfg.launch_unset_env,
                        launch_info=inproc_launch_info,
                        defer_rollback_on_failure=bool(cfg.close_on_exit),
                    )
                except BaseException as exc:
                    if inproc_launch_info:
                        receipt["launch_rollback"] = dict(inproc_launch_info)
                    if cfg.close_on_exit and inproc_launch_info.get("deferred_to_caller_close"):
                        root_p = int(inproc_launch_info.get("root_pid") or 0)
                        rest_p = int(inproc_launch_info.get("restore_pid") or 0)
                        chosen_pid = root_p or rest_p
                        if root_p and rest_p and root_p != rest_p and is_alive_fn(root_p) is False:
                            chosen_pid = rest_p
                        if chosen_pid > 0:
                            target_pid = chosen_pid
                            target_pipe = str(inproc_launch_info.get("pipe") or target_pipe or "") or None
                            launched_by_us = True
                            mute_needs_restore = True
                            deferred_launch_close = True
                            keeper = WasapiMuteKeeper(cfg.agent_path, target_pid, runner=runner, watcher=inproc_watcher)
                            receipt["pid"] = target_pid
                            if target_pipe:
                                receipt["pipe"] = target_pipe
                    if not deferred_launch_close:
                        if inproc_watcher.is_running:
                            try:
                                inproc_watcher.restore_and_stop(owned_only=True)
                            except Exception:
                                try:
                                    inproc_watcher.stop()
                                except Exception:
                                    pass
                        if not target_pid and inproc_launch_info.get("restore_pid"):
                            receipt["pid"] = int(inproc_launch_info["restore_pid"])
                    if not isinstance(exc, Exception):
                        receipt["launch_error"] = {"ok": False, "error": str(exc) or type(exc).__name__}
                        raise
                    receipt["commands"].append({
                        "args": display_args(launch_args),
                        "returncode": 1,
                        "ok": False,
                        "state": None,
                        "in_process_mute_watcher": True,
                    })
                    receipt["launch_error"] = {"ok": False, "error": str(exc)}
                    raise RunnerError(
                        f"Launch failed (in-process WASAPI watcher): {exc}"
                    ) from exc
                target_pid = int(l_pid)
                target_pipe = target_pipe or str(l_pipe)
                launched_by_us = True
                mute_needs_restore = True
                keeper = WasapiMuteKeeper(cfg.agent_path, target_pid, runner=runner, watcher=inproc_watcher)
                try:
                    st = inproc_agent.pipe_rpc(target_pipe, {"op": "status"}, timeout_s=15.0)
                except Exception as exc:
                    receipt["commands"].append({
                        "args": display_args(launch_args),
                        "returncode": 1,
                        "ok": False,
                        "state": None,
                        "in_process_mute_watcher": True,
                    })
                    receipt["launch_error"] = {"ok": False, "error": str(exc)}
                    raise RunnerError(f"Initial status after in-process launch failed: {exc}") from exc
                receipt["commands"].append({
                    "args": display_args(launch_args),
                    "returncode": 0,
                    "ok": (st or {}).get("ok"),
                    "state": (st or {}).get("state"),
                    "in_process_mute_watcher": True,
                })
            else:
                launch_res = call_agent(launch_args, timeout=cfg.wait_pipe + 45.0)
                if launch_res.returncode != 0:
                    receipt["launch_error"] = launch_res.payload or launch_res.stderr.strip()
                    raise RunnerError(
                        f"Launch failed (rc={launch_res.returncode}); stopping immediately without chaining follow-up RPCs"
                    )
                st = launch_res.payload or {}
                target_pid = int(st.get("pid") or 0) or None
                if not target_pid:
                    raise RunnerError(f"Launch status did not report a valid PID: {st}")
                target_pipe = target_pipe or rf"\\.\pipe\ue4ss_capture_{target_pid}"
                launched_by_us = True
                if cfg.mute_mode == "wasapi":
                    mute_needs_restore = True
                    # Arm event-driven WASAPI watcher immediately after launch (before wait_ready_sec / settle_sec).
                    cand_keeper = _make_keeper(target_pid)
                    cand_keeper.start()
                    keeper = cand_keeper
        else:
            st_res = call_agent(build_target_globals(target_pid, target_pipe) + ["status"], timeout=20.0)
            if st_res.returncode != 0 or not st_res.payload:
                raise RunnerError(f"Failed to query initial status (rc={st_res.returncode}): {st_res.stderr.strip()}")
            st = st_res.payload
            target_pid = target_pid or (int(st.get("pid") or 0) or None)
            if target_pid:
                target_pipe = target_pipe or rf"\\.\pipe\ue4ss_capture_{target_pid}"

        if not target_pid or target_pid <= 0 or not target_pipe:
            raise RunnerError("Missing capture target PID or pipe")
        receipt.update(pid=target_pid, pipe=target_pipe)
        target = build_target_globals(target_pid, target_pipe)

        def require_idle(sample: dict) -> None:
            if (not sample.get("capture_ready") or sample.get("service_ok") is False or sample.get("recording")
                    or sample.get("state") in ("starting", "recording", "draining")
                    or sample.get("capture_audio_active") or sample.get("pid") != target_pid):
                raise RunnerError(f"Target unavailable or busy: {_summarize_status(sample)}")

        def refresh() -> dict:
            poll = call_agent(target + ["status"], timeout=20.0)
            if poll.returncode or not poll.payload:
                raise RunnerError(f"Status refresh failed (rc={poll.returncode}): {poll.stderr.strip()}")
            return poll.payload

        def audit(phase: str) -> None:
            check = audit_fn(target_pid)
            receipt[phase + "_audit"] = check
            if not check.get("ok"):
                raise RunnerError(f"{phase} background audit failed: {check.get('reasons')}")
            query = call_agent(target + ["window-ctl", "--mode", "query"], timeout=20.0)
            window = query.payload or {}
            receipt[phase + "_window_query"] = window
            if (query.returncode or window.get("ok") is not True or window.get("cloaked") is not True
                    or window.get("sticky_bottom") is not True):
                raise RunnerError(f"{phase} window query could not confirm cloak and sticky_bottom")

        def _arm_attach_wasapi_mute(sample: dict) -> bool:
            nonlocal keeper, mute_needs_restore
            if cfg.mute_mode != "wasapi" or launched_by_us or mute_needs_restore:
                return mute_needs_restore
            if (
                sample.get("pid") != target_pid
                or sample.get("service_ok") is False
                or sample.get("recording")
                or sample.get("state") in ("starting", "recording", "draining")
                or sample.get("capture_audio_active")
            ):
                return False
            mute = call_agent(["--pid", str(target_pid), "mute-process", "--mode", "mute"], timeout=15.0)
            if mute.returncode or not (mute.payload or {}).get("ok") or mute.payload.get("skipped_audio_capture_active"):
                raise RunnerError("WASAPI mute failed or target already has an audio capture lease")
            mute_needs_restore = True
            if keeper is None:
                cand_keeper = _make_keeper(target_pid)
                cand_keeper.start()
                keeper = cand_keeper
            return True

        # In attach mode, arm WASAPI mute as soon as identity and non-recording state are verified,
        # covering both wait_ready_sec and settle_sec.
        _arm_attach_wasapi_mute(st)

        ready_deadline = time.monotonic() + cfg.wait_ready_sec
        while not st.get("capture_ready"):
            if st.get("service_ok") is False or time.monotonic() >= ready_deadline:
                raise RunnerError(f"Target did not become capture_ready: {_summarize_status(st)}")
            sleep_fn(.5)
            st = refresh()
            _arm_attach_wasapi_mute(st)
        require_idle(st)
        _arm_attach_wasapi_mute(st)
        if cfg.settle_sec:
            sleep_fn(cfg.settle_sec)
            st = refresh()
            require_idle(st)

        if cfg.mute_mode == "wasapi":
            if not launched_by_us and not mute_needs_restore:
                if not _arm_attach_wasapi_mute(st):
                    raise RunnerError("WASAPI mute could not be armed safely on attached target")
            elif keeper is None:
                cand_keeper = _make_keeper(target_pid)
                cand_keeper.start()
                keeper = cand_keeper

        if cfg.prep_cmd:
            receipt["prep"] = run_hook_command(cfg.prep_cmd, label="prep-cmd", pid=target_pid, pipe=target_pipe)
            st = refresh()
            require_idle(st)
        receipt["pre_status"] = _summarize_status(st)
        needs_l2 = bool(cfg.engine_opts or cfg.camera_ctl or cfg.sequence_ranges or cfg.clear_camera_fade)
        bridge_level = int(st.get("bridge_level", 0))
        if needs_l2 and bridge_level < 2:
            raise RunnerError(f"Requested Level 2 engine/camera/sequencer options, but active bridge_level={bridge_level}")
        if cfg.pacing == "game_tick" and bridge_level == 0:
            receipt["warnings"].append("bridge_level=0: game_tick needs an external uecap_notify_game_tick source.")
        caps = st.get("capabilities")
        if cfg.monitor and cfg.monitor.lower() not in ("auto", "current"):
            if isinstance(caps, dict) and caps.get("monitor_routing") is False:
                raise RunnerError("Target UECapture DLL reports capabilities.monitor_routing=false; cannot satisfy --monitor")
        if cfg.source_size and cfg.workflow in ("record", "start-wait"):
            if isinstance(caps, dict) and caps.get("source_size") is False:
                raise RunnerError("Target UECapture DLL reports capabilities.source_size=false; cannot satisfy --source-size")
        else:
            for axis, expected in (("width", cfg.expect_width), ("height", cfg.expect_height)):
                actual = int(st.get("swapchain_" + axis) or 0)
                if expected and actual != expected:
                    raise RunnerError(f"SwapChain {axis} mismatch: got {actual}, expected {expected}")

        if cfg.audit_background:
            audit("pre")
        managed = True
        if cfg.workflow == "keepalive":
            _keepalive(cfg, receipt, target_pid, target_pipe, is_alive_fn, sleep_fn)
            exit_code = 0
        else:
            _write_pid(cfg, target_pid)
            if cfg.workflow == "launch-only":
                exit_code = 0
            else:
                audio_switch_pause_token = ""
                pause_mod = (
                    inproc_agent
                    if inproc_agent is not None
                    else (_load_uecap_agent_module(cfg.agent_path) if (unmute_for_audio and os.name == "nt" and runner is run_agent_cli) else None)
                )
                can_manage_pause = bool(
                    unmute_for_audio
                    and pause_mod is not None
                    and hasattr(pause_mod, "_mute_state_lock")
                    and hasattr(pause_mod, "_set_pause_locked")
                    and hasattr(pause_mod, "_process_created")
                )
                try:
                    if can_manage_pause:
                        audio_switch_pause_token = uuid.uuid4().hex
                        with pause_mod._mute_state_lock(target_pid):
                            pause_mod._set_pause_locked(target_pid, audio_switch_pause_token, {
                                "owner": os.getpid(),
                                "created": pause_mod._process_created(os.getpid()),
                            })
                    if unmute_for_audio and keeper is not None:
                        if keeper.supports_post_exit_restore:
                            # Restore ALL held (including retired boot sessions) and live sessions
                            # while COM handles are still alive, under the active pause lease.
                            pre_audio_rest = keeper.restore_and_stop()
                            receipt["cleanup"]["pre_audio_mute_restore"] = pre_audio_rest
                            _record_keeper_stats(keeper)
                            keeper = None
                            if not pre_audio_rest.get("ok", True):
                                raise RunnerError(
                                    f"Failed to restore boot mute before audio capture: "
                                    f"{pre_audio_rest.get('errors') or pre_audio_rest}"
                                )
                            mute_needs_restore = False
                            audio_unmuted_pending_close_rearm = True
                        else:
                            # The host restores under its pause lease before the live audio precheck.
                            keeper.stop()
                            _record_keeper_stats(keeper)
                            keeper = None
                            audio_unmuted_pending_close_rearm = True
                    subcmd = "record" if cfg.workflow == "record" else "start"
                    args = target + audio_globals + build_capture_subcommand_args(cfg, subcmd)
                    if cfg.workflow == "record":
                        result = call_agent(args, timeout=None)
                    else:
                        result = _start_and_wait(cfg, receipt, call_agent, target, args)
                finally:
                    if audio_switch_pause_token and pause_mod is not None:
                        try:
                            with pause_mod._mute_state_lock(target_pid):
                                pause_mod._set_pause_locked(target_pid, audio_switch_pause_token, None)
                        except Exception:
                            pass
                payload = result.payload or {}
                if (result.returncode != 0 or payload.get("ok") is not True) and _is_foreign_active_session_rejection(payload):
                    receipt["owner_mismatch"] = True
                    receipt["cleanup"]["foreign_session_active"] = True
                    receipt["cleanup_ok"] = False
                # When closing on exit after an unmuted audio capture, re-arm COM mute immediately
                # so post-audit, post-status, and WM_CLOSE stay silent and restore post-exit.
                if (
                    unmute_for_audio
                    and cfg.close_on_exit
                    and launched_by_us
                    and keeper is None
                    and receipt["cleanup_ok"]
                    and not receipt.get("owner_mismatch")
                ):
                    rearm = _make_keeper(target_pid)
                    if rearm.supports_post_exit_restore:
                        try:
                            rearm.start()
                            keeper = rearm
                            mute_needs_restore = True
                            audio_unmuted_pending_close_rearm = False
                        except Exception as exc:
                            receipt["cleanup"]["closing_mute_rearm_error"] = str(exc)
                receipt["capture"] = _summarize_status(payload)
                if result.returncode == 0 and (payload.get("ok") is not True or payload.get("state") != "completed"):
                    raise RunnerError("Missing successful completion response")
                exit_code = result.returncode if result.returncode in (0, 2) else 1
                dim_err: str | None = None
                if exit_code == 0:
                    dim_err = _verify_post_capture_dimensions(cfg, payload)
                    if dim_err:
                        exit_code = 2
                        receipt["capture"]["verification_error"] = dim_err
                receipt["capture_ok"] = exit_code == 0
                if exit_code:
                    if dim_err:
                        receipt["error"] = dim_err
                    elif exit_code == 2 and not result.payload:
                        receipt["error"] = "Agent argument parsing failed: " + result.stderr.strip()
                    else:
                        receipt["error"] = (payload.get("verification_error") or payload.get("error")
                                            or result.stderr.strip() or f"rc={result.returncode}")
                    if payload.get("host_deadline_reached"):
                        receipt["error"] += " (host_deadline_reached: use start-wait with a larger --max-wall-sec)"
                if cfg.audit_background:
                    try:
                        audit("post")
                    except RunnerError as exc:
                        receipt.setdefault("error", str(exc))
                        exit_code = exit_code or 2
                post_st = call_agent(target + ["status"], timeout=20.0)
                if post_st.payload:
                    receipt["post_status"] = _summarize_status(post_st.payload)
    except (RunnerError, OSError, ValueError, subprocess.SubprocessError, KeyboardInterrupt) as exc:
        receipt.setdefault("error", str(exc) or type(exc).__name__)
        exit_code = exit_code or 1
    finally:
        cleanup = receipt["cleanup"]
        can_close = not receipt.get("owner_mismatch")
        want_close = bool(cfg.close_on_exit and launched_by_us and target_pid)
        if (
            audio_unmuted_pending_close_rearm
            and unmute_for_audio
            and want_close
            and can_close
            and keeper is None
            and not cfg.keep_mute_on_exit
        ):
            # Audio capture failed or exited before normal post-capture re-arm; re-arm closing mute
            # protection before WM_CLOSE (as long as ownership is intact and no active recording failed to stop).
            rearm_failed = False
            if receipt["cleanup_ok"]:
                try:
                    cand_rearm = _make_keeper(target_pid)
                    if cand_rearm.supports_post_exit_restore:
                        cand_rearm.start()
                        keeper = cand_rearm
                        mute_needs_restore = True
                        audio_unmuted_pending_close_rearm = False
                        cleanup.pop("closing_mute_rearm_error", None)
                    else:
                        cleanup["closing_mute_rearm_error"] = "post-exit COM watcher unavailable for closing re-arm"
                        rearm_failed = True
                except Exception as exc:
                    cleanup["closing_mute_rearm_error"] = str(exc)
                    rearm_failed = True
            else:
                cleanup.setdefault(
                    "closing_mute_rearm_error",
                    "skipped closing mute re-arm after emergency_stop or pre-ack cleanup failure",
                )
                rearm_failed = True
            if rearm_failed:
                cleanup["mute_restore_mode"] = "closing_rearm_failed"
                receipt["cleanup_ok"] = False
        want_restore = bool(mute_needs_restore and target_pid and not cfg.keep_mute_on_exit)
        mute_handled = False
        close_handled = False
        prior_live_com_restore_failed = False

        def _restore_mute_via_cli(*, require_nonzero_restored: bool = False) -> bool:
            for attempt in range(3):
                cleanup["mute_restore_attempts"] = attempt + 1
                try:
                    rm = call_agent(["--pid", str(target_pid), "mute-process", "--mode", "restore"], timeout=15.0)
                    cleanup["mute_restore_rc"] = rm.returncode
                    payload = rm.payload or {}
                    unrestored = payload.get("unrestored_sessions") or []
                    if rm.returncode == 0 and payload.get("ok") is True and not unrestored:
                        if require_nonzero_restored:
                            restored_n = int(payload.get("restored") or 0) + int(payload.get("preserved_muted") or 0)
                            if restored_n <= 0:
                                cleanup["mute_restore_error"] = (
                                    f"{cleanup.get('mute_restore_com_error') or 'live COM mute restore failed'}; "
                                    "CLI fallback restored 0 session(s)"
                                )
                                return False
                        cleanup.pop("mute_restore_error", None)
                        return True
                    cleanup["mute_restore_error"] = (
                        payload.get("error") or rm.stderr.strip() or "restore failed"
                    )
                except Exception as exc:
                    cleanup["mute_restore_error"] = str(exc)
                if attempt < 2:
                    sleep_fn(.25)
            return False

        def _recover_deferred_hidden_window() -> None:
            if not (deferred_launch_close and cfg.launch_mode == "background" and target_pid):
                return
            rec_pid = int(inproc_launch_info.get("restore_pid") or target_pid)
            cleanup["recovery_pid"] = rec_pid
            cleanup["recovery_window_restore_cmd"] = (
                f"python -X utf8 host/uecap_agent.py --pid {rec_pid} window-ctl --mode restore"
            )
            rec_pipe = inproc_launch_info.get("pipe") or target_pipe
            if inproc_agent is not None and rec_pipe:
                try:
                    cleanup["deferred_close_window_restore"] = inproc_agent.pipe_rpc(
                        rec_pipe, {"op": "window_ctl", "mode": "restore"}, timeout_s=2.0
                    )
                except Exception as w_exc:
                    cleanup["deferred_close_window_restore_error"] = str(w_exc)

        # Preferred shutdown path: hold COM audio session handles across WM_CLOSE so tracked
        # render sessions stay muted until exit, then restore Windows Volume Mixer post-exit.
        if want_close and want_restore and can_close:
            if keeper is None and target_pid:
                cand_close_keeper = _make_keeper(target_pid)
                if cand_close_keeper.supports_post_exit_restore:
                    try:
                        cand_close_keeper.start()
                        keeper = cand_close_keeper
                    except Exception as exc:
                        cleanup["closing_mute_rearm_error"] = str(exc)
            use_post_exit = bool(keeper is not None and keeper.supports_post_exit_restore)
            if use_post_exit and keeper is not None:
                try:
                    prep_res = keeper.prepare_for_close()
                    cleanup["mute_prepare_for_close"] = prep_res
                    if prep_res.get("ok") is not True:
                        cleanup["mute_prepare_for_close_error"] = str(
                            prep_res.get("errors") or "prepare_for_close returned ok=False"
                        )
                        use_post_exit = False
                except Exception as exc:
                    cleanup["mute_prepare_for_close_error"] = str(exc)
                    use_post_exit = False
            if use_post_exit and keeper is not None:
                close_confirmed_ok = False
                try:
                    try:
                        cleanup["close"] = close_fn(
                            target_pid,
                            timeout_s=cfg.close_timeout,
                            force_kill_on_timeout=cfg.force_kill_on_timeout,
                        )
                    except Exception as exc:
                        cleanup["close"] = {"ok": False, "error": str(exc)}
                    close_confirmed_ok = bool(cleanup["close"].get("ok"))
                    if not close_confirmed_ok:
                        receipt["cleanup_ok"] = False
                finally:
                    cleanup["mute_restore_mode"] = (
                        "post_exit_held_com" if close_confirmed_ok else "close_failed_rollback_held_com"
                    )
                    try:
                        rest_stats = keeper.restore_and_stop()
                        cleanup["mute_restore_stats"] = rest_stats
                        cleanup["mute_restore_rc"] = 0
                        if not rest_stats.get("ok", True):
                            cleanup["mute_restore_error"] = str(
                                rest_stats.get("errors") or "held-COM mute restore incomplete"
                            )
                            receipt["cleanup_ok"] = False
                    except Exception as exc:
                        cleanup["mute_restore_error"] = str(exc)
                        receipt["cleanup_ok"] = False
                    _record_keeper_stats(keeper)
                    keeper = None
                    if not close_confirmed_ok:
                        _recover_deferred_hidden_window()
                mute_handled = True
                close_handled = True

        if keeper is not None:
            if (not mute_handled) and want_restore and can_close and keeper.supports_post_exit_restore and (not want_close):
                cleanup["mute_restore_mode"] = "live_held_com"
                try:
                    rest_stats = keeper.restore_and_stop()
                    cleanup["mute_restore_stats"] = rest_stats
                    cleanup["mute_restore_rc"] = 0
                    if rest_stats.get("ok", True):
                        mute_handled = True
                    else:
                        prior_live_com_restore_failed = True
                        cleanup["mute_restore_error"] = str(
                            rest_stats.get("errors") or "live COM mute restore incomplete"
                        )
                        cleanup["mute_restore_com_error"] = cleanup["mute_restore_error"]
                except Exception as exc:
                    prior_live_com_restore_failed = True
                    cleanup["mute_restore_error"] = str(exc)
                    cleanup["mute_restore_com_error"] = str(exc)
                _record_keeper_stats(keeper)
                keeper = None
            else:
                try:
                    keeper.stop()
                except RunnerError as exc:
                    cleanup["keeper_stop_error"] = str(exc)
                    receipt["cleanup_ok"] = can_close = False
                _record_keeper_stats(keeper)
                keeper = None

        if not mute_handled:
            if mute_needs_restore and not cfg.keep_mute_on_exit and not can_close:
                cleanup["mute_restore_error"] = "Restore skipped after loss of target ownership or keeper stop failure"
                receipt["cleanup_ok"] = False
            if want_restore and can_close:
                cleanup["mute_restore_mode"] = "pre_close_cli_fallback" if want_close else "live_cli"
                if want_close:
                    cleanup["mute_degraded_pre_close_fallback"] = True
                if not _restore_mute_via_cli(require_nonzero_restored=prior_live_com_restore_failed):
                    receipt["cleanup_ok"] = can_close = False

        if managed and cfg.restore_window_on_exit and not receipt.get("owner_mismatch"):
            try:
                rw = call_agent(target + ["window-ctl", "--mode", "restore"], timeout=20.0)
                cleanup["window_restore_rc"] = rw.returncode
                if rw.returncode or (rw.payload or {}).get("ok") is not True:
                    receipt["cleanup_ok"] = False
            except Exception as exc:
                cleanup["window_restore_error"] = str(exc)
                receipt["cleanup_ok"] = False

        if want_close and not close_handled:
            if can_close:
                try:
                    cleanup["close"] = close_fn(
                        target_pid,
                        timeout_s=cfg.close_timeout,
                        force_kill_on_timeout=cfg.force_kill_on_timeout,
                    )
                except Exception as exc:
                    cleanup["close"] = {"ok": False, "error": str(exc)}
            else:
                cleanup["close"] = {"ok": False, "error": "close_skipped_after_owner_or_mute_failure"}
            if not cleanup["close"].get("ok"):
                receipt["cleanup_ok"] = False
                _recover_deferred_hidden_window()

    if not receipt["cleanup_ok"]:
        receipt.setdefault("error", "Cleanup failed. See cleanup for details.")
        exit_code = exit_code or 1
    receipt["ok"] = exit_code == 0
    return exit_code, receipt


def build_parser() -> argparse.ArgumentParser:
    class RunnerParser(argparse.ArgumentParser):
        def parse_known_args(self, args=None, namespace=None):
            argv = list(args if args is not None else sys.argv[1:])
            self.sensitive = any(
                a.startswith("--") and len(a) > 2 and key.startswith(a.partition("=")[0])
                for a in argv for key in ("--launch-env", "--launch-unset-env")
            )
            return super().parse_known_args(argv, namespace)

        def error(self, message):
            if getattr(self, "sensitive", False):
                message = "invalid arguments (values hidden). Check --launch-env KEY=VALUE and --launch-unset-env KEY"
            super().error(message)

    ap = RunnerParser(
        prog="standard_capture.py",
        description="Canonical reference wrapper for host/uecap_agent.py (UE 4.7 - 5.8).",
    )
    ap.add_argument("--agent", default=str(DEFAULT_AGENT_PATH), help="Path to host/uecap_agent.py")
    ap.add_argument(
        "--workflow",
        choices=["record", "start-wait", "launch-only", "keepalive"],
        default="record",
        help="Execution pattern (start-wait for long slow-render/--trigger-cmd; keepalive to survive parent Job Objects)",
    )
    ap.add_argument(
        "--recipe",
        choices=sorted(RECIPES.keys()),
        default=None,
        help="Optional explicit parameter preset (explicit flags override recipe defaults)",
    )

    tgt = ap.add_argument_group("Target & Launch")
    tgt.add_argument("--exe", default=None, help="Direct UE Shipping executable to launch (avoid wrapper launchers)")
    tgt.add_argument("--pid", type=int, default=None, help="Existing UE game PID to attach to")
    tgt.add_argument("--pipe", default=None, help=r"Explicit Named Pipe path (e.g. \\.\pipe\ue4ss_capture_1234)")
    tgt.add_argument("--launch-mode", choices=["background", "foreground"], default="background")
    tgt.add_argument("--launch-args", default="", help="Single string of UE CLI arguments (avoid -UseFixedTimeStep)")
    tgt.add_argument("--launch-env", action="append", default=[], metavar="KEY=VALUE")
    tgt.add_argument("--launch-unset-env", action="append", default=[], metavar="KEY")
    tgt.add_argument("--steam-app-id", default="")
    tgt.add_argument("--wait-pipe", type=float, default=120.0)
    tgt.add_argument("--wait-ready-sec", type=float, default=30.0)
    tgt.add_argument("--settle-sec", type=float, default=0.0)

    vid = ap.add_argument_group("Video & Pacing")
    vid.add_argument("-o", "--output", default=None, help="Output .mp4 or .mkv path")
    vid.add_argument("--pacing", choices=["every_present", "game_tick", "realtime"], default=None)
    vid.add_argument("--fps", type=float, default=None)
    vid.add_argument("--duration", type=float, default=None)
    vid.add_argument("--max-frames", type=int, default=None)
    vid.add_argument("--codec", choices=["auto", "hevc", "h264", "av1"], default=None)
    vid.add_argument("--chroma", choices=["420", "422", "444"], default=None)
    vid.add_argument("--quality-mode", choices=["turbo_ull", "balanced", "master_uhq"], default=None)
    vid.add_argument("--encoder", default=None)
    vid.add_argument("--qp", type=int, default=None)
    vid.add_argument("--cq", type=int, default=None)
    vid.add_argument("--preset", default=None)
    vid.add_argument("--rc", choices=["constqp", "vbr", "cbr"], default=None)
    vid.add_argument("--bitrate-kbps", type=int, default=None)
    vid.add_argument("--maxrate-kbps", type=int, default=None)
    vid.add_argument("--multipass", choices=["disabled", "qres", "fullres"], default=None)
    vid.add_argument("--bframes", type=int, default=None)
    vid.add_argument("--spatial-aq", dest="spatial_aq", action="store_true", default=None)
    vid.add_argument("--no-spatial-aq", dest="spatial_aq", action="store_false")
    vid.add_argument("--temporal-aq", action="store_true")
    vid.add_argument("--no-zero-copy", action="store_true")
    vid.add_argument("--split-strips", type=int, choices=[0, 2, 3, 4], default=None)
    vid.add_argument("--downscale", type=int, choices=[1, 2], default=None)
    vid.add_argument(
        "--source-size",
        default=None,
        help="Require actual SwapChain capture source size WxH (e.g. 3840x2160 or 5120x2880); fails closed on mismatch",
    )
    vid.add_argument(
        "--monitor",
        default=None,
        help=r"Display routing target: auto | current | <monitor_id> | \\.\DISPLAYx",
    )
    vid.add_argument(
        "--engine-ack-timeout-ms",
        type=int,
        default=None,
        help="GameThread / source_size handshake timeout in ms (100..60000; default 5000, or 15000 with --source-size)",
    )
    vid.add_argument("--low-vram", action="store_true")
    vid.add_argument("--no-10bit", action="store_true")
    vid.add_argument("--preserve-hdr10", action="store_true")
    vid.add_argument("--source-color-space", choices=["auto", "sdr", "hdr10_pq", "scrgb"], default=None)
    vid.add_argument("--faststart", action="store_true")
    vid.add_argument("--skip-initial", type=int, default=None)
    vid.add_argument("--trigger-on-motion", action="store_true")
    vid.add_argument("--stop-on-idle", type=int, default=None)
    vid.add_argument("--window-mode", choices=["keep", "unocclude_bottom", "unocclude_noactivate"], default=None)
    vid.add_argument("--contact-sheet", action="store_true")

    eng = ap.add_argument_group("Level 2 Engine / Camera / Sequencer")
    eng.add_argument("--engine-opts-json", default="", help="Inline engine_capture_options JSON object")
    eng.add_argument("--engine-opts-file", default="", help="Path to JSON file for engine_capture_options")
    eng.add_argument("--camera-ctl-json", default="", help="Inline session-scoped camera_ctl JSON object")
    eng.add_argument("--camera-ctl-file", default="", help="Path to JSON file for camera_ctl")
    eng.add_argument("--sequence-ranges-json", default="", help="Inline sequence_playback_ranges JSON")
    eng.add_argument("--sequence-ranges-file", default="", help="Path to JSON file for sequence_playback_ranges")
    eng.add_argument(
        "--clear-camera-fade",
        choices=["false", "true", "force_clear", "assert_not_fading"],
        default=None,
        help="Omit by default (some Shipping builds lack fade UPROPERTY metadata)",
    )

    aud = ap.add_argument_group("Audio & Opt-In Muting")
    aud.add_argument("--capture-audio", action="store_true")
    aud.add_argument("--audio-mode", choices=["auto", "deterministic", "realtime", "calibration"], default=None)
    aud.add_argument("--audio-max-tier", choices=["tier1", "tier2", "tier3"], default=None)
    aud.add_argument("--audio-delivery", choices=["wav", "mux", "both"], default=None)
    aud.add_argument("--audio-codec", default=None)
    aud.add_argument("--audio-wav", default=None)
    aud.add_argument("--audio-mix-policy", choices=["native_tracks", "explicit_mix"], default=None)
    aud.add_argument("--audio-mix-rate", type=int, default=None)
    aud.add_argument("--audio-mix-channels", type=int, default=None)
    aud.add_argument("--no-suppress-speakers", action="store_true")
    aud.add_argument("--allow-video-only-on-audio-unavailable", action="store_true")
    aud.add_argument("--allow-session-mute", action="store_true")
    aud.add_argument("--allow-unverified-audio-mux", action="store_true")
    aud.add_argument(
        "--mute-mode",
        choices=["none", "wasapi", "nosound"],
        default="none",
        help=(
            "Strictly opt-in muting (wasapi uses event-driven CoreAudio watcher and restores post-exit "
            "on --close-on-exit, with CLI fallback; nosound passes -nosound)"
        ),
    )
    aud.add_argument(
        "--keep-mute-on-exit",
        action="store_true",
        help="Leave persisted WASAPI mute active after exit (only when keeping the game running; forbidden with --close-on-exit)",
    )

    ops = ap.add_argument_group("Guardrails, Hooks & Lifecycle")
    ops.add_argument("--audit-background", action="store_true", help="Verify DWM-cloaked background isolation before/after capture")
    ops.add_argument("--expect-width", type=int, default=None, help="Assert SwapChain width before recording (or final output width when --source-size is set)")
    ops.add_argument("--expect-height", type=int, default=None, help="Assert SwapChain height before recording (or final output height when --source-size is set)")
    ops.add_argument("--prep-cmd", default="", help="Optional command executed after capture_ready (supports {pid} and {pipe})")
    ops.add_argument("--trigger-cmd", default="", help="Optional command executed right after start in start-wait mode")
    ops.add_argument("--start-timeout", type=float, default=None)
    ops.add_argument("--max-wall-sec", type=float, default=600.0, help="Wall-clock budget for --workflow start-wait")
    ops.add_argument("--wait-chunk-sec", type=float, default=10.0)
    ops.add_argument("--stop-timeout", type=float, default=30.0)
    ops.add_argument("--restore-window-on-exit", action="store_true", help="Restore window when leaving the game running")
    ops.add_argument("--close-on-exit", action="store_true", help="Send WM_CLOSE to self-launched game without uncloaking first")
    ops.add_argument("--close-timeout", type=float, default=20.0)
    ops.add_argument("--force-kill-on-timeout", action="store_true")
    ops.add_argument("--allow-duplicate-exe", action="store_true", help="Allow launching even if the same .exe is already running")
    ops.add_argument("--pid-file", default="", help="Write target PID to this file after capture_ready")
    ops.add_argument("--stop-file", default="", help="For --workflow keepalive, exit when this file appears")
    ops.add_argument("--ready-json", default="", help="For --workflow keepalive, write ready metadata JSON here")
    ops.add_argument("--keepalive-max-sec", type=float, default=0.0, help="Optional max seconds for --workflow keepalive (0 = unlimited)")
    ops.add_argument("--summary-json", default="", help="Write structured run receipt JSON to this path")
    ops.add_argument("--dry-run", action="store_true", help="Validate arguments and print planned commands without executing")
    return ap


def main(argv: Sequence[str] | None = None) -> int:
    ap = build_parser()
    ns = ap.parse_args(argv)
    try:
        cfg = validate_and_build_config(ns)
        rc, receipt = execute_workflow(cfg)
    except (RunnerError, OSError, ValueError) as exc:
        rc = 1
        receipt = {"ok": False, "capture_ok": None, "cleanup_ok": True, "error": str(exc)}
    text = json.dumps(receipt, indent=2, ensure_ascii=False)
    if ns.summary_json:
        sp = Path(ns.summary_json)
        try:
            sp.parent.mkdir(parents=True, exist_ok=True)
            sp.write_text(text, encoding="utf-8")
        except OSError as exc:
            rc = rc or 1
            receipt.update(ok=False, summary_error=str(exc))
            text = json.dumps(receipt, indent=2, ensure_ascii=False)
    print(text, file=sys.stdout if rc == 0 or ns.workflow == "keepalive" else sys.stderr)
    return rc


if __name__ == "__main__":
    raise SystemExit(main())

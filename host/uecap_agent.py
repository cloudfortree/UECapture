#!/usr/bin/env python3
"""uecap_agent.py: Pure-C++ Zero-Lua-Contention Host CLI & Python SDK for UE4SS Universal Capture.

Communicates directly with `Mods/UECapture/dlls/main.dll` inside the running UE4/UE5 process over
Win32 Named Pipe (`\\\\.\\pipe\\ue4ss_capture_<PID>`), with zero Lua script overhead or disk JSON relays.
"""
from __future__ import annotations

import argparse
import _winapi
from collections.abc import Sequence
from contextlib import contextmanager, nullcontext
import ctypes
from ctypes import wintypes
from fractions import Fraction
import math
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import threading
import time
from typing import Any, Callable
import uuid
import winreg

GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
OPEN_EXISTING = 3
PIPE_READMODE_MESSAGE = 0x00000002
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
ERROR_MORE_DATA = 234
ERROR_PIPE_BUSY = 231
ERROR_SEM_TIMEOUT = 121
SYNCHRONIZE = 0x00100000
WAIT_OBJECT_0 = 0
WAIT_TIMEOUT = 258
SW_SHOWNOACTIVATE = 4
SW_MINIMIZE = 6
SW_SHOWMINNOACTIVE = 7
HWND_TOP = 0
HWND_BOTTOM = 1
HWND_TOPMOST = -1
HWND_NOTOPMOST = -2
SWP_NOSIZE = 0x0001
SWP_NOMOVE = 0x0002
SWP_NOACTIVATE = 0x0010
SWP_NOOWNERZORDER = 0x0200
SWP_ASYNCWINDOWPOS = 0x4000
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
_PIPE_WAIT_EXISTS_NMPWAIT_NOWAIT = 0x00000001
DEFAULT_START_RPC_TIMEOUT_S = 60.0
DEFAULT_AUDIO_START_RPC_TIMEOUT_S = 30.0


class CaptureError(RuntimeError):
    pass


def _find_ffmpeg_tool(name: str) -> str | None:
    env_p = os.environ.get("UECAP_FFMPEG_PATH")
    if env_p and Path(env_p).is_file():
        cand = Path(env_p).with_name(name)
        if cand.is_file():
            return str(cand)
    found = shutil.which(name)
    if found:
        return found
    candidates: list[Path] = []
    for env_key in ("ProgramFiles", "ProgramFiles(x86)", "LOCALAPPDATA"):
        base = os.environ.get(env_key)
        if base:
            candidates.append(Path(base) / "ffmpeg" / "bin")
    candidates.append(Path(r"C:\ffmpeg\bin"))
    seen: set[str] = set()
    for d in candidates:
        key = str(d).lower()
        if key in seen:
            continue
        seen.add(key)
        p = d / name
        if p.is_file():
            return str(p)
    return None


_CAPTURE_PIPE_PREFIX = "ue4ss_capture_"
_ACF_KV_RE = re.compile(r'"([^"\\]+)"\s+"((?:[^"\\]|\\.)*)"')


class _UnicodeString(ctypes.Structure):
    _fields_ = [
        ("Length", wintypes.USHORT),
        ("MaximumLength", wintypes.USHORT),
        ("Buffer", ctypes.c_size_t),
    ]


class _Win32FindDataW(ctypes.Structure):
    _fields_ = [
        ("dwFileAttributes", wintypes.DWORD),
        ("ftCreationTime", wintypes.FILETIME),
        ("ftLastAccessTime", wintypes.FILETIME),
        ("ftLastWriteTime", wintypes.FILETIME),
        ("nFileSizeHigh", wintypes.DWORD),
        ("nFileSizeLow", wintypes.DWORD),
        ("dwReserved0", wintypes.DWORD),
        ("dwReserved1", wintypes.DWORD),
        ("cFileName", wintypes.WCHAR * 260),
        ("cAlternateFileName", wintypes.WCHAR * 14),
    ]


class _Guid(ctypes.Structure):
    _fields_ = [
        ("Data1", wintypes.UINT),
        ("Data2", wintypes.USHORT),
        ("Data3", wintypes.USHORT),
        ("Data4", ctypes.c_ubyte * 8),
    ]

    @classmethod
    def from_uuid_str(cls, text: str) -> "_Guid":
        u = uuid.UUID(text)
        g = cls()
        g.Data1 = u.time_low
        g.Data2 = u.time_mid
        g.Data3 = u.time_hi_version
        raw = u.bytes_le[8:16]
        for i in range(8):
            g.Data4[i] = raw[i]
        return g


class _PropertyKey(ctypes.Structure):
    _fields_ = [
        ("fmtid", _Guid),
        ("pid", wintypes.DWORD),
    ]


class _ProcessEntry32W(ctypes.Structure):
    _fields_ = [
        ("size", wintypes.DWORD), ("usage", wintypes.DWORD), ("pid", wintypes.DWORD),
        ("heap", ctypes.c_size_t), ("module", wintypes.DWORD), ("threads", wintypes.DWORD),
        ("parent", wintypes.DWORD), ("priority", wintypes.LONG), ("flags", wintypes.DWORD),
        ("exe", wintypes.WCHAR * 260),
    ]


def _enumerate_capture_pipe_pids() -> set[int]:
    """Enumerate PIDs currently exposing `\\\\.\\pipe\\ue4ss_capture_<PID>` via Win32 FindFirstFileW."""
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.FindFirstFileW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(_Win32FindDataW)]
    k32.FindFirstFileW.restype = wintypes.HANDLE
    k32.FindNextFileW.argtypes = [wintypes.HANDLE, ctypes.POINTER(_Win32FindDataW)]
    k32.FindNextFileW.restype = wintypes.BOOL
    k32.FindClose.argtypes = [wintypes.HANDLE]
    k32.FindClose.restype = wintypes.BOOL

    pids: set[int] = set()
    wfd = _Win32FindDataW()
    handle = k32.FindFirstFileW(r"\\.\pipe\ue4ss_capture_*", ctypes.byref(wfd))
    if handle in (None, INVALID_HANDLE_VALUE):
        return pids
    try:
        while True:
            name = wfd.cFileName
            if name.startswith(_CAPTURE_PIPE_PREFIX):
                suffix = name[len(_CAPTURE_PIPE_PREFIX):]
                if suffix.isdigit():
                    pids.add(int(suffix))
            if not k32.FindNextFileW(wintypes.HANDLE(handle), ctypes.byref(wfd)):
                break
    finally:
        k32.FindClose(wintypes.HANDLE(handle))
    return pids


def _pipe_availability(pipe_path: str) -> str:
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.WaitNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD]
    k32.WaitNamedPipeW.restype = wintypes.BOOL
    if k32.WaitNamedPipeW(pipe_path, _PIPE_WAIT_EXISTS_NMPWAIT_NOWAIT):
        return "ready"
    return "busy" if ctypes.get_last_error() in (ERROR_PIPE_BUSY, ERROR_SEM_TIMEOUT) else "absent"


def _pipe_exists_fast(pipe_path: str) -> bool:
    return _pipe_availability(pipe_path) != "absent"


def _query_process_cmdline_checked(pid: int) -> tuple[str, str, bool]:
    """Query process executable path, command line, and whether cmdline read succeeded without PowerShell/WMI."""
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    ntdll = ctypes.WinDLL("ntdll", use_last_error=True)
    k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    k32.OpenProcess.restype = wintypes.HANDLE
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL
    k32.QueryFullProcessImageNameW.argtypes = [
        wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD)
    ]
    k32.QueryFullProcessImageNameW.restype = wintypes.BOOL
    ntdll.NtQueryInformationProcess.argtypes = [
        wintypes.HANDLE, wintypes.ULONG, ctypes.c_void_p, wintypes.ULONG, ctypes.POINTER(wintypes.ULONG)
    ]
    ntdll.NtQueryInformationProcess.restype = wintypes.ULONG

    h_proc = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h_proc:
        return "", "", False
    handle = wintypes.HANDLE(h_proc)
    try:
        exe_buf = ctypes.create_unicode_buffer(1024)
        exe_len = wintypes.DWORD(len(exe_buf))
        exe_path = ""
        if k32.QueryFullProcessImageNameW(handle, 0, exe_buf, ctypes.byref(exe_len)):
            exe_path = exe_buf.value

        cmdline = ""
        cmdline_ok = False
        buf_size = 4096
        for _ in range(2):
            raw = ctypes.create_string_buffer(buf_size)
            ret_len = wintypes.ULONG(0)
            status = ntdll.NtQueryInformationProcess(handle, 60, raw, buf_size, ctypes.byref(ret_len))
            if status == 0:
                us = _UnicodeString.from_buffer_copy(raw.raw[: ctypes.sizeof(_UnicodeString)])
                base_addr = ctypes.addressof(raw)
                if us.Length == 0:
                    cmdline_ok = True
                elif us.Length > 0 and us.Buffer >= base_addr and (us.Buffer - base_addr + us.Length) <= buf_size:
                    cmdline = ctypes.wstring_at(us.Buffer, us.Length // 2)
                    cmdline_ok = True
                break
            if status in (0xC0000004, 0xC0000023, 0x80000005) and ret_len.value > buf_size and ret_len.value <= 1_048_576:
                buf_size = ret_len.value + 64
                continue
            break
        return exe_path, cmdline, cmdline_ok
    finally:
        k32.CloseHandle(handle)


def _query_process_image_and_cmdline(pid: int) -> tuple[str, str]:
    """Query process executable path and command line without spawning PowerShell/WMI."""
    exe_path, cmdline, _ = _query_process_cmdline_checked(pid)
    return exe_path, cmdline


def _iter_toolhelp_processes(*, strict: bool = False) -> list[tuple[int, int, str]]:
    """Snapshot all running `(pid, parent_pid, exe_name)` tuples via native CreateToolhelp32Snapshot."""
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    k32.Process32FirstW.argtypes = [wintypes.HANDLE, ctypes.POINTER(_ProcessEntry32W)]
    k32.Process32FirstW.restype = wintypes.BOOL
    k32.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(_ProcessEntry32W)]
    k32.Process32NextW.restype = wintypes.BOOL
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL

    snap = k32.CreateToolhelp32Snapshot(2, 0)
    if snap in (None, INVALID_HANDLE_VALUE):
        if strict:
            raise ctypes.WinError(ctypes.get_last_error())
        return []
    rows: list[tuple[int, int, str]] = []
    handle = wintypes.HANDLE(snap)
    try:
        entry = _ProcessEntry32W(size=ctypes.sizeof(_ProcessEntry32W))
        ok = k32.Process32FirstW(handle, ctypes.byref(entry))
        while ok:
            rows.append((int(entry.pid), int(entry.parent), str(entry.exe)))
            ok = k32.Process32NextW(handle, ctypes.byref(entry))
        if strict and ctypes.get_last_error() != 18:  # ERROR_NO_MORE_FILES
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        k32.CloseHandle(handle)
    return rows


def _find_ue4ss_dir(exe_path: Path) -> tuple[Path, bool]:
    """Resolve `ue4ss` directory for both nested (`<exe>/ue4ss`) and flat (`<exe>/UE4SS.dll`) layouts."""
    exe_dir = exe_path.parent
    nested = exe_dir / "ue4ss"
    if (nested / "UE4SS.dll").is_file() or (nested / "Mods" / "UECapture").is_dir():
        return nested, True
    if (exe_dir / "UE4SS.dll").is_file() or (exe_dir / "Mods" / "UECapture").is_dir():
        return exe_dir, True
    return nested, False


def _derive_project_name(exe_path: Path, pipe_status: dict[str, Any] | None = None) -> str:
    if pipe_status and isinstance(pipe_status.get("project"), str) and pipe_status["project"].strip():
        return pipe_status["project"].strip()
    project = exe_path.stem
    for suf in ("-Win64-Shipping", "-Win64-Test", "-Win64-DebugGame", "-Win64-Debug", "-Win64-Development"):
        if project.lower().endswith(suf.lower()):
            project = project[: -len(suf)]
            return project
    parts_lower = [p.lower() for p in exe_path.parts]
    for idx in range(1, len(parts_lower)):
        if parts_lower[idx] == "binaries":
            return exe_path.parts[idx - 1]
    return project or exe_path.parent.name


def discover_ue_game_processes() -> list[dict[str, Any]]:
    """Discover running UE4/UE5 processes via native Toolhelp32 + Named Pipe enumeration (pipe-first, layout-agnostic)."""
    pipe_pids = _enumerate_capture_pipe_pids()
    snap_rows = _iter_toolhelp_processes()
    results: list[dict[str, Any]] = []

    for pid, _ppid, proc_name in snap_rows:
        if pid <= 4:
            continue
        has_pipe_hint = pid in pipe_pids
        exe_str, cmdline, cmdline_ok = _query_process_cmdline_checked(pid)
        if not exe_str and not has_pipe_hint:
            continue

        exe = Path(exe_str) if exe_str else Path(proc_name)
        name = exe.name or proc_name
        if "crashpad" in name.lower():
            continue

        lower_parts = [p.lower() for p in exe.parts]
        is_std_ue_layout = bool(exe_str) and ("\\binaries\\win64\\" in exe_str.lower())
        if is_std_ue_layout and not has_pipe_hint:
            if exe.parent.parent.parent.name == "Engine" or "plugins" in lower_parts:
                continue

        ue4ss_dir_path, has_ue4ss_marker = _find_ue4ss_dir(exe) if exe_str else (Path("ue4ss"), False)
        pipe_path = rf"\\.\pipe\{_CAPTURE_PIPE_PREFIX}{pid}"
        pipe_present = has_pipe_hint or ((is_std_ue_layout or has_ue4ss_marker) and _pipe_exists_fast(pipe_path))
        if not (pipe_present or is_std_ue_layout or has_ue4ss_marker):
            continue

        pipe_alive = False
        swapchain_active = False
        st: dict[str, Any] | None = None
        if pipe_present:
            try:
                st = pipe_rpc(pipe_path, {"op": "status"}, timeout_s=0.6)
                pipe_alive = bool(st.get("pid") == pid)
                swapchain_active = (st.get("rhi") in ("D3D12", "D3D11")) and int(st.get("swapchain_width") or 0) >= 64
            except Exception:
                st = None

        results.append({
            "pid": pid,
            "name": name,
            "exe": str(exe) if exe_str else name,
            "project": _derive_project_name(exe, st),
            "cmdline": cmdline,
            "cmdline_ok": cmdline_ok,
            "pipe": pipe_path,
            "pipe_alive": pipe_alive,
            "swapchain_active": swapchain_active,
            "ue4ss_dir": str(ue4ss_dir_path),
        })

    results.sort(key=lambda item: (not item["swapchain_active"], not item["pipe_alive"], item["pid"]))
    return results


def _parse_acf_top_level_kv(text: str) -> dict[str, str]:
    """Parse Steam VDF/ACF text and return only top-level key/value pairs of AppState (ignores nested sub-blocks)."""
    tokens: list[str] = []
    n = len(text)
    i = 0
    while i < n:
        ch = text[i]
        if ch.isspace():
            i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            nl = text.find("\n", i + 2)
            i = n if nl < 0 else nl + 1
            continue
        if ch in ("{", "}"):
            tokens.append(ch)
            i += 1
            continue
        if ch == '"':
            i += 1
            buf: list[str] = []
            while i < n:
                c = text[i]
                if c == "\\" and i + 1 < n:
                    buf.append(text[i + 1])
                    i += 2
                    continue
                if c == '"':
                    i += 1
                    break
                buf.append(c)
                i += 1
            tokens.append("".join(buf))
            continue
        j = i
        while j < n and not text[j].isspace() and text[j] not in ("{", "}", '"'):
            j += 1
        tokens.append(text[i:j])
        i = j

    out: dict[str, str] = {}
    ti = 0
    tn = len(tokens)
    target_depth = 0
    if tn >= 2 and tokens[0].lower() == "appstate" and tokens[1] == "{":
        ti = 2
        target_depth = 1
    depth = target_depth
    while ti < tn:
        tok = tokens[ti]
        if tok == "{":
            depth += 1
            ti += 1
            continue
        if tok == "}":
            depth -= 1
            if depth < target_depth:
                break
            ti += 1
            continue
        if ti + 1 < tn:
            nxt = tokens[ti + 1]
            if nxt == "{":
                depth += 1
                ti += 2
                continue
            if nxt != "}":
                if depth == target_depth:
                    out[tok.lower()] = nxt
                ti += 2
                continue
        ti += 1
    return out


def _detect_steam_app_id_for_exe(exe_path: Path) -> str | None:
    """Walk upward from `exe_path` to `steamapps/common/<installdir>` and match `appmanifest_*.acf`."""
    candidates: list[Path] = [Path(os.path.abspath(str(exe_path)))]
    try:
        resolved = exe_path.resolve()
        if resolved != candidates[0]:
            candidates.append(resolved)
    except OSError:
        pass

    installdir_target: str | None = None
    steamapps_dir: Path | None = None
    for cand in candidates:
        prev = cand
        cur = cand.parent
        while cur != cur.parent:
            if cur.name.lower() == "common" and cur.parent.name.lower() == "steamapps":
                installdir_target = prev.name
                steamapps_dir = cur.parent
                break
            prev = cur
            cur = cur.parent
        if installdir_target and steamapps_dir:
            break

    if not installdir_target or not steamapps_dir or not steamapps_dir.is_dir():
        return None

    for acf in sorted(steamapps_dir.glob("appmanifest_*.acf")):
        try:
            text = acf.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        kv = _parse_acf_top_level_kv(text)
        if kv.get("installdir", "").casefold() == installdir_target.casefold():
            appid = kv.get("appid", "").strip()
            if appid.isdigit() and appid != "0":
                return appid
    return None


def _get_foreground_hwnd() -> int:
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    user32.GetForegroundWindow.restype = wintypes.HWND
    return int(user32.GetForegroundWindow() or 0)


_ENUM_WINDOW = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
_GWL_EXSTYLE = -20
_WS_EX_TOPMOST = 0x00000008
_GW_HWNDNEXT = 2
_GW_HWNDPREV = 3
_GW_OWNER = 4
_SWP_FLAGS = SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE
_SKIP_CLASSES = {"PseudoConsoleWindow", "IME", "MSCTFIME UI", "UECapDummyWndCls"}


def _window_api():
    u = ctypes.WinDLL("user32", use_last_error=True)
    hwnd = wintypes.HWND
    u.EnumWindows.argtypes = [_ENUM_WINDOW, wintypes.LPARAM]
    u.GetWindowThreadProcessId.argtypes = [hwnd, ctypes.POINTER(wintypes.DWORD)]
    u.GetWindowThreadProcessId.restype = wintypes.DWORD
    u.GetWindow.argtypes = [hwnd, wintypes.UINT]
    u.GetWindow.restype = hwnd
    u.GetWindowLongW.argtypes = [hwnd, ctypes.c_int]
    u.GetWindowLongW.restype = wintypes.LONG
    u.GetClassNameW.argtypes = [hwnd, wintypes.LPWSTR, ctypes.c_int]
    u.GetPropW.argtypes = [hwnd, wintypes.LPCWSTR]
    u.GetPropW.restype = wintypes.HANDLE
    u.SetWindowPos.argtypes = [hwnd, hwnd, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, wintypes.UINT]
    u.ShowWindow.argtypes = u.ShowWindowAsync.argtypes = [hwnd, ctypes.c_int]
    u.IsWindow.argtypes = u.IsWindowVisible.argtypes = u.IsIconic.argtypes = [hwnd]
    u.SetForegroundWindow.argtypes = [hwnd]
    return u


def _window_pid(u, hwnd: int) -> int:
    pid = wintypes.DWORD()
    u.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
    return int(pid.value)


def _window_class(u, hwnd: int) -> str:
    buf = ctypes.create_unicode_buffer(256)
    u.GetClassNameW(hwnd, buf, len(buf))
    return buf.value


def _visible_window(u, hwnd: int) -> bool:
    return bool(hwnd and u.IsWindowVisible(hwnd) and not u.IsIconic(hwnd))


def _topmost(u, hwnd: int) -> bool:
    return bool(u.GetWindowLongW(hwnd, _GWL_EXSTYLE) & _WS_EX_TOPMOST)


def _native_cloak(u, hwnd: int) -> bool:
    """Only skip host writes when both the DLL marker and DWM readback agree."""
    if not u.GetPropW(hwnd, "UECapture.BackgroundMask"):
        return False
    get = ctypes.WinDLL("dwmapi").DwmGetWindowAttribute
    get.argtypes = [wintypes.HWND, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD]
    flags = wintypes.DWORD()
    return get(hwnd, 14, ctypes.byref(flags), ctypes.sizeof(flags)) == 0 and bool(flags.value & 1)


def _settled_foreground() -> int:
    fg = _get_foreground_hwnd()
    if not fg:
        # Losing activation can temporarily return NULL. Take one delayed
        # sample, never a polling loop, even on a desktop with no foreground.
        time.sleep(0.075)
        fg = _get_foreground_hwnd()
    return fg


def _foreground_state(u, target_pids: set[int], fg_before: int) -> tuple[int, bool, bool]:
    """Return the sampled HWND, tree membership and whether activation is still unresolved."""
    fg = _settled_foreground()
    if not fg:
        return 0, False, bool(fg_before and u.IsWindow(fg_before))
    pid = _window_pid(u, fg)
    return fg, pid in target_pids, not pid or not _visible_window(u, fg)


def _is_pid_foreground(target_pids: set[int], *, fg_before: int = 0) -> bool:
    _, target, unresolved = _foreground_state(_window_api(), target_pids, fg_before)
    return target or unresolved


def _get_caller_console_hwnd() -> int:
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.GetConsoleWindow.restype = wintypes.HWND
    return int(k32.GetConsoleWindow() or 0)


def _tree_windows(u, target_pids: set[int], *, include_iconic: bool = False, caller_pids: set[int] | None = None) -> dict[int, tuple[int, str]]:
    """Collect top-level HWNDs before moving any. Use the same exclusions on push, verification and restore."""
    handles: list[int] = []

    @_ENUM_WINDOW
    def collect(hwnd, _lp):
        handles.append(int(hwnd))
        return True

    # An empty desktop can yield zero without setting an error. The final
    # check still requires the main HWND to be present and verified.
    ctypes.set_last_error(0)
    if not u.EnumWindows(collect, 0) and (handles or ctypes.get_last_error()):
        raise CaptureError(f"EnumWindows failed ({ctypes.get_last_error()})")
    caller_console = _get_caller_console_hwnd()
    ancestors = caller_pids
    windows = {}
    for hwnd in handles:
        pid = _window_pid(u, hwnd)
        if pid not in target_pids or hwnd == caller_console or not u.IsWindowVisible(hwnd):
            continue
        if not include_iconic and u.IsIconic(hwnd):
            continue
        cls = _window_class(u, hwnd)
        if cls in _SKIP_CLASSES:
            continue
        if cls == "ConsoleWindowClass":
            if ancestors is None:
                ancestors = _ancestor_pids({os.getpid()}) | {os.getpid()}
            if pid in ancestors:
                continue
        windows[hwnd] = (pid, cls)
    return windows


def _predecessor(u, hwnd: int) -> int:
    # Owned popups (including IME windows) move with their owner. Match
    # WindowGuard's independent predecessor and bound the walk on desktop churn.
    prev = hwnd
    seen = set()
    while prev and prev not in seen:
        seen.add(prev)
        prev = int(u.GetWindow(prev, _GW_HWNDPREV) or 0)
        owner = prev
        owners = set()
        while owner and owner != hwnd and owner not in owners:
            owners.add(owner)
            owner = int(u.GetWindow(owner, _GW_OWNER) or 0)
        if not owner:
            return prev
    return 0


def _window_state_file(pid: int) -> Path:
    return _mute_state_file(pid).with_name(f"uecap_window_state_{pid}.json")


@contextmanager
def _pid_state_lock(pid: int | None, kind: str):
    """Serialize snapshot ownership changes and restore through the last Win32 write."""
    if not pid:
        yield
        return
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateMutexW.argtypes = [wintypes.LPVOID, wintypes.BOOL, wintypes.LPCWSTR]
    k32.CreateMutexW.restype = wintypes.HANDLE
    k32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    k32.ReleaseMutex.argtypes = k32.CloseHandle.argtypes = [wintypes.HANDLE]
    mutex = k32.CreateMutexW(None, False, rf"Local\UECapture_{kind}State_{pid}")
    if not mutex:
        raise CaptureError(f"Cannot open {kind.lower()} state mutex for PID {pid}: {ctypes.get_last_error()}")
    try:
        if k32.WaitForSingleObject(mutex, 5000) not in (0, 0x80):  # acquired or abandoned
            raise CaptureError(f"Cannot acquire {kind.lower()} state mutex for PID {pid}")
        try:
            yield
        finally:
            k32.ReleaseMutex(mutex)
    finally:
        k32.CloseHandle(mutex)


def _window_state_lock(pid: int | None):
    return _pid_state_lock(pid, "Window")


def _mute_state_lock(pid: int):
    return _pid_state_lock(pid, "Mute")


def _placement(u, hwnd: int, pid: int, cls: str) -> dict[str, Any]:
    prev = _predecessor(u, hwnd)
    return {
        "hwnd": hwnd, "pid": pid, "created": _process_created(pid), "class": cls,
        "was_iconic": bool(u.IsIconic(hwnd)), "was_topmost": _topmost(u, hwnd),
        "previous": prev, "previous_pid": _window_pid(u, prev) if prev else 0,
    }


def _before_window_rpc(pid: int | None) -> dict[int, dict[str, Any]]:
    """Stage the unmodified order in memory. Rejected requests and protected skips don't publish it."""
    if not pid or pid <= 0 or pid == os.getpid():
        raise CaptureError("No valid target PID for window snapshot")
    u = _window_api()
    windows = _tree_windows(u, set(_process_tree(pid)) - {os.getpid()})
    return {h: _placement(u, h, p, cls) for h, (p, cls) in windows.items()}


class _WindowSnapshot:
    """Only the host's sibling windows are restorable. The native guard owns the main window."""

    def __init__(self, pid: int):
        self.pid = pid
        self.path = _window_state_file(pid)
        self.created = _process_created(pid)
        self.windows: dict[int, dict[str, Any]] = {}
        self.siblings_only = True
        self.restore_request_id = ""
        self.restore_session_id = None
        if self.path.is_file():
            data = json.loads(self.path.read_text(encoding="utf-8"))
            if data["created"] == self.created:
                self.windows = {w["hwnd"]: w for w in data["windows"]}
                self.siblings_only = data.get("siblings_only") is True
                self.restore_request_id = data.get("restore_request_id", "")
                self.restore_session_id = data.get("restore_session_id")

    def save(self) -> None:
        if not self.windows:
            self.path.unlink(missing_ok=True)
            return
        data = {"created": self.created, "siblings_only": self.siblings_only, "windows": list(self.windows.values()),
                "restore_request_id": self.restore_request_id, "restore_session_id": self.restore_session_id}
        tmp = self.path.with_suffix(f".{uuid.uuid4().hex}.tmp")
        try:
            tmp.write_text(json.dumps(data), encoding="utf-8")
            tmp.replace(self.path)
        finally:
            tmp.unlink(missing_ok=True)

    def bind(self, main_hwnd: int, pending: dict[int, dict[str, Any]]) -> None:
        # Before the pipe is ready, observations are only staged in memory.
        # Publish them under the capture PID once the main HWND is known.
        if not main_hwnd:
            raise CaptureError("Cannot bind sibling windows without a main HWND")
        self.remember(main_hwnd, pending)
        pending.clear()

    def remember(self, main_hwnd: int, moved: dict[int, dict[str, Any]]) -> None:
        changed = self.windows.pop(main_hwnd, None) is not None
        if main_hwnd and not self.siblings_only:
            self.siblings_only = True
            changed = True
        for hwnd, placement in moved.items():
            if hwnd == main_hwnd:
                continue
            previous = self.windows.get(hwnd)
            if previous and all(previous[k] == placement[k] for k in ("pid", "created", "class")):
                continue
            self.windows[hwnd] = placement
            changed = True
        if changed:
            self.save()

    def restore(self, main_hwnd: int = 0) -> dict[str, Any]:
        # Snapshots from earlier hosts could contain the main window. Never
        # replay one without the HWND returned by an explicit native restore.
        if main_hwnd:
            self.windows.pop(main_hwnd, None)
            self.siblings_only = True
        if not self.siblings_only:
            return {"ok": False, "error": "Legacy snapshot needs window-ctl --mode restore"}
        u = _window_api()
        windows = _tree_windows(u, {w["pid"] for w in self.windows.values()}, include_iconic=True)
        restored, stale = [], []
        flags = _SWP_FLAGS | SWP_NOOWNERZORDER
        for hwnd, w in list(self.windows.items()):
            pid = w["pid"]
            if (_window_pid(u, hwnd) != pid or _window_class(u, hwnd) != w["class"]
                    or _process_created(pid) != w["created"]):
                stale.append(hwnd)
                del self.windows[hwnd]

        # A dependent can move only after its saved predecessor has been
        # restored. Hidden, failed and cyclic chains stay on disk for retry.
        dependents: dict[int, list[int]] = {}
        ready = []
        for hwnd, w in self.windows.items():
            prev = w["previous"]
            if prev in self.windows and self.windows[prev]["pid"] == w["previous_pid"]:
                dependents.setdefault(prev, []).append(hwnd)
            else:
                ready.append(hwnd)
        for hwnd in ready:
            w = self.windows[hwnd]
            if hwnd not in windows or not u.IsWindowVisible(hwnd):
                continue
            if bool(u.IsIconic(hwnd)) != w["was_iconic"]:
                u.ShowWindow(hwnd, SW_SHOWMINNOACTIVE if w["was_iconic"] else SW_SHOWNOACTIVATE)
            topmost = w["was_topmost"]
            prev = w["previous"]
            valid_prev = bool(prev and u.IsWindow(prev) and _window_pid(u, prev) == w["previous_pid"])
            use_prev = valid_prev and _topmost(u, prev) == topmost
            if valid_prev and not topmost and not use_prev:
                # HWND_TOP can leave a non-activating console at the bottom.
                # Its original topmost predecessor is safe only at the boundary
                # with ordinary windows, never inside the topmost group.
                below = u.GetWindow(prev, _GW_HWNDNEXT)
                use_prev = bool(below and not _topmost(u, below))
            after = prev if use_prev else (HWND_TOPMOST if topmost else HWND_TOP)
            ok = True
            if _topmost(u, hwnd) != topmost:
                band = HWND_TOPMOST if topmost else HWND_NOTOPMOST
                ok = bool(u.SetWindowPos(hwnd, band, 0, 0, 0, 0, flags))
            if not ok or not u.SetWindowPos(hwnd, after, 0, 0, 0, 0, flags):
                continue
            if not topmost and _topmost(u, hwnd):
                u.SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, flags)
                continue
            actual = _predecessor(u, hwnd)
            at_band_top = not actual or (not topmost and _topmost(u, actual))
            position_ok = actual == prev if use_prev else at_band_top
            if (position_ok and u.IsWindowVisible(hwnd) and bool(u.IsIconic(hwnd)) == w["was_iconic"]
                    and _topmost(u, hwnd) == topmost):
                restored.append(hwnd)
                del self.windows[hwnd]
                ready.extend(dependents.get(hwnd, ()))
        failed = list(self.windows)
        self.save()
        return {"ok": not failed, "restored_hwnds": restored, "failed_hwnds": failed, "stale_hwnds": stale}


def _restore_host_windows(
    pid: int | None, terminal: dict[str, Any] | None = None,
    *, expected_owner: tuple[str, int | None] | None = None, main_hwnd: int = 0,
) -> dict[str, Any]:
    """Explicit restore, or the terminal reply for the start that requested --restore-window."""
    if not pid:
        return {"ok": False, "error": "Could not determine target PID for window restore"}
    try:
        with _window_state_lock(pid):
            snap = _WindowSnapshot(pid)
            if expected_owner is not None and terminal is None:
                return {"ok": True, "skipped": True}
            if terminal is not None:
                owner = (terminal.get("request_id"), terminal.get("session_id"))
                if (not snap.restore_request_id or not snap.restore_session_id
                        or terminal.get("owner_mismatch") or _is_status_session_active(terminal)
                        or terminal.get("state") not in ("completed", "failed", "idle")
                        or owner != (snap.restore_request_id, snap.restore_session_id)
                        or (expected_owner is not None and owner != expected_owner)):
                    return {"ok": True, "skipped": True}
            return snap.restore(main_hwnd)
    except (CaptureError, OSError, ValueError, KeyError, TypeError) as exc:
        return {"ok": False, "error": str(exc)}


def _finish_window_restore(
    pid: int | None, st: dict[str, Any], *, expected_owner: tuple[str, int | None] | None = None,
) -> None:
    if pid and _window_state_file(pid).is_file():
        result = _restore_host_windows(pid, st, expected_owner=expected_owner)
        if not result.get("skipped"):
            st["host_window_restore"] = result
            if not result["ok"]:
                st.update(ok=False, error="host_window_restore_failed")


def _window_diagnostics() -> dict[str, Any]:
    return {
        "ok": False, "skipped_foreground_main": False, "pushed": 0,
        "pushed_hwnds": [], "failed_hwnds": [], "minimized_console_hwnds": [],
        "console_fg_minimized": False, "fg_restore_attempted": False, "fg_restore_ok": True,
        "fg_still_target": False,
    }


def _push_pid_windows_to_bottom(
    target_pids: set[int],
    restore_fg_hwnd: int = 0,
    *,
    sync_zorder: bool = False,
    diag: dict[str, Any] | None = None,
    snapshot: _WindowSnapshot | None = None,
    before: dict[int, dict[str, Any]] | None = None,
    pending: dict[int, dict[str, Any]] | None = None,
    main_hwnd: int = 0,
    protect_main: bool = False,
    caller_pids: set[int] | None = None,
) -> int:
    """One push. Only the cold-start caller may retry after verification."""
    if diag is None:
        diag = {}
    diag.update(_window_diagnostics())
    u = _window_api()
    windows = _tree_windows(u, target_pids, caller_pids=caller_pids)
    if protect_main:
        fg = _settled_foreground()
        if fg == main_hwnd:
            diag.update(ok=True, skipped_foreground_main=True, fg_hwnd=fg, fg_still_target=True)
            return 0
        if not fg and restore_fg_hwnd and u.IsWindow(restore_fg_hwnd):
            diag.update(fg_unconfirmed=True, error="foreground_unconfirmed")
            return 0
    # Sample before any moves. Keep the original predecessor (which can
    # itself be the main HWND) but never make the main window a restore target.
    # DWM-cloaked siblings do not participate in desktop ordering. Moving
    # them here would manufacture a second, conflicting restore snapshot.
    masked = [h for h in windows if h != main_hwnd and _native_cloak(u, h)]
    for h in masked:
        del windows[h]
    diag["cloaked_hwnds"] = masked
    placements = {}
    if snapshot is not None or pending is not None:
        for hwnd, (pid, cls) in windows.items():
            if hwnd == main_hwnd:
                continue
            initial = (before or {}).get(hwnd)
            if initial and (initial["pid"], initial["class"], initial["created"]) == (pid, cls, _process_created(pid)):
                placements[hwnd] = initial
            else:
                placements[hwnd] = _placement(u, hwnd, pid, cls)
    if snapshot is not None:
        # Don't minimize a console if its recovery record can't be written.
        existing = set(snapshot.windows)
        snapshot.remember(main_hwnd, placements)
    flags = _SWP_FLAGS if sync_zorder else _SWP_FLAGS | SWP_ASYNCWINDOWPOS
    for hwnd, (pid, _) in windows.items():
        if _window_pid(u, hwnd) != pid or not _visible_window(u, hwnd):
            continue
        if u.SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, flags):
            diag["pushed_hwnds"].append(hwnd)
        elif sync_zorder and _visible_window(u, hwnd):
            diag["failed_hwnds"].append(hwnd)
    diag["pushed"] = len(diag["pushed_hwnds"])

    fg = _get_foreground_hwnd()
    if (fg in windows and _visible_window(u, restore_fg_hwnd)
            and _window_pid(u, restore_fg_hwnd) not in target_pids):
        diag["fg_restore_attempted"] = True
        u.SetForegroundWindow(restore_fg_hwnd)
        fg = _get_foreground_hwnd()

    # SWP_NOACTIVATE can leave a console in front. SW_MINIMIZE transfers
    # activation to a different window, possibly another target HWND.
    if (fg in windows and fg != main_hwnd and windows[fg][1] == "ConsoleWindowClass"
            and _window_pid(u, fg) == windows[fg][0] and _visible_window(u, fg)):
        if sync_zorder:
            u.ShowWindow(fg, SW_MINIMIZE)
            minimized = bool(u.IsIconic(fg))
        else:
            minimized = bool(u.ShowWindowAsync(fg, SW_MINIMIZE))
        if minimized:
            diag["console_fg_minimized"] = True
            diag["minimized_console_hwnds"].append(fg)
        elif sync_zorder and _visible_window(u, fg) and fg not in diag["failed_hwnds"]:
            diag["failed_hwnds"].append(fg)
        fg = _get_foreground_hwnd()
    if diag["fg_restore_attempted"]:
        diag["fg_restore_ok"] = bool(fg and _window_pid(u, fg) not in target_pids)
    moved = set(diag["pushed_hwnds"]) | set(diag["minimized_console_hwnds"])
    if pending is not None:
        for hwnd, placement in placements.items():
            if hwnd in moved:
                pending.setdefault(hwnd, placement)
    if snapshot is not None:
        untouched = placements.keys() - existing - moved
        if untouched:
            for hwnd in untouched:
                snapshot.windows.pop(hwnd, None)
            snapshot.save()
    return diag["pushed"]


def _verify_tree_windows(
    target_pids: set[int], main_hwnd: int, fg_before: int, diag: dict[str, Any],
    *, caller_pids: set[int] | None = None,
) -> None:
    """Independently read the final desktop after all RPCs, including newly shown siblings."""
    u = _window_api()
    fg, fg_target, uncertain = _foreground_state(u, target_pids, fg_before)
    windows = _tree_windows(u, target_pids, caller_pids=caller_pids)
    windows = {h: w for h, w in windows.items() if h == main_hwnd or not _native_cloak(u, h)}
    # GetWindow(GW_HWNDPREV) reads actual Z order. A changing window
    # chain must not trap the host or yield a successful verification.
    above = set()
    if fg and not uncertain and not fg_target:
        prev = fg
        while prev:
            prev = int(u.GetWindow(prev, _GW_HWNDPREV) or 0)
            if prev in above or prev == fg:
                uncertain = True
                break
            if prev:
                above.add(prev)
    missed = sorted(windows.keys() - set(diag["pushed_hwnds"]))
    topmost = [h for h in windows if _topmost(u, h)]
    # The shell desktop can be foreground yet sit below every application.
    # A verified app-cloaked surface cannot cover it, even in that Z band.
    covering = sorted(h for h in windows.keys() & above if not _native_cloak(u, h))
    failed = set(diag["failed_hwnds"]) | set(missed) | set(topmost) | set(covering)
    if not main_hwnd or main_hwnd not in windows:
        failed.add(main_hwnd)
    final_fg = _get_foreground_hwnd()
    if final_fg != fg:
        uncertain = True
        fg_target = bool(final_fg and _window_pid(u, final_fg) in target_pids)
    if diag["fg_restore_attempted"]:
        diag["fg_restore_ok"] = not (fg_target or uncertain)
    diag.update(
        ok=not (failed or fg_target or uncertain),
        failed_hwnds=sorted(failed), missed_hwnds=missed, topmost_hwnds=topmost,
        above_foreground_hwnds=covering, fg_hwnd=final_fg, fg_still_target=fg_target,
        fg_unconfirmed=uncertain,
    )


def _push_target_tree_windows_for_unocclude_bottom(
    target_pid: int | None,
    restore_fg_hwnd: int = 0,
    *,
    force_if_foreground: bool = False,
    main_hwnd: int = 0,
    before: dict[int, dict[str, Any]] | None = None,
    owner: tuple[str, int | None] | None = None,
) -> dict[str, Any]:
    """Apply foreground protection before any host mutation, never after a focus transfer."""
    diag = _window_diagnostics()
    try:
        if not target_pid or target_pid <= 0 or target_pid == os.getpid():
            raise CaptureError("No valid target PID for window verification")
        u = _window_api()
        if not main_hwnd or _window_pid(u, main_hwnd) != target_pid:
            raise CaptureError("Could not identify the target main HWND")
        tree = set(_process_tree(target_pid)) - {os.getpid()}
        with _window_state_lock(target_pid):
            snapshot = _WindowSnapshot(target_pid)
            if owner is not None:
                if snapshot.windows and (snapshot.restore_request_id, snapshot.restore_session_id) != owner:
                    raise CaptureError("Window snapshot ownership changed while awaiting start")
                snapshot.restore_request_id, snapshot.restore_session_id = owner
            _push_pid_windows_to_bottom(
                tree, restore_fg_hwnd, sync_zorder=True, diag=diag,
                snapshot=snapshot, main_hwnd=main_hwnd, protect_main=not force_if_foreground, before=before,
            )
        if not diag["skipped_foreground_main"] and not diag.get("error"):
            tree.update(_process_tree(target_pid))
            _verify_tree_windows(tree, main_hwnd, restore_fg_hwnd, diag)
        diag.update(visible=bool(u.IsWindowVisible(main_hwnd)), iconic=bool(u.IsIconic(main_hwnd)),
                    foreground=diag.get("fg_hwnd") == main_hwnd)
    except (CaptureError, OSError, ValueError, KeyError, TypeError) as exc:
        diag.update(ok=False, error=str(exc))
    return diag


def _is_status_session_active(st: dict[str, Any] | None) -> bool:
    if not isinstance(st, dict):
        return False
    return (st.get("recording") is True) or (st.get("state") in ("starting", "recording", "draining"))


def _is_status_audio_capturing(st: dict[str, Any] | None) -> bool:
    if not isinstance(st, dict):
        return False
    if st.get("capture_audio_active") is True or st.get("capture_audio") is True:
        return True
    aud = st.get("audio")
    if isinstance(aud, dict) and aud.get("active") is True:
        return True
    return False


def _claim_window_restore(pid: int | None, req: dict[str, Any], session_id: int | None) -> None:
    """Claim prior sibling changes only after verifying the current session."""
    if not pid or not _window_state_file(pid).is_file():
        return
    with _window_state_lock(pid):
        snap = _WindowSnapshot(pid)
        if not snap.windows:
            return
        # A newer start may have acquired this mutex after our status read.
        if snap.restore_session_id is not None and (
            not session_id or session_id < snap.restore_session_id
            or (session_id == snap.restore_session_id and req["request_id"] != snap.restore_request_id)
        ):
            raise CaptureError("Window snapshot already belongs to a newer or different session")
        # An empty request ID disables automatic restore. Keep the session
        # high-water mark so a delayed older completion cannot reclaim it.
        snap.restore_request_id = req["request_id"] if req["restore_window_on_stop"] else ""
        snap.restore_session_id = session_id
        snap.save()


def _apply_session_windows(
    pipe_name: str, target_pid: int | None, req: dict[str, Any], res: dict[str, Any],
    fg_before: int, *, launched_background: bool, before: dict[int, dict[str, Any]],
    wait_for_drain: bool = False,
) -> None:
    push = req["window_mode"] == "unocclude_bottom"
    if not push and not (target_pid and _window_state_file(target_pid).is_file()):
        return
    owner = (req["request_id"], res.get("session_id"))

    def checked_status(st: dict[str, Any]) -> dict[str, Any]:
        if not owner[1] or (st.get("request_id"), st.get("session_id")) != owner:
            raise CaptureError("Session changed before host window operation")
        return st

    # A successful start reply may already be obsolete. Reuse an actual
    # terminal ACK, otherwise sample status once before claiming or pushing.
    try:
        current = checked_status(res if res.get("state") == "completed" else
                                 pipe_rpc(pipe_name, {"op": "status"}, timeout_s=2.0))
        _claim_window_restore(target_pid, req, owner[1])
    except (OSError, ValueError, KeyError, TypeError) as exc:
        raise CaptureError(f"Could not persist window restore request: {exc}") from exc
    if (current.get("state") in ("completed", "failed", "idle", "draining")
            or current.get("recording") is False or current.get("ok") is False or current.get("last_error")
            or current.get("stop_reason") in ("engine_options_failed", "engine_ack_timeout")):
        res.update(current)
        if current.get("state") in ("completed", "failed", "idle"):
            res["recording"] = False
        if current.get("state") in ("failed", "idle"):
            res["ok"] = False
        if push:
            res["host_window"] = {**_window_diagnostics(), "ok": True, "skipped_completed": True}
        return
    if not push:
        return
    if current.get("state") != "recording" or not current.get("ok"):
        raise CaptureError("Cannot verify an active window session")

    # start doesn't return an HWND. Query the SwapChain root without
    # repeating WindowGuard's ApplyMode.
    try:
        wc = pipe_rpc(pipe_name, {"op": "window_ctl", "mode": "query"}, timeout_s=2.0)
        if not wc.get("ok"):
            raise CaptureError(f"window_ctl(query) failed: {wc}")
        diag = _push_target_tree_windows_for_unocclude_bottom(
            target_pid, fg_before, force_if_foreground=launched_background,
            main_hwnd=int(wc.get("hwnd") or 0), before=before,
            owner=owner if req["restore_window_on_stop"] else ("", owner[1]),
        )
    except (CaptureError, ValueError, TypeError) as exc:
        res["host_window"] = {**_window_diagnostics(), "error": str(exc)}
        raise CaptureError("host_window_verification_failed") from exc
    res["host_window"] = diag
    if not diag["ok"]:
        # A one-frame capture may have restored its iconic main window
        # during the push. Only a successful terminal reply for this owner
        # supersedes the failed readback. Keep the diagnostics for callers.
        try:
            final = checked_status(pipe_rpc(pipe_name, {"op": "status"}, timeout_s=2.0))
        except CaptureError as exc:
            diag["status_error"] = str(exc)
        else:
            if wait_for_drain and final.get("state") == "draining":
                _check_start_status(pipe_name, final, *owner, wait_for_drain=True)
            if final.get("state") == "completed" and final.get("ok") is True and not final.get("recording"):
                res.update(final)
                res["recording"] = False
                diag.update(ok=True, skipped_completed=True, completed_during_push=True)
                return
        raise CaptureError("host_window_verification_failed")


def _check_start_status(pipe: str, res: dict[str, Any], request_id: str, session_id: int | None,
                        *, wait_for_drain: bool) -> None:
    """Resolve a short start that has already begun draining before committing host state."""
    draining = res.get("state") == "draining"
    deadline = time.monotonic() + 30.0 if draining and wait_for_drain else 0.0
    current = res
    while True:
        state = current.get("state")
        if draining and (not session_id or (current.get("session_id"), current.get("request_id")) != (session_id, request_id)):
            raise CaptureError(f"Session {session_id} changed while awaiting start completion")
        reason = current.get("stop_reason")
        if (current.get("ok") is False or state in ("failed", "idle") or current.get("last_error")
                or reason in ("engine_options_failed", "engine_ack_timeout")):
            raise CaptureError(current.get("last_error") or current.get("error") or reason or f"Start ended in {state}")
        if state != "draining" or not wait_for_drain:
            if draining and wait_for_drain:
                if state != "completed" or current.get("ok") is not True:
                    raise CaptureError(f"Unexpected state after draining session {session_id}: {state}")
                res.update(current)
                res["recording"] = False
            return
        time.sleep(.02)
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise CaptureError(f"Session {session_id} did not finish draining before the start deadline")
        current = pipe_rpc(pipe, {"op": "status"}, timeout_s=min(2.0, remaining))


def _process_created(pid: int) -> int | None:
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    k32.OpenProcess.restype = wintypes.HANDLE
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL

    process = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not process:
        return None
    times = [wintypes.FILETIME() for _ in range(4)]
    try:
        if k32.GetProcessTimes(wintypes.HANDLE(process), *(ctypes.byref(t) for t in times)):
            return (times[0].dwHighDateTime << 32) | times[0].dwLowDateTime
    finally:
        k32.CloseHandle(wintypes.HANDLE(process))
    return None


class _LaunchTree:
    """Pin observed identities until launch and any rollback are finished."""

    def __init__(self, root: int):
        self.root = root
        self.job: int | None = None
        self._root_handle: int | None = None
        self.handles: dict[int, int] = {}
        self.births: dict[int, int] = {}
        self.exits: dict[int, int] = {}
        self.all_exited = False
        self.caller_pids = {os.getpid()}
        k = self.k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        k.OpenProcess.restype = wintypes.HANDLE
        k.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        k.WaitForSingleObject.restype = wintypes.DWORD
        k.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(wintypes.FILETIME)] * 4
        k.GetProcessTimes.restype = wintypes.BOOL
        k.CloseHandle.argtypes = [wintypes.HANDLE]
        k.CloseHandle.restype = wintypes.BOOL
        k.CreateJobObjectW.argtypes = [wintypes.LPVOID, wintypes.LPCWSTR]
        k.CreateJobObjectW.restype = wintypes.HANDLE
        k.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
        k.AssignProcessToJobObject.restype = wintypes.BOOL
        k.IsProcessInJob.argtypes = [wintypes.HANDLE, wintypes.HANDLE, ctypes.POINTER(wintypes.BOOL)]
        k.IsProcessInJob.restype = wintypes.BOOL
        k.QueryInformationJobObject.argtypes = [
            wintypes.HANDLE, ctypes.c_int, wintypes.LPVOID, wintypes.DWORD, wintypes.LPDWORD,
        ]
        k.QueryInformationJobObject.restype = wintypes.BOOL
        k.ResumeThread.argtypes = [wintypes.HANDLE]
        k.ResumeThread.restype = wintypes.DWORD

    @property
    def pid(self) -> int:
        return self.root

    def poll(self) -> int | None:
        if self.k32.WaitForSingleObject(self._root_handle, 0) != WAIT_OBJECT_0:
            return None
        return _winapi.GetExitCodeProcess(self._root_handle)

    def close(self) -> None:
        for handle in self.handles.values():
            self.k32.CloseHandle(handle)
        self.handles.clear()
        if self._root_handle:
            self.k32.CloseHandle(self._root_handle)
            self._root_handle = None
        if self.job:
            self.k32.CloseHandle(self.job)
            self.job = None

    def _job_members(self) -> list[int] | None:
        # JobObjectBasicProcessIdList has two DWORDs followed by ULONG_PTR entries.
        size = 16
        while size <= 65536:
            buf = ctypes.create_string_buffer(8 + size * ctypes.sizeof(ctypes.c_size_t))
            if self.k32.QueryInformationJobObject(self.job, 3, buf, len(buf), None):
                count = wintypes.DWORD.from_buffer(buf, 4).value
                if count <= size:
                    return list((ctypes.c_size_t * count).from_buffer(buf, 8))
                break
            if ctypes.get_last_error() != ERROR_MORE_DATA:
                break
            size *= 2
        return None

    def _job_empty(self) -> bool:
        # JOBOBJECT_BASIC_ACCOUNTING_INFORMATION ends with four DWORD counters.
        class Accounting(ctypes.Structure):
            _fields_ = [("times", ctypes.c_int64 * 4), ("faults", wintypes.DWORD),
                        ("total", wintypes.DWORD), ("active", wintypes.DWORD), ("terminated", wintypes.DWORD)]

        info = Accounting()
        return bool(self.k32.QueryInformationJobObject(self.job, 1, ctypes.byref(info),
                                                       ctypes.sizeof(info), None) and info.active == 0)

    def _times(self, handle: int, *, exited: bool = False) -> int | None:
        times = [wintypes.FILETIME() for _ in range(4)]
        if not self.k32.GetProcessTimes(handle, *(ctypes.byref(t) for t in times)):
            return None
        t = times[1] if exited else times[0]
        return (t.dwHighDateTime << 32) | t.dwLowDateTime

    def _observe(self, pid: int, parent: int | None) -> bool:
        handle = self.k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, False, pid)
        if not handle:
            return False  # inaccessible or vanished between snapshot and open
        try:
            if self.job:
                member = wintypes.BOOL()
                if not self.k32.IsProcessInJob(handle, self.job, ctypes.byref(member)) or not member.value:
                    return False
            birth = self._times(handle)
            if birth is None:
                return False
            if parent is not None and (birth < self.births[parent] or
                                       (parent in self.exits and birth > self.exits[parent])):
                return True  # recycled numeric parent, unrelated to this launch
            self.births[pid] = birth
            self.handles[pid] = handle
            return True
        finally:
            if pid not in self.handles:
                self.k32.CloseHandle(handle)

    def refresh(self) -> list[int]:
        self.all_exited = False
        try:
            rows = _iter_toolhelp_processes(strict=True)
        except OSError:
            rows = []  # incomplete snapshot cannot establish tree exit
        self.caller_pids = _ancestor_pids({os.getpid()}, rows=rows) | {os.getpid()}
        children: dict[int, list[int]] = {}
        for pid, ppid, _ in rows:
            children.setdefault(ppid, []).append(pid)
        if self.root not in self.handles and not self._observe(self.root, None):
            return []
        complete = bool(rows)
        if self.job:
            members = self._job_members()
            if members is not None:
                # Pin descendants before use, even if their immediate parent was never sampled.
                for pid in members:
                    if pid not in self.handles:
                        self._observe(pid, None)
                children.clear()
        live = []
        # A departed launcher can still be the parent of a newly visible process.
        queue = list(self.handles)
        for pid in queue:
            handle = self.handles[pid]
            if pid not in self.exits:
                state = self.k32.WaitForSingleObject(handle, 0)
                if state == WAIT_TIMEOUT:
                    live.append(pid)
                elif state == WAIT_OBJECT_0:
                    end = self._times(handle, exited=True)
                    if end is None:
                        complete = False
                        continue
                    self.exits[pid] = end
                else:
                    complete = False
                    continue
            for child in children.get(pid, ()):
                if child in self.handles:
                    continue
                if not self._observe(child, pid):
                    complete = False
                elif child in self.handles:
                    queue.append(child)
        self.all_exited = len(self.exits) == len(self.handles) and (self._job_empty() if self.job else complete)
        return live


def _spawn_launch_process(command: str, *, cwd: str, env: dict[str, str],
                          startupinfo: subprocess.STARTUPINFO, creationflags: int,
                          _on_before_resume: Callable[[int], None] | None = None) -> _LaunchTree:
    # Popen closes the primary thread handle. Keep it until assignment so a fast launcher
    # cannot spawn an unobserved descendant before joining our unnamed, non-killing job.
    tree = _LaunchTree(0)
    k = tree.k32
    create_suspended = 0x00000004
    hp, ht, pid, _ = _winapi.CreateProcess(
        None, command, None, None, False, creationflags | create_suspended, env, cwd, startupinfo,
    )
    tree.root = pid
    tree._root_handle = hp
    resumed = False
    try:
        tree.job = k.CreateJobObjectW(None, None)
        if tree.job and not k.AssignProcessToJobObject(tree.job, hp):
            k.CloseHandle(tree.job)
            tree.job = None  # e.g. a parent job disallows nesting. Use pinned Toolhelp observations.
        if _on_before_resume is not None:
            _on_before_resume(pid)
        if k.ResumeThread(ht) == 0xFFFFFFFF:
            raise ctypes.WinError(ctypes.get_last_error())
        resumed = True
        return tree
    finally:
        k.CloseHandle(ht)
        if not resumed:
            try:
                # Only our just-created, still-suspended root can enter this failure path.
                _winapi.TerminateProcess(hp, 1)
            finally:
                tree.close()


_REAL_SPAWN_LAUNCH_PROCESS = _spawn_launch_process


def _process_tree(root_pid: int) -> list[int]:
    snap_rows = _iter_toolhelp_processes()
    children: dict[int, list[int]] = {}
    for pid, ppid, _exe in snap_rows:
        children.setdefault(ppid, []).append(pid)

    result = [root_pid]
    births = {root_pid: _process_created(root_pid)}
    for parent in result:
        for child in children.get(parent, ()):
            birth = _process_created(child)
            # An orphan's numeric ParentProcessId may have been reassigned since it was born.
            if child not in births and birth is not None and births[parent] is not None and birth >= births[parent]:
                births[child] = birth
                result.append(child)
    return result


def _ancestor_pids(pids: set[int], *, rows: list[tuple[int, int, str]] | None = None) -> set[int]:
    if not pids:
        return set()
    parent_map = {pid: ppid for pid, ppid, _exe in (rows if rows is not None else _iter_toolhelp_processes())}
    out: set[int] = set()
    queue = list(pids)
    seen = set(pids)
    while queue:
        cur = queue.pop(0)
        pp = parent_map.get(cur)
        if pp and pp > 4 and pp not in seen:
            seen.add(pp)
            out.add(pp)
            queue.append(pp)
    return out


class _ComWasapiBackend:
    """eRender-only CoreAudio ISimpleAudioVolume enumerator (never touches capture/microphone endpoints)."""

    _CLSID_MMDEVICE_ENUMERATOR = "{BCDE0395-E52F-467C-8E3D-C4579291692E}"
    _IID_IMMDEVICE_ENUMERATOR = "{A95664D2-9614-4F35-A746-DE8DB63617E6}"
    _IID_IAUDIO_SESSION_MANAGER2 = "{77AA99A0-1BD6-484F-8BC7-2C654C9A9B6F}"
    _IID_IAUDIO_SESSION_CONTROL2 = "{BFB7FF88-7239-4FC9-8FA2-07C950BE9C6D}"
    _IID_ISIMPLE_AUDIO_VOLUME = "{87CE5498-68D6-44E5-9215-6DA47EF883D8}"
    _E_RENDER = 0
    _DEVICE_STATE_ACTIVE = 1
    _CLSCTX_ALL = 23

    @staticmethod
    def _vtbl_fn(com_ptr: int, index: int, restype, *argtypes):
        vtbl = ctypes.cast(ctypes.c_void_p.from_address(com_ptr).value, ctypes.POINTER(ctypes.c_void_p))
        return ctypes.WINFUNCTYPE(restype, ctypes.c_void_p, *argtypes)(vtbl[index])

    @classmethod
    def _addref(cls, com_ptr: int | None) -> int:
        if com_ptr:
            return int(cls._vtbl_fn(com_ptr, 1, wintypes.ULONG)(com_ptr))
        return 0

    @classmethod
    def _release(cls, com_ptr: int | None) -> None:
        if com_ptr:
            cls._vtbl_fn(com_ptr, 2, wintypes.ULONG)(com_ptr)

    @staticmethod
    def _read_cotask_wstr(ptr: int, ole32) -> str:
        if not ptr:
            return ""
        try:
            return ctypes.wstring_at(ptr)
        finally:
            ole32.CoTaskMemFree(ctypes.c_void_p(ptr))

    def _visit_render_sessions(
        self, target_pids: set[int], callback, *, include_cross_proc_ancestors: bool = False
    ) -> None:
        ole32 = ctypes.WinDLL("ole32", use_last_error=True)
        ole32.CoInitializeEx.argtypes = [ctypes.c_void_p, wintypes.DWORD]
        ole32.CoInitializeEx.restype = ctypes.c_long
        ole32.CoUninitialize.argtypes = []
        ole32.CoUninitialize.restype = None
        ole32.CoCreateInstance.argtypes = [
            ctypes.POINTER(_Guid), ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
        ]
        ole32.CoCreateInstance.restype = ctypes.c_long
        ole32.CoTaskMemFree.argtypes = [ctypes.c_void_p]
        ole32.CoTaskMemFree.restype = None

        hr_init = ole32.CoInitializeEx(None, 0)  # COINIT_MULTITHREADED
        need_uninit = hr_init in (0, 1)
        if hr_init not in (0, 1, -2147417850):  # S_OK, S_FALSE, RPC_E_CHANGED_MODE
            raise CaptureError(f"CoInitializeEx failed with HRESULT 0x{hr_init & 0xFFFFFFFF:08X}")

        clsid_enum = _Guid.from_uuid_str(self._CLSID_MMDEVICE_ENUMERATOR)
        iid_enum = _Guid.from_uuid_str(self._IID_IMMDEVICE_ENUMERATOR)
        iid_mgr2 = _Guid.from_uuid_str(self._IID_IAUDIO_SESSION_MANAGER2)
        iid_ctl2 = _Guid.from_uuid_str(self._IID_IAUDIO_SESSION_CONTROL2)
        iid_vol = _Guid.from_uuid_str(self._IID_ISIMPLE_AUDIO_VOLUME)
        anc_pids = _ancestor_pids(target_pids) if include_cross_proc_ancestors else set()
        _AUDCLNT_S_NO_SINGLE_PROCESS = 0x0889000D

        p_enum = ctypes.c_void_p()
        p_coll = ctypes.c_void_p()
        try:
            hr = ole32.CoCreateInstance(
                ctypes.byref(clsid_enum), None, self._CLSCTX_ALL, ctypes.byref(iid_enum), ctypes.byref(p_enum)
            )
            if hr < 0 or not p_enum.value:
                raise CaptureError(f"CoCreateInstance(MMDeviceEnumerator) failed: 0x{hr & 0xFFFFFFFF:08X}")

            # Strictly enumerate eRender (0) active output endpoints only.
            enum_endpoints = self._vtbl_fn(
                p_enum.value, 3, ctypes.c_long, wintypes.UINT, wintypes.DWORD, ctypes.POINTER(ctypes.c_void_p)
            )
            hr = enum_endpoints(p_enum.value, self._E_RENDER, self._DEVICE_STATE_ACTIVE, ctypes.byref(p_coll))
            if hr < 0 or not p_coll.value:
                raise CaptureError(f"EnumAudioEndpoints(eRender) failed: 0x{hr & 0xFFFFFFFF:08X}")

            dev_count = wintypes.UINT(0)
            hr_cnt = self._vtbl_fn(p_coll.value, 3, ctypes.c_long, ctypes.POINTER(wintypes.UINT))(
                p_coll.value, ctypes.byref(dev_count)
            )
            if hr_cnt < 0:
                raise CaptureError(f"IMMDeviceCollection::GetCount failed: 0x{hr_cnt & 0xFFFFFFFF:08X}")
            get_item = self._vtbl_fn(p_coll.value, 4, ctypes.c_long, wintypes.UINT, ctypes.POINTER(ctypes.c_void_p))

            for di in range(int(dev_count.value)):
                p_dev = ctypes.c_void_p()
                hr_dev = get_item(p_coll.value, di, ctypes.byref(p_dev))
                if hr_dev < 0 or not p_dev.value:
                    raise CaptureError(f"IMMDeviceCollection::Item({di}) failed: 0x{hr_dev & 0xFFFFFFFF:08X}")
                p_mgr = ctypes.c_void_p()
                p_ses_enum = ctypes.c_void_p()
                try:
                    dev_id_ptr = ctypes.c_void_p()
                    self._vtbl_fn(p_dev.value, 5, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p))(
                        p_dev.value, ctypes.byref(dev_id_ptr)
                    )
                    dev_id = self._read_cotask_wstr(dev_id_ptr.value or 0, ole32) or f"render:{di}"

                    hr = self._vtbl_fn(
                        p_dev.value, 3, ctypes.c_long,
                        ctypes.POINTER(_Guid), wintypes.DWORD, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)
                    )(p_dev.value, ctypes.byref(iid_mgr2), self._CLSCTX_ALL, None, ctypes.byref(p_mgr))
                    if hr < 0 or not p_mgr.value:
                        raise CaptureError(f"IMMDevice::Activate(IAudioSessionManager2) failed: 0x{hr & 0xFFFFFFFF:08X}")

                    hr = self._vtbl_fn(p_mgr.value, 5, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p))(
                        p_mgr.value, ctypes.byref(p_ses_enum)
                    )
                    if hr < 0 or not p_ses_enum.value:
                        raise CaptureError(f"IAudioSessionManager2::GetSessionEnumerator failed: 0x{hr & 0xFFFFFFFF:08X}")

                    ses_count = ctypes.c_int(0)
                    hr_sc = self._vtbl_fn(p_ses_enum.value, 3, ctypes.c_long, ctypes.POINTER(ctypes.c_int))(
                        p_ses_enum.value, ctypes.byref(ses_count)
                    )
                    if hr_sc < 0:
                        raise CaptureError(f"IAudioSessionEnumerator::GetCount failed: 0x{hr_sc & 0xFFFFFFFF:08X}")
                    get_ses = self._vtbl_fn(
                        p_ses_enum.value, 4, ctypes.c_long, ctypes.c_int, ctypes.POINTER(ctypes.c_void_p)
                    )

                    for si in range(int(ses_count.value)):
                        p_ctl = ctypes.c_void_p()
                        hr_gs = get_ses(p_ses_enum.value, si, ctypes.byref(p_ctl))
                        if hr_gs < 0 or not p_ctl.value:
                            raise CaptureError(f"IAudioSessionEnumerator::GetSession({si}) failed: 0x{hr_gs & 0xFFFFFFFF:08X}")
                        p_ctl2 = ctypes.c_void_p()
                        p_vol = ctypes.c_void_p()
                        try:
                            hr_qi = self._vtbl_fn(
                                p_ctl.value, 0, ctypes.c_long, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
                            )(p_ctl.value, ctypes.byref(iid_ctl2), ctypes.byref(p_ctl2))
                            if hr_qi < 0 or not p_ctl2.value:
                                raise CaptureError(f"QueryInterface(IAudioSessionControl2) failed: 0x{hr_qi & 0xFFFFFFFF:08X}")
                            spid = wintypes.DWORD(0)
                            hr_pid = self._vtbl_fn(p_ctl2.value, 14, ctypes.c_long, ctypes.POINTER(wintypes.DWORD))(
                                p_ctl2.value, ctypes.byref(spid)
                            )
                            if hr_pid < 0:
                                raise CaptureError(f"IAudioSessionControl2::GetProcessId failed: 0x{hr_pid & 0xFFFFFFFF:08X}")
                            spid_val = int(spid.value)
                            is_cross_proc = (hr_pid == _AUDCLNT_S_NO_SINGLE_PROCESS)
                            in_target_tree = (spid_val in target_pids)
                            creator_is_ancestor = (not in_target_tree) and is_cross_proc and (spid_val in anc_pids)
                            matches = in_target_tree or (include_cross_proc_ancestors and creator_is_ancestor)
                            if not matches:
                                continue
                            hr_vol = self._vtbl_fn(
                                p_ctl.value, 0, ctypes.c_long, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
                            )(p_ctl.value, ctypes.byref(iid_vol), ctypes.byref(p_vol))
                            if hr_vol < 0 or not p_vol.value:
                                raise CaptureError(f"QueryInterface(ISimpleAudioVolume) failed: 0x{hr_vol & 0xFFFFFFFF:08X}")

                            inst_ptr = ctypes.c_void_p()
                            self._vtbl_fn(p_ctl2.value, 13, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p))(
                                p_ctl2.value, ctypes.byref(inst_ptr)
                            )
                            inst_id = self._read_cotask_wstr(inst_ptr.value or 0, ole32) or f"session:{si}"

                            get_mute_fn = self._vtbl_fn(
                                p_vol.value, 6, ctypes.c_long, ctypes.POINTER(wintypes.BOOL)
                            )
                            set_mute_fn = self._vtbl_fn(
                                p_vol.value, 5, ctypes.c_long, wintypes.BOOL, ctypes.c_void_p
                            )

                            def _get_mute(_fn=get_mute_fn, _pv=p_vol.value) -> bool:
                                val = wintypes.BOOL(0)
                                hr_g = _fn(_pv, ctypes.byref(val))
                                if hr_g < 0:
                                    raise CaptureError(f"ISimpleAudioVolume::GetMute failed: 0x{hr_g & 0xFFFFFFFF:08X}")
                                return bool(val.value)

                            def _set_mute(m: bool, _fn=set_mute_fn, _pv=p_vol.value) -> None:
                                hr_s = _fn(_pv, wintypes.BOOL(1 if m else 0), None)
                                if hr_s < 0:
                                    raise CaptureError(f"ISimpleAudioVolume::SetMute failed: 0x{hr_s & 0xFFFFFFFF:08X}")

                            callback(dev_id, inst_id, spid_val, _get_mute, _set_mute, is_cross_proc, creator_is_ancestor)
                        finally:
                            self._release(p_vol.value)
                            self._release(p_ctl2.value)
                            self._release(p_ctl.value)
                finally:
                    self._release(p_ses_enum.value)
                    self._release(p_mgr.value)
                    self._release(p_dev.value)
        finally:
            self._release(p_coll.value)
            self._release(p_enum.value)
            if need_uninit:
                ole32.CoUninitialize()

    def iter_sessions(self, target_pids: set[int]) -> list[dict[str, Any]]:
        out: list[dict[str, Any]] = []
        self._visit_render_sessions(
            target_pids,
            lambda dev_id, inst_id, pid, g, _s, is_cross, anc_creator: out.append({
                "device_id": dev_id,
                "session_instance_id": inst_id,
                "pid": pid,
                "muted": bool(g()),
                "cross_process": bool(is_cross),
                "creator_is_ancestor": bool(anc_creator),
            }),
            include_cross_proc_ancestors=True,
        )
        return out

    def apply_mute(self, target_pids: set[int], mute: bool, snapshot: dict[tuple[str, str, int], bool]) -> list[dict[str, Any]]:
        changed: list[dict[str, Any]] = []
        succeeded: set[_MuteKey] = set()

        def _cb(dev_id: str, inst_id: str, pid: int, g, s, _is_cross: bool, _anc_creator: bool) -> None:
            orig = bool(g())
            key = (dev_id, inst_id, pid)
            snapshot.setdefault(key, orig)
            s(bool(mute))
            succeeded.add(key)
            changed.append({
                "device_id": dev_id,
                "session_instance_id": inst_id,
                "pid": pid,
                "orig_muted": snapshot[key],
                "muted": bool(mute),
            })

        try:
            self._visit_render_sessions(target_pids, _cb, include_cross_proc_ancestors=False)
        except CaptureError as exc:
            setattr(exc, "_mutated_mute_keys", set(succeeded))
            raise
        return changed

    def restore_mute(self, target_pids: set[int], snapshot: dict[tuple[str, str, int], bool]) -> dict[str, Any]:
        stats: dict[str, Any] = {"restored": 0, "preserved_muted": 0, "skipped_untracked": 0, "sessions": []}
        restored_map: dict[_MuteKey, bool] = {}

        def _cb(dev_id: str, inst_id: str, pid: int, _g, s, _is_cross: bool, _anc_creator: bool) -> None:
            key = (dev_id, inst_id, pid)
            if key not in snapshot:
                stats["skipped_untracked"] += 1
                return
            orig = bool(snapshot[key])
            s(orig)
            restored_map[key] = orig
            if orig:
                stats["preserved_muted"] += 1
            else:
                stats["restored"] += 1
            stats["sessions"].append({
                "device_id": dev_id,
                "session_instance_id": inst_id,
                "pid": pid,
                "restored_muted": orig,
            })

        try:
            self._visit_render_sessions(target_pids, _cb, include_cross_proc_ancestors=False)
        except CaptureError as exc:
            setattr(exc, "_restored_mute_keys", dict(restored_map))
            raise
        return stats


_DEFAULT_WASAPI_BACKEND = _ComWasapiBackend()
_REAL_COM_WASAPI_BACKEND = _DEFAULT_WASAPI_BACKEND


def query_process_audio_mute(root_pid: int, backend: Any = None, *, pids: set[int] | None = None) -> list[dict[str, Any]]:
    be = backend or _DEFAULT_WASAPI_BACKEND
    target_pids = set(pids) if pids is not None else set(_process_tree(root_pid))
    return be.iter_sessions(target_pids)


def set_process_audio_mute(
    root_pid: int,
    mute: bool,
    snapshot: dict[tuple[str, str, int], bool] | None = None,
    backend: Any = None,
    *,
    pids: set[int] | None = None,
) -> tuple[dict[tuple[str, str, int], bool], list[dict[str, Any]]]:
    be = backend or _DEFAULT_WASAPI_BACKEND
    snap = snapshot if snapshot is not None else {}
    target_pids = set(pids) if pids is not None else set(_process_tree(root_pid))
    changed = be.apply_mute(target_pids, bool(mute), snap)
    return snap, changed


_REAL_SET_PROCESS_AUDIO_MUTE = set_process_audio_mute


def restore_process_audio_mute(
    snapshot: dict[tuple[str, str, int], bool],
    root_pid: int | None = None,
    backend: Any = None,
    *,
    pids: set[int] | None = None,
) -> dict[str, Any]:
    be = backend or _DEFAULT_WASAPI_BACKEND
    snap_pids = {k[2] for k in snapshot}
    if pids is not None:
        target_pids = set(pids) | snap_pids
    elif root_pid is not None:
        target_pids = set(_process_tree(root_pid)) | snap_pids
    else:
        target_pids = snap_pids
    return be.restore_mute(target_pids, snapshot)


def _has_nosound_flag(arg_text: str) -> bool:
    if not arg_text:
        return False
    try:
        tokens = shlex.split(arg_text, posix=False)
    except ValueError:
        tokens = arg_text.split()
    return any(tok.strip("\"'").lower() == "-nosound" for tok in tokens)


def _validate_audio_delivery_options(
    output_path: str,
    audio_delivery: str,
    audio_codec: str,
    audio_wav_path: str = "",
) -> None:
    if output_path and audio_wav_path:
        norm_vid = os.path.normcase(str(Path(output_path).resolve()))
        norm_wav = os.path.normcase(str(Path(audio_wav_path).resolve()))
        norm_sidecar = os.path.normcase(str(Path(str(Path(output_path).resolve()) + ".audio.json")))
        if norm_vid == norm_wav or norm_wav == norm_sidecar:
            raise CaptureError(
                "audio_output_path_conflicts_with_video_output_path: --audio-wav must not match --output or its .audio.json sidecar."
            )
    delivery = (audio_delivery or "wav").strip().lower()
    codec = (audio_codec or "").strip().lower()
    if delivery not in ("wav", "mux", "both"):
        raise CaptureError(f"Invalid --audio-delivery '{audio_delivery}': expected wav, mux, or both.")
    if delivery == "wav":
        return
    if not codec:
        raise CaptureError(
            "audio_codec_required_for_mux_delivery: --audio-delivery mux/both requires explicit --audio-codec (no preset codec)."
        )
    if not all(ch.isalnum() or ch == "_" for ch in codec):
        raise CaptureError(f"Invalid --audio-codec '{audio_codec}'.")
    if codec == "copy":
        raise CaptureError(
            "unsupported_audio_codec_copy_requires_explicit_encode_codec: --audio-codec copy cannot be used with mux/both delivery."
        )
    ext = Path(output_path).suffix.lower() if output_path else ""
    if codec.startswith("pcm_") and ext in (".mp4", ".m4v"):
        raise CaptureError(
            f"Container '{ext}' does not support raw PCM codec '{codec}'; use .mov/.mkv or explicit MP4 codec (alac/flac/aac)."
        )


def validate_audio_capture_preconditions(
    *,
    capture_audio: bool,
    launch_args: str = "",
    no_sound: bool = False,
    mute_boot: bool = False,
    mute_until_record: bool = False,
    target_pid: int | None = None,
    target_cmdline: str | None = None,
    backend: Any = None,
    pids: set[int] | None = None,
    check_live_sessions: bool = True,
    audio_mode: str = "realtime",
    pacing: str = "realtime",
    allow_session_mute: bool = False,
) -> dict[str, Any]:
    """Fail-closed anti-fake-silence guardrails before enabling WASAPI audio capture."""
    if not capture_audio:
        return {"ok": True, "capture_audio": False}

    mode_low = (audio_mode or "realtime").strip().lower()
    pacing_low = (pacing or "realtime").strip().lower()
    is_upstream_det = (mode_low == "deterministic") or (mode_low == "auto" and pacing_low != "realtime")
    session_mute_permitted = bool(allow_session_mute and is_upstream_det)

    if pacing_low == "realtime" and mode_low == "deterministic":
        raise CaptureError(
            "unsupported_audio_pacing_combination: `--audio-mode deterministic` requires CFR pacing "
            "(`game_tick` or `every_present`); use `--audio-mode realtime` or `auto` with `--pacing realtime`."
        )
    if no_sound or _has_nosound_flag(launch_args) or (target_cmdline and _has_nosound_flag(target_cmdline)):
        raise CaptureError(
            "Audio capture conflict (anti-fake-silence): `-nosound` disables UE audio rendering and cannot be combined with audio capture."
        )
    if allow_session_mute and not is_upstream_det:
        raise CaptureError(
            "Audio capture conflict (anti-fake-silence): `--allow-session-mute` is forbidden for loopback/realtime/calibration audio capture."
        )
    if mute_boot and not mute_until_record and not session_mute_permitted:
        raise CaptureError(
            "Audio capture conflict (anti-fake-silence): `--mute-boot` keeps process WASAPI audio muted during recording; use `--mute-until-record` or deterministic upstream capture with `--allow-session-mute`."
        )

    sessions: list[dict[str, Any]] = []
    unverified_cross_proc: list[dict[str, Any]] = []
    muted_observed_count = 0
    if check_live_sessions:
        if not target_pid:
            raise CaptureError(
                "Audio capture conflict check failed: target PID could not be resolved; pass --pid or ensure pipe status reports pid."
            )
        if target_cmdline is None:
            _, probed_cmd, cmd_ok = _query_process_cmdline_checked(target_pid)
            if not cmd_ok:
                raise CaptureError(
                    f"Audio capture conflict check failed (anti-fake-silence): unable to query command line for PID {target_pid} to verify absence of `-nosound`."
                )
            target_cmdline = probed_cmd
        if _has_nosound_flag(target_cmdline):
            raise CaptureError(
                f"Audio capture conflict (anti-fake-silence): PID {target_pid} was launched with `-nosound`."
            )
        sessions = query_process_audio_mute(target_pid, backend=backend, pids=pids)
        unverified_cross_proc = [s for s in sessions if s.get("creator_is_ancestor")]
        direct_muted = [s for s in sessions if s.get("muted") and not s.get("creator_is_ancestor")]
        muted_observed_count = len(direct_muted)
        if direct_muted and not session_mute_permitted:
            muted_pids = sorted({int(s.get("pid", 0)) for s in direct_muted})
            raise CaptureError(
                f"Audio capture conflict (anti-fake-silence): process tree PIDs {muted_pids} already have muted WASAPI output session(s) (`GetMute() == True`)."
            )
        anc_muted = [s for s in unverified_cross_proc if s.get("muted")]
        if anc_muted and not session_mute_permitted:
            anc_pids_muted = sorted({int(s.get("pid", 0)) for s in anc_muted})
            raise CaptureError(
                f"Audio capture conflict check failed (unverified cross-process session): ancestor PIDs {anc_pids_muted} own muted cross-process WASAPI session(s) (`AUDCLNT_S_NO_SINGLE_PROCESS`); cannot verify whether target process tree joined this session."
            )
    return {
        "ok": True,
        "capture_audio": True,
        "audio_backend_kind": "upstream_deterministic" if is_upstream_det else "process_loopback",
        "session_mute_allowed_for_upstream": session_mute_permitted,
        "muted_sessions_observed": muted_observed_count,
        "sessions": sessions,
        "unverified_cross_process_sessions": unverified_cross_proc,
    }


def _mute_state_file(pid: int) -> Path:
    tmp_dir = Path(os.environ.get("TEMP") or os.environ.get("TMP") or ".")
    return tmp_dir / f"uecap_mute_state_{pid}.json"


_MuteKey = tuple[str, str, int]


def _write_mute_json_locked(p: Path, payload: Any) -> Path:
    tmp = p.with_suffix(f".{uuid.uuid4().hex}.tmp")
    try:
        tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
        os.replace(tmp, p)
    except OSError as exc:
        raise CaptureError(f"Cannot save mute snapshot {p}: {exc}") from exc
    finally:
        tmp.unlink(missing_ok=True)
    return p


def _replace_mute_snapshot_locked(
    pid: int,
    snapshot: dict[_MuteKey, bool],
    versions: dict[_MuteKey, str],
    applied: dict[_MuteKey, bool] | None = None,
) -> Path:
    # Keep the legacy list and omit optional metadata for untouched legacy entries.
    return _write_mute_json_locked(_mute_state_file(pid), [
        {"device_id": k[0], "session_instance_id": k[1], "pid": k[2], "orig_muted": bool(v),
         **({"version": versions[k]} if versions.get(k) else {}),
         **({"applied_muted": bool(applied[k])} if (applied is not None and k in applied) else {})}
        for k, v in snapshot.items()
    ])


def _read_mute_snapshot_locked(
    pid: int,
    versions: dict[_MuteKey, str] | None = None,
    applied: dict[_MuteKey, bool] | None = None,
) -> dict[_MuteKey, bool]:
    p = _mute_state_file(pid)
    try:
        raw = json.loads(p.read_text(encoding="utf-8"))
        out: dict[_MuteKey, bool] = {}
        for item in raw:
            key = (str(item["device_id"]), str(item["session_instance_id"]), int(item["pid"]))
            out[key] = bool(item["orig_muted"])
            if versions is not None:
                versions[key] = str(item.get("version", ""))
            if applied is not None and isinstance(item.get("applied_muted"), bool):
                applied[key] = bool(item["applied_muted"])
        return out
    except FileNotFoundError:
        return {}
    except (OSError, ValueError, KeyError, TypeError) as exc:
        raise CaptureError(f"Cannot read mute snapshot {p}: {exc}") from exc


def _load_mute_snapshot_file(pid: int) -> dict[tuple[str, str, int], bool]:
    with _mute_state_lock(pid):
        return _read_mute_snapshot_locked(pid)


def _save_mute_snapshot_file(
    pid: int,
    snapshot: dict[tuple[str, str, int], bool],
    *,
    applied: dict[_MuteKey, bool] | None = None,
    default_applied_muted: bool | None = True,
) -> Path:
    with _mute_state_lock(pid):
        return _publish_mute_locked(
            pid,
            snapshot,
            {},
            applied=applied,
            default_applied_muted=default_applied_muted,
        )


def _publish_mute_locked(
    pid: int,
    snapshot: dict[_MuteKey, bool],
    owned: dict[_MuteKey, str],
    *,
    applied: dict[_MuteKey, bool] | None = None,
    default_applied_muted: bool | None = True,
) -> Path:
    """Publish the first baseline before another process can observe our temporary mute."""
    versions: dict[_MuteKey, str] = {}
    saved_applied: dict[_MuteKey, bool] = {}
    saved = _read_mute_snapshot_locked(pid, versions, saved_applied)
    dirty = False
    claimed = {}
    for key, original in snapshot.items():
        if key in owned:
            continue
        if key not in saved:
            saved[key] = original
            versions[key] = uuid.uuid4().hex
            if applied is not None and key in applied:
                saved_applied[key] = bool(applied[key])
            elif default_applied_muted is not None:
                saved_applied[key] = bool(default_applied_muted)
            dirty = True
        else:
            snapshot[key] = saved[key]
            if applied is not None and key in applied and saved_applied.get(key) != bool(applied[key]):
                saved_applied[key] = bool(applied[key])
                dirty = True
        claimed[key] = versions[key]
    if dirty:
        _replace_mute_snapshot_locked(pid, saved, versions, saved_applied)
    owned.update(claimed)
    return _mute_state_file(pid)


def _owned_mute_locked(pid: int, snapshot: dict[_MuteKey, bool], owned: dict[_MuteKey, str]) -> dict[_MuteKey, bool]:
    versions: dict[_MuteKey, str] = {}
    saved = _read_mute_snapshot_locked(pid, versions)
    return {k: v for k, v in snapshot.items()
            if (k not in saved and k not in owned) or (saved.get(k) == v and versions.get(k) == owned.get(k))}


def _forget_restored_mute_locked(pid: int, consumed: dict[_MuteKey, bool],
                                 owned: dict[_MuteKey, str] | None = None) -> None:
    versions: dict[_MuteKey, str] = {}
    saved_applied: dict[_MuteKey, bool] = {}
    saved = _read_mute_snapshot_locked(pid, versions, saved_applied)
    remaining = {k: v for k, v in saved.items() if consumed.get(k) != v
                 or (owned is not None and owned.get(k) != versions[k])}
    if remaining == saved:
        return
    if remaining:
        _replace_mute_snapshot_locked(pid, remaining, versions, saved_applied)
    else:
        _mute_state_file(pid).unlink(missing_ok=True)


def _pause_file(pid: int) -> Path:
    return _mute_state_file(pid).with_name(f"uecap_mute_pause_{pid}.json")


def _pauses_locked(pid: int) -> dict[str, dict]:
    try:
        leases = json.loads(_pause_file(pid).read_text(encoding="utf-8"))
        if not isinstance(leases, dict) or any(not isinstance(v, dict) or type(v.get("owner")) is not int
                                               for v in leases.values()):
            raise ValueError("invalid mute pause lease")
        return leases
    except FileNotFoundError:
        return {}
    except (OSError, ValueError) as exc:
        raise CaptureError(f"Cannot read mute pause for PID {pid}: {exc}") from exc


def _set_pause_locked(pid: int, token: str, lease: dict | None) -> None:
    leases = _pauses_locked(pid)
    if lease is not None:
        leases[token] = lease
    elif leases.pop(token, None) is None:
        return
    if leases:
        _write_mute_json_locked(_pause_file(pid), leases)
    else:
        _pause_file(pid).unlink(missing_ok=True)


def _live_pauses_locked(pid: int) -> dict[str, dict]:
    leases = _pauses_locked(pid)
    for token, lease in list(leases.items()):
        owner = lease["owner"]
        if not _is_pid_alive(owner) or (lease.get("created") and
                                       _process_created(owner) not in (None, lease["created"])):
            _set_pause_locked(pid, token, None)
            del leases[token]
    return leases


def _retire_audio_pause(pid: int | None, status: dict) -> None:
    # A delayed terminal response must never remove the next session's pause.
    if (not pid or not status.get("request_id") or _is_status_session_active(status)
            or status.get("state") not in ("completed", "failed", "idle")):
        return
    with _mute_state_lock(pid):
        for token, lease in _pauses_locked(pid).items():
            if (lease.get("session_id"), lease.get("request_id")) == (status.get("session_id"), status["request_id"]):
                _set_pause_locked(pid, token, None)


def _prune_audio_pauses(pid: int) -> None:
    # A nonblocking start transfers its lease to the target. Sample the native session
    # outside the mutex, then remove only the exact generation we sampled.
    with _mute_state_lock(pid):
        leases = _live_pauses_locked(pid)
    for token, lease in leases.items():
        if "pipe" not in lease:
            continue
        try:
            audio_only = lease.get("audio_only")
            st = pipe_rpc(lease["pipe"], {"op": "audio_status" if audio_only else "status"}, timeout_s=1.0)
        except CaptureError:
            continue  # A busy pipe cannot establish that the recording ended.
        if audio_only:
            if st.get("active") is not False:
                continue
        elif _is_status_session_active(st):
            if (st.get("session_id") == lease.get("session_id") or
                    (_is_status_audio_capturing(st) and st.get("allow_session_mute") is not True)):
                continue
        elif st.get("state") not in ("failed", "completed", "idle"):
            continue
        with _mute_state_lock(pid):
            if _pauses_locked(pid).get(token) == lease:
                _set_pause_locked(pid, token, None)


def _reconcile_live_mute_restore(
    expected: dict[_MuteKey, bool],
    stats: Any,
    *,
    applied: dict[_MuteKey, bool | None] | None = None,
) -> tuple[dict[_MuteKey, bool], list[dict[str, Any]]]:
    """Reconcile expected snapshot entries against actual live-enumerated restores.

    Returns ``(consumable_keys, unrestored_entries)`` where ``consumable_keys`` may
    be removed from the persisted snapshot file and ``unrestored_entries`` lists
    sessions that cannot be proved unchanged/restored and MUST stay preserved.
    A missing entry is treated as safely consumable ONLY when both its baseline
    ``orig_muted`` and last-applied ``applied_muted`` are ``True`` (never unmuted).
    """
    if not expected:
        if isinstance(stats, dict):
            stats.setdefault("ok", True)
            stats.setdefault("unverified_orig_muted", 0)
            stats.setdefault("unrestored_sessions", [])
        return {}, []
    if not (isinstance(stats, dict) and isinstance(stats.get("sessions"), list)):
        return dict(expected), []
    restored_keys: dict[_MuteKey, bool] = {}
    for row in stats["sessions"]:
        if not isinstance(row, dict):
            continue
        try:
            key: _MuteKey = (str(row["device_id"]), str(row["session_instance_id"]), int(row["pid"]))
        except (KeyError, TypeError, ValueError):
            continue
        if key in expected:
            restored_keys[key] = bool(expected[key])
    consumable: dict[_MuteKey, bool] = dict(restored_keys)
    unrestored: list[dict[str, Any]] = []
    unverified_orig_muted = 0
    for key, want_muted in expected.items():
        if key in restored_keys:
            continue
        applied_val = applied.get(key) if applied is not None else None
        if want_muted and applied_val is True:
            unverified_orig_muted += 1
            consumable[key] = True
            continue
        unrestored.append({
            "device_id": key[0],
            "session_instance_id": key[1],
            "pid": key[2],
            "want_muted": bool(want_muted),
            "applied_muted": applied_val,
            "reason": "session_not_found_in_live_enum",
        })
    stats["unverified_orig_muted"] = unverified_orig_muted
    stats["unrestored_sessions"] = unrestored
    stats["ok"] = len(unrestored) == 0
    return consumable, unrestored


def _restore_saved_mute(pid: int, *, explicit: bool = False) -> dict[str, Any] | None:
    with _mute_state_lock(pid):
        saved_applied: dict[_MuteKey, bool] = {}
        saved = _read_mute_snapshot_locked(pid, applied=saved_applied)
        if not saved and not explicit:
            return None
        stats = restore_process_audio_mute(saved, root_pid=pid)
        if not saved:
            if isinstance(stats, dict):
                stats.setdefault("ok", True)
                stats.setdefault("unverified_orig_muted", 0)
                stats.setdefault("unrestored_sessions", [])
            return stats
        consumable, unrestored = _reconcile_live_mute_restore(saved, stats, applied=saved_applied)
        if consumable:
            _forget_restored_mute_locked(pid, consumable)
        if unrestored:
            snap_path = _mute_state_file(pid)
            detail = "; ".join(f"pid={u['pid']}:{u['session_instance_id']}" for u in unrestored)
            raise CaptureError(
                f"Failed to restore {len(unrestored)} WASAPI mute session(s) via live enumeration "
                f"(unrestored snapshot preserved at {snap_path}): {detail}"
            )
        return stats


def _change_saved_mute(pid: int, mute: bool) -> list[dict[str, Any]] | None:
    if mute:
        _prune_audio_pauses(pid)
    with _mute_state_lock(pid):
        if mute and _live_pauses_locked(pid):
            return None
        versions: dict[_MuteKey, str] = {}
        applied: dict[_MuteKey, bool] = {}
        saved = _read_mute_snapshot_locked(pid, versions, applied)
        prior_applied = dict(applied)
        # Keep the immediate rollback values separate from the original persisted baseline.
        current: dict[tuple[str, str, int], bool] = {}
        try:
            _, changed = set_process_audio_mute(pid, mute, snapshot=current)
            for row in changed:
                key = (row["device_id"], row["session_instance_id"], row["pid"])
                row["orig_muted"] = saved.setdefault(key, current[key])
                versions[key] = uuid.uuid4().hex
                applied[key] = bool(mute)
            _replace_mute_snapshot_locked(pid, saved, versions, applied)
            return changed
        except CaptureError as exc:
            if current:
                mutated_keys: set[_MuteKey] | None = getattr(exc, "_mutated_mute_keys", None)
                rolled_back: dict[_MuteKey, bool] = {}
                try:
                    rb_stats = restore_process_audio_mute(current, root_pid=pid)
                    if isinstance(rb_stats, dict) and isinstance(rb_stats.get("sessions"), list):
                        for row in rb_stats["sessions"]:
                            if not isinstance(row, dict):
                                continue
                            try:
                                r_key: _MuteKey = (
                                    str(row["device_id"]), str(row["session_instance_id"]), int(row["pid"])
                                )
                            except (KeyError, TypeError, ValueError):
                                continue
                            if r_key in current:
                                rolled_back[r_key] = bool(row.get("restored_muted", current[r_key]))
                    rb_applied: dict[_MuteKey, bool | None] = {}
                    for k in current:
                        if mutated_keys is not None and k in mutated_keys:
                            rb_applied[k] = bool(mute)
                        else:
                            rb_applied[k] = prior_applied.get(k)
                    _, rb_unrestored = _reconcile_live_mute_restore(current, rb_stats, applied=rb_applied)
                    if rb_unrestored:
                        detail = "; ".join(f"pid={u['pid']}:{u['session_instance_id']}" for u in rb_unrestored)
                        raise CaptureError(f"Unrestored session(s) during rollback: {detail}")
                except CaptureError as rollback:
                    partial_rb = getattr(rollback, "_restored_mute_keys", None)
                    if isinstance(partial_rb, dict):
                        for r_k, r_v in partial_rb.items():
                            if r_k in current:
                                rolled_back[r_k] = bool(r_v)
                    for key, original in current.items():
                        saved.setdefault(key, original)
                        versions[key] = uuid.uuid4().hex
                        if key in rolled_back:
                            applied[key] = bool(rolled_back[key])
                        elif mutated_keys is not None and key in mutated_keys:
                            applied[key] = bool(mute)
                        elif key in prior_applied:
                            applied[key] = prior_applied[key]
                        else:
                            applied.pop(key, None)
                    path = _replace_mute_snapshot_locked(pid, saved, versions, applied)
                    raise CaptureError(f"{exc} (rollback failed, snapshot preserved at {path}): {rollback}") from exc
                raise CaptureError(f"{exc} (rolled back partial mute change)") from exc
            raise


class _ComCallbackSink:
    """Minimal pure-ctypes COM callback object with refcount tracking."""

    _IID_IUNKNOWN_BYTES = uuid.UUID("{00000000-0000-0000-C000-000000000046}").bytes_le
    _QI_TYPE = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p)
    _REF_TYPE = ctypes.WINFUNCTYPE(wintypes.ULONG, ctypes.c_void_p)

    def __init__(self, iid_str: str, extra_callbacks: list[Any]) -> None:
        self._lock = threading.Lock()
        self._refcount = 1
        accepted = frozenset((self._IID_IUNKNOWN_BYTES, uuid.UUID(iid_str).bytes_le))

        def _qi(this_ptr: int, riid_ptr: int, ppv_ptr: int) -> int:
            if not ppv_ptr:
                return -2147467261  # E_POINTER
            if riid_ptr and ctypes.string_at(riid_ptr, 16) in accepted:
                ctypes.c_void_p.from_address(ppv_ptr).value = this_ptr
                with self._lock:
                    self._refcount += 1
                return 0  # S_OK
            ctypes.c_void_p.from_address(ppv_ptr).value = 0
            return -2147467262  # E_NOINTERFACE

        def _addref(_this_ptr: int) -> int:
            with self._lock:
                self._refcount += 1
                return self._refcount

        def _release(_this_ptr: int) -> int:
            with self._lock:
                self._refcount = max(0, self._refcount - 1)
                return self._refcount

        self._callbacks = [self._QI_TYPE(_qi), self._REF_TYPE(_addref), self._REF_TYPE(_release), *extra_callbacks]
        self._vtbl = (ctypes.c_void_p * len(self._callbacks))(
            *[ctypes.cast(cb, ctypes.c_void_p).value for cb in self._callbacks]
        )
        self._obj = ctypes.c_void_p(ctypes.addressof(self._vtbl))
        self.ptr = ctypes.addressof(self._obj)


class WasapiMuteWatcher:
    """Event-driven CoreAudio eRender mute watcher with held-COM post-exit restore.

    Registers ``IMMNotificationClient`` (for endpoint hotplug/default switches) and
    ``IAudioSessionNotification`` on active ``eRender`` endpoints so newly created
    or recreated sessions (e.g. boot init or Wwise ``WakeupFromSuspend``) are muted
    when ``OnSessionCreated`` arrives, supplemented by periodic sweeps on a separate
    transient enumerator.

    Holding ``(IAudioSessionControl, ISimpleAudioVolume)`` COM references across
    target shutdown keeps tracked WASAPI render sessions muted through ``WM_CLOSE``
    and restores Windows Volume Mixer state *after* process exit.
    """

    _IID_IMM_NOTIFICATION_CLIENT = "{7991EEC9-7E89-4D85-8390-6C703CEC60C0}"
    _IID_IAUDIO_SESSION_NOTIFICATION = "{641DD20B-4D41-49CC-ABA3-174B9477BB08}"
    _SESSION_CREATED_TYPE = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p)
    _DEV_STATE_TYPE = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, wintypes.LPCWSTR, wintypes.DWORD)
    _DEV_EVENT_TYPE = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, wintypes.LPCWSTR)
    _DEV_DEFAULT_TYPE = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, wintypes.UINT, wintypes.UINT, wintypes.LPCWSTR)
    _DEV_PROP_TYPE = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, wintypes.LPCWSTR, _PropertyKey)

    def __init__(
        self,
        root_pid: int | None = None,
        *,
        target_pids: set[int] | None = None,
        snapshot_pid: int | None = None,
        in_memory_snapshot: dict[_MuteKey, bool] | None = None,
        owned_versions: dict[_MuteKey, str] | None = None,
        confirmed_muted_keys: set[_MuteKey] | None = None,
        persist_snapshot_file: bool = True,
        sweep_interval_s: float = 0.5,
    ) -> None:
        self._root_pid: int | None = int(root_pid) if root_pid else None
        self._root_created: int | None = _process_created(self._root_pid) if self._root_pid else None
        self._snapshot_pid: int | None = int(snapshot_pid) if snapshot_pid else self._root_pid
        init_pids: set[int] = set(int(p) for p in (target_pids or ()) if int(p) > 0)
        if self._root_pid:
            init_pids.add(self._root_pid)
        self._target_identities: dict[int, int | None] = {p: _process_created(p) for p in init_pids}
        self._in_memory_snapshot: dict[_MuteKey, bool] = (
            in_memory_snapshot if in_memory_snapshot is not None else {}
        )
        self._owned_versions: dict[_MuteKey, str] = owned_versions if owned_versions is not None else {}
        self._confirmed_muted_keys: set[_MuteKey] = set(confirmed_muted_keys or ())
        self._persist_snapshot_file = bool(persist_snapshot_file)
        self._sweep_interval_s = max(0.05, float(sweep_interval_s))

        self._state_lock = threading.Lock()
        self._snapshot_op_lock = threading.Lock()
        self._cb_lock = threading.Lock()
        self._cb_cond = threading.Condition(self._cb_lock)
        self._stopping = False
        self._inflight_callbacks = 0

        self._cmd_lock = threading.Lock()
        self._cmd_queue: list[tuple[str, Any, threading.Event, dict[str, Any]]] = []
        self._wake_evt = threading.Event()
        self._devices_dirty = threading.Event()
        self._ready_evt = threading.Event()
        self._start_error: BaseException | None = None

        self._stop_requested = False
        self._restore_on_stop = False
        self._restore_opts: tuple[bool, bool] = (False, True)  # (owned_only, clear_snapshot_file)
        self._restore_result: dict[str, Any] | None = None
        self._restore_error: BaseException | None = None
        self._thread_crashed_error: BaseException | None = None

        self._held_sessions: dict[_MuteKey, tuple[int, int, bool]] = {}
        self._thread: threading.Thread | None = None
        self._started = False
        self._finished = False

        # Public telemetry
        self.callback_mutes = 0
        self.sweep_mutes = 0
        self.apply_count = 0
        self.paused_count = 0
        self.endpoint_refreshes = 0
        self.last_error = ""

    @property
    def is_running(self) -> bool:
        return self._thread is not None and self._thread.is_alive()

    @property
    def held_session_count(self) -> int:
        with self._state_lock:
            return len(self._held_sessions)

    def bind_external_snapshot(
        self,
        snapshot: dict[_MuteKey, bool],
        versions: dict[_MuteKey, str] | None = None,
    ) -> None:
        with self._snapshot_op_lock:
            with self._state_lock:
                if snapshot is not self._in_memory_snapshot:
                    for k, v in self._in_memory_snapshot.items():
                        snapshot.setdefault(k, v)
                    self._in_memory_snapshot = snapshot
                if versions is not None and versions is not self._owned_versions:
                    for k, v in self._owned_versions.items():
                        versions.setdefault(k, v)
                    self._owned_versions = versions

    def start(self, timeout_s: float = 5.0) -> None:
        if os.name != "nt":
            raise CaptureError("WasapiMuteWatcher is only supported on Windows")
        if self._thread is not None and self._thread.is_alive():
            return
        if self._finished:
            raise CaptureError("WasapiMuteWatcher cannot be restarted after stop")
        self._ready_evt.clear()
        self._start_error = None
        self._stop_requested = False
        self._stopping = False
        self._restore_on_stop = False
        self._restore_result = None
        self._restore_error = None
        name = f"uecap-wasapi-watch-{self._root_pid or 'boot'}"
        self._thread = threading.Thread(target=self._thread_main, name=name, daemon=True)
        self._started = True
        self._thread.start()
        if not self._ready_evt.wait(timeout=max(0.5, float(timeout_s))):
            self._stop_requested = True
            self._wake_evt.set()
            self._thread.join(timeout=2.0)
            raise CaptureError(f"WasapiMuteWatcher failed to initialize within {timeout_s}s")
        if self._start_error is not None:
            self._thread.join(timeout=2.0)
            if isinstance(self._start_error, CaptureError):
                raise self._start_error
            raise CaptureError(f"WasapiMuteWatcher failed to initialize: {self._start_error}") from self._start_error

    def _run_on_thread(self, op: str, payload: Any = None, *, timeout_s: float = 5.0) -> Any:
        if not self.is_running:
            raise CaptureError(f"WasapiMuteWatcher is not running (op={op})")
        done = threading.Event()
        box: dict[str, Any] = {}
        with self._cmd_lock:
            self._cmd_queue.append((op, payload, done, box))
        self._wake_evt.set()
        if not done.wait(timeout=max(0.5, float(timeout_s))):
            raise CaptureError(f"WasapiMuteWatcher command '{op}' timed out after {timeout_s}s")
        if "error" in box:
            err = box["error"]
            if isinstance(err, CaptureError):
                raise err
            raise CaptureError(f"WasapiMuteWatcher command '{op}' failed: {err}") from err
        return box.get("result")

    def set_target_pids(
        self,
        pids: set[int],
        *,
        root_pid: int | None = None,
        snapshot_pid: int | None = None,
        sweep: bool = False,
        timeout_s: float = 5.0,
    ) -> None:
        clean = {int(p) for p in pids if int(p) > 0}
        if root_pid and int(root_pid) > 0:
            clean.add(int(root_pid))
        with self._state_lock:
            prev_ids = dict(self._target_identities)
            old_root = self._root_pid
        new_ids: dict[int, int | None] = {}
        for p in clean:
            cur_c = _process_created(p)
            if p in prev_ids and prev_ids[p] is not None and cur_c == prev_ids[p]:
                new_ids[p] = prev_ids[p]
            else:
                new_ids[p] = cur_c
        new_root_created: int | None = None
        if root_pid is not None and int(root_pid) > 0:
            rpid = int(root_pid)
            new_root_created = (
                self._root_created
                if (old_root == rpid and self._root_created is not None and _process_created(rpid) == self._root_created)
                else _process_created(rpid)
            )
        with self._state_lock:
            changed = (set(new_ids) != set(self._target_identities))
            self._target_identities = new_ids
            if root_pid is not None and int(root_pid) > 0:
                self._root_pid = int(root_pid)
                self._root_created = new_root_created
            if snapshot_pid is not None and int(snapshot_pid) > 0:
                self._snapshot_pid = int(snapshot_pid)
        if sweep and self.is_running:
            self._run_on_thread("sweep", None, timeout_s=timeout_s)
        elif changed and self.is_running:
            self._wake_evt.set()

    def sync_sweep(self, *, force_refresh_handles: bool = False, timeout_s: float = 5.0) -> dict[str, Any]:
        return self._run_on_thread(
            "sweep",
            {"force_refresh_handles": bool(force_refresh_handles)},
            timeout_s=timeout_s,
        )

    def prepare_for_close(self, timeout_s: float = 5.0) -> dict[str, Any]:
        """Refresh tree + endpoints and lock COM handles for every active target session before WM_CLOSE."""
        return self._run_on_thread("prepare_for_close", None, timeout_s=timeout_s)

    def rebind_snapshot_pid(
        self,
        new_pid: int,
        *,
        root_pid: int | None = None,
        target_pids: set[int] | None = None,
        timeout_s: float = 5.0,
    ) -> None:
        self._run_on_thread(
            "rebind_snapshot_pid",
            {"new_pid": int(new_pid), "root_pid": root_pid, "target_pids": target_pids},
            timeout_s=timeout_s,
        )

    def stop(self, timeout_s: float = 5.0) -> None:
        """Stop watcher without restoring mute (leaves process muted and snapshot persisted)."""
        if not self._started or self._thread is None:
            self._finished = True
            return
        if self._thread.is_alive():
            self._restore_on_stop = False
            self._stop_requested = True
            self._wake_evt.set()
            self._thread.join(timeout=max(0.5, float(timeout_s)))
            if self._thread.is_alive():
                raise CaptureError(f"WasapiMuteWatcher did not stop within {timeout_s}s")
        self._finished = True

    def restore_and_stop(
        self,
        timeout_s: float = 10.0,
        *,
        owned_only: bool = False,
        clear_snapshot_file: bool = True,
    ) -> dict[str, Any]:
        """Unregister callbacks, restore all held/live sessions (works post-exit!), and stop thread."""
        if not self._started or self._thread is None:
            self._finished = True
            if self._restore_result is not None:
                return dict(self._restore_result)
            return {
                "ok": True,
                "restored": 0,
                "preserved_muted": 0,
                "held_restored": 0,
                "live_extra_restored": 0,
                "skipped_untracked": 0,
                "sessions": [],
            }
        if self._thread.is_alive():
            self._restore_opts = (bool(owned_only), bool(clear_snapshot_file))
            self._restore_on_stop = True
            self._stop_requested = True
            self._wake_evt.set()
            self._thread.join(timeout=max(1.0, float(timeout_s)))
            if self._thread.is_alive():
                raise CaptureError(f"WasapiMuteWatcher did not finish restore_and_stop within {timeout_s}s")
        self._finished = True
        if self._restore_error is not None:
            err = self._restore_error
            if isinstance(err, CaptureError):
                raise err
            raise CaptureError(f"WasapiMuteWatcher restore failed: {err}") from err
        if self._restore_result is not None:
            return dict(self._restore_result)
        # Watcher had previously been stopped via stop() without restore; fall back to live restore.
        snap_pid = self._snapshot_pid or self._root_pid
        if self._persist_snapshot_file and snap_pid and not owned_only:
            stats = _restore_saved_mute(snap_pid, explicit=True) or {}
            stats.setdefault("ok", True)
            stats.setdefault("held_restored", 0)
            stats.setdefault("live_extra_restored", int(stats.get("restored", 0)) + int(stats.get("preserved_muted", 0)))
            self._restore_result = stats
            return dict(stats)
        if self._in_memory_snapshot:
            snap_copy = dict(self._in_memory_snapshot)
            with self._state_lock:
                confirmed_copy = set(self._confirmed_muted_keys)
            disk_applied_fb: dict[_MuteKey, bool] = {}
            if self._persist_snapshot_file and snap_pid:
                with _mute_state_lock(snap_pid):
                    _read_mute_snapshot_locked(snap_pid, applied=disk_applied_fb)
            stats = restore_process_audio_mute(snap_copy, root_pid=self._root_pid)
            applied_map: dict[_MuteKey, bool | None] = {
                k: (True if k in confirmed_copy else disk_applied_fb.get(k))
                for k in snap_copy
            }
            consumable, unrestored = _reconcile_live_mute_restore(snap_copy, stats, applied=applied_map)
            if isinstance(stats, dict):
                stats.setdefault("ok", len(unrestored) == 0)
                stats.setdefault("held_restored", 0)
                stats.setdefault("live_extra_restored", int(stats.get("restored", 0)) + int(stats.get("preserved_muted", 0)))
            for k in consumable:
                self._in_memory_snapshot.pop(k, None)
            self._restore_result = stats if isinstance(stats, dict) else {"ok": len(unrestored) == 0}
            if unrestored:
                detail = "; ".join(f"pid={u['pid']}:{u['session_instance_id']}" for u in unrestored)
                raise CaptureError(f"Failed to restore {len(unrestored)} WASAPI mute session(s) after stop: {detail}")
            return dict(self._restore_result)
        if self._thread_crashed_error is not None:
            raise CaptureError(f"WasapiMuteWatcher stopped unexpectedly: {self._thread_crashed_error}") from self._thread_crashed_error
        return {
            "ok": True,
            "restored": 0,
            "preserved_muted": 0,
            "held_restored": 0,
            "live_extra_restored": 0,
            "skipped_untracked": 0,
            "sessions": [],
        }

    # --- Internal MTA thread & COM helpers ---

    @staticmethod
    def _com_get_mute(p_vol: int) -> bool:
        val = wintypes.BOOL(0)
        hr = _ComWasapiBackend._vtbl_fn(p_vol, 6, ctypes.c_long, ctypes.POINTER(wintypes.BOOL))(
            p_vol, ctypes.byref(val)
        )
        if hr < 0:
            raise CaptureError(f"ISimpleAudioVolume::GetMute failed: 0x{hr & 0xFFFFFFFF:08X}")
        return bool(val.value)

    @staticmethod
    def _com_set_mute(p_vol: int, mute: bool) -> None:
        hr = _ComWasapiBackend._vtbl_fn(p_vol, 5, ctypes.c_long, wintypes.BOOL, ctypes.c_void_p)(
            p_vol, wintypes.BOOL(1 if mute else 0), None
        )
        if hr < 0:
            raise CaptureError(f"ISimpleAudioVolume::SetMute failed: 0x{hr & 0xFFFFFFFF:08X}")

    @staticmethod
    def _pid_identity_alive(pid: int, expected_created: int | None) -> tuple[bool, int | None]:
        if pid <= 0 or not _is_pid_alive(pid):
            return False, None
        cur = _process_created(pid)
        if expected_created is not None and cur is not None and cur != expected_created:
            return False, None
        return True, (cur if cur is not None else expected_created)

    def _refresh_tree_pids(self) -> set[int]:
        with self._state_lock:
            root_pid = self._root_pid
            root_created = self._root_created
            prev_ids = dict(self._target_identities)
        live_ids: dict[int, int | None] = {}
        roots_to_walk: list[int] = []

        if root_pid:
            r_alive, r_created = self._pid_identity_alive(root_pid, root_created)
            if r_alive:
                live_ids[root_pid] = r_created
                roots_to_walk.append(root_pid)
                if root_created is None and r_created is not None:
                    with self._state_lock:
                        if self._root_pid == root_pid and self._root_created is None:
                            self._root_created = r_created

        for pid, expected_c in prev_ids.items():
            if pid in live_ids:
                continue
            alive, cur_c = self._pid_identity_alive(pid, expected_c)
            if alive:
                live_ids[pid] = cur_c
                roots_to_walk.append(pid)

        for seed in roots_to_walk:
            try:
                tree = _process_tree(seed)
            except Exception:
                continue
            for member in tree:
                if member in live_ids:
                    continue
                if member in prev_ids:
                    alive, cur_c = self._pid_identity_alive(member, prev_ids[member])
                    if alive:
                        live_ids[member] = cur_c
                elif _is_pid_alive(member):
                    live_ids[member] = _process_created(member)

        with self._state_lock:
            self._target_identities = live_ids
        return set(live_ids)

    def _matches_pid(self, spid: int) -> bool:
        if spid <= 0:
            return False
        with self._state_lock:
            in_cache = spid in self._target_identities
            expected_c = self._target_identities.get(spid)
        if in_cache:
            alive, cur_c = self._pid_identity_alive(spid, expected_c)
            if alive:
                if expected_c is None and cur_c is not None:
                    with self._state_lock:
                        if spid in self._target_identities:
                            self._target_identities[spid] = cur_c
                return True
            with self._state_lock:
                self._target_identities.pop(spid, None)
            return False
        return spid in self._refresh_tree_pids()

    def _mute_and_hold_session(
        self,
        dev_id: str,
        inst_id: str,
        spid: int,
        p_ctl: int,
        p_vol: int,
        *,
        from_callback: bool,
    ) -> bool:
        key: _MuteKey = (dev_id, inst_id, spid)
        with self._snapshot_op_lock:
            with self._state_lock:
                snap_pid = self._snapshot_pid
                existing_held = self._held_sessions.get(key)
                mem_baseline = self._in_memory_snapshot.get(key)
            lock_cm = _mute_state_lock(snap_pid) if (self._persist_snapshot_file and snap_pid) else nullcontext()
            with lock_cm:
                if self._persist_snapshot_file and snap_pid and _live_pauses_locked(snap_pid):
                    with self._state_lock:
                        self.paused_count += 1
                    return False

                # Read persisted baseline BEFORE changing OS mute state for atomicity.
                versions: dict[_MuteKey, str] = {}
                saved_applied: dict[_MuteKey, bool] = {}
                saved: dict[_MuteKey, bool] = (
                    _read_mute_snapshot_locked(snap_pid, versions, saved_applied)
                    if (self._persist_snapshot_file and snap_pid)
                    else {}
                )
                active_vol = existing_held[1] if existing_held is not None else p_vol
                orig = self._com_get_mute(active_vol)
                if key in saved:
                    baseline_orig = bool(saved[key])
                elif mem_baseline is not None:
                    baseline_orig = bool(mem_baseline)
                else:
                    baseline_orig = orig

                already_persisted = (
                    (not self._persist_snapshot_file)
                    or (not snap_pid)
                    or (key in saved and saved_applied.get(key) is True)
                )
                if existing_held is not None and orig and already_persisted and (not from_callback):
                    with self._state_lock:
                        self.last_error = ""
                    return False

                published_ver: str | None = None
                if self._persist_snapshot_file and snap_pid and key not in saved:
                    saved[key] = baseline_orig
                    published_ver = uuid.uuid4().hex
                    versions[key] = published_ver
                    saved_applied[key] = True
                    # Publish baseline to disk BEFORE SetMute(True) so snapshot I/O errors
                    # never leave an untracked temporary mute in Windows Volume Mixer.
                    _replace_mute_snapshot_locked(snap_pid, saved, versions, saved_applied)

                try:
                    self._com_set_mute(active_vol, True)
                except Exception:
                    if published_ver is not None and self._persist_snapshot_file and snap_pid:
                        try:
                            _forget_restored_mute_locked(snap_pid, {key: baseline_orig}, {key: published_ver})
                        except Exception:
                            pass
                    raise

                if self._persist_snapshot_file and snap_pid and key in saved and saved_applied.get(key) is not True:
                    saved_applied[key] = True
                    _replace_mute_snapshot_locked(snap_pid, saved, versions, saved_applied)

                with self._state_lock:
                    self._in_memory_snapshot[key] = baseline_orig
                    self._confirmed_muted_keys.add(key)
                    if published_ver is not None:
                        self._owned_versions[key] = published_ver
                    elif key in versions and key not in self._owned_versions:
                        self._owned_versions[key] = versions[key]

            if existing_held is None:
                _ComWasapiBackend._addref(p_ctl)
                _ComWasapiBackend._addref(p_vol)
            with self._state_lock:
                if existing_held is None:
                    self._held_sessions[key] = (p_ctl, p_vol, baseline_orig)
                else:
                    self._held_sessions[key] = (existing_held[0], existing_held[1], baseline_orig)
                if from_callback:
                    self.callback_mutes += 1
                else:
                    self.sweep_mutes += 1
                self.apply_count += 1
                self.last_error = ""
            return True

    def _rebind_snapshot_pid_on_thread(
        self,
        new_pid: int,
        root_pid: int | None,
        target_pids: set[int] | None,
    ) -> None:
        with self._snapshot_op_lock:
            with self._state_lock:
                old_pid = self._snapshot_pid
                snap_copy = dict(self._in_memory_snapshot)
                old_versions = dict(self._owned_versions)
            if self._persist_snapshot_file and old_pid and new_pid and new_pid != old_pid and snap_copy:
                new_versions: dict[_MuteKey, str] = {}
                with _mute_state_lock(new_pid):
                    _publish_mute_locked(new_pid, snap_copy, new_versions)
                with _mute_state_lock(old_pid):
                    _forget_restored_mute_locked(old_pid, snap_copy, old_versions)
                with self._state_lock:
                    for k, v in snap_copy.items():
                        self._in_memory_snapshot[k] = v
                    self._owned_versions.clear()
                    self._owned_versions.update(new_versions)
            rebound_root = int(root_pid) if (root_pid and int(root_pid) > 0) else None
            rebound_root_c = _process_created(rebound_root) if rebound_root else None
            rebound_ids: dict[int, int | None] | None = None
            if target_pids is not None:
                clean = {int(p) for p in target_pids if int(p) > 0}
                if rebound_root:
                    clean.add(rebound_root)
                rebound_ids = {p: _process_created(p) for p in clean}
            with self._state_lock:
                if new_pid > 0:
                    self._snapshot_pid = new_pid
                if rebound_root:
                    self._root_pid = rebound_root
                    self._root_created = rebound_root_c
                if rebound_ids is not None:
                    self._target_identities = rebound_ids

    def _thread_main(self) -> None:
        ole32 = ctypes.WinDLL("ole32", use_last_error=True)
        ole32.CoInitializeEx.argtypes = [ctypes.c_void_p, wintypes.DWORD]
        ole32.CoInitializeEx.restype = ctypes.c_long
        ole32.CoUninitialize.argtypes = []
        ole32.CoUninitialize.restype = None
        ole32.CoCreateInstance.argtypes = [
            ctypes.POINTER(_Guid), ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
        ]
        ole32.CoCreateInstance.restype = ctypes.c_long
        ole32.CoTaskMemFree.argtypes = [ctypes.c_void_p]
        ole32.CoTaskMemFree.restype = None

        hr_init = ole32.CoInitializeEx(None, 0)  # COINIT_MULTITHREADED
        need_uninit = hr_init in (0, 1)
        if hr_init not in (0, 1, -2147417850):
            self._start_error = CaptureError(f"CoInitializeEx failed: 0x{hr_init & 0xFFFFFFFF:08X}")
            self._ready_evt.set()
            return

        clsid_enum = _Guid.from_uuid_str(_ComWasapiBackend._CLSID_MMDEVICE_ENUMERATOR)
        iid_enum = _Guid.from_uuid_str(_ComWasapiBackend._IID_IMMDEVICE_ENUMERATOR)
        iid_mgr2 = _Guid.from_uuid_str(_ComWasapiBackend._IID_IAUDIO_SESSION_MANAGER2)
        iid_ctl2 = _Guid.from_uuid_str(_ComWasapiBackend._IID_IAUDIO_SESSION_CONTROL2)
        iid_vol = _Guid.from_uuid_str(_ComWasapiBackend._IID_ISIMPLE_AUDIO_VOLUME)

        p_enum = ctypes.c_void_p()
        endpoint_sink: _ComCallbackSink | None = None
        endpoint_registered = False
        # dev_id -> (p_mgr_ptr, session_sink)
        endpoint_regs: dict[str, tuple[int, _ComCallbackSink]] = {}
        retired_sinks: list[_ComCallbackSink] = []

        def _make_session_sink(dev_id: str) -> _ComCallbackSink:
            def _on_session_created(_this: int, p_new_session: int) -> int:
                with self._cb_lock:
                    if self._stopping:
                        return 0
                    self._inflight_callbacks += 1
                p_ctl2 = ctypes.c_void_p()
                p_vol = ctypes.c_void_p()
                try:
                    if not p_new_session:
                        return 0
                    hr_qi = _ComWasapiBackend._vtbl_fn(
                        p_new_session, 0, ctypes.c_long, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
                    )(p_new_session, ctypes.byref(iid_ctl2), ctypes.byref(p_ctl2))
                    if hr_qi < 0 or not p_ctl2.value:
                        return 0
                    spid = wintypes.DWORD(0)
                    hr_pid = _ComWasapiBackend._vtbl_fn(
                        p_ctl2.value, 14, ctypes.c_long, ctypes.POINTER(wintypes.DWORD)
                    )(p_ctl2.value, ctypes.byref(spid))
                    if hr_pid < 0:
                        return 0
                    spid_val = int(spid.value)
                    if not self._matches_pid(spid_val):
                        return 0
                    inst_ptr = ctypes.c_void_p()
                    _ComWasapiBackend._vtbl_fn(
                        p_ctl2.value, 13, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p)
                    )(p_ctl2.value, ctypes.byref(inst_ptr))
                    inst_id = _ComWasapiBackend._read_cotask_wstr(inst_ptr.value or 0, ole32) or f"cb:{spid_val}"
                    hr_vol = _ComWasapiBackend._vtbl_fn(
                        p_new_session, 0, ctypes.c_long, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
                    )(p_new_session, ctypes.byref(iid_vol), ctypes.byref(p_vol))
                    if hr_vol < 0 or not p_vol.value:
                        return 0
                    self._mute_and_hold_session(
                        dev_id, inst_id, spid_val, p_new_session, p_vol.value, from_callback=True
                    )
                except Exception as exc:
                    with self._state_lock:
                        self.last_error = str(exc)
                finally:
                    _ComWasapiBackend._release(p_vol.value)
                    _ComWasapiBackend._release(p_ctl2.value)
                    with self._cb_lock:
                        self._inflight_callbacks -= 1
                        if self._inflight_callbacks == 0:
                            self._cb_cond.notify_all()
                return 0

            return _ComCallbackSink(self._IID_IAUDIO_SESSION_NOTIFICATION, [self._SESSION_CREATED_TYPE(_on_session_created)])

        def _make_endpoint_sink() -> _ComCallbackSink:
            def _mark_dirty(*_args: Any) -> int:
                self._devices_dirty.set()
                self._wake_evt.set()
                return 0

            def _noop_prop(_this: int, _dev_id: Any, _pkey: Any) -> int:
                return 0

            return _ComCallbackSink(
                self._IID_IMM_NOTIFICATION_CLIENT,
                [
                    self._DEV_STATE_TYPE(_mark_dirty),
                    self._DEV_EVENT_TYPE(_mark_dirty),
                    self._DEV_EVENT_TYPE(_mark_dirty),
                    self._DEV_DEFAULT_TYPE(_mark_dirty),
                    self._DEV_PROP_TYPE(_noop_prop),
                ],
            )

        def _enum_active_render_devices() -> list[tuple[str, int]]:
            """Returns list of (dev_id, p_dev_ptr) owned by caller."""
            out: list[tuple[str, int]] = []
            p_coll = ctypes.c_void_p()
            try:
                hr_e = _ComWasapiBackend._vtbl_fn(
                    p_enum.value, 3, ctypes.c_long, wintypes.UINT, wintypes.DWORD, ctypes.POINTER(ctypes.c_void_p)
                )(p_enum.value, _ComWasapiBackend._E_RENDER, _ComWasapiBackend._DEVICE_STATE_ACTIVE, ctypes.byref(p_coll))
                if hr_e < 0 or not p_coll.value:
                    raise CaptureError(f"EnumAudioEndpoints(eRender) failed: 0x{hr_e & 0xFFFFFFFF:08X}")
                dev_count = wintypes.UINT(0)
                hr_c = _ComWasapiBackend._vtbl_fn(p_coll.value, 3, ctypes.c_long, ctypes.POINTER(wintypes.UINT))(
                    p_coll.value, ctypes.byref(dev_count)
                )
                if hr_c < 0:
                    raise CaptureError(f"IMMDeviceCollection::GetCount failed: 0x{hr_c & 0xFFFFFFFF:08X}")
                get_item = _ComWasapiBackend._vtbl_fn(
                    p_coll.value, 4, ctypes.c_long, wintypes.UINT, ctypes.POINTER(ctypes.c_void_p)
                )
                for di in range(int(dev_count.value)):
                    p_dev = ctypes.c_void_p()
                    hr_d = get_item(p_coll.value, di, ctypes.byref(p_dev))
                    if hr_d < 0 or not p_dev.value:
                        continue
                    dev_id_ptr = ctypes.c_void_p()
                    _ComWasapiBackend._vtbl_fn(p_dev.value, 5, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p))(
                        p_dev.value, ctypes.byref(dev_id_ptr)
                    )
                    dev_id = _ComWasapiBackend._read_cotask_wstr(dev_id_ptr.value or 0, ole32) or f"render:{di}"
                    out.append((dev_id, p_dev.value))
            finally:
                _ComWasapiBackend._release(p_coll.value)
            return out

        def _refresh_endpoints(*, initial: bool = False) -> None:
            self._devices_dirty.clear()
            devices = _enum_active_render_devices()
            active_ids = {dev_id for dev_id, _ in devices}
            try:
                # Unregister endpoints that are no longer active.
                for stale_id in [k for k in endpoint_regs if k not in active_ids]:
                    p_mgr_old, sink_old = endpoint_regs.pop(stale_id)
                    try:
                        _ComWasapiBackend._vtbl_fn(p_mgr_old, 7, ctypes.c_long, ctypes.c_void_p)(
                            p_mgr_old, sink_old.ptr
                        )
                    except Exception:
                        pass
                    _ComWasapiBackend._release(p_mgr_old)
                    retired_sinks.append(sink_old)

                reg_errors: list[str] = []
                for dev_id, p_dev_ptr in devices:
                    if dev_id in endpoint_regs:
                        continue
                    p_mgr = ctypes.c_void_p()
                    p_ses_enum = ctypes.c_void_p()
                    try:
                        hr_act = _ComWasapiBackend._vtbl_fn(
                            p_dev_ptr, 3, ctypes.c_long,
                            ctypes.POINTER(_Guid), wintypes.DWORD, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)
                        )(p_dev_ptr, ctypes.byref(iid_mgr2), _ComWasapiBackend._CLSCTX_ALL, None, ctypes.byref(p_mgr))
                        if hr_act < 0 or not p_mgr.value:
                            reg_errors.append(f"{dev_id}: Activate=0x{hr_act & 0xFFFFFFFF:08X}")
                            continue
                        sink = _make_session_sink(dev_id)
                        hr_reg = _ComWasapiBackend._vtbl_fn(p_mgr.value, 6, ctypes.c_long, ctypes.c_void_p)(
                            p_mgr.value, sink.ptr
                        )
                        if hr_reg < 0:
                            reg_errors.append(f"{dev_id}: RegisterSessionNotification=0x{hr_reg & 0xFFFFFFFF:08X}")
                            _ComWasapiBackend._release(p_mgr.value)
                            continue
                        # MSDN (RegisterSessionNotification / IAudioSessionEnumerator): call
                        # GetSessionEnumerator() + GetCount() once to activate notifications, and
                        # NEVER invoke GetSessionEnumerator() a second time on this notification
                        # manager (re-calling it detaches Win11 post-exit PolicyStore write-back).
                        hr_se = _ComWasapiBackend._vtbl_fn(
                            p_mgr.value, 5, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p)
                        )(p_mgr.value, ctypes.byref(p_ses_enum))
                        if hr_se < 0 or not p_ses_enum.value:
                            try:
                                _ComWasapiBackend._vtbl_fn(p_mgr.value, 7, ctypes.c_long, ctypes.c_void_p)(
                                    p_mgr.value, sink.ptr
                                )
                            except Exception:
                                pass
                            reg_errors.append(f"{dev_id}: GetSessionEnumerator=0x{hr_se & 0xFFFFFFFF:08X}")
                            _ComWasapiBackend._release(p_mgr.value)
                            continue
                        init_cnt = ctypes.c_int(0)
                        hr_ic = _ComWasapiBackend._vtbl_fn(
                            p_ses_enum.value, 3, ctypes.c_long, ctypes.POINTER(ctypes.c_int)
                        )(p_ses_enum.value, ctypes.byref(init_cnt))
                        _ComWasapiBackend._release(p_ses_enum.value)
                        p_ses_enum.value = None
                        if hr_ic < 0:
                            try:
                                _ComWasapiBackend._vtbl_fn(p_mgr.value, 7, ctypes.c_long, ctypes.c_void_p)(
                                    p_mgr.value, sink.ptr
                                )
                            except Exception:
                                pass
                            reg_errors.append(f"{dev_id}: GetCount=0x{hr_ic & 0xFFFFFFFF:08X}")
                            _ComWasapiBackend._release(p_mgr.value)
                            continue
                        endpoint_regs[dev_id] = (p_mgr.value, sink)
                    finally:
                        _ComWasapiBackend._release(p_ses_enum.value)
                self.endpoint_refreshes += 1
                if initial and devices and not endpoint_regs and reg_errors:
                    raise CaptureError(f"Failed to register WASAPI session notifications: {'; '.join(reg_errors)}")
            finally:
                for _, p_dev_ptr in devices:
                    _ComWasapiBackend._release(p_dev_ptr)

        def _sweep_all() -> dict[str, Any]:
            sweep_errors: list[str] = []
            if self._devices_dirty.is_set():
                try:
                    _refresh_endpoints(initial=False)
                except Exception as exc:
                    sweep_errors.append(f"endpoint_refresh: {exc}")
                    with self._state_lock:
                        self.last_error = str(exc)

            with self._state_lock:
                snap_pid = self._snapshot_pid
            if self._persist_snapshot_file and snap_pid and _pause_file(snap_pid).exists():
                try:
                    _prune_audio_pauses(snap_pid)
                except Exception:
                    pass

            target_pids = self._refresh_tree_pids()
            matched = 0
            muted_now = 0
            unattributed_sessions = 0
            if not target_pids:
                return {
                    "ok": len(sweep_errors) == 0,
                    "held_sessions": self.held_session_count,
                    "live_matched": 0,
                    "muted_now": 0,
                    **({"errors": sweep_errors} if sweep_errors else {}),
                }

            # IMPORTANT (Win11 AudioSes.dll quirk): NEVER call GetSessionEnumerator() a second time
            # on the same IAudioSessionManager2 that owns RegisterSessionNotification; doing so
            # detaches post-exit PolicyStore persistence on previously handed-out session controls.
            # Always enumerate via a dedicated transient MMDeviceEnumerator / IAudioSessionManager2.
            p_sweep_enum = ctypes.c_void_p()
            p_sweep_coll = ctypes.c_void_p()
            try:
                hr_se_ci = ole32.CoCreateInstance(
                    ctypes.byref(clsid_enum), None, _ComWasapiBackend._CLSCTX_ALL,
                    ctypes.byref(iid_enum), ctypes.byref(p_sweep_enum),
                )
                if hr_se_ci < 0 or not p_sweep_enum.value:
                    raise CaptureError(f"CoCreateInstance(MMDeviceEnumerator/sweep) failed: 0x{hr_se_ci & 0xFFFFFFFF:08X}")
                hr_ec = _ComWasapiBackend._vtbl_fn(
                    p_sweep_enum.value, 3, ctypes.c_long, wintypes.UINT, wintypes.DWORD, ctypes.POINTER(ctypes.c_void_p)
                )(p_sweep_enum.value, _ComWasapiBackend._E_RENDER, _ComWasapiBackend._DEVICE_STATE_ACTIVE, ctypes.byref(p_sweep_coll))
                if hr_ec < 0 or not p_sweep_coll.value:
                    raise CaptureError(f"EnumAudioEndpoints(eRender/sweep) failed: 0x{hr_ec & 0xFFFFFFFF:08X}")
                dev_count = wintypes.UINT(0)
                hr_dc = _ComWasapiBackend._vtbl_fn(p_sweep_coll.value, 3, ctypes.c_long, ctypes.POINTER(wintypes.UINT))(
                    p_sweep_coll.value, ctypes.byref(dev_count)
                )
                if hr_dc < 0:
                    raise CaptureError(f"IMMDeviceCollection::GetCount(sweep) failed: 0x{hr_dc & 0xFFFFFFFF:08X}")
                get_dev = _ComWasapiBackend._vtbl_fn(
                    p_sweep_coll.value, 4, ctypes.c_long, wintypes.UINT, ctypes.POINTER(ctypes.c_void_p)
                )

                for di in range(int(dev_count.value)):
                    p_dev = ctypes.c_void_p()
                    hr_gd = get_dev(p_sweep_coll.value, di, ctypes.byref(p_dev))
                    if hr_gd < 0 or not p_dev.value:
                        sweep_errors.append(f"device[{di}]: Item=0x{hr_gd & 0xFFFFFFFF:08X}")
                        continue
                    p_mgr_sweep = ctypes.c_void_p()
                    p_ses_enum = ctypes.c_void_p()
                    try:
                        dev_id_ptr = ctypes.c_void_p()
                        _ComWasapiBackend._vtbl_fn(p_dev.value, 5, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p))(
                            p_dev.value, ctypes.byref(dev_id_ptr)
                        )
                        dev_id = _ComWasapiBackend._read_cotask_wstr(dev_id_ptr.value or 0, ole32) or f"render:{di}"
                        hr_act = _ComWasapiBackend._vtbl_fn(
                            p_dev.value, 3, ctypes.c_long,
                            ctypes.POINTER(_Guid), wintypes.DWORD, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)
                        )(p_dev.value, ctypes.byref(iid_mgr2), _ComWasapiBackend._CLSCTX_ALL, None, ctypes.byref(p_mgr_sweep))
                        if hr_act < 0 or not p_mgr_sweep.value:
                            sweep_errors.append(f"{dev_id}: Activate=0x{hr_act & 0xFFFFFFFF:08X}")
                            continue
                        hr_se = _ComWasapiBackend._vtbl_fn(
                            p_mgr_sweep.value, 5, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p)
                        )(p_mgr_sweep.value, ctypes.byref(p_ses_enum))
                        if hr_se < 0 or not p_ses_enum.value:
                            sweep_errors.append(f"{dev_id}: GetSessionEnumerator=0x{hr_se & 0xFFFFFFFF:08X}")
                            continue
                        ses_count = ctypes.c_int(0)
                        hr_sc = _ComWasapiBackend._vtbl_fn(p_ses_enum.value, 3, ctypes.c_long, ctypes.POINTER(ctypes.c_int))(
                            p_ses_enum.value, ctypes.byref(ses_count)
                        )
                        if hr_sc < 0:
                            sweep_errors.append(f"{dev_id}: GetCount=0x{hr_sc & 0xFFFFFFFF:08X}")
                            continue
                        get_ses = _ComWasapiBackend._vtbl_fn(
                            p_ses_enum.value, 4, ctypes.c_long, ctypes.c_int, ctypes.POINTER(ctypes.c_void_p)
                        )
                        for si in range(int(ses_count.value)):
                            p_ctl = ctypes.c_void_p()
                            hr_gs = get_ses(p_ses_enum.value, si, ctypes.byref(p_ctl))
                            if hr_gs < 0 or not p_ctl.value:
                                unattributed_sessions += 1
                                sweep_errors.append(f"{dev_id}: session[{si}] GetSession=0x{hr_gs & 0xFFFFFFFF:08X}")
                                if (hr_gs & 0xFFFFFFFF) == 0x88890004:
                                    self._devices_dirty.set()
                                continue
                            p_ctl2 = ctypes.c_void_p()
                            p_vol = ctypes.c_void_p()
                            try:
                                hr_qi = _ComWasapiBackend._vtbl_fn(
                                    p_ctl.value, 0, ctypes.c_long, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
                                )(p_ctl.value, ctypes.byref(iid_ctl2), ctypes.byref(p_ctl2))
                                if hr_qi < 0 or not p_ctl2.value:
                                    unattributed_sessions += 1
                                    sweep_errors.append(
                                        f"{dev_id}: session[{si}] QI(IAudioSessionControl2)=0x{hr_qi & 0xFFFFFFFF:08X}"
                                    )
                                    if (hr_qi & 0xFFFFFFFF) == 0x88890004:
                                        self._devices_dirty.set()
                                    continue
                                spid = wintypes.DWORD(0)
                                hr_pid = _ComWasapiBackend._vtbl_fn(
                                    p_ctl2.value, 14, ctypes.c_long, ctypes.POINTER(wintypes.DWORD)
                                )(p_ctl2.value, ctypes.byref(spid))
                                if hr_pid < 0:
                                    unattributed_sessions += 1
                                    sweep_errors.append(
                                        f"{dev_id}: session[{si}] GetProcessId=0x{hr_pid & 0xFFFFFFFF:08X}"
                                    )
                                    if (hr_pid & 0xFFFFFFFF) == 0x88890004:
                                        self._devices_dirty.set()
                                    continue
                                spid_val = int(spid.value)
                                if spid_val not in target_pids:
                                    continue
                                matched += 1
                                inst_ptr = ctypes.c_void_p()
                                _ComWasapiBackend._vtbl_fn(
                                    p_ctl2.value, 13, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p)
                                )(p_ctl2.value, ctypes.byref(inst_ptr))
                                inst_id = _ComWasapiBackend._read_cotask_wstr(inst_ptr.value or 0, ole32) or f"session:{si}"
                                hr_vol = _ComWasapiBackend._vtbl_fn(
                                    p_ctl.value, 0, ctypes.c_long, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
                                )(p_ctl.value, ctypes.byref(iid_vol), ctypes.byref(p_vol))
                                if hr_vol < 0 or not p_vol.value:
                                    sweep_errors.append(f"pid={spid_val}: QI(ISimpleAudioVolume)=0x{hr_vol & 0xFFFFFFFF:08X}")
                                    continue
                                if self._mute_and_hold_session(
                                    dev_id, inst_id, spid_val, p_ctl.value, p_vol.value, from_callback=False
                                ):
                                    muted_now += 1
                            except Exception as exc:
                                sweep_errors.append(f"session[{si}]: {exc}")
                                with self._state_lock:
                                    self.last_error = str(exc)
                            finally:
                                _ComWasapiBackend._release(p_vol.value)
                                _ComWasapiBackend._release(p_ctl2.value)
                                _ComWasapiBackend._release(p_ctl.value)
                    finally:
                        _ComWasapiBackend._release(p_ses_enum.value)
                        _ComWasapiBackend._release(p_mgr_sweep.value)
                        _ComWasapiBackend._release(p_dev.value)
            except Exception as exc:
                sweep_errors.append(str(exc))
                with self._state_lock:
                    self.last_error = str(exc)
            finally:
                _ComWasapiBackend._release(p_sweep_coll.value)
                _ComWasapiBackend._release(p_sweep_enum.value)
            return {
                "ok": len(sweep_errors) == 0,
                "held_sessions": self.held_session_count,
                "live_matched": matched,
                "muted_now": muted_now,
                **({"unattributed_sessions": unattributed_sessions} if unattributed_sessions else {}),
                **({"errors": sweep_errors} if sweep_errors else {}),
            }

        def _restore_all_on_thread(owned_only: bool, clear_snapshot_file: bool) -> None:
            stats: dict[str, Any] = {
                "ok": True,
                "restored": 0,
                "preserved_muted": 0,
                "held_restored": 0,
                "live_extra_restored": 0,
                "skipped_untracked": 0,
                "unverified_orig_muted": 0,
                "unrestored_sessions": [],
                "sessions": [],
            }
            with self._snapshot_op_lock:
                with self._state_lock:
                    snap_pid = self._snapshot_pid
                    root_pid = self._root_pid
                    held_items = list(self._held_sessions.items())
                    in_mem_copy = dict(self._in_memory_snapshot)
                    owned_vers_copy = dict(self._owned_versions)
                    confirmed_copy = set(self._confirmed_muted_keys)
                    cur_targets = set(self._target_identities)

                lock_cm = _mute_state_lock(snap_pid) if (self._persist_snapshot_file and snap_pid) else nullcontext()
                errors: dict[_MuteKey, str] = {}
                restored_keys: dict[_MuteKey, bool] = {}

                try:
                    with lock_cm:
                        disk_versions: dict[_MuteKey, str] = {}
                        disk_applied: dict[_MuteKey, bool] = {}
                        disk_saved: dict[_MuteKey, bool] = (
                            _read_mute_snapshot_locked(snap_pid, disk_versions, disk_applied)
                            if (self._persist_snapshot_file and snap_pid)
                            else {}
                        )
                        authoritative: dict[_MuteKey, bool] = dict(in_mem_copy)
                        authoritative_applied: dict[_MuteKey, bool | None] = {
                            k: (True if k in confirmed_copy else None) for k in in_mem_copy
                        }
                        for k, v in disk_saved.items():
                            authoritative[k] = bool(v)
                            if k in confirmed_copy:
                                authoritative_applied[k] = True
                            elif k in disk_applied:
                                authoritative_applied[k] = bool(disk_applied[k])
                            else:
                                authoritative_applied[k] = None

                        if owned_only:
                            if self._persist_snapshot_file and snap_pid:
                                eligible = _owned_mute_locked(snap_pid, in_mem_copy, owned_vers_copy)
                            else:
                                eligible = dict(in_mem_copy)
                        else:
                            eligible = dict(authoritative)
                            for k, (_pc, _pv, h_orig) in held_items:
                                eligible.setdefault(k, bool(h_orig))

                        # 1. Restore via held COM handles (works even after child process exits!).
                        for key, (_p_ctl, p_vol, held_orig) in held_items:
                            if owned_only and key not in eligible:
                                continue
                            want_muted = bool(authoritative.get(key, held_orig))
                            last_err_str = ""
                            for attempt in range(3):
                                try:
                                    self._com_set_mute(p_vol, want_muted)
                                    last_err_str = ""
                                    break
                                except CaptureError as exc:
                                    last_err_str = str(exc)
                                    if attempt < 2:
                                        time.sleep(0.1)
                            if last_err_str:
                                errors[key] = last_err_str
                                continue
                            restored_keys[key] = want_muted
                            stats["held_restored"] += 1
                            if want_muted:
                                stats["preserved_muted"] += 1
                            else:
                                stats["restored"] += 1
                            stats["sessions"].append({
                                "device_id": key[0],
                                "session_instance_id": key[1],
                                "pid": key[2],
                                "restored_muted": want_muted,
                                "via": "held_com",
                            })

                        # 2. For any remaining eligible keys whose process is still alive, restore live sessions too.
                        remaining_keys = {
                            k: bool(v) for k, v in eligible.items()
                            if k not in restored_keys and k not in errors
                        }
                        if remaining_keys:
                            live_check_pids = {k[2] for k in remaining_keys} | cur_targets
                            if root_pid:
                                try:
                                    live_check_pids.update(_process_tree(root_pid))
                                except Exception:
                                    pass
                            alive_pids = {p for p in live_check_pids if p > 0 and _is_pid_alive(p)}
                            if alive_pids:
                                devices = _enum_active_render_devices()
                                try:
                                    for dev_id, p_dev_ptr in devices:
                                        p_mgr = ctypes.c_void_p()
                                        p_ses_enum = ctypes.c_void_p()
                                        try:
                                            hr_a = _ComWasapiBackend._vtbl_fn(
                                                p_dev_ptr, 3, ctypes.c_long,
                                                ctypes.POINTER(_Guid), wintypes.DWORD, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)
                                            )(p_dev_ptr, ctypes.byref(iid_mgr2), _ComWasapiBackend._CLSCTX_ALL, None, ctypes.byref(p_mgr))
                                            if hr_a < 0 or not p_mgr.value:
                                                continue
                                            hr_se = _ComWasapiBackend._vtbl_fn(
                                                p_mgr.value, 5, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p)
                                            )(p_mgr.value, ctypes.byref(p_ses_enum))
                                            if hr_se < 0 or not p_ses_enum.value:
                                                continue
                                            ses_count = ctypes.c_int(0)
                                            hr_sc = _ComWasapiBackend._vtbl_fn(
                                                p_ses_enum.value, 3, ctypes.c_long, ctypes.POINTER(ctypes.c_int)
                                            )(p_ses_enum.value, ctypes.byref(ses_count))
                                            if hr_sc < 0:
                                                continue
                                            get_ses = _ComWasapiBackend._vtbl_fn(
                                                p_ses_enum.value, 4, ctypes.c_long, ctypes.c_int, ctypes.POINTER(ctypes.c_void_p)
                                            )
                                            for si in range(int(ses_count.value)):
                                                p_ctl = ctypes.c_void_p()
                                                if get_ses(p_ses_enum.value, si, ctypes.byref(p_ctl)) < 0 or not p_ctl.value:
                                                    continue
                                                p_ctl2 = ctypes.c_void_p()
                                                p_vol = ctypes.c_void_p()
                                                try:
                                                    if _ComWasapiBackend._vtbl_fn(
                                                        p_ctl.value, 0, ctypes.c_long, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
                                                    )(p_ctl.value, ctypes.byref(iid_ctl2), ctypes.byref(p_ctl2)) < 0 or not p_ctl2.value:
                                                        continue
                                                    spid = wintypes.DWORD(0)
                                                    if _ComWasapiBackend._vtbl_fn(
                                                        p_ctl2.value, 14, ctypes.c_long, ctypes.POINTER(wintypes.DWORD)
                                                    )(p_ctl2.value, ctypes.byref(spid)) < 0:
                                                        continue
                                                    spid_val = int(spid.value)
                                                    if spid_val not in alive_pids:
                                                        continue
                                                    inst_ptr = ctypes.c_void_p()
                                                    _ComWasapiBackend._vtbl_fn(
                                                        p_ctl2.value, 13, ctypes.c_long, ctypes.POINTER(ctypes.c_void_p)
                                                    )(p_ctl2.value, ctypes.byref(inst_ptr))
                                                    inst_id = _ComWasapiBackend._read_cotask_wstr(inst_ptr.value or 0, ole32) or f"session:{si}"
                                                    key = (dev_id, inst_id, spid_val)
                                                    if key not in remaining_keys:
                                                        stats["skipped_untracked"] += 1
                                                        continue
                                                    if _ComWasapiBackend._vtbl_fn(
                                                        p_ctl.value, 0, ctypes.c_long, ctypes.POINTER(_Guid), ctypes.POINTER(ctypes.c_void_p)
                                                    )(p_ctl.value, ctypes.byref(iid_vol), ctypes.byref(p_vol)) < 0 or not p_vol.value:
                                                        errors[key] = "QueryInterface(ISimpleAudioVolume) failed during live restore"
                                                        continue
                                                    want_muted = remaining_keys[key]
                                                    try:
                                                        self._com_set_mute(p_vol.value, want_muted)
                                                    except CaptureError as exc:
                                                        errors[key] = str(exc)
                                                        continue
                                                    restored_keys[key] = want_muted
                                                    stats["live_extra_restored"] += 1
                                                    if want_muted:
                                                        stats["preserved_muted"] += 1
                                                    else:
                                                        stats["restored"] += 1
                                                    stats["sessions"].append({
                                                        "device_id": dev_id,
                                                        "session_instance_id": inst_id,
                                                        "pid": spid_val,
                                                        "restored_muted": want_muted,
                                                        "via": "live_enum",
                                                    })
                                                finally:
                                                    _ComWasapiBackend._release(p_vol.value)
                                                    _ComWasapiBackend._release(p_ctl2.value)
                                                    _ComWasapiBackend._release(p_ctl.value)
                                        finally:
                                            _ComWasapiBackend._release(p_ses_enum.value)
                                            _ComWasapiBackend._release(p_mgr.value)
                                finally:
                                    for _, p_dev_ptr in devices:
                                        _ComWasapiBackend._release(p_dev_ptr)

                        # 3. Reconcile EVERY eligible key before deciding success or removing snapshot.
                        # A missing entry may be treated as unverified_orig_muted ONLY when both its
                        # baseline orig_muted and last-applied applied_muted are True (never unmuted).
                        unrestored_after_enum = {
                            k: bool(v) for k, v in eligible.items()
                            if k not in restored_keys and k not in errors
                        }
                        for key, want_muted in unrestored_after_enum.items():
                            applied_val = authoritative_applied.get(key)
                            if want_muted and applied_val is True:
                                stats["unverified_orig_muted"] += 1
                                continue
                            errors[key] = "session_unheld_or_expired_not_restored"
                            stats["unrestored_sessions"].append({
                                "device_id": key[0],
                                "session_instance_id": key[1],
                                "pid": key[2],
                                "want_muted": bool(want_muted),
                                "applied_muted": applied_val,
                                "reason": "session_unheld_or_expired_not_restored",
                            })

                        # 4. Reconcile persisted snapshot file cleanly.
                        if self._persist_snapshot_file and snap_pid:
                            if not errors:
                                if owned_only:
                                    _forget_restored_mute_locked(snap_pid, eligible, owned_vers_copy)
                                elif clear_snapshot_file:
                                    _mute_state_file(snap_pid).unlink(missing_ok=True)
                            else:
                                if restored_keys:
                                    _forget_restored_mute_locked(
                                        snap_pid, restored_keys, owned_vers_copy if owned_only else None
                                    )
                                # Ensure failed/unrestored keys remain preserved on disk for manual recovery.
                                failed_snap = {k: authoritative[k] for k in errors if k in authoritative}
                                failed_applied = {
                                    k: bool(authoritative_applied[k])
                                    for k in failed_snap
                                    if authoritative_applied.get(k) is not None
                                }
                                if failed_snap:
                                    _publish_mute_locked(
                                        snap_pid,
                                        failed_snap,
                                        {},
                                        applied=failed_applied,
                                        default_applied_muted=None,
                                    )

                    with self._state_lock:
                        for k in restored_keys:
                            self._in_memory_snapshot.pop(k, None)
                            self._owned_versions.pop(k, None)
                            self._confirmed_muted_keys.discard(k)
                    if errors:
                        stats["ok"] = False
                        stats["errors"] = {f"{k[0]}|{k[1]}|{k[2]}": v for k, v in errors.items()}
                        self._restore_result = stats
                        self._restore_error = CaptureError(
                            f"Failed to restore {len(errors)} WASAPI mute session(s): "
                            + "; ".join(f"pid={k[2]}: {v}" for k, v in errors.items())
                        )
                    else:
                        self._restore_result = stats
                except Exception as exc:
                    stats["ok"] = False
                    self._restore_result = stats
                    self._restore_error = exc

        try:
            hr_ci = ole32.CoCreateInstance(
                ctypes.byref(clsid_enum), None, _ComWasapiBackend._CLSCTX_ALL, ctypes.byref(iid_enum), ctypes.byref(p_enum)
            )
            if hr_ci < 0 or not p_enum.value:
                raise CaptureError(f"CoCreateInstance(MMDeviceEnumerator) failed: 0x{hr_ci & 0xFFFFFFFF:08X}")

            endpoint_sink = _make_endpoint_sink()
            hr_ep = _ComWasapiBackend._vtbl_fn(p_enum.value, 6, ctypes.c_long, ctypes.c_void_p)(
                p_enum.value, endpoint_sink.ptr
            )
            if hr_ep >= 0:
                endpoint_registered = True

            _refresh_endpoints(initial=True)
            _sweep_all()
            self._ready_evt.set()

            while not self._stop_requested:
                # Drain queued synchronous commands.
                while True:
                    with self._cmd_lock:
                        cmd = self._cmd_queue.pop(0) if self._cmd_queue else None
                    if cmd is None:
                        break
                    op, payload, done, box = cmd
                    try:
                        if op == "sweep":
                            box["result"] = _sweep_all()
                        elif op == "prepare_for_close":
                            if self._devices_dirty.is_set():
                                _refresh_endpoints(initial=False)
                            prep_res = _sweep_all()
                            if (not prep_res.get("ok")) and prep_res.get("unattributed_sessions"):
                                time.sleep(0.05)
                                if self._devices_dirty.is_set():
                                    try:
                                        _refresh_endpoints(initial=False)
                                    except Exception:
                                        pass
                                prep_res = _sweep_all()
                            box["result"] = prep_res
                        elif op == "rebind_snapshot_pid":
                            self._rebind_snapshot_pid_on_thread(
                                int(payload["new_pid"]), payload.get("root_pid"), payload.get("target_pids")
                            )
                            box["result"] = {"ok": True}
                        else:
                            box["error"] = CaptureError(f"Unknown WasapiMuteWatcher command: {op}")
                    except Exception as exc:
                        box["error"] = exc
                    finally:
                        done.set()

                if self._stop_requested:
                    break
                self._wake_evt.wait(timeout=self._sweep_interval_s)
                self._wake_evt.clear()
                if self._stop_requested:
                    break
                if self._devices_dirty.is_set():
                    try:
                        _refresh_endpoints(initial=False)
                    except Exception as exc:
                        with self._state_lock:
                            self.last_error = str(exc)
                _sweep_all()
        except BaseException as exc:
            if not self._ready_evt.is_set():
                self._start_error = exc
                self._ready_evt.set()
            else:
                self._thread_crashed_error = exc
                with self._state_lock:
                    self.last_error = str(exc)
        finally:
            # Fail any unserved queued commands.
            with self._cmd_lock:
                while self._cmd_queue:
                    _op, _payload, done, box = self._cmd_queue.pop(0)
                    box["error"] = CaptureError("WasapiMuteWatcher stopped before executing command")
                    done.set()

            # 1. Stop accepting new callbacks, unregister ALL COM sinks with ZERO locks held, then drain in-flight callbacks.
            with self._cb_lock:
                self._stopping = True

            if endpoint_registered and p_enum.value and endpoint_sink is not None:
                try:
                    _ComWasapiBackend._vtbl_fn(p_enum.value, 7, ctypes.c_long, ctypes.c_void_p)(
                        p_enum.value, endpoint_sink.ptr
                    )
                except Exception:
                    pass

            for _dev_id, (p_mgr_ptr, sink) in list(endpoint_regs.items()):
                try:
                    _ComWasapiBackend._vtbl_fn(p_mgr_ptr, 7, ctypes.c_long, ctypes.c_void_p)(p_mgr_ptr, sink.ptr)
                except Exception:
                    pass
                _ComWasapiBackend._release(p_mgr_ptr)
                retired_sinks.append(sink)
            endpoint_regs.clear()

            with self._cb_lock:
                deadline_cb = time.monotonic() + 3.0
                while self._inflight_callbacks > 0:
                    rem = deadline_cb - time.monotonic()
                    if rem <= 0:
                        break
                    self._cb_cond.wait(timeout=rem)

            # 2. If requested, restore Volume Mixer while still in MTA with ALL held COM handles alive!
            if self._restore_on_stop and p_enum.value:
                owned_only, clear_snap = self._restore_opts
                _restore_all_on_thread(owned_only=owned_only, clear_snapshot_file=clear_snap)

            # 3. Release all held COM session handles, enumerator, and ONLY THEN drop callback sinks.
            with self._state_lock:
                held_to_release = list(self._held_sessions.values())
                self._held_sessions.clear()
            for p_ctl, p_vol, _orig in held_to_release:
                _ComWasapiBackend._release(p_vol)
                _ComWasapiBackend._release(p_ctl)

            _ComWasapiBackend._release(p_enum.value)
            retired_sinks.clear()
            endpoint_sink = None
            if need_uninit:
                ole32.CoUninitialize()


def _extract_pid_from_pipe(pipe_name: str) -> int | None:
    tail = pipe_name.rsplit("\\", 1)[-1]
    if tail.startswith(_CAPTURE_PIPE_PREFIX):
        suf = tail[len(_CAPTURE_PIPE_PREFIX):]
        if suf.isdigit():
            return int(suf)
    return None


def _expand_ue_basedir(arguments: str) -> str:
    """Give UE the same directory spelling as the native launcher.

    A short path can open the executable just fine yet break lookups of
    packaged resources under the long mount root. Leave unrelated arguments
    (including quoted console commands), junctions and relative paths alone.
    """
    def expand(match: re.Match[str]) -> str:
        token = match.group()
        # list2cmdline can quote the entire argument. Only unwrap for matching
        # so non-target tokens and unresolved paths retain their exact spelling.
        arg = token[1:-1] if token.startswith('"') and token.endswith('"') else token
        key, sep, value = arg.partition("=")
        if not sep or key.lower() != "-basedir" or "~" not in value:
            return token
        path = value[1:-1] if value.startswith('"') and value.endswith('"') else value
        if not os.path.isabs(path) or '"' in path:
            return token
        get_long = ctypes.WinDLL("kernel32", use_last_error=True).GetLongPathNameW
        get_long.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, wintypes.DWORD]
        get_long.restype = wintypes.DWORD
        buf = ctypes.create_unicode_buffer(32768)
        n = get_long(path, buf, len(buf))
        if not 0 < n < len(buf) or buf.value == path:
            return token
        # Avoid a backslash escaping the closing quote in Windows argv.
        expanded = buf.value.rstrip("\\")
        if expanded != buf.value:
            expanded += "/"
        return f'{key}="{expanded}"'

    return re.sub(r'(?:[^\s"]|"(?:\\.|[^"\\])*")+', expand, arguments)


def _late_launch_pipe(tree: _LaunchTree) -> str | None:
    """Give live launch processes one shared second to accept a restore."""
    deadline = time.monotonic() + 1.0
    while True:
        for pid in tree.refresh():
            pipe = rf"\\.\pipe\{_CAPTURE_PIPE_PREFIX}{pid}"
            if _pipe_availability(pipe) == "ready":
                return pipe
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return None
        time.sleep(min(0.05, remaining))


_MANAGED_LAUNCH_ENV_KEYS = frozenset({"UECAP_BACKGROUND"})
_LAUNCH_EXIT_GRACE_S = 0.5


def _append_error_sentence(exc: Exception, sentence: str) -> CaptureError:
    return CaptureError(f"{str(exc).rstrip('.')}. {sentence}")


def _validate_launch_env_sequence(values: Sequence[str], flag: str) -> Sequence[str]:
    if isinstance(values, (str, bytes, bytearray)) or not isinstance(values, Sequence):
        raise CaptureError(f"{flag} must be a sequence of strings")
    return values


def _parse_launch_env(
    launch_env: Sequence[str],
    launch_unset_env: Sequence[str],
) -> tuple[list[tuple[str, str]], list[str]]:
    raw_env = _validate_launch_env_sequence(launch_env, "--launch-env")
    raw_unset = _validate_launch_env_sequence(launch_unset_env, "--launch-unset-env")

    assignments: list[tuple[str, str]] = []
    for item in raw_env:
        if not isinstance(item, str):
            raise CaptureError("--launch-env must be a sequence of strings")
        if "\x00" in item:
            raise CaptureError("Environment variable names and values must not contain NUL")
        key, sep, value = item.partition("=")
        if not sep:
            raise CaptureError("--launch-env requires KEY=VALUE")
        if not key or key != key.strip():
            raise CaptureError("Environment variable names must be nonempty and have no surrounding whitespace")
        if key.upper() in _MANAGED_LAUNCH_ENV_KEYS:
            raise CaptureError("UECAP_BACKGROUND is managed by --launch-mode")
        assignments.append((key, value))

    removals: list[str] = []
    for key in raw_unset:
        if not isinstance(key, str):
            raise CaptureError("--launch-unset-env must be a sequence of strings")
        if "\x00" in key:
            raise CaptureError("Environment variable names and values must not contain NUL")
        if "=" in key:
            raise CaptureError("--launch-unset-env requires KEY without '='")
        if not key or key != key.strip():
            raise CaptureError("Environment variable names must be nonempty and have no surrounding whitespace")
        if key.upper() in _MANAGED_LAUNCH_ENV_KEYS:
            raise CaptureError("UECAP_BACKGROUND is managed by --launch-mode")
        removals.append(key)

    return assignments, removals


def _apply_launch_env(
    env: dict[str, str],
    assignments: Sequence[tuple[str, str]],
    removals: Sequence[str],
) -> None:
    index: dict[str, list[str]] = {}
    for existing_key in env:
        index.setdefault(existing_key.upper(), []).append(existing_key)

    for key in removals:
        for existing_key in index.pop(key.upper(), ()):
            env.pop(existing_key, None)

    for key, value in assignments:
        upper = key.upper()
        for existing_key in index.pop(upper, ()):
            env.pop(existing_key, None)
        env[key] = value
        index[upper] = [key]


def launch_ue_game(
    exe_path: str,
    launch_args: str,
    mode: str,
    wait_pipe_s: float = 45.0,
    *,
    steam_app_id: str | None = None,
    no_sound: bool = False,
    mute_boot: bool = False,
    mute_until_record: bool = False,
    mute_snapshot: dict[tuple[str, str, int], bool] | None = None,
    mute_versions: dict[_MuteKey, str] | None = None,
    audio_backend: Any = None,
    mute_watcher: WasapiMuteWatcher | None = None,
    launch_env: Sequence[str] = (),
    launch_unset_env: Sequence[str] = (),
    unfocused_guard: bool = False,
    launch_info: dict[str, Any] | None = None,
    defer_rollback_on_failure: bool = False,
) -> tuple[str, int]:
    """Background launch arms the in-process window guard before the first swap chain."""
    raw_env = _validate_launch_env_sequence(launch_env, "--launch-env")
    raw_unset = _validate_launch_env_sequence(launch_unset_env, "--launch-unset-env")
    if (raw_env or raw_unset) and (
        mode not in ("background", "foreground")
        or not isinstance(exe_path, (str, os.PathLike))
        or not str(exe_path).strip()
    ):
        raise CaptureError(
            "--launch-env and --launch-unset-env require --launch-mode background or foreground and --exe"
        )
    assignments, removals = _parse_launch_env(raw_env, raw_unset)

    exe = Path(exe_path)
    if not exe.is_file():
        raise CaptureError(f"Executable not found: {exe_path}")
    # UE parses GetCommandLineW directly. Splitting and quoting again changes
    # -key="value with spaces" and even embeds literal quotes in the value.
    command = subprocess.list2cmdline([str(exe)])
    if launch_args:
        command += " " + _expand_ue_basedir(launch_args)
    if no_sound and not _has_nosound_flag(launch_args):
        command += " -nosound"

    env = os.environ.copy()
    if assignments or removals:
        _apply_launch_env(env, assignments, removals)
    eff_app_id = (steam_app_id or "").strip() or _detect_steam_app_id_for_exe(exe)
    if eff_app_id:
        _apply_launch_env(
            env,
            (
                ("SteamAppId", eff_app_id),
                ("SteamGameId", eff_app_id),
                ("SteamOverlayGameId", eff_app_id),
            ),
            (),
        )

    fg_before = _get_foreground_hwnd() if mode == "background" else 0
    si = subprocess.STARTUPINFO()
    if unfocused_guard:
        _apply_launch_env(env, (("UECAP_UNFOCUSED_GUARD", "1"),), ())
    if mode == "background":
        _apply_launch_env(env, (("UECAP_BACKGROUND", "1"),), ())
        si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        si.wShowWindow = subprocess.SW_HIDE
    elif mode == "foreground":
        _apply_launch_env(env, (), ("UECAP_BACKGROUND",))
        if unfocused_guard or env.get("UECAP_UNFOCUSED_GUARD") == "1":
            si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
            si.wShowWindow = 4  # SW_SHOWNOACTIVATE: prevent early pre-UE4SS boot focus steal
    apply_boot_mute = bool(mute_boot or mute_until_record)
    active_mute_snap = mute_snapshot if mute_snapshot is not None else ({} if apply_boot_mute else None)
    boot_versions = mute_versions if mute_versions is not None else {}

    use_com_watcher = bool(
        apply_boot_mute
        and os.name == "nt"
        and (
            mute_watcher is not None
            or (audio_backend is None and _DEFAULT_WASAPI_BACKEND is _REAL_COM_WASAPI_BACKEND)
        )
    )
    watcher: WasapiMuteWatcher | None = None
    owns_watcher = False
    if use_com_watcher:
        assert active_mute_snap is not None
        if mute_watcher is not None:
            watcher = mute_watcher
            watcher.bind_external_snapshot(active_mute_snap, boot_versions)
        else:
            watcher = WasapiMuteWatcher(
                in_memory_snapshot=active_mute_snap,
                owned_versions=boot_versions,
                persist_snapshot_file=True,
                sweep_interval_s=0.15,
            )
            owns_watcher = True
        if not watcher.is_running:
            watcher.start()

    spawn_kwargs: dict[str, Any] = {
        "cwd": str(exe.parent),
        "env": env,
        "startupinfo": si,
        "creationflags": subprocess.CREATE_NO_WINDOW if mode == "background" else 0,
    }
    if watcher is not None and _spawn_launch_process is _REAL_SPAWN_LAUNCH_PROCESS:
        spawn_kwargs["_on_before_resume"] = lambda pid: watcher.set_target_pids(
            {pid}, root_pid=pid, snapshot_pid=pid
        )
    try:
        proc = _spawn_launch_process(command, **spawn_kwargs)
    except BaseException:
        if watcher is not None and owns_watcher:
            try:
                watcher.stop()
            except Exception:
                pass
        raise
    if launch_info is not None:
        launch_info["root_pid"] = proc.pid
        launch_info["restore_pid"] = proc.pid

    def finish_launch(pipe: str, pid: int) -> tuple[str, int]:
        nonlocal launched_ok
        if watcher is not None:
            try:
                watcher.sync_sweep()
            except Exception:
                pass
            if pid != proc.pid:
                final_pids = set(tree.refresh()) | {pid}
                watcher.rebind_snapshot_pid(pid, root_pid=pid, target_pids=final_pids)
            if owns_watcher:
                watcher.stop()
            launched_ok = True
            return pipe, pid
        if active_mute_snap and pid != proc.pid:
            # The pipe may be owned by a child. Establish its baseline before retiring the launcher copy.
            child_versions: dict[_MuteKey, str] = {}
            with _mute_state_lock(pid):
                _publish_mute_locked(pid, active_mute_snap, child_versions)
            with _mute_state_lock(proc.pid):
                _forget_restored_mute_locked(proc.pid, active_mute_snap, boot_versions)
            boot_versions.clear()
            boot_versions.update(child_versions)
        launched_ok = True
        return pipe, pid

    tree = proc if isinstance(proc, _LaunchTree) else _LaunchTree(proc.pid)
    pending_windows: dict[int, dict[str, Any]] = {}
    window_snapshot = None
    native_sticky_pipe: str | None = None
    last_mute_err: Exception | None = None
    saw_pipe: str | None = None
    busy_pipe: str | None = None
    last_status: dict[str, Any] | None = None
    last_status_pipe: str | None = None
    last_status_err: str | None = None
    exited_since: float | None = None
    root_tree_exited = False

    def _format_launch_detail() -> str:
        if saw_pipe is None:
            if busy_pipe:
                return f"pipe {busy_pipe} appeared but was busy"
            return "no capture pipe appeared in the launch process tree"
        if last_status is not None:
            summary = (
                f"pipe {last_status_pipe} responded "
                f"(pid={last_status.get('pid')}, hooks_installed={last_status.get('hooks_installed')}, "
                f"swapchain={last_status.get('swapchain_width')}x{last_status.get('swapchain_height')})"
            )
            if last_status_err:
                summary += f"; latest status RPC failed: {last_status_err}"
            return summary
        return f"pipe {saw_pipe} appeared but status RPC failed: {last_status_err or 'no response'}"

    deadline = time.monotonic() + wait_pipe_s

    def launch_rpc(pipe: str, payload: dict[str, Any], timeout_s: float) -> dict[str, Any]:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise CaptureError("Launch RPC deadline expired")
        return pipe_rpc(pipe, payload, timeout_s=min(timeout_s, remaining))

    launched_ok = False
    deferred_to_caller = False
    try:
        if watcher is not None:
            # Placed inside the rollback try/finally so sweep timeouts or errors still restore mute and close tree.
            watcher.set_target_pids({proc.pid}, root_pid=proc.pid, snapshot_pid=proc.pid, sweep=True)
        while time.monotonic() < deadline:
            probe_pids = tree.refresh()
            live_pids = set(probe_pids)
            if mode == "background":
                _push_pid_windows_to_bottom(live_pids, fg_before, pending=pending_windows, caller_pids=tree.caller_pids)
            if watcher is not None:
                if live_pids:
                    watcher.set_target_pids(live_pids, root_pid=proc.pid)
                last_mute_err = CaptureError(watcher.last_error) if watcher.last_error else None
            elif apply_boot_mute and live_pids:
                try:
                    with _mute_state_lock(proc.pid):
                        try:
                            set_process_audio_mute(
                                proc.pid, True, snapshot=active_mute_snap, backend=audio_backend, pids=live_pids
                            )
                        finally:
                            if active_mute_snap:
                                _publish_mute_locked(proc.pid, active_mute_snap, boot_versions)
                    last_mute_err = None
                except CaptureError as exc:
                    last_mute_err = exc
            for cpid in probe_pids:
                p_name = rf"\\.\pipe\{_CAPTURE_PIPE_PREFIX}{cpid}"
                availability = _pipe_availability(p_name)
                if availability == "busy":
                    busy_pipe = p_name
                    continue
                if availability != "ready":
                    continue
                saw_pipe = p_name
                if mode == "background":
                    # The launch guard is live before a swap chain exists.
                    # A boot timeout or a lost arm reply also needs rollback.
                    native_sticky_pipe = p_name
                    if launch_info is not None:
                        launch_info["pipe"] = p_name
                        launch_info["restore_pid"] = _extract_pid_from_pipe(p_name) or proc.pid
                try:
                    st = launch_rpc(p_name, {"op": "status"}, timeout_s=0.6)
                except Exception as status_exc:
                    last_status_err = f"{p_name}: {status_exc}"
                    continue
                last_status = st
                last_status_pipe = p_name
                last_status_err = None
                if st.get("pid") == cpid and st.get("hooks_installed") and int(st.get("swapchain_width") or 0) >= 64:
                    if unfocused_guard:
                        _validate_unfocused_guard_status(st)
                    if apply_boot_mute and last_mute_err is not None:
                        raise CaptureError(f"Boot audio mute failed: {last_mute_err}")
                    def _mark_verified_unfocused() -> None:
                        global _LAST_VERIFIED_LAUNCH_UNFOCUSED
                        if unfocused_guard:
                            _LAST_VERIFIED_LAUNCH_UNFOCUSED = (p_name, cpid)
                    if mode == "background":
                        while True:
                            u = _window_api()
                            before = {h: _placement(u, h, p, cls)
                                      for h, (p, cls) in _tree_windows(u, live_pids, caller_pids=tree.caller_pids).items()}
                            wc_res = launch_rpc(
                                p_name,
                                {
                                    "op": "window_ctl",
                                    "mode": "unocclude_bottom",
                                    "force_if_foreground": True,
                                    "sticky": True,
                                    "include_siblings": True,
                                    "restore_fg_hwnd": int(fg_before or 0),
                                },
                                timeout_s=2.0,
                            )
                            main_hwnd = int(wc_res.get("hwnd") or 0)
                            if main_hwnd:
                                if window_snapshot is None:
                                    window_snapshot = _WindowSnapshot(cpid)
                                window_snapshot.bind(main_hwnd, pending_windows)
                            if not wc_res.get("ok") or not main_hwnd:
                                raise CaptureError(
                                    f"Background launch window_ctl(unocclude_bottom) failed: {wc_res}"
                                )
                            push_diag = _window_diagnostics()
                            pushed_sync = _push_pid_windows_to_bottom(
                                live_pids, fg_before, sync_zorder=True, diag=push_diag, caller_pids=tree.caller_pids,
                                snapshot=window_snapshot, main_hwnd=main_hwnd, before=before,
                            )
                            wc_q = launch_rpc(p_name, {"op": "window_ctl", "mode": "query"}, timeout_s=1.0)
                            win_visible_ok = (wc_q.get("visible") is True) and not bool(wc_q.get("iconic"))
                            target_hwnd = int(wc_q.get("hwnd") or main_hwnd)
                            # The status/previous verification round supplied the push set.
                            # Sample once after query so newly spawned siblings cannot escape verification.
                            live_pids = set(tree.refresh())
                            if cpid not in live_pids:
                                raise CaptureError(f"Cannot verify live window owner PID {cpid}")
                            _verify_tree_windows(live_pids, target_hwnd, fg_before, push_diag, caller_pids=tree.caller_pids)
                            fg_still_target = bool(wc_q.get("foreground")) or push_diag["fg_still_target"]
                            if (wc_q.get("ok") and win_visible_ok and target_hwnd == main_hwnd
                                    and wc_q.get("cloaked", True) and wc_q.get("sticky_bottom", True)
                                    and pushed_sync > 0 and push_diag["ok"] and not fg_still_target):
                                _mark_verified_unfocused()
                                return finish_launch(p_name, cpid)
                            last_win_err = (
                                "Background launch failed window verification "
                                f"(visible={win_visible_ok}, pushed_sync={pushed_sync}, fg_still_target={fg_still_target}, "
                                f"wc_res={wc_res}, wc_q={wc_q}, push_diag={push_diag})"
                            )
                            if time.monotonic() + 0.1 >= deadline:
                                raise CaptureError(last_win_err)
                            time.sleep(0.1)
                    _mark_verified_unfocused()
                    return finish_launch(p_name, cpid)
            root_rc = proc.poll()
            if root_rc is None or not tree.all_exited:
                exited_since = None
            else:
                now = time.monotonic()
                if exited_since is None:
                    exited_since = now
                elif now - exited_since >= _LAUNCH_EXIT_GRACE_S:
                    root_tree_exited = True
                    raise CaptureError(
                        f"Launched process PID {proc.pid} exited with code {root_rc} "
                        f"before reporting an active SwapChain ({_format_launch_detail()})"
                    )
            time.sleep(min(0.15, max(0.0, deadline - time.monotonic())))
        raise CaptureError(
            f"UECapture pipe did not report an active SwapChain for launch PID {proc.pid} "
            f"within {wait_pipe_s}s ({_format_launch_detail()})"
        )
    except BaseException as exc:
        is_exc = isinstance(exc, Exception)
        if not root_tree_exited:
            try:
                if proc.poll() is not None and not tree.refresh():
                    root_tree_exited = True
            except Exception:
                pass
        restore_pid = _extract_pid_from_pipe(native_sticky_pipe or "") or proc.pid
        recovery_cmd = f"python -X utf8 host/uecap_agent.py --pid {restore_pid} window-ctl --mode restore"

        if defer_rollback_on_failure and (not root_tree_exited) and (watcher is not None):
            deferred_to_caller = True
            if launch_info is not None:
                launch_info.update({
                    "root_pid": proc.pid,
                    "restore_pid": restore_pid,
                    "pipe": native_sticky_pipe,
                    "root_tree_exited": False,
                    "deferred_to_caller_close": True,
                    "recovery_command": recovery_cmd if mode == "background" else "",
                })
            if isinstance(exc, (OSError, ValueError, KeyError, TypeError)):
                raise CaptureError(f"Background launch failed: {exc}") from exc
            raise

        rollback_notes: list[str] = []
        native_win_restored: bool | None = None
        host_win_restored: bool | None = None
        mute_restored_ok: bool | None = None

        if mode == "background" and not root_tree_exited:
            native_win_restored = False
            try:
                # Cleanup has its own bounded budget after the launch deadline or interrupt.
                if not native_sticky_pipe or _extract_pid_from_pipe(native_sticky_pipe) not in tree.refresh():
                    native_sticky_pipe = _late_launch_pipe(tree)
                if native_sticky_pipe:
                    restore_pid = _extract_pid_from_pipe(native_sticky_pipe) or proc.pid
                    recovery_cmd = f"python -X utf8 host/uecap_agent.py --pid {restore_pid} window-ctl --mode restore"
                    restored_native = pipe_rpc(native_sticky_pipe, {"op": "window_ctl", "mode": "restore"}, timeout_s=2.0)
                    if restored_native.get("sticky_bottom") or (restored_native.get("found") and not restored_native.get("ok")):
                        note = f"Native window rollback incomplete: {restored_native}"
                        rollback_notes.append(note)
                        if is_exc:
                            exc = _append_error_sentence(exc, note)
                    else:
                        native_win_restored = True
            except Exception as restore_exc:
                note = f"Native window rollback failed: {restore_exc}"
                rollback_notes.append(note)
                if is_exc:
                    exc = _append_error_sentence(exc, note)
        if window_snapshot is None and pending_windows:
            # No pipe HWND was ever identified. A target console can still
            # be unminimized safely without guessing which GUI is the game.
            consoles = {h: w for h, w in pending_windows.items() if w["class"] == "ConsoleWindowClass"}
            if consoles:
                window_snapshot = _WindowSnapshot(proc.pid)
                window_snapshot.windows = consoles
        if window_snapshot is not None and window_snapshot.windows:
            host_win_restored = False
            try:
                restored = window_snapshot.restore()
                if not restored["ok"]:
                    note = f"Window rollback incomplete: {restored}"
                    rollback_notes.append(note)
                    if is_exc:
                        exc = _append_error_sentence(exc, note)
                else:
                    host_win_restored = True
            except (CaptureError, OSError) as restore_exc:
                note = f"Window rollback failed: {restore_exc}"
                rollback_notes.append(note)
                if is_exc:
                    exc = _append_error_sentence(exc, note)
        if watcher is not None:
            mute_restored_ok = False
            try:
                watcher.restore_and_stop(owned_only=True)
                mute_restored_ok = True
            except CaptureError as rest_exc:
                snap_path = _mute_state_file(proc.pid)
                if active_mute_snap:
                    try:
                        snap_path = _save_mute_snapshot_file(proc.pid, active_mute_snap)
                    except Exception:
                        pass
                note = f"ALSO failed to restore boot audio mute (snapshot preserved at {snap_path}): {rest_exc}"
                rollback_notes.append(note)
                if is_exc:
                    exc = CaptureError(f"{str(exc).rstrip('.')}; {note}")
        elif apply_boot_mute and active_mute_snap:
            mute_restored_ok = False
            try:
                live_pids = set(tree.refresh())
                with _mute_state_lock(proc.pid):
                    ours = _owned_mute_locked(proc.pid, active_mute_snap, boot_versions)
                    live_snap = {key: val for key, val in ours.items() if key[2] in live_pids}
                    rb_stats = (
                        restore_process_audio_mute(
                            live_snap, root_pid=proc.pid, backend=audio_backend, pids=live_pids
                        )
                        if live_snap
                        else {"sessions": []}
                    )
                    consumable, unrestored = _reconcile_live_mute_restore(
                        ours, rb_stats, applied={k: True for k in ours}
                    )
                    if consumable:
                        _forget_restored_mute_locked(proc.pid, consumable, boot_versions)
                    for k in consumable:
                        active_mute_snap.pop(k, None)
                    if unrestored:
                        detail = "; ".join(f"pid={u['pid']}:{u['session_instance_id']}" for u in unrestored)
                        raise CaptureError(f"Unrestored boot mute session(s): {detail}")
                active_mute_snap.clear()
                mute_restored_ok = True
            except CaptureError as rest_exc:
                snap_path = _save_mute_snapshot_file(proc.pid, active_mute_snap)
                note = f"ALSO failed to restore boot audio mute (snapshot preserved at {snap_path}): {rest_exc}"
                rollback_notes.append(note)
                if is_exc:
                    exc = CaptureError(f"{str(exc).rstrip('.')}; {note}")

        if launch_info is not None:
            launch_info.update({
                "root_pid": proc.pid,
                "restore_pid": restore_pid,
                "pipe": native_sticky_pipe,
                "root_tree_exited": root_tree_exited,
                "deferred_to_caller_close": False,
                "native_window_restored": native_win_restored,
                "host_window_restored": host_win_restored,
                "mute_restored": mute_restored_ok,
                "rollback_errors": rollback_notes,
                "recovery_command": recovery_cmd if (mode == "background" and not root_tree_exited) else "",
            })

        if not is_exc:
            if (mode == "background" and not root_tree_exited) or rollback_notes:
                parts = [f"Launch interrupted ({type(exc).__name__}) for PID {restore_pid}."]
                if rollback_notes:
                    parts.append("; ".join(rollback_notes))
                if mode == "background" and not root_tree_exited:
                    parts.append(
                        f"If PID {restore_pid} remains hidden in the background once its pipe is ready, run:\n{recovery_cmd}"
                    )
                print("\n".join(parts), file=sys.stderr, flush=True)
            raise
        if mode == "background" and not root_tree_exited:
            raise CaptureError(
                f"{exc}\nPID {restore_pid} may still be initializing with its windows hidden in the background. "
                "If still hidden once the pipe is ready, run this command from the repository root.\n"
                f"{recovery_cmd}"
            ) from exc
        if isinstance(exc, (OSError, ValueError, KeyError, TypeError)):
            raise CaptureError(f"Background launch failed: {exc}") from exc
        raise exc
    finally:
        if watcher is not None and (not launched_ok) and (not deferred_to_caller) and watcher.is_running:
            try:
                watcher.restore_and_stop(owned_only=True)
            except Exception:
                try:
                    watcher.stop()
                except Exception:
                    pass
        tree.close()


_REAL_LAUNCH_UE_GAME = launch_ue_game


def _default_rpc_timeout_s(payload: dict[str, Any]) -> float:
    op_name = payload.get("op")
    if op_name == "start":
        # Cold 4K D3D12 NVENC Zero-Copy + shader PSO init + first ffmpeg.exe spawn under heavy GPU/CPU load
        # can exceed 15s; keep >= 60s default and >= 45s headroom above engine_ack_timeout_ms.
        ack_ms = float(payload.get("engine_ack_timeout_ms", 5000) or 5000)
        aud_ms = float(payload.get("audio_step_progress_timeout_ms", 0) or 0)
        return max(DEFAULT_START_RPC_TIMEOUT_S, (ack_ms + aud_ms) / 1000.0 + 45.0)
    if op_name == "audio_start":
        return DEFAULT_AUDIO_START_RPC_TIMEOUT_S
    if op_name == "stop":
        # Native `stop` waits up to `timeout_ms` (default 30s) + up to 15s post-mux grace (`45s` total);
        # keep >= 10s RPC margin (`55s` default) so host never disconnects during valid post-mux grace!
        req_ms = float(payload.get("timeout_ms", 30000))
        return max(55.0, req_ms / 1000.0 + 25.0)
    if op_name == "wait":
        req_ms = float(payload.get("timeout_ms", 30000))
        return max(35.0, req_ms / 1000.0 + 5.0)
    return 15.0


_LAST_VERIFIED_LAUNCH_UNFOCUSED: tuple[str, int] | None = None


def _validate_unfocused_guard_status(st: Any) -> None:
    """Fail closed when --unfocused-guard is unsupported OR installed hook coverage is zero."""
    if not isinstance(st, dict) or (st.get("capabilities") or {}).get("background_input_guard") is not True:
        raise CaptureError(
            "Connected UECapture DLL does not support --unfocused-guard "
            "(upgrade Mods/UECapture/dlls/main.dll)"
        )
    bg = st.get("background_input")
    if isinstance(bg, dict):
        cov = str(bg.get("coverage") or "").lower()
        eff = bg.get("unfocused_guard_effective")
        if eff is False or cov == "none" or ("unfocused_guard_effective" in bg and eff is not True):
            raise CaptureError(
                "Requested --unfocused-guard is not effective on target process "
                f"(coverage={cov or 'unknown'}, unfocused_guard_effective={eff}, background_input={bg})"
            )


def _default_start_reconcile_timeout_s(payload: dict[str, Any]) -> float:
    """Post-write reconciliation budget: always covers full cold-start window regardless of short `--start-timeout`."""
    return max(45.0, _default_rpc_timeout_s(payload))


def pipe_rpc(pipe_name: str, payload: dict[str, Any], timeout_s: float | None = None) -> dict[str, Any]:
    """Send a JSON RPC message over Win32 Named Pipe using pure ctypes (zero pip dependencies)."""
    if timeout_s is None:
        timeout_s = _default_rpc_timeout_s(payload)
    write_attempted = False

    def _raise_rpc_error(message: str) -> None:
        exc = CaptureError(message)
        setattr(exc, "rpc_sent", write_attempted)
        raise exc

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
        wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    ]
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.WaitNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD]
    k32.WaitNamedPipeW.restype = wintypes.BOOL

    class Overlapped(ctypes.Structure):
        _fields_ = [("internal", ctypes.c_size_t), ("internal_high", ctypes.c_size_t),
                    ("offset", wintypes.DWORD), ("offset_high", wintypes.DWORD), ("event", wintypes.HANDLE)]

    deadline = time.monotonic() + timeout_s

    def remaining_ms() -> int:
        return max(0, math.ceil((deadline - time.monotonic()) * 1000))

    while remaining_ms():
        raw_handle = k32.CreateFileW(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, None, OPEN_EXISTING, 0x40000000, None)
        if raw_handle not in (INVALID_HANDLE_VALUE, None):
            break
        if ctypes.get_last_error() == ERROR_PIPE_BUSY:
            k32.WaitNamedPipeW(pipe_name, max(1, min(remaining_ms(), 100)))
        else:
            time.sleep(min(0.04, remaining_ms() / 1000))
    else:
        _raise_rpc_error(f"Connection deadline expired for {pipe_name}")

    handle = wintypes.HANDLE(raw_handle)
    k32.CreateEventW.restype = wintypes.HANDLE
    event = wintypes.HANDLE(k32.CreateEventW(None, True, False, None))
    chunks: list[bytes] = []
    try:
        if not event:
            raise ctypes.WinError(ctypes.get_last_error())
        mode = wintypes.DWORD(PIPE_READMODE_MESSAGE)
        if not k32.SetNamedPipeHandleState(handle, ctypes.byref(mode), None, None):
            raise ctypes.WinError(ctypes.get_last_error())

        def transfer(operation, buffer, length, *, is_write: bool = False):
            nonlocal write_attempted
            io = Overlapped(event=event)
            n = wintypes.DWORD()
            k32.ResetEvent(event)
            if not remaining_ms():
                _raise_rpc_error(f"RPC deadline expired for {pipe_name}")
            if is_write:
                write_attempted = True
            ok = operation(handle, buffer, length, ctypes.byref(n), ctypes.byref(io))
            err = 0 if ok else ctypes.get_last_error()
            if err == 997:  # ERROR_IO_PENDING
                if k32.WaitForSingleObject(event, remaining_ms()) != 0:
                    k32.CancelIoEx(handle, ctypes.byref(io))
                    k32.GetOverlappedResult(handle, ctypes.byref(io), ctypes.byref(n), True)
                    _raise_rpc_error(f"RPC deadline expired for {pipe_name}")
                ok = k32.GetOverlappedResult(handle, ctypes.byref(io), ctypes.byref(n), False)
                err = 0 if ok else ctypes.get_last_error()
            if err not in (0, ERROR_MORE_DATA):
                _raise_rpc_error(f"Pipe I/O failed with WinError {err}")
            return n.value, err

        request = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        count, _ = transfer(k32.WriteFile, request, len(request), is_write=True)
        if count != len(request):
            _raise_rpc_error("Incomplete capture pipe request")
        buffer = ctypes.create_string_buffer(65536)
        while True:
            count, err = transfer(k32.ReadFile, buffer, len(buffer))
            chunks.append(buffer.raw[:count])
            if err != ERROR_MORE_DATA:
                break
    except BaseException as exc:
        if not hasattr(exc, "rpc_sent"):
            try:
                setattr(exc, "rpc_sent", write_attempted)
            except Exception:
                pass
        raise
    finally:
        if event:
            k32.CloseHandle(event)
        k32.CloseHandle(handle)

    raw_resp = b"".join(chunks).decode("utf-8", errors="replace").strip()
    if not raw_resp:
        _raise_rpc_error("Empty response from UECapture Named Pipe")
    try:
        return json.loads(raw_resp)
    except json.JSONDecodeError as exc:
        err = CaptureError(f"Invalid JSON response from UECapture Named Pipe: {exc}")
        setattr(err, "rpc_sent", True)
        raise err from exc


def _is_pid_alive(pid: int | None) -> bool:
    if pid is None or pid <= 0:
        return True
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    k32.OpenProcess.restype = wintypes.HANDLE
    k32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    k32.GetExitCodeProcess.restype = wintypes.BOOL
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL
    h = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
    if not h:
        return ctypes.get_last_error() == 5  # ERROR_ACCESS_DENIED => process still exists
    try:
        code = wintypes.DWORD(0)
        if k32.GetExitCodeProcess(h, ctypes.byref(code)):
            return code.value == 259  # STILL_ACTIVE
        return True
    finally:
        k32.CloseHandle(h)


def _stop_owned_session_best_effort(
    pipe_name: str,
    request_id: str,
    session_id: int | None = None,
    *,
    stop_timeout_ms: int = 30000,
) -> dict[str, Any]:
    if not pipe_name or not request_id:
        return {"attempted": False, "stopped": False, "owner_mismatch": False}
    stop_req: dict[str, Any] = {
        "op": "stop",
        "timeout_ms": max(100, int(stop_timeout_ms)),
        "expected_request_id": request_id,
    }
    if isinstance(session_id, int) and session_id > 0:
        stop_req["expected_session_id"] = session_id
    try:
        st = pipe_rpc(pipe_name, stop_req, timeout_s=max(55.0, float(stop_timeout_ms) / 1000.0 + 25.0))
    except CaptureError as exc:
        return {"attempted": True, "stopped": False, "owner_mismatch": False, "error": str(exc)}
    owner_mismatch = bool(isinstance(st, dict) and st.get("owner_mismatch"))
    stopped = bool(isinstance(st, dict) and not owner_mismatch and not _is_status_session_active(st))
    return {
        "attempted": True,
        "stopped": stopped,
        "owner_mismatch": owner_mismatch,
        "status": st if isinstance(st, dict) else {},
    }


def reconcile_timed_out_start(
    pipe_name: str,
    request_id: str,
    *,
    target_pid: int | None = None,
    reconcile_timeout_s: float = DEFAULT_START_RPC_TIMEOUT_S,
    stop_timeout_ms: int = 30000,
) -> dict[str, Any]:
    """Reconcile an uncertain `start` RPC failure by polling `status` and stopping ONLY our own orphan session."""
    if not pipe_name or not request_id:
        return {
            "reconciled": False,
            "owned": False,
            "foreign_active": False,
            "stopped_orphan": False,
            "reason": "missing_pipe_or_request_id",
        }
    deadline = time.monotonic() + max(0.5, float(reconcile_timeout_s))
    st: dict[str, Any] | None = None
    last_err = ""
    while True:
        rem = deadline - time.monotonic()
        probe_timeout = min(2.0, max(0.1, rem))
        try:
            cand = pipe_rpc(pipe_name, {"op": "status"}, timeout_s=probe_timeout)
            if isinstance(cand, dict):
                st = cand
                break
        except CaptureError as exc:
            last_err = str(exc)
            if target_pid is not None and not _is_pid_alive(target_pid):
                return {
                    "reconciled": False,
                    "owned": False,
                    "foreign_active": False,
                    "stopped_orphan": False,
                    "reason": "target_process_exited",
                    "error": last_err,
                }
        rem = deadline - time.monotonic()
        if rem <= 0:
            break
        time.sleep(min(0.05, rem))

    if st is None:
        return {
            "reconciled": False,
            "owned": False,
            "foreign_active": False,
            "stopped_orphan": False,
            "reason": "status_unreachable",
            "error": last_err,
        }

    st_req_id = str(st.get("request_id") or st.get("client_request_id") or "")
    st_sid = st.get("session_id") if isinstance(st.get("session_id"), int) else None
    if st_req_id != request_id:
        return {
            "reconciled": True,
            "owned": False,
            "foreign_active": _is_status_session_active(st),
            "capture_audio_active": (
                st.get("capture_audio_active")
                if isinstance(st.get("capture_audio_active"), bool)
                else None
            ),
            "stopped_orphan": False,
            "session_id": st_sid,
            "active_request_id": st_req_id,
            "status": st,
        }

    if _is_status_session_active(st):
        stop_info = _stop_owned_session_best_effort(
            pipe_name,
            request_id,
            st_sid,
            stop_timeout_ms=stop_timeout_ms,
        )
        stop_st = stop_info.get("status") if isinstance(stop_info.get("status"), dict) else {}
        if stop_info.get("owner_mismatch"):
            return {
                "reconciled": True,
                "owned": True,
                "foreign_active": _is_status_session_active(stop_st),
                "capture_audio_active": (
                    stop_st.get("capture_audio_active")
                    if isinstance(stop_st.get("capture_audio_active"), bool)
                    else None
                ),
                "stopped_orphan": False,
                "owner_mismatch": True,
                "already_terminated": True,
                "session_id": st_sid,
                "status": stop_st or st,
            }
        return {
            "reconciled": True,
            "owned": True,
            "foreign_active": False,
            "stopped_orphan": bool(stop_info.get("stopped")),
            "owner_mismatch": False,
            "session_id": st_sid,
            "status": stop_st or st,
            "stop_error": stop_info.get("error", ""),
        }

    return {
        "reconciled": True,
        "owned": True,
        "foreign_active": False,
        "stopped_orphan": False,
        "already_terminated": True,
        "session_id": st_sid,
        "status": st,
    }


def resolve_pipe(pid: int | None = None, pipe: str | None = None) -> tuple[str, dict[str, Any] | None]:
    if pipe:
        if pid is not None:
            pipe_pid = _extract_pid_from_pipe(pipe)
            if pipe_pid is not None and pipe_pid != pid:
                raise CaptureError(f"--pid {pid} conflicts with --pipe target PID {pipe_pid} ({pipe})")
        return pipe, None
    if pid:
        return rf"\\.\pipe\ue4ss_capture_{pid}", None
    procs = discover_ue_game_processes()
    if not procs:
        raise CaptureError("No running Unreal Engine Win64 game found. Pass --pid or --pipe if running a custom exe.")

    live = [p for p in procs if p.get("pipe_alive") and p.get("swapchain_active")]
    if not live:
        live = [p for p in procs if p.get("pipe_alive")]
    if len(live) > 1:
        summary = ", ".join(f"{p['project']} (PID {p['pid']})" for p in live)
        raise CaptureError(f"Multiple UE capture targets active ({summary}). Pass explicit --pid <PID>.")
    if len(live) == 1:
        return live[0]["pipe"], live[0]
    if len(procs) > 1:
        summary = ", ".join(f"{p['project']} (PID {p['pid']})" for p in procs)
        raise CaptureError(f"Multiple UE processes running ({summary}) and none have UECapture loaded yet. Pass --pid <PID>.")
    return procs[0]["pipe"], procs[0]


def _read_registry_64bit_vram() -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    cls_key = r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, cls_key) as root:
            idx = 0
            while True:
                try:
                    sub_name = winreg.EnumKey(root, idx)
                    idx += 1
                except OSError:
                    break
                if not sub_name[:4].isdigit():
                    continue
                try:
                    with winreg.OpenKey(root, sub_name) as sk:
                        desc, _ = winreg.QueryValueEx(sk, "DriverDesc")
                        drv, _ = winreg.QueryValueEx(sk, "DriverVersion")
                        provider = ""
                        try:
                            provider, _ = winreg.QueryValueEx(sk, "ProviderName")
                        except OSError:
                            pass
                        qw_bytes = 0
                        try:
                            val, _ = winreg.QueryValueEx(sk, "HardwareInformation.qwMemorySize")
                            if isinstance(val, int):
                                qw_bytes = val
                            elif isinstance(val, (bytes, bytearray)) and len(val) >= 8:
                                qw_bytes = int.from_bytes(val[:8], "little")
                        except OSError:
                            pass
                        if qw_bytes > 0:
                            out.append({
                                "vendor": provider or "DisplayAdapter",
                                "name": str(desc),
                                "driver": str(drv),
                                "vram_total_mib": round(qw_bytes / (1024 * 1024), 1),
                            })
                except OSError:
                    continue
    except OSError:
        pass
    return out


def query_gpu_vram_status() -> list[dict[str, Any]]:
    gpus: list[dict[str, Any]] = []
    nvsmi = shutil.which("nvidia-smi")
    if nvsmi:
        try:
            out = subprocess.check_output(
                [nvsmi, "--query-gpu=name,driver_version,memory.total,memory.used,memory.free,utilization.gpu",
                 "--format=csv,noheader,nounits"],
                text=True, timeout=5, creationflags=subprocess.CREATE_NO_WINDOW,
            )
            for line in out.strip().splitlines():
                cols = [c.strip() for c in line.split(",")]
                if len(cols) >= 6:
                    gpus.append({
                        "vendor": "NVIDIA",
                        "name": cols[0],
                        "driver": cols[1],
                        "vram_total_mib": float(cols[2]),
                        "vram_used_mib": float(cols[3]),
                        "vram_free_mib": float(cols[4]),
                        "gpu_util_pct": float(cols[5]),
                    })
        except Exception:
            pass

    for reg_gpu in _read_registry_64bit_vram():
        if not any(reg_gpu["name"].lower() in g["name"].lower() or g["name"].lower() in reg_gpu["name"].lower() for g in gpus):
            gpus.append(reg_gpu)
    return gpus


def audit_local_engine_ini(project_name: str | None) -> list[dict[str, str]]:
    warnings: list[dict[str, str]] = []
    if not project_name:
        return warnings
    local_app = Path(os.environ.get("LOCALAPPDATA", ""))
    saved_cfg = local_app / project_name / "Saved" / "Config"
    if not saved_cfg.is_dir():
        return warnings

    watch_rules = {
        "r.streaming.fullyloadusedtextures": ("VRAM_OOM_RISK", "Locks all off-screen Mip0 textures in VRAM; set to 0!"),
        "r.materialqualitylevel": ("VISUAL_DOWNGRADE_RISK", "Mod overrides material shader tier (0=Low strips weapon/cloth shaders; Epic=3)."),
        "r.skeletalmeshlodbias": ("VISUAL_DOWNGRADE_RISK", "Positive LOD bias forces low-poly character meshes in closeups (set to 0)."),
        "r.lumen.tracemeshsdfs.allow": ("GI_ACCURACY_NOTE", "0 disables per-mesh SDF tracing (faster, softer contact bounce; Epic=1)."),
        "r.lumen.reflections.downsamplefactor": ("VRAM_AND_PERF_NOTE", "1 = full-res reflection buffer (2x+ VRAM spike at 4K; Epic default=2)."),
        "r.lumenscene.surfacecache.atlassize": ("VRAM_OOM_RISK", "Values >2048 allocate huge surface cache atlases and trigger PCIe paging at 4K."),
    }

    for ini_path in saved_cfg.rglob("Engine.ini"):
        try:
            lines = ini_path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError:
            continue
        for ln in lines:
            s = ln.strip()
            if not s or s.startswith(";") or s.startswith("#") or "=" not in s:
                continue
            k, _, v = s.partition("=")
            kl = k.strip().lower()
            if kl in watch_rules:
                tag, msg = watch_rules[kl]
                warnings.append({
                    "file": str(ini_path),
                    "cvar": k.strip(),
                    "value": v.strip(),
                    "severity": tag,
                    "advice": msg,
                })
    return warnings


def _resolve_short_probe_threads() -> int:
    return min(max(int(os.cpu_count() or 1), 1), 8)


def probe_video_file(video_path: str) -> dict[str, Any]:
    ffprobe = _find_ffmpeg_tool("ffprobe.exe")
    ffmpeg = _find_ffmpeg_tool("ffmpeg.exe")
    vp = Path(video_path)
    if not ffprobe or not vp.is_file():
        return {"exists": vp.is_file()}
    try:
        pkt_raw = subprocess.check_output(
            [
                ffprobe, "-v", "error", "-select_streams", "v:0",
                "-show_packets",
                "-show_entries",
                "stream=codec_name,profile,pix_fmt,color_space,color_transfer,color_primaries,width,height,r_frame_rate,avg_frame_rate,nb_frames,duration,time_base:packet=pts,flags:format=size,bit_rate",
                "-of", "json", video_path,
            ],
            text=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        info = json.loads(pkt_raw)
        packets = info.pop("packets", None) or []
        streams = info.get("streams") or []
        if not streams:
            return info
        st0 = streams[0]
        pkt_count = len(packets)
        st0["nb_read_packets"] = str(pkt_count)
        if 0 < pkt_count <= 90:
            probe_threads = _resolve_short_probe_threads()
            base_cmd = [
                ffprobe, "-v", "error", "-select_streams", "v:0",
                "-count_frames",
                "-show_entries",
                "stream=codec_name,profile,pix_fmt,color_space,color_transfer,color_primaries,width,height,r_frame_rate,avg_frame_rate,nb_read_frames,duration:format=size,bit_rate",
                "-of", "json", video_path,
            ]
            if probe_threads > 1:
                threaded_cmd = base_cmd[:5] + ["-threads", str(probe_threads)] + base_cmd[5:]
                try:
                    dec_raw = subprocess.check_output(
                        threaded_cmd,
                        stderr=subprocess.PIPE,
                        text=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW,
                    )
                except subprocess.CalledProcessError as exc:
                    err_txt = str(exc.stderr or "")
                    if ("Unrecognized option" in err_txt or
                            "Option threads not found" in err_txt or
                            "Failed to set value" in err_txt):
                        dec_raw = subprocess.check_output(
                            base_cmd,
                            text=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW,
                        )
                    else:
                        raise
            else:
                dec_raw = subprocess.check_output(
                    base_cmd,
                    text=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW,
                )
            return json.loads(dec_raw)
        if pkt_count > 90:
            hdr_nb = st0.get("nb_frames")
            if hdr_nb not in (None, "", "N/A") and int(hdr_nb) != pkt_count:
                st0["header_packet_mismatch"] = True
                return info
            if not ffmpeg or not st0.get("time_base"):
                return info
            tb = Fraction(st0["time_base"])

            def _parse_framemd5(proc: subprocess.CompletedProcess[str], allow_mid_seek_mmco: bool) -> tuple[bool, list[int], Fraction, bool]:
                if proc.returncode != 0:
                    return False, [], tb, False
                saw_mmco = False
                prev_mmco = False
                for err_ln in proc.stderr.splitlines():
                    s = err_ln.strip()
                    if not s:
                        continue
                    if allow_mid_seek_mmco and (
                        "mmco: unref short failure" in s or (prev_mmco and "Last message repeated" in s)
                    ):
                        saw_mmco = True
                        prev_mmco = True
                        continue
                    return False, [], tb, False
                out_tb = tb
                pts_list: list[int] = []
                for ln in proc.stdout.splitlines():
                    ln = ln.strip()
                    if not ln:
                        continue
                    if ln.startswith("#"):
                        if ln.startswith("#tb 0:"):
                            out_tb = Fraction(ln.split(":", 1)[1].strip())
                        continue
                    if not ln.startswith("0,"):
                        return False, [], out_tb, saw_mmco
                    cols = ln.split(",")
                    if len(cols) < 4:
                        return False, [], out_tb, saw_mmco
                    pts_list.append(int(cols[2].strip()))
                return True, pts_list, out_tb, saw_mmco

            kf_indices = [idx for idx, p in enumerate(packets) if "K" in str(p.get("flags") or "")]
            last_kf_idx = kf_indices[-1] if kf_indices else 0

            if last_kf_idx > 0:
                head_proc = subprocess.run(
                    [
                        ffmpeg, "-v", "error", "-xerror", "-threads", "0", "-i", video_path,
                        "-map", "0:v:0", "-fps_mode", "passthrough", "-frames:v", "2", "-f", "framemd5", "-",
                    ],
                    capture_output=True, text=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW,
                )
                head_ok, head_pts, _, _ = _parse_framemd5(head_proc, False)
                if not head_ok or len(head_pts) < 2:
                    st0["boundary_decode_empty"] = True
                    return info

            candidate_kfs: list[int] = [last_kf_idx]
            if last_kf_idx > 0:
                prev_kf = kf_indices[-2] if len(kf_indices) >= 2 else 0
                if prev_kf != last_kf_idx:
                    candidate_kfs.append(prev_kf)
                if prev_kf > 0:
                    prev2_kf = kf_indices[-3] if len(kf_indices) >= 3 else 0
                    if prev2_kf != prev_kf:
                        candidate_kfs.append(prev2_kf)
                if candidate_kfs[-1] != 0:
                    candidate_kfs.append(0)

            all_pts_vals = [int(p["pts"]) for p in packets if p.get("pts") not in (None, "N/A")]
            verified_tail = False
            for attempt_idx, start_kf_idx in enumerate(candidate_kfs):
                seek_pkts = packets[start_kf_idx:]
                seek_pts_vals = [int(p["pts"]) for p in seek_pkts if p.get("pts") not in (None, "N/A")]
                if start_kf_idx > 0 and seek_pts_vals:
                    seek_pts = min(seek_pts_vals)
                    seek_sec = max(0.0, float(Fraction(seek_pts, 1) * tb - tb / 4))
                    tail_cmd = [
                        ffmpeg, "-v", "error", "-xerror", "-threads", "0", "-noaccurate_seek", "-ss", f"{seek_sec:.6f}",
                        "-copyts", "-i", video_path, "-map", "0:v:0", "-fps_mode", "passthrough", "-enc_time_base", "demux", "-f", "framemd5", "-",
                    ]
                else:
                    tail_cmd = [
                        ffmpeg, "-v", "error", "-xerror", "-threads", "0",
                        "-copyts", "-i", video_path, "-map", "0:v:0", "-fps_mode", "passthrough", "-enc_time_base", "demux", "-f", "framemd5", "-",
                    ]

                tail_proc = subprocess.run(
                    tail_cmd, capture_output=True, text=True, timeout=60, creationflags=subprocess.CREATE_NO_WINDOW,
                )
                tail_ok, tail_pts, tail_tb, saw_mmco = _parse_framemd5(tail_proc, start_kf_idx > 0)
                if not tail_ok:
                    st0["boundary_decode_empty"] = True
                    return info
                if attempt_idx == 0 and start_kf_idx > 0 and saw_mmco and len(candidate_kfs) > 1:
                    continue

                req_start = 0 if start_kf_idx == 0 else last_kf_idx
                if len(tail_pts) < (pkt_count - req_start):
                    if attempt_idx + 1 < len(candidate_kfs):
                        continue
                    st0["boundary_decode_empty"] = True
                    return info

                pts_matched = True
                if all_pts_vals:
                    if Fraction(max(tail_pts), 1) * tail_tb != Fraction(max(all_pts_vals), 1) * tb:
                        pts_matched = False
                    else:
                        dec_scaled = sorted(Fraction(v, 1) * tail_tb for v in tail_pts)
                        req_scaled = sorted(
                            Fraction(int(p["pts"]), 1) * tb
                            for p in packets[req_start:]
                            if p.get("pts") not in (None, "N/A")
                        )
                        di = 0
                        for rv in req_scaled:
                            while di < len(dec_scaled) and dec_scaled[di] < rv:
                                di += 1
                            if di >= len(dec_scaled) or dec_scaled[di] != rv:
                                pts_matched = False
                                break
                            di += 1
                if pts_matched:
                    verified_tail = True
                    break
                if attempt_idx + 1 >= len(candidate_kfs):
                    st0["tail_pts_mismatch"] = True
                    return info

            if not verified_tail:
                st0["boundary_decode_empty"] = True
                return info
            st0["nb_read_frames"] = str(pkt_count)
            st0["frame_count_mode"] = "packets_plus_final_gop_decode"
        return info
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        return {"exists": vp.is_file(), "probe_error": str(exc)}


def _video_timeline(ffprobe: str, path: Path) -> tuple[list[Fraction], Fraction, Fraction]:
    probe = json.loads(subprocess.check_output([
        ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets",
        "-show_entries", "stream=time_base,duration_ts,start_pts:packet=pts,duration",
        "-of", "json", str(path)], timeout=60, creationflags=subprocess.CREATE_NO_WINDOW))
    stream = probe["streams"][0]
    tick = Fraction(stream["time_base"])
    packets = sorted(
        ((int(pkt["pts"]), int(pkt.get("duration") or 0)) for pkt in probe.get("packets", []) if pkt.get("pts") is not None),
        key=lambda item: item[0],
    )
    times = [pts * tick for pts, _ in packets]
    if not times or any(a >= b for a, b in zip(times, times[1:])):
        raise CaptureError("Missing or nonmonotonic demuxed video timestamps")
    duration = int(stream.get("duration_ts", 0)) * tick
    if not duration:
        duration = times[-1] - times[0] + packets[-1][1] * tick
    return times, duration, tick


def mux_qpc_aligned_audio(
    video_path: str,
    audio_info: dict[str, Any],
    first_video_qpc_us: int,
    *,
    audio_codec: str = "aac",
    audio_bitrate: str = "256k",
) -> bool:
    """Align audio samples to the first delivered video frame and verify coverage + remux before replacing it."""
    ffmpeg, ffprobe = _find_ffmpeg_tool("ffmpeg.exe"), _find_ffmpeg_tool("ffprobe.exe")
    wav_path = audio_info.get("output_path")
    if not ffmpeg or not ffprobe or not wav_path or not Path(wav_path).is_file() or not audio_info.get("frames_written"):
        return False
    if audio_info.get("ok") is False or audio_info.get("active"):
        return False
    codec = (audio_codec or "").strip().lower()
    if not codec or codec == "copy":
        return False
    vp = Path(video_path)
    tmp = vp.with_name(f"{vp.stem}.{uuid.uuid4().hex}.avmux{vp.suffix}")
    try:
        times, duration, tick = _video_timeline(ffprobe, vp)
        aud_probe = json.loads(subprocess.check_output([
            ffprobe, "-v", "error", "-select_streams", "a:0",
            "-show_entries", "stream=sample_rate,duration_ts,time_base", "-of", "json", wav_path,
        ], timeout=15, creationflags=subprocess.CREATE_NO_WINDOW))
        aud_streams = aud_probe.get("streams") or []
        if not aud_streams:
            return False
        a_st = aud_streams[0]
        sample_rate = int(a_st["sample_rate"])
        if sample_rate <= 0:
            return False
        wav_samples = 0
        if a_st.get("duration_ts") is not None and a_st.get("time_base"):
            wav_samples = round(Fraction(int(a_st["duration_ts"])) * Fraction(a_st["time_base"]) * sample_rate)
        reported_samples = int(audio_info.get("frames_written") or 0)
        effective_samples = min(reported_samples, wav_samples) if wav_samples > 0 else reported_samples
        if effective_samples <= 0:
            return False

        delta = int(audio_info.get("start_qpc_us") or 0) - first_video_qpc_us
        samples = round(Fraction(delta * sample_rate, 1_000_000)) if first_video_qpc_us and audio_info.get("start_qpc_us") else 0
        target_end_samples = round(duration * sample_rate)
        last_frame_samples = round((times[-1] - times[0]) * sample_rate)
        aligned_end_samples = samples + effective_samples
        # Refuse to silently mask missing head or truncated tail audio with `adelay` / `apad`!
        max_head_delay_samples = round(Fraction(1, 2) * sample_rate)
        max_tail_pad_samples = max(
            round(Fraction(1, 2) * sample_rate),
            (target_end_samples - last_frame_samples) + round(Fraction(1, 10) * sample_rate),
        )
        if samples > max_head_delay_samples:
            return False
        if aligned_end_samples <= max(0, samples) or (aligned_end_samples + max_tail_pad_samples < target_end_samples):
            return False

        filters = [f"atrim=start_sample={-samples}", "asetpts=PTS-STARTPTS"] if samples < 0 else [f"adelay={samples}S:all=1"]
        filters += ["apad", f"atrim=end_sample={target_end_samples}",
                    f"asetpts=PTS-STARTPTS+({times[0].numerator}/{times[0].denominator})/TB"]
        mux_cmd = [
            ffmpeg, "-y", "-v", "error", "-copyts", "-i", str(vp), "-i", wav_path,
            "-map", "0:v:0", "-map", "1:a:0", "-c:v", "copy",
        ]
        if vp.suffix.lower() in (".mp4", ".mov", ".m4v"):
            mux_cmd += ["-video_track_timescale", str(tick.denominator), "-movie_timescale", "1000000"]
        mux_cmd += ["-af", ",".join(filters), "-c:a", codec]
        if codec in ("aac", "opus", "mp3") and audio_bitrate:
            mux_cmd += ["-b:a", audio_bitrate]
        mux_cmd += ["-avoid_negative_ts", "disabled", str(tmp)]
        subprocess.run(mux_cmd, check=True, timeout=300, creationflags=subprocess.CREATE_NO_WINDOW)
        after, after_duration, _ = _video_timeline(ffprobe, tmp)
        audio = subprocess.check_output([ffprobe, "-v", "error", "-select_streams", "a:0", "-count_packets",
            "-show_entries", "stream=nb_read_packets", "-of", "csv=p=0", str(tmp)], timeout=30, creationflags=subprocess.CREATE_NO_WINDOW)
        if after != times or after_duration != duration or int(audio.strip()) <= 0:
            return False
        os.replace(tmp, vp)
        return True
    except (OSError, KeyError, ValueError, IndexError, CaptureError, subprocess.SubprocessError):
        return False
    finally:
        tmp.unlink(missing_ok=True)


def _norm_path_key(path: str) -> str:
    """Return a canonical case-folded path key so 8.3 short paths match resolved paths."""
    try:
        resolved = os.path.realpath(path)
    except OSError:
        resolved = os.path.abspath(path)
    return os.path.normcase(os.path.abspath(resolved))


def _file_has_audio_stream(video_path: str) -> bool:
    """Directly probe `a:0` (independent of video-only `probe_video_file()`) to detect an existing audio stream."""
    ffprobe = _find_ffmpeg_tool("ffprobe.exe")
    if not ffprobe or not Path(video_path).is_file():
        return False
    try:
        out = subprocess.check_output(
            [ffprobe, "-v", "error", "-select_streams", "a:0", "-show_entries", "stream=codec_name", "-of", "csv=p=0", video_path],
            text=True, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW,
        ).strip()
        return bool(out)
    except (OSError, subprocess.SubprocessError):
        return False


def _mux_and_verify_session_audio(st: dict[str, Any], out_path: str, audio_codec: str = "") -> tuple[bool, str]:
    """Verify session audio status, mux aligned audio into `out_path` with explicit codec, and refresh `st['ffprobe']`."""
    aud_info = st.get("audio")
    if not isinstance(aud_info, dict) or not aud_info.get("ok", False):
        return False, f"Audio capture reported failure: {(aud_info or {}).get('last_error', 'missing_audio_stats')}"
    codec = (audio_codec or str(st.get("audio_codec") or "")).strip().lower()
    if not codec:
        return False, "audio_codec_required_for_mux_delivery: refusing implicit codec selection"
    muxed = mux_qpc_aligned_audio(out_path, aud_info, int(st.get("first_video_qpc_us") or 0), audio_codec=codec)
    st["audio_muxed"] = muxed
    if not muxed:
        return False, "Requested audio mux did not pass coverage, video timeline, and audio-track verification"
    st["ffprobe"] = probe_video_file(out_path)
    return True, ""


def _verify_audio_sidecar(st: dict[str, Any]) -> tuple[bool, str]:
    aud_info = st.get("audio")
    if not isinstance(aud_info, dict):
        return True, ""
    sidecar_p = aud_info.get("sidecar_path")
    if not sidecar_p:
        return True, ""
    sp = Path(sidecar_p)
    if not sp.is_file() or sp.stat().st_size <= 0:
        return False, f"Audio evidence sidecar missing or empty: {sidecar_p}"
    try:
        sc_data = json.loads(sp.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        return False, f"Audio evidence sidecar unreadable ({sidecar_p}): {exc}"
    if not isinstance(sc_data, dict):
        return False, f"Audio evidence sidecar must be a JSON object: {sidecar_p}"
    st_sid = st.get("session_id")
    if "session_id" in sc_data:
        sid = sc_data["session_id"]
        if type(sid) is not int or ("session_id" in st and (type(st_sid) is not int or sid != st_sid)):
            return False, f"Audio evidence sidecar session_id mismatch ({sid} != {st_sid}): {sidecar_p}"
    if "backend" in sc_data:
        backend = sc_data["backend"]
        if (not isinstance(backend, str) or not backend.strip()
                or ("backend" in aud_info and backend != aud_info["backend"])):
            return False, f"Audio evidence sidecar backend mismatch ({backend} != {aud_info.get('backend')}): {sidecar_p}"
    if "ok" in sc_data and not isinstance(sc_data["ok"], bool):
        return False, f"Audio evidence sidecar ok must be a boolean: {sidecar_p}"
    if sc_data.get("ok") is False and aud_info.get("ok") is True:
        return False, f"Audio evidence sidecar reports ok=false despite status ok=true: {sidecar_p}"
    if "output_path" in aud_info and "output_path" in sc_data:
        st_wav, sc_wav = aud_info["output_path"], sc_data["output_path"]
        if (not isinstance(st_wav, str) or not isinstance(sc_wav, str) or bool(st_wav) != bool(sc_wav)
                or (st_wav and _norm_path_key(sc_wav) != _norm_path_key(st_wav))):
            return False, f"Audio evidence sidecar output_path mismatch ({sc_wav} != {st_wav}): {sidecar_p}"
    if "audio_delivery" in sc_data:
        for source in (st, aud_info):
            if "audio_delivery" in source and sc_data["audio_delivery"] != source["audio_delivery"]:
                return False, f"Audio evidence sidecar audio_delivery mismatch: {sidecar_p}"
    return True, ""


def _verify_native_wav_deliverables(st: dict[str, Any]) -> tuple[bool, str]:
    aud_info = st.get("audio")
    if not isinstance(aud_info, dict):
        return False, "Missing audio status metadata for session_audio=True"
    if not aud_info.get("ok", False):
        return False, f"Audio capture reported failure: {aud_info.get('last_error', 'unknown_audio_error')}"
    if aud_info.get("silent_due_to_session_mute") and not (aud_info.get("ok") is True and st.get("allow_session_mute") is True):
        return False, "Audio capture detected silent_due_to_session_mute: game stopped upstream render packets under session mute"

    ok_sc, err_sc = _verify_audio_sidecar(st)
    if not ok_sc:
        return False, err_sc

    tracks = aud_info.get("tracks") or []
    wav_paths: list[str] = []
    if tracks:
        for tr in tracks:
            wp = tr.get("wav_path")
            if wp:
                wav_paths.append(str(wp))
    if (not tracks or aud_info.get("explicit_mix_generated") is True) and aud_info.get("output_path"):
        wav_paths.append(str(aud_info["output_path"]))

    # A derived mix is an independent deliverable even when the source tracks exist.
    wav_paths = list({_norm_path_key(wp): wp for wp in wav_paths}.values())
    if not wav_paths:
        return False, "No native WAV output path reported for session audio"

    for wp in wav_paths:
        p = Path(wp)
        if not p.is_file() or p.stat().st_size < 80:
            return False, f"Native WAV deliverable missing or truncated: {wp}"
        if not _file_has_audio_stream(wp):
            return False, f"ffprobe failed to verify audio stream in native WAV: {wp}"
    return True, ""


def _verify_session_audio_deliverables(st: dict[str, Any], out_path: str) -> tuple[bool, str]:
    """Unified audio deliverable verification for `record`, `stop`, and `wait` (zero implicit preset codec!)."""
    if not st.get("session_audio"):
        return True, ""
    aud_info = st.get("audio") or {}
    if isinstance(aud_info, dict) and aud_info.get("silent_due_to_session_mute") and not (
        aud_info.get("ok") is True and st.get("allow_session_mute") is True
    ):
        return False, "Audio capture detected silent_due_to_session_mute"

    # Native status only selects this backend for an opted-in session with no live render stream.
    if isinstance(aud_info, dict) and aud_info.get("backend") == "video_only":
        st["audio_muxed"] = False
        if aud_info.get("ok") is not True or st.get("allow_video_only_on_audio_unavailable", True) is not True:
            return False, "Audio capture did not authorize a successful video_only fallback"
        return _verify_audio_sidecar(st)

    has_embedded_audio = _file_has_audio_stream(out_path)
    raw_delivery = str(st.get("audio_delivery") or "").strip().lower()
    if not raw_delivery:
        # Backward-compat with pre-v1.3 status mocks where an already-muxed realtime MP4 has no `audio_delivery` key.
        raw_delivery = "mux" if has_embedded_audio else "wav"

    if raw_delivery == "wav":
        if has_embedded_audio:
            st["audio_muxed"] = True
        else:
            st["audio_muxed"] = False
        ok_wav, err_wav = _verify_native_wav_deliverables(st)
        st["audio_wav_verified"] = ok_wav
        return ok_wav, err_wav

    # Explicit `mux` or `both`
    if has_embedded_audio:
        st["audio_muxed"] = True
        if raw_delivery == "both":
            ok_wav, err_wav = _verify_native_wav_deliverables(st)
            st["audio_wav_verified"] = ok_wav
            return ok_wav, err_wav
        return _verify_audio_sidecar(st)

    # Embedded audio not yet present: only loopback QPC mux fallback runs host-side (requiring explicit audio_codec
    # AND explicit allow_unverified_audio_mux when status carries Tier 3 / unverified film_sync metadata!).
    is_loopback_fallback = (st.get("pacing_mode") == "realtime") or (
        isinstance(aud_info, dict) and aud_info.get("backend") == "process_loopback"
    )
    if is_loopback_fallback:
        explicit_unverified = isinstance(aud_info, dict) and (
            aud_info.get("film_sync_verified") is False or aud_info.get("tier") == "tier3_wallclock_reference"
        )
        if explicit_unverified and not st.get("allow_unverified_audio_mux"):
            return False, "refused_mux_of_unverified_audio_tier: allow_unverified_audio_mux is required for Tier 3 mux"
        ok_m, err_m = _mux_and_verify_session_audio(st, out_path)
        if not ok_m:
            return False, err_m
        if raw_delivery == "both":
            ok_wav, err_wav = _verify_native_wav_deliverables(st)
            st["audio_wav_verified"] = ok_wav
            return ok_wav, err_wav
        return _verify_audio_sidecar(st)

    return False, f"Requested audio_delivery='{raw_delivery}' did not produce embedded audio stream in {out_path}"


def generate_contact_sheet(
    video_path: str,
    out_jpg: str | None = None,
    cols: int = 4,
    rows: int = 4,
    probe_info: dict[str, Any] | None = None,
) -> str | None:
    """Generate a single timestamped NxM JPEG grid reusing `probe_info` and spanning exact frame 0 .. N-1!"""
    ffmpeg = _find_ffmpeg_tool("ffmpeg.exe")
    if not ffmpeg or not Path(video_path).is_file():
        return None

    info = probe_info if probe_info is not None else probe_video_file(video_path)
    streams = info.get("streams") or []
    if not streams:
        return None
    st = streams[0]
    total_frames = int(st.get("nb_read_frames") or 0)
    if total_frames <= 0:
        return None

    grid_n = max(1, cols * rows)
    if total_frames <= grid_n:
        indices = list(range(total_frames))
    else:
        indices = sorted({round(i * (total_frames - 1) / (grid_n - 1)) for i in range(grid_n)})

    select_expr = "+".join(f"eq(n\\,{idx})" for idx in indices)
    dest = out_jpg or str(Path(video_path).with_suffix(".contact_sheet.jpg"))

    font_candidates = [
        Path(os.environ.get("WINDIR", r"C:\Windows")) / "Fonts" / "consola.ttf",
        Path(os.environ.get("WINDIR", r"C:\Windows")) / "Fonts" / "arial.ttf",
    ]
    font_arg = ""
    for fc in font_candidates:
        if fc.is_file():
            escaped_font = fc.as_posix().replace(":", r"\:")
            font_arg = f"fontfile='{escaped_font}':"
            break

    draw_part = (
        f"drawtext={font_arg}text='f=%{{n}} t=%{{pts\\:hms}}':x=8:y=8:fontsize=16:fontcolor=white:box=1:boxcolor=black@0.65,"
        if font_arg else ""
    )
    vf = (
        f"select='{select_expr}',"
        f"scale=480:-2,"
        f"{draw_part}"
        f"tile={cols}x{rows}"
    )
    res = subprocess.run(
        [ffmpeg, "-y", "-hide_banner", "-loglevel", "error", "-threads", "0", "-i", video_path, "-vf", vf, "-fps_mode", "passthrough", "-frames:v", "1", "-q:v", "3", dest],
        check=False, timeout=120, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    if res.returncode != 0 or not Path(dest).is_file():
        subprocess.run(
            [ffmpeg, "-y", "-hide_banner", "-loglevel", "error", "-threads", "0", "-i", video_path, "-vf", vf, "-vsync", "0", "-frames:v", "1", "-q:v", "3", dest],
            check=False, timeout=120, creationflags=subprocess.CREATE_NO_WINDOW,
        )
    return dest if Path(dest).is_file() else None


def _emit_rpc_result(res: dict[str, Any]) -> int:
    ok = bool(res.get("ok", False))
    stream = sys.stdout if ok else sys.stderr
    print(json.dumps(res, indent=2, ensure_ascii=False), file=stream)
    return 0 if ok else 1


def _parse_source_size_arg(text: str) -> tuple[int, int]:
    raw = (text or "").strip()
    m = re.fullmatch(r"(\d+)\s*[xX]\s*(\d+)", raw)
    if not m:
        raise CaptureError(f"invalid_source_size: expected WxH (e.g. 3840x2160), got '{text}'")
    w, h = int(m.group(1)), int(m.group(2))
    if w < 64 or h < 64 or w > 8192 or h > 8192 or (w & 1) != 0 or (h & 1) != 0 or (w * h > 8192 * 4320):
        raise CaptureError(
            f"invalid_source_size: {w}x{h} must be positive even dimensions within 8192x4320"
        )
    return w, h


def _parse_positive_int_dim(val: Any, min_dim: int = 16) -> int | None:
    if isinstance(val, bool) or val is None:
        return None
    if isinstance(val, int):
        return val if val >= min_dim else None
    return None


def _parse_ffprobe_dim(val: Any, min_dim: int = 16) -> int | None:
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


def _parse_source_requested_pair(src: Any, min_dim: int = 16) -> tuple[int, int] | None:
    if not isinstance(src, dict):
        return None
    req = src.get("requested")
    if isinstance(req, (list, tuple)) and len(req) == 2:
        w = _parse_positive_int_dim(req[0], min_dim=min_dim)
        h = _parse_positive_int_dim(req[1], min_dim=min_dim)
        if w is not None and h is not None:
            return (w, h)
    return None


def _verify_completed_session(
    st: dict[str, Any],
    expected_session_id: int | None,
    out_path: str | None,
    min_mtime_ns: int | None = None,
    expected_source_size: tuple[int, int] | None = None,
    expected_output_size: tuple[int, int] | None = None,
) -> tuple[bool, str]:
    """Strict session and deliverable verification:
    Requires `state == completed`, `session_id` match, target `output_path` identity,
    exact frame parity (`ffprobe.nb_read_frames == encoded_frames == expected_frames`),
    and source/output dimension verification when requested or reported.
    """
    if expected_session_id is not None and st.get("session_id") != expected_session_id:
        return False, f"Session ID mismatch (expected {expected_session_id}, got {st.get('session_id')})"
    if st.get("recording") or st.get("state") != "completed":
        return False, f"Session did not reach completed state (state={st.get('state')}, stop_reason={st.get('stop_reason')}, last_error={st.get('last_error')})"
    if not st.get("ok", False):
        return False, f"Capture failed: {st.get('stop_reason')} ({st.get('last_error')})"
    if st.get("host_deadline_reached") and st.get("stop_reason") not in ("max_frames_reached", "max_duration_reached", "auto_idle_detected"):
        return False, (
            f"Host wait deadline reached before requested capture target completed "
            f"(stop_reason={st.get('stop_reason')}, encoded_frames={int(st.get('encoded_frames') or 0)}); "
            f"partial output preserved at {out_path or st.get('output_path', '')}"
        )

    enc_frames = int(st.get("encoded_frames") or 0)
    exp_frames = int(st.get("expected_frames") if st.get("expected_frames") is not None else enc_frames)
    if enc_frames <= 0:
        return False, f"Zero frames encoded (stop_reason={st.get('stop_reason')}, last_error={st.get('last_error')})"
    if exp_frames > 0 and enc_frames != exp_frames:
        return False, f"Encoded frame count ({enc_frames}) != expected accepted frames ({exp_frames})"

    src_any = st.get("source")
    if expected_source_size is None:
        derived_source_size = _parse_source_requested_pair(src_any, min_dim=16)
        if derived_source_size is not None:
            expected_source_size = derived_source_size

    if out_path:
        p = Path(out_path)
        if not p.is_file() or p.stat().st_size <= 0:
            return False, f"Output video {out_path} missing or empty"
        st_out = st.get("output_path")
        if st_out and _norm_path_key(st_out) != _norm_path_key(out_path):
            return False, f"Output path mismatch (status reported {st_out}, expected {out_path})"
        if min_mtime_ns is not None and p.stat().st_mtime_ns < min_mtime_ns:
            return False, f"Output file {out_path} predates current session (stale file)"
        streams = (st.get("ffprobe") or {}).get("streams") or []
        if not streams:
            return False, f"ffprobe found no video stream in {out_path}"
        nb_read = int(streams[0].get("nb_read_frames") or 0)
        if nb_read <= 0:
            return False, f"Output video {out_path} contains 0 decodable frames"
        if nb_read != enc_frames:
            return False, f"Decoded frame count ({nb_read}) != encoded_frames ({enc_frames}) in {out_path}"

        st_ow = _parse_positive_int_dim(st.get("output_width"), min_dim=16)
        st_oh = _parse_positive_int_dim(st.get("output_height"), min_dim=16)
        ds_raw = st.get("downscale_factor") if st.get("downscale_factor") is not None else st.get("downscale")
        is_downscaled = (
            isinstance(ds_raw, (int, float))
            and not isinstance(ds_raw, bool)
            and ds_raw > 1
        )
        eff_expected_output_size = expected_output_size
        if eff_expected_output_size is None and expected_source_size is not None:
            if st_ow is not None and st_oh is not None:
                eff_expected_output_size = (st_ow, st_oh)
            elif not is_downscaled:
                eff_expected_output_size = (expected_source_size[0] & ~1, expected_source_size[1] & ~1)

        if eff_expected_output_size is not None:
            want_ow, want_oh = eff_expected_output_size
            got_ow = int(streams[0].get("width") or 0)
            got_oh = int(streams[0].get("height") or 0)
            if (got_ow, got_oh) != (want_ow, want_oh):
                return False, f"Output video dimensions ({got_ow}x{got_oh}) != expected ({want_ow}x{want_oh}) in {out_path}"
        elif st_ow is not None and st_oh is not None:
            got_ow_opt = _parse_ffprobe_dim(streams[0].get("width"), min_dim=1)
            got_oh_opt = _parse_ffprobe_dim(streams[0].get("height"), min_dim=1)
            if got_ow_opt is not None and got_oh_opt is not None and (got_ow_opt, got_oh_opt) != (st_ow, st_oh):
                return False, f"Output video dimensions ({got_ow_opt}x{got_oh_opt}) != expected ({st_ow}x{st_oh}) in {out_path}"

    if isinstance(src_any, dict) and src_any.get("restore_pending") is True:
        return False, "Window session restore still pending after capture completion"

    if expected_source_size is not None:
        exp_w, exp_h = expected_source_size
        if st.get("stop_reason") == "source_size_mismatch":
            return False, f"Capture stopped due to source_size_mismatch ({st.get('last_error')})"
        src = st.get("source")
        if not isinstance(src, dict):
            return False, "Missing source verification block in final status for requested --source-size"
        if src.get("source_size_verified") is not True:
            return False, f"Requested source_size {exp_w}x{exp_h} was not verified (source={src})"
        mm_cnt = int(src.get("source_size_mismatch_count") or 0)
        if mm_cnt > 0:
            return False, f"Detected {mm_cnt} source_size_mismatch frame(s) (first_mismatch_frame={src.get('first_mismatch_frame')})"
        fw, fh = int(src.get("first_source_width") or 0), int(src.get("first_source_height") or 0)
        lw, lh = int(src.get("last_source_width") or 0), int(src.get("last_source_height") or 0)
        if (fw, fh) != (exp_w, exp_h) or (lw, lh) != (exp_w, exp_h):
            return False, f"Observed source size first={fw}x{fh}, last={lw}x{lh} != requested {exp_w}x{exp_h}"
    return True, ""


def run_doctor(pid: int | None, pipe: str | None) -> dict[str, Any]:
    report: dict[str, Any] = {
        "ffmpeg": _find_ffmpeg_tool("ffmpeg.exe"),
        "ffprobe": _find_ffmpeg_tool("ffprobe.exe"),
        "gpus": query_gpu_vram_status(),
        "running_games": discover_ue_game_processes(),
        "issues": [],
        "recommendations": [],
    }

    if not report["ffmpeg"]:
        report["issues"].append("CRITICAL: ffmpeg.exe not found. Set UECAP_FFMPEG_PATH or install FFmpeg.")

    for g in report["gpus"]:
        free_mib = g.get("vram_free_mib")
        if free_mib is not None and free_mib < 2800:
            report["issues"].append(
                f"LOW_FREE_VRAM ({free_mib:.0f} MiB free on {g['name']}): close background GPU renderers "
                "or use `--low-vram` / `agent_fast` / `low_vram_safe` profile to avoid 4K D3D12 DeviceRemoved."
            )

    target_game = report["running_games"][0] if len(report["running_games"]) == 1 else None
    if target_game:
        cmdline_lower = (target_game.get("cmdline") or "").lower()
        if "-usefixedtimestep" in cmdline_lower:
            report["issues"].append(
                "CLI_FIXED_TIMESTEP_TRAP: Game was launched with `-UseFixedTimeStep`, which locks UE5 Shipping "
                "to 1/30s (0.0333s) and ignores `GEngine->FixedFrameRate=60` (causing 2x fast-forward)! Relaunch without `-UseFixedTimeStep`."
            )
        report["engine_ini_overrides"] = audit_local_engine_ini(target_game.get("project"))

    if pipe or pid or target_game:
        try:
            p_name, _ = resolve_pipe(pid, pipe)
            st = pipe_rpc(p_name, {"op": "status"}, timeout_s=4.0)
            report["plugin_status"] = st
            caps = st.get("gpu_capabilities") or {}
            if caps.get("vram_budget_mib"):
                report["active_adapter_dxgi_budget"] = {
                    "gpu_name": st.get("gpu_name"),
                    "vram_total_mib": caps.get("vram_mib"),
                    "dxgi_budget_mib": caps.get("vram_budget_mib"),
                    "dxgi_usage_mib": caps.get("vram_usage_mib"),
                }
            report["hardware_encoders"] = pipe_rpc(p_name, {"op": "probe_encoders"}, timeout_s=12.0)
        except Exception as exc:
            report["plugin_connection_note"] = str(exc)

    return report


def main(argv: list[str] | None = None) -> int:
    # argparse can quote any token (including abbreviated options and values
    # parsed as positionals). Never format its raw error for an env-bearing argv.
    args = list(sys.argv[1:] if argv is None else argv)
    sensitive = any(
        token.startswith("--") and len(token) > 2 and flag.startswith(token.partition("=")[0])
        for token in args for flag in ("--launch-env", "--launch-unset-env")
    )

    class LaunchParser(argparse.ArgumentParser):
        def error(self, message):
            if sensitive:
                message = ("invalid arguments (values hidden). Place --launch-env KEY=VALUE "
                           "and --launch-unset-env KEY before the subcommand")
            super().error(message)

    ap = LaunchParser(prog="uecap_agent", description="UE4SS Universal Capture Agent Controller")
    ap.add_argument("--pid", type=int, help="Target game PID (auto-discovered if omitted)")
    ap.add_argument("--pipe", help=r"Explicit Named Pipe path (e.g. \\.\pipe\ue4ss_capture_1234)")
    ap.add_argument("--launch-mode", choices=["attach", "background", "foreground"], default="attach",
                    help="Attach to running process, or launch --exe in background (zero focus steal) or foreground")
    ap.add_argument("--exe", help="Game executable path when --launch-mode is background or foreground")
    ap.add_argument("--launch-args", default="", help="Optional command-line arguments when launching --exe")
    ap.add_argument("--unfocused-guard", dest="launch_unfocused_guard", action="store_true", help="Enable UECAP_UNFOCUSED_GUARD=1 when launching --exe so the game cannot steal focus or lock the cursor while unfocused")
    ap.add_argument(
        "--launch-env",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help="Set an environment variable for the launched process (repeatable; last value wins)",
    )
    ap.add_argument(
        "--launch-unset-env",
        action="append",
        default=[],
        metavar="KEY",
        help="Remove an inherited environment variable before applying --launch-env (repeatable)",
    )
    ap.add_argument("--steam-app-id", default="", help="Explicit SteamAppId/SteamGameId/SteamOverlayGameId override")
    ap.add_argument("--wait-pipe", type=float, default=45.0, help="Seconds to wait for UECapture pipe when launching --exe")
    ap.add_argument("--no-sound", action="store_true", help="Pass -nosound when launching --exe (forbidden with audio capture)")
    ap.add_argument("--mute-boot", action="store_true", help="WASAPI mute process tree during boot/prep (conflicts with --capture-audio)")
    ap.add_argument("--keep-boot-mute", action="store_true",
                    help="With --mute-boot, retain mute after a successful RPC until mute-process --mode restore. "
                         "Conflicts with --mute-until-record. Unsupported for doctor, mute-process, record, stop and wait.")
    ap.add_argument("--mute-until-record", action="store_true", help="WASAPI mute during boot/prep and restore before recording")

    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("doctor", help="Audit GPU VRAM, DXGI budget, hardware encoders, CLI flags, and Engine.ini CVars")
    sub.add_parser("status", help="Query live SwapChain RHI, resolution, pixel format, FPS, and capture counters")
    sub.add_parser("probe", help="Probe available hardware encoders (NVENC / AMF / QSV / MF / CPU)")
    sub.add_parser("monitors", help="List active display monitors, virtual desktop rects, DPI, and HDR state")

    p_win = sub.add_parser("window-ctl", help="Query or adjust game window occlusion state without stealing focus")
    p_win.add_argument("--mode", choices=["query", "keep", "unocclude_bottom", "unocclude_noactivate", "restore"], default="query")
    p_win.add_argument("--force-if-foreground", action="store_true")
    p_win.add_argument("--unfocused-guard", dest="window_unfocused_guard", action=argparse.BooleanOptionalAction, default=None, help="Enable or disable runtime unfocused input/focus-steal guard")

    p_mute = sub.add_parser("mute-process", help="Query, apply, or restore WASAPI ISimpleAudioVolume mute for process tree")
    p_mute.add_argument("--mode", choices=["query", "mute", "unmute", "restore"], default="query")

    p_astart = sub.add_parser("audio-start", help="Start isolated WASAPI Process-Tree Loopback WAV capture")
    p_astart.add_argument("-o", "--output", required=True, help="Output .wav path")
    p_astart.add_argument("--duration", type=float, default=3600.0)
    p_astart.add_argument("--start-timeout", type=float, default=None,
                          help="Start RPC deadline in seconds (default: 30s cold-start budget)")

    sub.add_parser("audio-stop", help="Stop Process-Tree Loopback WAV capture and return QPC sync stats")
    sub.add_parser("audio-status", help="Query Process-Tree Loopback WAV capture stats")

    p_cam = sub.add_parser("camera-ctl", help="Configure optional CameraActor lock / follow / tripod controller")
    p_cam.add_argument("--json", default="", help="Full camera_ctl JSON payload")
    p_cam.add_argument("--mode", default="", help="keep | native_seq | restore | tripod | wide | fixed | follow")
    p_cam.add_argument("--wait-ms", type=int, default=3000)

    p_seq = sub.add_parser("sequence-ctl", help="Configure optional LevelSequence playback ranges")
    p_seq.add_argument("--json", required=True, help="sequence_playback_ranges JSON array or object payload")
    p_seq.add_argument("--wait-ms", type=int, default=3000)

    p_trig = sub.add_parser("trigger-timeline", help="Manually trigger armed camera_ctl keyframe timeline")
    p_trig.add_argument("--source", default="manual")
    p_trig.add_argument("--wait-ms", type=int, default=3000)

    sub.add_parser("camera-status", help="Query CameraSequencerController status")

    p_rcam = sub.add_parser("restore-camera", help="LIFO restore camera_ctl overrides")
    p_rcam.add_argument("--wait-ms", type=int, default=3000)

    p_rall = sub.add_parser("restore-all", help="LIFO restore all CameraSequencerController and EngineGT overrides")
    p_rall.add_argument("--wait-ms", type=int, default=3000)

    p_start = sub.add_parser("start", help="Start non-blocking background capture")
    p_rec = sub.add_parser("record", help="Start capture, wait for final completion, verify parity, and emit contact sheet")

    for p in (p_start, p_rec):
        p.add_argument("-o", "--output", required=True, help="Output .mp4 / .mkv path")
        p.add_argument("--fps", type=float, default=60.0, help="Target output video FPS (default: 60)")
        p.add_argument("--codec", choices=["auto", "hevc", "h264", "av1"], default="auto")
        p.add_argument("--chroma", choices=["420", "422", "444"], default="420")
        p.add_argument("--quality-mode", choices=["turbo_ull", "balanced", "master_uhq"], default="balanced")
        p.add_argument("--encoder", default="auto", help="auto | nvenc | amf | qsv | mf | software | exact codec")
        p.add_argument("--no-zero-copy", action="store_true", help="Disable In-VRAM Zero-Copy and force Readback pipe")
        p.add_argument("--split-strips", type=int, choices=[0, 2, 3, 4], default=0)
        p.add_argument("--pacing", choices=["every_present", "game_tick", "realtime"], default="every_present")
        p.add_argument("--duration", type=float, default=0.0, help="Auto-stop after N video seconds (0 = manual stop)")
        p.add_argument("--max-frames", type=int, default=0, help="Auto-stop after exact frame count")
        p.add_argument("--skip-initial", type=int, default=0, help="Skip initial N frames")
        p.add_argument("--trigger-on-motion", action="store_true")
        p.add_argument("--stop-on-idle", type=int, default=0)
        p.add_argument("--downscale", type=int, choices=[1, 2], default=1)
        p.add_argument("--source-size", default=None, help="Require actual SwapChain capture source size WxH (e.g. 3840x2160 or 7680x4320); fails closed on mismatch")
        p.add_argument("--monitor", default=None, help="Display routing target: auto | current | <monitor_id> | \\\\.\\DISPLAYx")
        p.add_argument("--engine-ack-timeout-ms", type=int, default=None, help="GameThread/source-size handshake timeout in ms (default: 5000, or 15000 with --source-size)")
        p.add_argument("--qp", type=int, default=20)
        p.add_argument("--cq", type=int, help="Alias for --qp / VBR constant quality target")
        p.add_argument("--preset", default="", help="Optional explicit HW encoder preset (e.g. p1..p7)")
        p.add_argument("--rc", choices=["", "constqp", "vbr", "cbr"], default="")
        p.add_argument("--bitrate-kbps", type=int, default=0)
        p.add_argument("--maxrate-kbps", type=int, default=0)
        p.add_argument("--multipass", choices=["", "disabled", "qres", "fullres"], default="")
        p.add_argument("--bframes", type=int, default=-1)
        p.add_argument("--spatial-aq", dest="spatial_aq", action="store_true", default=None)
        p.add_argument("--no-spatial-aq", dest="spatial_aq", action="store_false")
        p.add_argument("--temporal-aq", action="store_true", default=None)
        p.add_argument("--faststart", action="store_true", help="Emit +faststart MP4 instead of fragmented MP4")
        p.add_argument("--window-mode", choices=["keep", "unocclude_bottom", "unocclude_noactivate"], default="keep")
        p.add_argument("--restore-window", action="store_true")
        p.add_argument("--capture-audio", action="store_true", help="Capture deterministic upstream or Process-Tree WASAPI audio")
        p.add_argument("--audio-wav", default="", help="Optional explicit master .wav path for session audio")
        p.add_argument("--audio-mode", choices=["auto", "deterministic", "realtime", "calibration"], default="auto",
                       help="Audio backend policy: auto | deterministic | realtime | calibration")
        p.add_argument("--audio-max-tier", choices=["", "tier1", "tier2", "tier3"], default="",
                       help="Maximum accepted audio honesty tier (tier1 | tier2 | tier3)")
        p.add_argument("--audio-delivery", choices=["wav", "mux", "both"], default="wav",
                       help="Audio deliverable mode: wav (default raw master, no preset codec) | mux | both")
        p.add_argument("--audio-codec", default="",
                       help="Explicit audio codec required when --audio-delivery is mux or both (e.g. alac, flac, pcm_s24le, pcm_f32le, aac)")
        p.add_argument("--audio-mix-policy", choices=["native_tracks", "explicit_mix"], default="native_tracks",
                       help="Multi-stream policy: native_tracks (default lossless split) | explicit_mix (anti-aliased FIR)")
        p.add_argument("--audio-mix-rate", type=int, default=0, help="Target sample rate when --audio-mix-policy explicit_mix")
        p.add_argument("--audio-mix-channels", type=int, default=0, help="Target channel count when --audio-mix-policy explicit_mix")
        p.add_argument("--no-suppress-speakers", action="store_true",
                       help="Disable per-stream hardware speaker silence suppression during deterministic capture")
        p.add_argument("--allow-video-only-on-audio-unavailable", action="store_true",
                       help="Gracefully produce video_only sidecar instead of failing when no active render stream exists")
        p.add_argument("--allow-session-mute", action="store_true",
                       help="Allow --mute-boot/session-mute with upstream deterministic capture (still audited for game-stopped upstream packets)")
        p.add_argument("--allow-unverified-audio-mux", action="store_true",
                       help="Explicitly allow muxing Tier 2 / Tier 3 audio when --audio-delivery mux/both is requested")
        p.add_argument("--engine-opts-json", default="", help="Optional reversible GameThread options JSON")
        p.add_argument("--clear-camera-fade", choices=["false", "true", "force_clear", "assert_not_fading"], default="",
                       help="Camera fade policy: false | true/assert_not_fading | force_clear")
        p.add_argument("--camera-ctl-json", default="", help="Optional session-scoped camera_ctl JSON config")
        p.add_argument("--sequence-ranges-json", default="", help="Optional session-scoped sequence_playback_ranges JSON array")
        p.add_argument("--restore-mute", action="store_true", help="Restore saved WASAPI mute state after session")
        p.add_argument("--low-vram", action="store_true")
        p.add_argument("--no-10bit", action="store_true")
        p.add_argument("--preserve-hdr10", action="store_true", help="Preserve native ST.2084 PQ BT.2020 when SwapChain is HDR10")
        p.add_argument("--source-color-space", choices=["auto", "sdr", "hdr10_pq", "scrgb"], default="auto",
                       help="Source swapchain color space (auto uses explicit SetColorSpace1 / UE HDR CVars)")
        p.add_argument("--start-timeout", type=float, default=None,
                       help="Start RPC deadline in seconds (default: >= 60s cold-start budget)")
        p.add_argument("--request-id", default="",
                       help="Optional caller-generated request_id for idempotent start & ownership reconciliation")
        p.add_argument("--contact-sheet", action="store_true")

    p_stop = sub.add_parser("stop", help="Stop active capture, flush GPU ring, and verify output")
    p_stop.add_argument("--timeout", type=float, default=30.0, help="Native stop drain budget in seconds (default: 30)")
    p_stop.add_argument("--expected-session-id", type=int, help="Only stop this session ID")
    p_stop.add_argument("--expected-request-id", help="Only stop the matching start request")
    p_stop.add_argument("--restore-mute", action="store_true", help="Restore saved WASAPI mute state for target PID")
    p_stop.add_argument("--contact-sheet", action="store_true")

    p_wait = sub.add_parser("wait", help="Wait until active capture finishes over Named Pipe")
    p_wait.add_argument("--timeout", type=float, default=300.0)
    p_wait.add_argument("--restore-mute", action="store_true", help="Restore saved WASAPI mute after the session ends")
    p_wait.add_argument("--contact-sheet", action="store_true")

    ns = ap.parse_args(args)
    mute_snapshot: dict[tuple[str, str, int], bool] = {}
    launch_cmdline = ns.launch_args or ""

    try:
        if ns.keep_boot_mute:
            if not ns.mute_boot:
                raise CaptureError("--keep-boot-mute requires --mute-boot")
            if ns.mute_until_record:
                raise CaptureError("--keep-boot-mute conflicts with --mute-until-record")
            if ns.cmd in ("doctor", "mute-process", "record", "stop", "wait"):
                raise CaptureError(f"--keep-boot-mute is unsupported for {ns.cmd}")

        if ns.launch_env or ns.launch_unset_env:
            if ns.cmd in ("doctor", "mute-process"):
                raise CaptureError(
                    f"--launch-env and --launch-unset-env are not supported "
                    f"with {ns.cmd}, which does not launch a process"
                )
            if ns.launch_mode not in ("background", "foreground") or not ns.exe or not ns.exe.strip():
                raise CaptureError(
                    "--launch-env and --launch-unset-env require "
                    "--launch-mode background or foreground and --exe"
                )
            _parse_launch_env(ns.launch_env, ns.launch_unset_env)

        if ns.cmd in ("start", "record"):
            if getattr(ns, "source_size", None) is not None:
                _parse_source_size_arg(ns.source_size)
            if getattr(ns, "monitor", None) is not None and not str(ns.monitor).strip():
                raise CaptureError("invalid_monitor: expected auto, current, <monitor_id>, or \\\\.\\DISPLAYx")
            _enc_val = (getattr(ns, "encoder", "") or "").strip().lower()
            _known_encoders = {
                "", "auto", "zerocopy",
                "nvenc", "h264_nvenc", "hevc_nvenc", "av1_nvenc",
                "amf", "h264_amf", "hevc_amf", "av1_amf",
                "qsv", "h264_qsv", "hevc_qsv", "av1_qsv",
                "mf", "h264_mf", "hevc_mf", "av1_mf",
                "software", "cpu", "libx264", "libx265",
            }
            if _enc_val not in _known_encoders:
                raise CaptureError(
                    f"unsupported_encoder: '{ns.encoder}' is not a supported encoder "
                    "(supported: auto, zerocopy, nvenc, amf, qsv, mf, software, cpu, "
                    "h264/hevc/av1_{nvenc,amf,qsv,mf}, libx264, libx265)"
                )
            if bool(getattr(ns, "capture_audio", False)):
                _mix_ch = int(getattr(ns, "audio_mix_channels", 0) or 0)
                if _mix_ch not in (0, 1, 2, 4, 6, 8):
                    raise CaptureError(
                        f"unsupported_audio_mix_channels: {_mix_ch} has no defined channel layout "
                        "(supported: 0/auto, 1, 2, 4, 6, 8)"
                    )

        if ns.cmd == "doctor":
            print(json.dumps(run_doctor(ns.pid, ns.pipe), indent=2, ensure_ascii=False))
            return 0

        if ns.cmd == "mute-process":
            pipe_pid: int | None = None
            if ns.pipe:
                pipe_pid = _extract_pid_from_pipe(ns.pipe)
                if pipe_pid is None and ns.pid is not None:
                    st_probe = pipe_rpc(ns.pipe, {"op": "status"}, timeout_s=2.0)
                    if isinstance(st_probe.get("pid"), int) and st_probe["pid"] > 0:
                        pipe_pid = int(st_probe["pid"])
                if ns.pid is not None:
                    if pipe_pid is None:
                        raise CaptureError(
                            f"Cannot verify that --pipe {ns.pipe} serves --pid {ns.pid}: pipe status reported no pid"
                        )
                    if pipe_pid != ns.pid:
                        raise CaptureError(f"--pid {ns.pid} conflicts with --pipe target PID {pipe_pid} ({ns.pipe})")
            target_pid = pipe_pid or ns.pid
            if not target_pid:
                pipe_hint, proc_info = resolve_pipe(ns.pid, ns.pipe)
                target_pid = (proc_info or {}).get("pid") or _extract_pid_from_pipe(pipe_hint)
                if not target_pid:
                    try:
                        st_probe = pipe_rpc(pipe_hint, {"op": "status"}, timeout_s=2.0)
                        if isinstance(st_probe.get("pid"), int) and st_probe["pid"] > 0:
                            target_pid = int(st_probe["pid"])
                    except Exception:
                        pass
            if not target_pid:
                raise CaptureError("Could not determine target PID for mute-process")
            if ns.mode == "query":
                res_m: Any = {"ok": True, "pid": target_pid, "sessions": query_process_audio_mute(target_pid)}
            elif ns.mode in ("mute", "unmute"):
                changed = _change_saved_mute(target_pid, ns.mode == "mute")
                res_m = {"ok": True, "pid": target_pid, "mode": ns.mode, "sessions": changed or []}
                if changed is None:
                    res_m["skipped_audio_capture_active"] = True
            else:
                stats = _restore_saved_mute(target_pid, explicit=True)
                res_m = {"ok": True, "pid": target_pid, "mode": "restore", **stats}
            print(json.dumps(res_m, indent=2, ensure_ascii=False))
            return 0

        if getattr(ns, "start_timeout", None) is not None and ns.start_timeout <= 0:
            raise CaptureError("--start-timeout must be greater than 0")

        wants_audio_precheck = (ns.cmd == "audio-start") or (ns.cmd in ("start", "record") and bool(getattr(ns, "capture_audio", False)))
        eff_audio_mode = "realtime" if ns.cmd == "audio-start" else getattr(ns, "audio_mode", "auto")
        eff_pacing = "realtime" if ns.cmd == "audio-start" else getattr(ns, "pacing", "every_present")
        eff_allow_sess_mute = False if ns.cmd == "audio-start" else bool(getattr(ns, "allow_session_mute", False))
        if ns.cmd in ("start", "record") and bool(getattr(ns, "capture_audio", False)):
            _validate_audio_delivery_options(ns.output, ns.audio_delivery, ns.audio_codec, getattr(ns, "audio_wav", "") or "")
            mode_low = (ns.audio_mode or "auto").strip().lower()
            pacing_low = (ns.pacing or "every_present").strip().lower()
            is_det_audio = (mode_low == "deterministic") or (mode_low == "auto" and pacing_low != "realtime")
            if not is_det_audio:
                max_tier_low = (ns.audio_max_tier or "").strip().lower()
                if max_tier_low in ("tier1", "tier2"):
                    raise CaptureError(
                        f"audio_tier_exceeds_max_tier: loopback/realtime audio is tier3_wallclock_reference and exceeds --audio-max-tier {ns.audio_max_tier}."
                    )
                deliv_low = (ns.audio_delivery or "wav").strip().lower()
                if deliv_low in ("mux", "both") and not ns.allow_unverified_audio_mux:
                    raise CaptureError(
                        "refused_mux_of_unverified_audio_tier: loopback/realtime audio (tier3_wallclock_reference) requires --allow-unverified-audio-mux for mux/both delivery."
                    )
        if wants_audio_precheck:
            validate_audio_capture_preconditions(
                capture_audio=True,
                launch_args=launch_cmdline,
                no_sound=ns.no_sound,
                mute_boot=ns.mute_boot,
                mute_until_record=ns.mute_until_record,
                check_live_sessions=False,
                audio_mode=eff_audio_mode,
                pacing=eff_pacing,
                allow_session_mute=eff_allow_sess_mute,
            )

        proc_info: dict[str, Any] | None = None
        pipe_name = ""
        target_pid: int | None = None
        keep_mute_for_session = False
        launched_background = False
        boot_mute_applied_in_launch = False
        mute_loaded_from_disk = False
        prior_snap: dict[tuple[str, str, int], bool] = {}
        pre_unmute_snap: dict[tuple[str, str, int], bool] = {}
        pre_unmute_restored: dict[tuple[str, str, int], bool] = {}
        unmuted_for_record = False
        initial_st_probe: dict[str, Any] | None = None
        cur_st_probe: dict[str, Any] | None = None
        start_rejected_active = False
        rejected_audio_capture_active = False
        rejected_capture_audio_flag: bool | None = None
        session_rc: int | None = None
        restore_mute_err: str | None = None
        restore_snap_path: str | None = None
        active_exc: Exception | None = None
        mute_versions: dict[_MuteKey, str] = {}
        pause_token = ""
        pause_session: dict | None = None
        cli_mute_watcher: WasapiMuteWatcher | None = None
        can_use_cli_com_watcher = (
            os.name == "nt"
            and _DEFAULT_WASAPI_BACKEND is _REAL_COM_WASAPI_BACKEND
            and set_process_audio_mute is _REAL_SET_PROCESS_AUDIO_MUTE
        )

        def emit_command(reply: dict[str, Any]) -> int:
            nonlocal keep_mute_for_session
            if (
                (ns.keep_boot_mute or ns.cmd == "start")
                and reply.get("ok") is True
                and target_pid
                and (mute_snapshot or (cli_mute_watcher is not None and cli_mute_watcher.is_running))
            ):
                # Changes were published at SetMute time. Never resurrect a consumed snapshot.
                keep_mute_for_session = True
            if ns.cmd in ("status", "probe"):
                print(json.dumps(reply, indent=2, ensure_ascii=False))
                return 0
            return _emit_rpc_result(reply)

        try:
            if ns.launch_mode in ("background", "foreground") and ns.exe:
                launch_kwargs: dict[str, Any] = {
                    "wait_pipe_s": ns.wait_pipe,
                    "steam_app_id": ns.steam_app_id or None,
                    "no_sound": ns.no_sound,
                    "mute_boot": ns.mute_boot,
                    "mute_until_record": ns.mute_until_record,
                    "mute_snapshot": mute_snapshot,
                    "mute_versions": mute_versions,
                    "launch_env": ns.launch_env,
                    "launch_unset_env": ns.launch_unset_env,
                    "unfocused_guard": bool(ns.launch_unfocused_guard),
                }
                if (
                    (ns.mute_boot or ns.mute_until_record)
                    and can_use_cli_com_watcher
                    and launch_ue_game is _REAL_LAUNCH_UE_GAME
                ):
                    cli_mute_watcher = WasapiMuteWatcher(
                        in_memory_snapshot=mute_snapshot,
                        owned_versions=mute_versions,
                        persist_snapshot_file=True,
                        sweep_interval_s=0.25,
                    )
                    launch_kwargs["mute_watcher"] = cli_mute_watcher
                pipe_name, launched_pid = launch_ue_game(
                    ns.exe,
                    ns.launch_args,
                    ns.launch_mode,
                    **launch_kwargs,
                )
                target_pid = launched_pid
                if mute_snapshot and not mute_versions:
                    with _mute_state_lock(target_pid):
                        _publish_mute_locked(target_pid, mute_snapshot, mute_versions)
                launched_background = ns.launch_mode == "background"
                boot_mute_applied_in_launch = bool(ns.mute_boot or ns.mute_until_record)
                if ns.launch_unfocused_guard:
                    global _LAST_VERIFIED_LAUNCH_UNFOCUSED
                    already_verified = (_LAST_VERIFIED_LAUNCH_UNFOCUSED == (pipe_name, target_pid))
                    _LAST_VERIFIED_LAUNCH_UNFOCUSED = None
                    if not already_verified:
                        try:
                            try:
                                st_uf = pipe_rpc(pipe_name, {"op": "status"}, timeout_s=2.0)
                            except Exception as uf_exc:
                                raise CaptureError(
                                    f"Failed to query status for --unfocused-guard verification: {uf_exc}"
                                ) from uf_exc
                            _validate_unfocused_guard_status(st_uf)
                        except Exception as uf_fail:
                            if launched_background:
                                try:
                                    pipe_rpc(pipe_name, {"op": "window_ctl", "mode": "restore"}, timeout_s=2.0)
                                except Exception:
                                    pass
                            raise uf_fail
            else:
                pipe_name, proc_info = resolve_pipe(ns.pid, ns.pipe)
                pipe_pid = (proc_info or {}).get("pid") or _extract_pid_from_pipe(pipe_name)
                need_status_pid_check = (
                    (pipe_pid is None)
                    or (ns.pid is not None and ns.pipe is not None)
                    or wants_audio_precheck
                    or bool(ns.mute_boot)
                    or bool(ns.mute_until_record)
                    or (ns.cmd in ("stop", "wait") and bool(ns.restore_mute))
                )
                if need_status_pid_check:
                    server_pid: int | None = None
                    status_probe_err: Exception | None = None
                    try:
                        st_probe = pipe_rpc(pipe_name, {"op": "status"}, timeout_s=2.0)
                        initial_st_probe = st_probe
                        if isinstance(st_probe.get("pid"), int) and st_probe["pid"] > 0:
                            server_pid = int(st_probe["pid"])
                    except Exception as exc:
                        status_probe_err = exc
                    if ns.pid is not None and ns.pipe is not None:
                        resolved_pipe_pid = server_pid or pipe_pid
                        if resolved_pipe_pid is None:
                            detail = f": {status_probe_err}" if status_probe_err else ": status probe reported no pid"
                            raise CaptureError(
                                f"Cannot verify that custom --pipe {pipe_name} serves --pid {ns.pid}{detail}"
                            )
                        if resolved_pipe_pid != ns.pid:
                            raise CaptureError(
                                f"--pid {ns.pid} conflicts with pipe {pipe_name} server PID {resolved_pipe_pid}"
                            )
                    if server_pid is not None:
                        if pipe_pid is not None and server_pid != pipe_pid:
                            raise CaptureError(
                                f"Pipe {pipe_name} server reported PID {server_pid}, expected {pipe_pid}"
                            )
                        pipe_pid = server_pid
                target_pid = pipe_pid or ns.pid

            resolved_target_cmdline = (
                str(proc_info["cmdline"])
                if (proc_info and proc_info.get("cmdline_ok") and target_pid == proc_info.get("pid"))
                else None
            )
            if target_pid and wants_audio_precheck and not eff_allow_sess_mute:
                pause_token = uuid.uuid4().hex
                with _mute_state_lock(target_pid):
                    _set_pause_locked(target_pid, pause_token, {
                        "owner": os.getpid(), "created": _process_created(os.getpid()),
                    })
            if not boot_mute_applied_in_launch and target_pid and (ns.mute_boot or ns.mute_until_record):
                with _mute_state_lock(target_pid):
                    prior_snap = _read_mute_snapshot_locked(target_pid, mute_versions)
                mute_snapshot.update(prior_snap)
                mute_loaded_from_disk = bool(prior_snap)

            if ns.cmd == "status":
                session_rc = emit_command(pipe_rpc(pipe_name, {"op": "status"}))
            elif ns.cmd == "probe":
                session_rc = emit_command(pipe_rpc(pipe_name, {"op": "probe_encoders"}, timeout_s=20.0))
            elif ns.cmd == "monitors":
                mon_res = pipe_rpc(pipe_name, {"op": "monitors"}, timeout_s=5.0)
                if not isinstance(mon_res.get("monitors"), list):
                    raise CaptureError(
                        "Connected UECapture DLL does not support 'monitors' RPC (upgrade Mods/UECapture/dlls/main.dll)"
                    )
                session_rc = emit_command(mon_res)
            elif ns.cmd == "window-ctl":
                before = _before_window_rpc(target_pid) if ns.mode == "unocclude_bottom" else {}
                fg_before_wc = _get_foreground_hwnd() if ns.mode == "unocclude_bottom" else 0
                win_req: dict[str, Any] = {"op": "window_ctl", "mode": ns.mode}
                if ns.force_if_foreground:
                    win_req["force_if_foreground"] = True
                if ns.window_unfocused_guard is not None:
                    win_req["unfocused_guard"] = bool(ns.window_unfocused_guard)
                if ns.mode == "unocclude_bottom":
                    win_req["sticky"] = True
                    win_req["include_siblings"] = bool(ns.force_if_foreground)
                    if fg_before_wc:
                        win_req["restore_fg_hwnd"] = int(fg_before_wc)
                elif ns.mode == "keep":
                    win_req["sticky"] = False
                wc_res = pipe_rpc(pipe_name, win_req)
                if ns.window_unfocused_guard is not None and wc_res.get("ok") and "unfocused_guard" not in wc_res:
                    raise CaptureError(
                        "Connected UECapture DLL does not support 'unfocused_guard' in window_ctl "
                        "(upgrade Mods/UECapture/dlls/main.dll)"
                    )
                if ns.mode == "unocclude_bottom" and wc_res.get("ok"):
                    host_window = _push_target_tree_windows_for_unocclude_bottom(
                        target_pid, fg_before_wc, force_if_foreground=ns.force_if_foreground,
                        main_hwnd=int(wc_res.get("hwnd") or 0), before=before,
                    )
                    wc_res["host_window"] = host_window
                    for key in ("foreground", "visible", "iconic"):
                        if key in host_window:
                            wc_res[key] = host_window[key]
                    if not host_window["ok"]:
                        wc_res.update(ok=False, error="host_window_verification_failed")
                elif ns.mode == "restore":
                    wc_res["host_window_restore"] = _restore_host_windows(
                        target_pid, main_hwnd=int(wc_res.get("hwnd") or 0),
                    )
                    if not wc_res["host_window_restore"]["ok"]:
                        wc_res.update(ok=False, error="host_window_restore_failed")
                session_rc = emit_command(wc_res)
            elif ns.cmd == "camera-status":
                session_rc = emit_command(pipe_rpc(pipe_name, {"op": "camera_status"}))
            elif ns.cmd == "camera-ctl":
                cam_req: dict[str, Any] = {"op": "camera_ctl", "wait_ms": ns.wait_ms}
                if ns.json:
                    parsed = json.loads(ns.json)
                    if not isinstance(parsed, dict):
                        raise CaptureError("--json for camera-ctl must be a JSON object")
                    cam_req.update(parsed)
                    cam_req["op"] = "camera_ctl"
                if ns.mode:
                    cam_req["mode"] = ns.mode
                session_rc = emit_command(pipe_rpc(pipe_name, cam_req))
            elif ns.cmd == "sequence-ctl":
                parsed_seq = json.loads(ns.json)
                if isinstance(parsed_seq, list):
                    seq_req: dict[str, Any] = {"op": "sequence_ctl", "ranges": parsed_seq, "wait_ms": ns.wait_ms}
                elif isinstance(parsed_seq, dict):
                    seq_req = {**parsed_seq, "op": "sequence_ctl"}
                    seq_req.setdefault("wait_ms", ns.wait_ms)
                else:
                    raise CaptureError("--json for sequence-ctl must be a JSON array or object")
                session_rc = emit_command(pipe_rpc(pipe_name, seq_req))
            elif ns.cmd == "trigger-timeline":
                session_rc = emit_command(
                    pipe_rpc(pipe_name, {"op": "trigger_timeline", "source": ns.source, "wait_ms": ns.wait_ms})
                )
            elif ns.cmd == "restore-camera":
                session_rc = emit_command(pipe_rpc(pipe_name, {"op": "restore_camera", "wait_ms": ns.wait_ms}))
            elif ns.cmd == "restore-all":
                session_rc = emit_command(pipe_rpc(pipe_name, {"op": "restore_all", "wait_ms": ns.wait_ms}))
            elif ns.cmd == "audio-start":
                cur_st_probe = initial_st_probe
                if ns.mute_until_record:
                    try:
                        cur_st_probe = pipe_rpc(pipe_name, {"op": "status"}, timeout_s=1.0)
                    except Exception:
                        pass
                if ns.mute_until_record and target_pid and (mute_snapshot or (cli_mute_watcher is not None and cli_mute_watcher.is_running)) and not _is_status_session_active(cur_st_probe):
                    if cli_mute_watcher is not None and cli_mute_watcher.is_running:
                        cli_mute_watcher.restore_and_stop(owned_only=True)
                        mute_snapshot.clear()
                        mute_loaded_from_disk = False
                    else:
                        with _mute_state_lock(target_pid):
                            disk_applied_a: dict[_MuteKey, bool] = {}
                            disk_saved_a = _read_mute_snapshot_locked(target_pid, applied=disk_applied_a)
                            pre_unmute_snap = _owned_mute_locked(target_pid, mute_snapshot, mute_versions)
                            u_stats = restore_process_audio_mute(pre_unmute_snap, root_pid=target_pid)
                            pre_unmute_applied: dict[_MuteKey, bool | None] = {
                                k: (disk_applied_a.get(k) if k in disk_saved_a else True) for k in pre_unmute_snap
                            }
                            pre_unmute_restored, u_unrestored = _reconcile_live_mute_restore(
                                pre_unmute_snap, u_stats, applied=pre_unmute_applied
                            )
                            if u_unrestored:
                                if pre_unmute_restored:
                                    _forget_restored_mute_locked(target_pid, pre_unmute_restored, mute_versions)
                                    for k in pre_unmute_restored:
                                        mute_snapshot.pop(k, None)
                                        pre_unmute_snap.pop(k, None)
                                snap_path = _mute_state_file(target_pid)
                                detail = "; ".join(f"pid={u['pid']}:{u['session_instance_id']}" for u in u_unrestored)
                                raise CaptureError(
                                    f"Failed to restore {len(u_unrestored)} WASAPI mute session(s) before audio-start "
                                    f"(unrestored snapshot preserved at {snap_path}): {detail}"
                                )
                        mute_snapshot.clear()
                        unmuted_for_record = True
                validate_audio_capture_preconditions(
                    capture_audio=True,
                    launch_args=launch_cmdline,
                    no_sound=ns.no_sound,
                    mute_boot=ns.mute_boot,
                    mute_until_record=ns.mute_until_record,
                    target_pid=target_pid,
                    target_cmdline=resolved_target_cmdline,
                )
                out_wav = str(Path(ns.output).resolve())
                aud_res = pipe_rpc(
                    pipe_name,
                    {"op": "audio_start", "output_path": out_wav, "duration_sec": ns.duration},
                    timeout_s=ns.start_timeout,
                )
                if not aud_res.get("ok"):
                    if "capture_audio_active" in aud_res and isinstance(aud_res.get("capture_audio_active"), bool):
                        rejected_capture_audio_flag = aud_res["capture_audio_active"]
                        if rejected_capture_audio_flag:
                            rejected_audio_capture_active = True
                    err_low = str(aud_res.get("error") or "").lower()
                    if "still active" in err_low or "already" in err_low or "recording" in err_low or "owns_audio" in err_low:
                        start_rejected_active = True
                    if "owns_audio" in err_low or "independent audio recording" in err_low or "already" in err_low:
                        rejected_audio_capture_active = True
                elif unmuted_for_record:
                    if target_pid:
                        with _mute_state_lock(target_pid):
                            _forget_restored_mute_locked(target_pid, pre_unmute_restored, mute_versions)
                        mute_loaded_from_disk = False
                    unmuted_for_record = False
                if aud_res.get("ok") is True:
                    pause_session = {"pipe": pipe_name, "audio_only": True}
                session_rc = emit_command(aud_res)
            elif ns.cmd == "audio-stop":
                session_rc = emit_command(pipe_rpc(pipe_name, {"op": "audio_stop"}))
            elif ns.cmd == "audio-status":
                session_rc = emit_command(pipe_rpc(pipe_name, {"op": "audio_status"}))
            elif ns.cmd in ("start", "record"):
                parsed_source_size: tuple[int, int] | None = None
                if getattr(ns, "source_size", None) is not None:
                    parsed_source_size = _parse_source_size_arg(ns.source_size)
                raw_mon = getattr(ns, "monitor", None)
                if raw_mon is None:
                    mon_arg = "auto"
                else:
                    mon_arg = str(raw_mon).strip()
                    if not mon_arg:
                        raise CaptureError("invalid_monitor: expected auto, current, <monitor_id>, or \\\\.\\DISPLAYx")
                wants_source_caps = (parsed_source_size is not None) or (mon_arg.lower() not in ("", "auto", "current"))

                cur_st_probe = initial_st_probe
                if ns.mute_boot or ns.mute_until_record or (wants_source_caps and cur_st_probe is None):
                    try:
                        cur_st_probe = pipe_rpc(pipe_name, {"op": "status"}, timeout_s=2.0)
                    except Exception:
                        pass
                if wants_source_caps:
                    if not isinstance(cur_st_probe, dict):
                        raise CaptureError("Unable to verify UECapture DLL capabilities for --source-size / --monitor")
                    dll_caps = cur_st_probe.get("capabilities")
                    if not isinstance(dll_caps, dict):
                        dll_caps = {}
                    if parsed_source_size is not None and dll_caps.get("source_size") is not True:
                        raise CaptureError(
                            "Connected UECapture DLL does not support source_size (upgrade Mods/UECapture/dlls/main.dll); "
                            "refusing to silently ignore --source-size"
                        )
                    if mon_arg.lower() not in ("", "auto", "current") and dll_caps.get("monitor_routing") is not True:
                        raise CaptureError(
                            "Connected UECapture DLL does not support monitor_routing (upgrade Mods/UECapture/dlls/main.dll); "
                            "refusing to silently ignore --monitor"
                        )
                session_already_active = _is_status_session_active(cur_st_probe)
                if not session_already_active:
                    if not boot_mute_applied_in_launch and ns.mute_boot and not ns.mute_until_record and target_pid:
                        _prune_audio_pauses(target_pid)
                        with _mute_state_lock(target_pid):
                            if _live_pauses_locked(target_pid):
                                mute_snapshot.clear()  # This command never acquired any audio state.
                                raise CaptureError("Cannot apply boot mute during protected audio capture")
                            mute_versions.clear()
                            prior_snap = _read_mute_snapshot_locked(target_pid, mute_versions)
                            mute_loaded_from_disk = bool(prior_snap)
                            mute_snapshot = dict(prior_snap)
                            boot_changed_keys: set[_MuteKey] = set()
                            try:
                                _, boot_changed = set_process_audio_mute(target_pid, True, snapshot=mute_snapshot)
                                boot_changed_keys = {
                                    (r["device_id"], r["session_instance_id"], int(r["pid"]))
                                    for r in (boot_changed or [])
                                }
                            finally:
                                _publish_mute_locked(
                                    target_pid,
                                    mute_snapshot,
                                    mute_versions,
                                    applied={k: True for k in boot_changed_keys},
                                    default_applied_muted=None,
                                )
                        if can_use_cli_com_watcher and ns.cmd == "record" and cli_mute_watcher is None:
                            cli_mute_watcher = WasapiMuteWatcher(
                                root_pid=target_pid,
                                snapshot_pid=target_pid,
                                in_memory_snapshot=mute_snapshot,
                                owned_versions=mute_versions,
                                confirmed_muted_keys=boot_changed_keys,
                                persist_snapshot_file=True,
                                sweep_interval_s=0.25,
                            )
                            cli_mute_watcher.start()
                    if ns.mute_until_record and ns.capture_audio and target_pid and (mute_snapshot or (cli_mute_watcher is not None and cli_mute_watcher.is_running)):
                        if cli_mute_watcher is not None and cli_mute_watcher.is_running:
                            cli_mute_watcher.restore_and_stop(owned_only=True)
                            mute_snapshot.clear()
                            mute_loaded_from_disk = False
                        else:
                            with _mute_state_lock(target_pid):
                                disk_applied_s: dict[_MuteKey, bool] = {}
                                disk_saved_s = _read_mute_snapshot_locked(target_pid, applied=disk_applied_s)
                                pre_unmute_snap = _owned_mute_locked(target_pid, mute_snapshot, mute_versions)
                                u_stats = restore_process_audio_mute(pre_unmute_snap, root_pid=target_pid)
                                pre_unmute_applied_s: dict[_MuteKey, bool | None] = {
                                    k: (disk_applied_s.get(k) if k in disk_saved_s else True) for k in pre_unmute_snap
                                }
                                pre_unmute_restored, u_unrestored = _reconcile_live_mute_restore(
                                    pre_unmute_snap, u_stats, applied=pre_unmute_applied_s
                                )
                                if u_unrestored:
                                    if pre_unmute_restored:
                                        _forget_restored_mute_locked(target_pid, pre_unmute_restored, mute_versions)
                                        for k in pre_unmute_restored:
                                            mute_snapshot.pop(k, None)
                                            pre_unmute_snap.pop(k, None)
                                    snap_path = _mute_state_file(target_pid)
                                    detail = "; ".join(f"pid={u['pid']}:{u['session_instance_id']}" for u in u_unrestored)
                                    raise CaptureError(
                                        f"Failed to restore {len(u_unrestored)} WASAPI mute session(s) before audio capture "
                                        f"(unrestored snapshot preserved at {snap_path}): {detail}"
                                    )
                            mute_snapshot.clear()
                            unmuted_for_record = True
                if ns.capture_audio:
                    validate_audio_capture_preconditions(
                        capture_audio=True,
                        launch_args=launch_cmdline,
                        no_sound=ns.no_sound,
                        mute_boot=ns.mute_boot,
                        mute_until_record=ns.mute_until_record,
                        target_pid=target_pid,
                        target_cmdline=resolved_target_cmdline,
                        audio_mode=ns.audio_mode,
                        pacing=ns.pacing,
                        allow_session_mute=ns.allow_session_mute,
                    )

                out_abs = str(Path(ns.output).resolve())
                start_Floor_ns = time.time_ns() - 500_000_000
                eff_qp = ns.cq if ns.cq is not None else ns.qp
                req: dict[str, Any] = {
                    "op": "start",
                    "request_id": (str(getattr(ns, "request_id", "") or "").strip() or uuid.uuid4().hex),
                    "output_path": out_abs,
                    "fps": ns.fps,
                    "codec": ns.codec,
                    "chroma": ns.chroma,
                    "quality_mode": ns.quality_mode,
                    "encoder": ns.encoder,
                    "zero_copy": not ns.no_zero_copy,
                    "split_strips": ns.split_strips,
                    "pacing": ns.pacing,
                    "duration_sec": ns.duration,
                    "max_frames": ns.max_frames,
                    "skip_initial_frames": ns.skip_initial,
                    "trigger_on_motion": ns.trigger_on_motion,
                    "stop_on_idle_frames": ns.stop_on_idle,
                    "downscale_factor": ns.downscale,
                    "qp": eff_qp,
                    "faststart": ns.faststart,
                    "window_mode": ns.window_mode,
                    "restore_window_on_stop": ns.restore_window,
                    "capture_audio": ns.capture_audio,
                    "low_vram": ns.low_vram,
                    "allow_10bit": not ns.no_10bit,
                    "preserve_hdr10": ns.preserve_hdr10,
                }
                if ns.source_color_space and ns.source_color_space != "auto":
                    req["source_color_space"] = ns.source_color_space
                if parsed_source_size is not None:
                    req["source_size"] = f"{parsed_source_size[0]}x{parsed_source_size[1]}"
                if mon_arg and mon_arg.lower() != "auto":
                    req["monitor"] = mon_arg
                if getattr(ns, "engine_ack_timeout_ms", None) is not None:
                    req["engine_ack_timeout_ms"] = max(100, min(60000, int(ns.engine_ack_timeout_ms)))
                elif parsed_source_size is not None:
                    req["engine_ack_timeout_ms"] = 15000
                if ns.preset:
                    req["preset"] = ns.preset
                if ns.rc:
                    req["rc"] = ns.rc
                if ns.bitrate_kbps > 0:
                    req["bitrate_kbps"] = ns.bitrate_kbps
                if ns.maxrate_kbps > 0:
                    req["maxrate_kbps"] = ns.maxrate_kbps
                if ns.multipass:
                    req["multipass"] = ns.multipass
                if ns.bframes >= 0:
                    req["bframes"] = ns.bframes
                if ns.spatial_aq is not None:
                    req["spatial_aq"] = ns.spatial_aq
                if ns.temporal_aq is not None:
                    req["temporal_aq"] = ns.temporal_aq
                if ns.audio_wav:
                    req["audio_wav_path"] = str(Path(ns.audio_wav).resolve())
                if ns.capture_audio:
                    req["audio_mode"] = ns.audio_mode
                    if ns.audio_max_tier:
                        req["audio_max_tier"] = ns.audio_max_tier
                    req["audio_delivery"] = ns.audio_delivery
                    if ns.audio_codec:
                        req["audio_codec"] = ns.audio_codec
                    req["audio_mix_policy"] = ns.audio_mix_policy
                    if ns.audio_mix_rate > 0:
                        req["audio_mix_sample_rate"] = ns.audio_mix_rate
                    if ns.audio_mix_channels > 0:
                        req["audio_mix_channels"] = ns.audio_mix_channels
                    req["audio_suppress_speakers"] = not ns.no_suppress_speakers
                    if ns.allow_video_only_on_audio_unavailable:
                        req["allow_video_only_on_audio_unavailable"] = True
                    if ns.allow_session_mute:
                        req["allow_session_mute"] = True
                    if ns.allow_unverified_audio_mux:
                        req["allow_unverified_audio_mux"] = True

                engine_opts: dict[str, Any] = json.loads(ns.engine_opts_json) if ns.engine_opts_json else {}
                if ns.clear_camera_fade:
                    if ns.clear_camera_fade == "true":
                        engine_opts["clear_camera_fade"] = True
                    elif ns.clear_camera_fade == "false":
                        engine_opts["clear_camera_fade"] = False
                    else:
                        engine_opts["clear_camera_fade"] = ns.clear_camera_fade
                if engine_opts:
                    req["engine_capture_options"] = engine_opts
                if ns.camera_ctl_json:
                    req["camera_ctl"] = json.loads(ns.camera_ctl_json)
                if ns.sequence_ranges_json:
                    req["sequence_playback_ranges"] = json.loads(ns.sequence_ranges_json)

                before = _before_window_rpc(target_pid) if ns.window_mode == "unocclude_bottom" else {}
                fg_before_start = _get_foreground_hwnd() if ns.window_mode == "unocclude_bottom" else 0
                req_id = req["request_id"]
                try:
                    res = pipe_rpc(pipe_name, req, timeout_s=ns.start_timeout)
                except CaptureError as start_exc:
                    if getattr(start_exc, "rpc_sent", None) is False:
                        raise
                    eff_reconcile_s = _default_start_reconcile_timeout_s(req)
                    rec_info = reconcile_timed_out_start(
                        pipe_name,
                        req_id,
                        target_pid=target_pid,
                        reconcile_timeout_s=eff_reconcile_s,
                    )
                    if rec_info.get("foreign_active"):
                        start_rejected_active = True
                        cap_aud_flag = rec_info.get("capture_audio_active")
                        if isinstance(cap_aud_flag, bool):
                            rejected_capture_audio_flag = cap_aud_flag
                            if cap_aud_flag:
                                rejected_audio_capture_active = True
                        if rec_info.get("owned") and rec_info.get("owner_mismatch"):
                            err_f = CaptureError(
                                f"{start_exc} (reconciled request_id={req_id}; late-started session "
                                f"{rec_info.get('session_id')} already ended before stop and newer session was left untouched)"
                            )
                        else:
                            err_f = CaptureError(
                                f"{start_exc} (active session {rec_info.get('session_id')} belongs to another request; left untouched)"
                            )
                        setattr(err_f, "owner_mismatch", True)
                        setattr(err_f, "foreign_active", True)
                        if rec_info.get("session_id") is not None:
                            setattr(err_f, "active_session_id", rec_info.get("session_id"))
                        raise err_f from start_exc
                    if rec_info.get("owned"):
                        sid_note = rec_info.get("session_id")
                        if rec_info.get("stopped_orphan"):
                            raise CaptureError(
                                f"{start_exc} (reconciled request_id={req_id} and stopped late-started orphan session {sid_note})"
                            ) from start_exc
                        if rec_info.get("already_terminated"):
                            st_end = rec_info.get("status") or {}
                            end_state = st_end.get("state", "unknown")
                            end_err = st_end.get("last_error") or ""
                            extra = f": {end_err}" if end_err else ""
                            raise CaptureError(
                                f"{start_exc} (reconciled request_id={req_id}; late-started session {sid_note} already ended in state={end_state}{extra})"
                            ) from start_exc
                        raise CaptureError(
                            f"{start_exc} (reconciled request_id={req_id} on session {sid_note}, but stop recovery could not confirm idle)"
                        ) from start_exc
                    raise
                except BaseException as start_intr:
                    if getattr(start_intr, "rpc_sent", None) is not False:
                        try:
                            eff_intr_reconcile_s = _default_start_reconcile_timeout_s(req)
                            reconcile_timed_out_start(
                                pipe_name,
                                req_id,
                                target_pid=target_pid,
                                reconcile_timeout_s=eff_intr_reconcile_s,
                                stop_timeout_ms=10000,
                            )
                        except BaseException:
                            pass
                    raise
                if not res.get("ok"):
                    if "capture_audio_active" in res and isinstance(res.get("capture_audio_active"), bool):
                        rejected_capture_audio_flag = res["capture_audio_active"]
                        if rejected_capture_audio_flag:
                            rejected_audio_capture_active = True
                    err_low = str(res.get("error") or "").lower()
                    if "still active" in err_low or "already" in err_low or "recording" in err_low:
                        start_rejected_active = True
                    if "independent audio recording" in err_low or "video_session_owns_audio" in err_low:
                        rejected_audio_capture_active = True
                    print(json.dumps(res, indent=2, ensure_ascii=False), file=sys.stderr)
                    session_rc = 1
                else:
                    owned_sid = res.get("session_id") if isinstance(res.get("session_id"), int) else None
                    owned_session_needs_abort = True
                    try:
                        if res.get("state") == "starting":
                            sid = res["session_id"]
                            deadline = time.monotonic() + float(req.get("engine_ack_timeout_ms", 5000)) / 1000 + 2
                            last_ack_err: Exception | None = None
                            while res.get("state") == "starting" and time.monotonic() < deadline:
                                _check_start_status(pipe_name, res, req_id, owned_sid, wait_for_drain=False)
                                time.sleep(.02)
                                try:
                                    res = pipe_rpc(pipe_name, {"op": "status"}, timeout_s=2)
                                    last_ack_err = None
                                except CaptureError as ack_exc:
                                    last_ack_err = ack_exc
                                    if time.monotonic() >= deadline:
                                        raise
                                    continue
                                if res.get("session_id") != sid or res.get("request_id", req_id) != req_id:
                                    raise CaptureError(f"Session {sid} changed while awaiting GameThread acknowledgement")
                            if res.get("state") not in ("recording", "draining", "completed"):
                                raise CaptureError(
                                    res.get("last_error")
                                    or (str(last_ack_err) if last_ack_err else "GameThread acknowledgement deadline expired")
                                )

                        _check_start_status(pipe_name, res, req_id, owned_sid, wait_for_drain=ns.cmd == "start")
                        _apply_session_windows(
                            pipe_name, target_pid, req, res, fg_before_start,
                            launched_background=launched_background, before=before,
                            wait_for_drain=ns.cmd == "start",
                        )
                        _check_start_status(pipe_name, res, req_id, owned_sid, wait_for_drain=ns.cmd == "start")
                        if ns.cmd == "start" and ns.restore_window and res.get("state") == "completed":
                            _finish_window_restore(target_pid, res, expected_owner=(req_id, owned_sid))
                            if res.get("ok") is False:
                                raise CaptureError(res.get("error") or "host_window_restore_failed")

                        if ns.mute_until_record and target_pid:
                            if cli_mute_watcher is not None and cli_mute_watcher.is_running:
                                cli_mute_watcher.restore_and_stop(owned_only=True)
                                mute_snapshot.clear()
                                mute_loaded_from_disk = False
                                unmuted_for_record = False
                            else:
                                with _mute_state_lock(target_pid):
                                    if unmuted_for_record:
                                        if pre_unmute_restored:
                                            _forget_restored_mute_locked(target_pid, pre_unmute_restored, mute_versions)
                                        mute_snapshot.clear()
                                        mute_loaded_from_disk = False
                                    elif mute_snapshot:
                                        disk_applied_r: dict[_MuteKey, bool] = {}
                                        disk_saved_r = _read_mute_snapshot_locked(target_pid, applied=disk_applied_r)
                                        ours = _owned_mute_locked(target_pid, mute_snapshot, mute_versions)
                                        u_stats = restore_process_audio_mute(ours, root_pid=target_pid)
                                        ours_applied_r: dict[_MuteKey, bool | None] = {
                                            k: (disk_applied_r.get(k) if k in disk_saved_r else True) for k in ours
                                        }
                                        u_restored, u_unrestored = _reconcile_live_mute_restore(
                                            ours, u_stats, applied=ours_applied_r
                                        )
                                        if u_restored:
                                            _forget_restored_mute_locked(target_pid, u_restored, mute_versions)
                                            for k in u_restored:
                                                mute_snapshot.pop(k, None)
                                        if u_unrestored:
                                            snap_path = _mute_state_file(target_pid)
                                            detail = "; ".join(f"pid={u['pid']}:{u['session_instance_id']}" for u in u_unrestored)
                                            raise CaptureError(
                                                f"Failed to restore {len(u_unrestored)} WASAPI mute session(s) on record start "
                                                f"(unrestored snapshot preserved at {snap_path}): {detail}"
                                            )
                                        mute_snapshot.clear()
                                        mute_loaded_from_disk = False
                                unmuted_for_record = False

                        if ns.cmd == "start":
                            if pause_token and _is_status_session_active(res):
                                pause_session = {"pipe": pipe_name, "session_id": owned_sid, "request_id": req_id}
                            session_rc = emit_command(res)
                            owned_session_needs_abort = False
                        else:
                            expected_sid = res.get("session_id")
                            expected_wall = max(30.0, (ns.duration or (ns.max_frames / max(1.0, ns.fps)) or 10.0) * 15.0)
                            deadline = time.monotonic() + expected_wall
                            final_st = res
                            host_deadline_reached = False
                            while time.monotonic() < deadline:
                                if not final_st.get("recording") and final_st.get("state") in ("completed", "failed", "idle"):
                                    break
                                final_st = pipe_rpc(pipe_name, {"op": "wait", "timeout_ms": 2000}, timeout_s=6.0)
                            if final_st.get("recording") or final_st.get("state") in ("starting", "recording", "draining"):
                                host_deadline_reached = (final_st.get("state") != "draining")
                                stop_req: dict[str, Any] = {
                                    "op": "stop",
                                    "timeout_ms": 30000,
                                    "expected_request_id": req_id,
                                }
                                if isinstance(expected_sid, int) and expected_sid > 0:
                                    stop_req["expected_session_id"] = expected_sid
                                final_st = pipe_rpc(pipe_name, stop_req, timeout_s=55.0)
                            if host_deadline_reached and final_st.get("stop_reason") not in ("max_frames_reached", "max_duration_reached", "auto_idle_detected"):
                                final_st["host_deadline_reached"] = True
                            if not final_st.get("recording"):
                                owned_session_needs_abort = False
                    except BaseException as exc:
                        if not owned_session_needs_abort:
                            raise
                        cleanup = _stop_owned_session_best_effort(pipe_name, req_id, owned_sid)
                        failure = {"ok": False, "error": str(exc), "request_id": req_id,
                                   "session_id": owned_sid, "cleanup": cleanup}
                        if "host_window" in res:
                            failure["host_window"] = res["host_window"]
                        if cleanup["stopped"]:
                            failure.update(recording=False, state=cleanup["status"].get("state"))
                            if ns.restore_window:
                                failure["host_window_restore"] = _restore_host_windows(
                                    target_pid, cleanup["status"], expected_owner=(req_id, owned_sid),
                                )
                        if not isinstance(exc, CaptureError) or not ("host_window" in res or ns.restore_window):
                            raise
                        session_rc = _emit_rpc_result(failure)

                    if ns.cmd == "record" and session_rc is None:
                        if "host_window" in res:
                            final_st["host_window"] = res["host_window"]
                        if ns.restore_window and final_st.get("session_id") == expected_sid:
                            _finish_window_restore(target_pid, final_st, expected_owner=(req_id, owned_sid))
                        probe_res = probe_video_file(out_abs)
                        final_st["ffprobe"] = probe_res
                        exp_out_size: tuple[int, int] | None = None
                        if int(getattr(ns, "output_width", 0) or 0) >= 16 and int(getattr(ns, "output_height", 0) or 0) >= 16:
                            exp_out_size = (int(ns.output_width) & ~1, int(ns.output_height) & ~1)
                        elif parsed_source_size is not None:
                            ds_factor = int(getattr(ns, "downscale", 1) or 1)
                            if ds_factor <= 1:
                                exp_out_size = (parsed_source_size[0] & ~1, parsed_source_size[1] & ~1)
                            else:
                                exp_out_size = ((parsed_source_size[0] // ds_factor) & ~1, (parsed_source_size[1] // ds_factor) & ~1)
                        valid, v_err = _verify_completed_session(
                            final_st, expected_sid, out_abs,
                            min_mtime_ns=start_Floor_ns,
                            expected_source_size=parsed_source_size,
                            expected_output_size=exp_out_size,
                        )
                        if not valid:
                            final_st["verification_error"] = v_err
                            print(json.dumps(final_st, indent=2, ensure_ascii=False), file=sys.stderr)
                            session_rc = 2
                        else:
                            aud_ok = True
                            if ns.capture_audio or final_st.get("session_audio"):
                                aud_ok, aud_err = _verify_session_audio_deliverables(final_st, out_abs)
                                if not aud_ok:
                                    final_st["verification_error"] = aud_err
                                    print(json.dumps(final_st, indent=2, ensure_ascii=False), file=sys.stderr)
                                    session_rc = 2
                                else:
                                    probe_res = final_st["ffprobe"]

                            if aud_ok:
                                if ns.contact_sheet:
                                    final_st["contact_sheet"] = generate_contact_sheet(out_abs, probe_info=probe_res)
                                print(json.dumps(final_st, indent=2, ensure_ascii=False))
                                session_rc = 0
        except Exception as exc:
            active_exc = exc
            raise
        finally:
            try:
                if target_pid and (
                    unmuted_for_record
                    or (
                        not keep_mute_for_session
                        and (mute_snapshot or (cli_mute_watcher is not None and cli_mute_watcher.is_running))
                    )
                ):
                    preserve_existing_snap = False
                    active_audio_capture = (
                        rejected_audio_capture_active
                        or (rejected_capture_audio_flag is True)
                        or _is_status_audio_capturing(initial_st_probe)
                        or _is_status_audio_capturing(cur_st_probe)
                    )
                    post_status_ok = False
                    post_audio_ok = False
                    post_st: dict[str, Any] | None = None
                    aud_st_now: dict[str, Any] | None = None
                    if mute_loaded_from_disk or unmuted_for_record:
                        preserve_existing_snap = (
                            (mute_loaded_from_disk and ns.keep_boot_mute)
                            or _is_status_session_active(initial_st_probe)
                            or _is_status_session_active(cur_st_probe)
                            or start_rejected_active
                        )
                        if pipe_name and rejected_capture_audio_flag is None and not ns.keep_boot_mute:
                            try:
                                post_st = pipe_rpc(pipe_name, {"op": "status"}, timeout_s=1.0)
                                post_status_ok = isinstance(post_st, dict)
                                if _is_status_session_active(post_st):
                                    preserve_existing_snap = True
                                if _is_status_audio_capturing(post_st):
                                    active_audio_capture = True
                                    preserve_existing_snap = True
                            except Exception:
                                pass
                            if not active_audio_capture:
                                try:
                                    aud_st_now = pipe_rpc(pipe_name, {"op": "audio_status"}, timeout_s=1.0)
                                    post_audio_ok = isinstance(aud_st_now, dict)
                                    if post_audio_ok and aud_st_now.get("active") is True:
                                        active_audio_capture = True
                                        preserve_existing_snap = True
                                except Exception:
                                    pass
                    confirmed_non_audio = (rejected_capture_audio_flag is False) or (
                        post_status_ok
                        and not active_audio_capture
                        and (
                            (isinstance(post_st, dict) and post_st.get("capture_audio_active") is False)
                            or (post_audio_ok and isinstance(aud_st_now, dict) and aud_st_now.get("active") is not True)
                        )
                    )
                    try:
                        if (
                            cli_mute_watcher is not None
                            and not unmuted_for_record
                            and not preserve_existing_snap
                            and not keep_mute_for_session
                        ):
                            cli_mute_watcher.restore_and_stop(owned_only=True)
                        else:
                            if cli_mute_watcher is not None and cli_mute_watcher.is_running:
                                cli_mute_watcher.stop()
                            with _mute_state_lock(target_pid):
                                if unmuted_for_record:
                                    if preserve_existing_snap and pre_unmute_snap and not active_audio_capture and confirmed_non_audio:
                                        remute_map = {k: True for k in _owned_mute_locked(target_pid, pre_unmute_snap, mute_versions)}
                                        restore_process_audio_mute(remute_map, root_pid=target_pid)
                                    elif not preserve_existing_snap or active_audio_capture:
                                        _forget_restored_mute_locked(target_pid, pre_unmute_restored or pre_unmute_snap, mute_versions)
                                else:
                                    ours = _owned_mute_locked(target_pid, mute_snapshot, mute_versions)
                                    snap_to_restore = {k: v for k, v in ours.items()
                                                       if not preserve_existing_snap or k not in prior_snap}
                                    if snap_to_restore:
                                        disk_applied_f: dict[_MuteKey, bool] = {}
                                        disk_saved_f = _read_mute_snapshot_locked(target_pid, applied=disk_applied_f)
                                        f_stats = restore_process_audio_mute(snap_to_restore, root_pid=target_pid)
                                        f_applied: dict[_MuteKey, bool | None] = {
                                            k: (disk_applied_f.get(k) if k in disk_saved_f else True)
                                            for k in snap_to_restore
                                        }
                                        f_restored, f_unrestored = _reconcile_live_mute_restore(
                                            snap_to_restore, f_stats, applied=f_applied
                                        )
                                        if f_restored:
                                            _forget_restored_mute_locked(target_pid, f_restored, mute_versions)
                                            for k in f_restored:
                                                mute_snapshot.pop(k, None)
                                        if f_unrestored:
                                            snap_path = _mute_state_file(target_pid)
                                            detail = "; ".join(f"pid={u['pid']}:{u['session_instance_id']}" for u in f_unrestored)
                                            raise CaptureError(
                                                f"Failed to restore {len(f_unrestored)} WASAPI mute session(s) "
                                                f"(unrestored snapshot preserved at {snap_path}): {detail}"
                                            )
                    except CaptureError as r_exc:
                        snap_to_save = (pre_unmute_snap if unmuted_for_record else mute_snapshot) or mute_snapshot
                        if snap_to_save:
                            restore_snap_path = str(
                                _save_mute_snapshot_file(target_pid, snap_to_save, default_applied_muted=None)
                            )
                        elif _mute_state_file(target_pid).exists():
                            restore_snap_path = str(_mute_state_file(target_pid))
                        restore_mute_err = str(r_exc)
                        if active_exc is not None:
                            wrapped_err = CaptureError(
                                f"{active_exc}; ALSO failed to restore WASAPI audio mute (snapshot preserved at {restore_snap_path}): {r_exc}"
                            )
                            for attr_name in ("owner_mismatch", "foreign_active", "active_session_id"):
                                if hasattr(active_exc, attr_name):
                                    setattr(wrapped_err, attr_name, getattr(active_exc, attr_name))
                            raise wrapped_err from active_exc

            finally:
                if cli_mute_watcher is not None and cli_mute_watcher.is_running:
                    try:
                        cli_mute_watcher.stop()
                    except Exception:
                        pass
                if pause_token and target_pid:
                    if pause_session:
                        pause_session.update(owner=target_pid, created=_process_created(target_pid))
                    with _mute_state_lock(target_pid):
                        _set_pause_locked(target_pid, pause_token, pause_session)

        if restore_mute_err is not None:
            snap_note = f" (unrestored snapshot preserved at {restore_snap_path})" if restore_snap_path else ""
            raise CaptureError(f"Failed to restore WASAPI process audio mute: {restore_mute_err}{snap_note}")
        if session_rc is not None:
            return session_rc

        if ns.cmd == "stop":
            stop_ms = max(100, int(ns.timeout * 1000))
            stop_payload = {"op": "stop", "timeout_ms": stop_ms}
            for key in ("expected_session_id", "expected_request_id"):
                if getattr(ns, key) is not None:
                    stop_payload[key] = getattr(ns, key)
            st = pipe_rpc(pipe_name, stop_payload, timeout_s=max(55.0, ns.timeout + 25.0))
            if st.get("owner_mismatch") or any(
                key in stop_payload and st.get(key.removeprefix("expected_")) != stop_payload[key]
                for key in ("expected_session_id", "expected_request_id")
            ):
                return _emit_rpc_result(dict(st, ok=False, owner_mismatch=True, error="active_session_owner_mismatch"))
            _retire_audio_pause(target_pid, st)
            _finish_window_restore(target_pid, st)
            if ns.restore_mute and target_pid and not _is_status_session_active(st):
                restored = _restore_saved_mute(target_pid)
                if restored is not None:
                    st["mute_restored"] = restored
            out_p = st.get("output_path")
            probe_res = None
            if out_p:
                probe_res = probe_video_file(out_p)
                st["ffprobe"] = probe_res
            valid, v_err = _verify_completed_session(st, None, out_p)
            if not valid:
                st["verification_error"] = v_err
                print(json.dumps(st, indent=2, ensure_ascii=False), file=sys.stderr)
                return 2
            if out_p and st.get("session_audio"):
                aud_ok, aud_err = _verify_session_audio_deliverables(st, out_p)
                if not aud_ok:
                    st["verification_error"] = aud_err
                    print(json.dumps(st, indent=2, ensure_ascii=False), file=sys.stderr)
                    return 2
                probe_res = st["ffprobe"]
            if out_p and ns.contact_sheet:
                st["contact_sheet"] = generate_contact_sheet(out_p, probe_info=probe_res)
            print(json.dumps(st, indent=2, ensure_ascii=False))
            return 0

        if ns.cmd == "wait":
            deadline = time.monotonic() + ns.timeout
            st = {}
            while time.monotonic() < deadline:
                st = pipe_rpc(pipe_name, {"op": "wait", "timeout_ms": 2000}, timeout_s=6.0)
                if not st.get("recording") and st.get("state") in ("completed", "failed", "idle"):
                    break
            _retire_audio_pause(target_pid, st)
            _finish_window_restore(target_pid, st)
            if ns.restore_mute and target_pid and st.get("state") in ("completed", "failed", "idle") and not st.get("recording"):
                restored = _restore_saved_mute(target_pid)
                if restored is not None:
                    st["mute_restored"] = restored
            out_p = st.get("output_path")
            probe_res = None
            if out_p and not st.get("recording"):
                probe_res = probe_video_file(out_p)
                st["ffprobe"] = probe_res
            valid, v_err = _verify_completed_session(st, None, out_p)
            if not valid:
                st["verification_error"] = v_err
                print(json.dumps(st, indent=2, ensure_ascii=False), file=sys.stderr)
                return 2
            if out_p and st.get("session_audio"):
                aud_ok, aud_err = _verify_session_audio_deliverables(st, out_p)
                if not aud_ok:
                    st["verification_error"] = aud_err
                    print(json.dumps(st, indent=2, ensure_ascii=False), file=sys.stderr)
                    return 2
                probe_res = st["ffprobe"]
            if out_p and ns.contact_sheet:
                st["contact_sheet"] = generate_contact_sheet(out_p, probe_info=probe_res)
            print(json.dumps(st, indent=2, ensure_ascii=False))
            return 0

    except CaptureError as exc:
        err_out: dict[str, Any] = {"ok": False, "error": str(exc)}
        if getattr(exc, "owner_mismatch", False):
            err_out["owner_mismatch"] = True
        if getattr(exc, "foreign_active", False):
            err_out["foreign_active"] = True
        if getattr(exc, "active_session_id", None) is not None:
            err_out["session_id"] = getattr(exc, "active_session_id")
        print(json.dumps(err_out, ensure_ascii=False), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

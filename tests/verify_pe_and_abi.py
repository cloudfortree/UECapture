#!/usr/bin/env python3
"""Verify PE import/delay-import/export contracts, full VEX/EVEX isolation (.obj + main.dll), and offline UE4SS PE ABI fingerprints."""
from __future__ import annotations

import argparse
import bisect
import ctypes
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys


FORBIDDEN_IMPORTS = {
    "ue4ss.dll",
    "d3d11.dll",
    "d3d12.dll",
    "dxgi.dll",
    "mmdevapi.dll",
    "ole32.dll",
    "combase.dll",
    "avrt.dll",
    "ksuser.dll",
    "version.dll",
    "winmm.dll",
}

REQUIRED_EXPORTS = {
    "start_mod",
    "uninstall_mod",
    "uecap_initialize",
    "uecap_shutdown",
    "uecap_command_json",
    "uecap_notify_game_tick",
    "uecap_set_gt_bridge_active_for_test",
    "uecap_set_external_engine_ack_for_test",
    "uecap_verify_ue4ss_pe_abi",
    "uecap_audio_register_provider",
    "uecap_audio_unregister_provider",
    "uecap_audio_open_stream",
    "uecap_audio_close_stream",
    "uecap_audio_bind_step_frame",
    "uecap_audio_submit_pcm",
}

def _parse_env_local_reference_ue4ss_dlls() -> list[tuple[str, Path, int, int | None]]:
    """Parse optional UECAP_LOCAL_UE4SS_REFS env var: semicolon-separated '[label=]<dll_path>:<expected_level>[:<expected_slots>]'."""
    raw = os.environ.get("UECAP_LOCAL_UE4SS_REFS", "").strip()
    if not raw:
        return []
    entries: list[tuple[str, Path, int, int | None]] = []
    for item in raw.split(";"):
        spec = item.strip()
        if not spec:
            continue
        if "=" in spec and not spec.startswith(("\\\\", "/")) and spec.index("=") < spec.find("\\") if "\\" in spec else "=" in spec:
            label, spec_rest = spec.split("=", 1)
            label = label.strip()
        else:
            label, spec_rest = "", spec
        parts = spec_rest.rsplit(":", 2)
        if len(parts) == 3 and parts[1].isdigit() and parts[2].isdigit():
            p_str, lvl_str, slots_str = parts
            exp_slots: int | None = int(slots_str)
        else:
            p_str, lvl_str = spec_rest.rsplit(":", 1)
            exp_slots = None
        ref_path = Path(p_str.strip())
        eff_label = label or f"local:{ref_path.parent.name}/{ref_path.name}"
        entries.append((eff_label, ref_path, int(lvl_str), exp_slots))
    return entries

LEGACY_PREFIXES = {"26", "2E", "36", "3E", "64", "65", "66", "67", "F0", "F2", "F3"}
VEX_EVEX_LEADS = {"62", "C4", "C5"}
VEC_REG_PAT = re.compile(r"\b[yz]mm\d+\b|\bxmm(1[6-9]|2\d|3[01])\b|\bk[0-7]\b", re.IGNORECASE)
DISASM_LINE_PAT = re.compile(r"^\s*([0-9A-Fa-f]{8,16}):\s+((?:[0-9A-Fa-f]{2}\s+)+)(.*)$")
CRT_GUARD_PAT = re.compile(r"\b(_Avx2WmemEnabled|__isa_available)\b")
AVX2_WMEM_GUARD_PAT = re.compile(r"\b_Avx2WmemEnabled\b")
UCRT_WMEM_AVX2_MNEMONICS = {"vmovd", "vpbroadcastw", "vmovdqu", "vpcmpeqw", "vpmovmskb", "vzeroupper"}
CRT_ALLOWED_FUNCS = {"wmemchr", "wmemcmp", "memchr", "memcmp", "memcpy", "memmove", "memset"}
CRT_ALLOWED_OBJ_SUBSTRS = (
    "libvcruntime:",
    "vcruntime",
    "msvcrt:",
    "msvcprt:",
    "libcpmt",
    "libcmt:",
    "ucrt",
)


def parse_pe64(path: Path) -> dict:
    data = path.read_bytes()
    if data[:2] != b"MZ":
        raise AssertionError(f"{path}: invalid DOS signature")
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise AssertionError(f"{path}: invalid PE signature")
    num_sections = struct.unpack_from("<H", data, e_lfanew + 6)[0]
    opt_size = struct.unpack_from("<H", data, e_lfanew + 20)[0]
    opt_off = e_lfanew + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != 0x20B:
        raise AssertionError(f"{path}: expected PE32+ (0x20B), got 0x{magic:X}")

    dd_off = opt_off + 112
    dirs = [struct.unpack_from("<II", data, dd_off + i * 8) for i in range(16)]

    sec_off = opt_off + opt_size
    sections = []
    for i in range(num_sections):
        vsz, vrva, rsz, roff = struct.unpack_from("<IIII", data, sec_off + i * 40 + 8)
        sections.append((vrva, max(vsz, rsz), roff))

    def rva_to_off(rva: int) -> int | None:
        for vrva, span, roff in sections:
            if vrva <= rva < vrva + span:
                return roff + (rva - vrva)
        return None

    def read_cstr(rva: int) -> str:
        off = rva_to_off(rva)
        if off is None:
            return ""
        end = data.index(0, off)
        return data[off:end].decode("ascii", errors="replace")

    imports: list[str] = []
    imp_rva, imp_sz = dirs[1]
    if imp_rva and imp_sz:
        off = rva_to_off(imp_rva)
        assert off is not None
        while True:
            orig_thunk, ts, fwd, name_rva, first_thunk = struct.unpack_from("<IIIII", data, off)
            if orig_thunk == 0 and name_rva == 0 and first_thunk == 0:
                break
            if name_rva:
                imports.append(read_cstr(name_rva))
            off += 20

    delay_imports: list[str] = []
    dimp_rva, dimp_sz = dirs[13]
    if dimp_rva and dimp_sz:
        off = rva_to_off(dimp_rva)
        assert off is not None
        while True:
            attrs, dll_name_rva, mod_h, iat, int_t, bound, unload, ts = struct.unpack_from("<IIIIIIII", data, off)
            if attrs == 0 and dll_name_rva == 0 and iat == 0:
                break
            if dll_name_rva:
                name = read_cstr(dll_name_rva)
                if name:
                    delay_imports.append(name)
            off += 32

    exports: list[str] = []
    exp_rva, exp_sz = dirs[0]
    if exp_rva and exp_sz:
        eoff = rva_to_off(exp_rva)
        assert eoff is not None
        num_names = struct.unpack_from("<I", data, eoff + 24)[0]
        names_rva = struct.unpack_from("<I", data, eoff + 32)[0]
        noff = rva_to_off(names_rva)
        assert noff is not None
        for i in range(num_names):
            nrva = struct.unpack_from("<I", data, noff + i * 4)[0]
            exports.append(read_cstr(nrva))

    return {
        "size": len(data),
        "imports": imports,
        "delay_imports": delay_imports,
        "exports": exports,
    }


def find_dumpbin() -> Path | None:
    vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Microsoft Visual Studio/Installer/vswhere.exe"
    roots: list[Path] = []
    if vswhere.is_file():
        out = subprocess.check_output(
            [str(vswhere), "-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
            text=True,
            creationflags=subprocess.CREATE_NO_WINDOW,
        ).strip()
        if out:
            roots.append(Path(out))
    vs_env = os.environ.get("VSINSTALLDIR", "").strip()
    if vs_env:
        vs_root = Path(vs_env)
        if vs_root.is_dir():
            roots.append(vs_root)
    for r in roots:
        for cand in sorted((r / "VC/Tools/MSVC").glob("*/bin/Hostx64/x64/dumpbin.exe"), reverse=True):
            if cand.is_file():
                return cand
    which_dumpbin = shutil.which("dumpbin.exe")
    if which_dumpbin:
        return Path(which_dumpbin)
    return None


def classify_vex_evex_line(raw_line: str) -> tuple[int, str] | None:
    """Return (address_int, stripped_instruction) if a dumpbin /disasm:bytes line uses VEX (C4/C5) or EVEX (62) or YMM/ZMM/k-regs."""
    m = DISASM_LINE_PAT.match(raw_line)
    if not m:
        return None
    addr = int(m.group(1), 16)
    byte_tokens = [b.upper() for b in m.group(2).split()]
    rest = m.group(3).strip()
    if not rest:
        # Continuation line of long instruction bytes (no mnemonic)
        return None

    first_opcode = None
    for bt in byte_tokens:
        if bt in LEGACY_PREFIXES:
            continue
        first_opcode = bt
        break

    if first_opcode in VEX_EVEX_LEADS:
        return (addr, raw_line.strip())
    # Exclude MSVC mangled symbol names (`?...@@K0@Z` where `K0` is DWORD+backref, not AVX-512 opmask `k0`).
    operands_only = re.sub(r"\?\S+", "", rest)
    if VEC_REG_PAT.search(operands_only):
        return (addr, raw_line.strip())
    return None


def parse_vex_evex_mnemonic(raw_line: str) -> tuple[str, bool]:
    """Return (lowercase_mnemonic, is_evex) for a dumpbin /disasm:bytes line."""
    m = DISASM_LINE_PAT.match(raw_line)
    if not m:
        return ("", False)
    byte_tokens = [b.upper() for b in m.group(2).split()]
    rest = m.group(3).strip()
    first_opcode = next((bt for bt in byte_tokens if bt not in LEGACY_PREFIXES), None)
    mnemonic = rest.split()[0].lower() if rest else ""
    return (mnemonic, first_opcode == "62")


def parse_map_symbols(map_path: Path) -> tuple[list[int], list[tuple[str, str, bool]]]:
    """Parse MSVC linker .map file into sorted (va_list, [(symbol, lib_obj, is_func), ...]) for .text (section 0001)."""
    entries: list[tuple[int, str, str, bool]] = []
    sym_pat = re.compile(r"^\s*0001:[0-9A-Fa-f]{8}\s+(\S+)\s+([0-9A-Fa-f]{16})\s+(f\s+)?(?:i\s+)?(.+?)\s*$")
    for line in map_path.read_text("utf-8", errors="replace").splitlines():
        m = sym_pat.match(line)
        if not m:
            continue
        sym_name = m.group(1)
        va = int(m.group(2), 16)
        is_func = bool(m.group(3))
        obj_src = m.group(4).strip()
        entries.append((va, sym_name, obj_src, is_func))
    entries.sort(key=lambda e: e[0])
    vas = [e[0] for e in entries]
    meta = [(e[1], e[2], e[3]) for e in entries]
    return vas, meta


def verify_vex_evex_isolation(
    repo_root: Path,
    main_dll: Path,
    map_path: Path | None = None,
    obj_dir: Path | None = None,
) -> dict:
    dumpbin = find_dumpbin()
    if not dumpbin:
        raise AssertionError("MSVC dumpbin.exe not found; cannot verify non-AVX2 TU & final PE isolation")

    build_dir = repo_root / "build"
    plugin_objs: list[Path] = []
    if obj_dir is not None:
        plugin_objs = sorted(obj_dir.rglob("*.obj"))
    else:
        for obj in build_dir.rglob("*.obj"):
            s = str(obj).replace("\\", "/")
            if "/ue_capture.dir/" in s or "/ue_capture_encoding.dir/" in s:
                plugin_objs.append(obj)
    if not plugin_objs:
        raise AssertionError(f"No plugin .obj files found under {obj_dir or build_dir}")

    # Layer 1: Audit EVERY plugin .obj with `/disasm:bytes` (catches XMM-width EVEX/VEX as well as YMM/ZMM!)
    avx2_obj_hits = 0
    leaked_objs: dict[str, list[str]] = {}
    checked_objs: list[str] = []
    audited_obj_names: set[str] = set()
    guarded_inlined_wmem_funcs: set[tuple[str, str]] = set()

    for obj in sorted(plugin_objs):
        obj_leaf_low = obj.name.lower()
        audited_obj_names.add(obj_leaf_low)
        proc = subprocess.run(
            [str(dumpbin), "/nologo", "/disasm:bytes", str(obj)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            creationflags=subprocess.CREATE_NO_WINDOW,
            check=True,
        )
        cur_func = "<top>"
        func_guarded = False
        func_wmem_guarded = False
        func_hits: list[tuple[str, str, bool]] = []
        obj_hits: list[str] = []
        obj_leaks: list[str] = []

        def flush_func() -> None:
            if not func_hits or obj_leaf_low == "simd_pack_avx2.cpp.obj":
                return
            cur_sym = cur_func.split()[0]
            is_standalone_crt = func_guarded and (
                cur_sym in CRT_ALLOWED_FUNCS or cur_sym.startswith("__std_")
            )
            if is_standalone_crt:
                return
            # MSVC 2022 (v14.4x) can inline UCRT `<wchar.h>` `__inline wmemcmp`/`wmemchr`, which
            # checks `_Avx2WmemEnabled` at runtime before executing only the 6 VEX wmem opcodes.
            is_inlined_ucrt_wmem = func_wmem_guarded and all(
                (not is_evex) and (mn in UCRT_WMEM_AVX2_MNEMONICS)
                for _, mn, is_evex in func_hits
            )
            if is_inlined_ucrt_wmem:
                guarded_inlined_wmem_funcs.add((obj_leaf_low, cur_sym.lower()))
                return
            for text_line, _, _ in func_hits:
                obj_leaks.append(f"{cur_func}: {text_line}")

        for raw_line in proc.stdout.splitlines():
            if raw_line and not raw_line.startswith(" ") and raw_line.endswith(":"):
                flush_func()
                cur_func = raw_line[:-1].strip()
                func_guarded = False
                func_wmem_guarded = False
                func_hits = []
                continue
            if CRT_GUARD_PAT.search(raw_line):
                func_guarded = True
            if AVX2_WMEM_GUARD_PAT.search(raw_line):
                func_wmem_guarded = True
            hit = classify_vex_evex_line(raw_line)
            if hit is not None:
                _, text_line = hit
                obj_hits.append(text_line)
                mn, is_evex = parse_vex_evex_mnemonic(raw_line)
                func_hits.append((text_line, mn, is_evex))
        flush_func()

        if obj_leaf_low == "simd_pack_avx2.cpp.obj":
            avx2_obj_hits = len(obj_hits)
            checked_objs.append(f"{obj.name} (AVX2-isolated, {avx2_obj_hits} VEX/EVEX ops)")
        else:
            if obj_hits and not obj_leaks:
                checked_objs.append(f"{obj.name} (0 unguarded VEX/EVEX, {len(obj_hits)} guarded CRT ops)")
            else:
                checked_objs.append(f"{obj.name} (0 VEX/EVEX)")
            if obj_leaks:
                leaked_objs[obj.name] = obj_leaks[:10]

    if avx2_obj_hits == 0:
        raise AssertionError("simd_pack_avx2.cpp.obj missing or contained zero VEX/EVEX instructions")
    if leaked_objs:
        raise AssertionError(f"Non-AVX2 .obj TU leaked VEX/EVEX instructions: {json.dumps(leaked_objs, indent=2)}")

    # Layer 2: Audit the FINAL DELIVERED `main.dll` using linker `.map` symbol attribution!
    eff_map_path = map_path if map_path is not None else (build_dir / "main.map")
    if not eff_map_path.is_file():
        raise AssertionError(f"Missing linker map for final PE VEX/EVEX audit: {eff_map_path}")
    sym_vas, sym_meta = parse_map_symbols(eff_map_path)
    if not sym_vas:
        raise AssertionError(f"Failed to parse .text symbols from {eff_map_path}")

    pe_proc = subprocess.run(
        [str(dumpbin), "/nologo", "/disasm:bytes", str(main_dll)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        creationflags=subprocess.CREATE_NO_WINDOW,
        check=True,
    )
    pe_avx2_hits = 0
    pe_crt_hits = 0
    pe_text_jumptable_skipped = 0
    pe_leaks: list[str] = []
    jmptbl_pat = re.compile(r"^\$LN\d+$")
    for raw_line in pe_proc.stdout.splitlines():
        hit = classify_vex_evex_line(raw_line)
        if hit is None:
            continue
        va, text_line = hit
        idx = bisect.bisect_right(sym_vas, va) - 1
        if idx < 0:
            pe_leaks.append(f"<unmapped VA 0x{va:X}>: {text_line}")
            continue
        sym_name, obj_src, is_func = sym_meta[idx]
        obj_low = obj_src.lower()
        sym_low = sym_name.lower()
        obj_leaf = Path(obj_src.split(":")[-1]).name.lower()
        if (not is_func) and jmptbl_pat.match(sym_name) and (
            obj_leaf in audited_obj_names or any(sub in obj_low for sub in CRT_ALLOWED_OBJ_SUBSTRS)
        ):
            # Non-function `$LN<n>` label in MSVC .map belonging to a Layer-1-audited .obj or CRT is a read-only
            # switch RVA/index data table embedded in `.text` (never executed as instructions).
            pe_text_jumptable_skipped += 1
            continue
        if "simd_pack_avx2.cpp.obj" in obj_low:
            pe_avx2_hits += 1
        elif any(sub in obj_low for sub in CRT_ALLOWED_OBJ_SUBSTRS) or any(
            sym_low == fn or sym_low.startswith(fn + "@") or sym_low.startswith("?" + fn + "@") or sym_low.startswith("__std_")
            for fn in CRT_ALLOWED_FUNCS
        ):
            pe_crt_hits += 1
        else:
            mn, is_evex = parse_vex_evex_mnemonic(text_line)
            if (obj_leaf, sym_low) in guarded_inlined_wmem_funcs and (not is_evex) and (mn in UCRT_WMEM_AVX2_MNEMONICS):
                pe_crt_hits += 1
            else:
                pe_leaks.append(f"{obj_src} :: {sym_name}: {text_line}")

    if pe_avx2_hits == 0:
        raise AssertionError("Delivered main.dll contained zero AVX2 instructions attributed to simd_pack_avx2.cpp.obj")
    if pe_leaks:
        raise AssertionError(
            f"Delivered main.dll leaked {len(pe_leaks)} VEX/EVEX instructions outside simd_pack_avx2.cpp.obj:\n"
            + "\n".join(pe_leaks[:15])
        )

    return {
        "dumpbin": str(dumpbin),
        "checked_objs": len(checked_objs),
        "obj_avx2_ops": avx2_obj_hits,
        "pe_audited": str(main_dll),
        "map_audited": str(eff_map_path),
        "pe_map_symbols": len(sym_vas),
        "pe_avx2_ops": pe_avx2_hits,
        "pe_crt_guarded_ops": pe_crt_hits,
        "pe_text_jumptable_data_skipped": pe_text_jumptable_skipped,
        "pe_leaked_ops": 0,
        "avx2_isolated_ok": True,
    }


def verify_offline_abi(
    main_dll: Path,
    repo_root: Path,
    expect_profile: str | None,
    require_ue4ss: list[str],
    skip_local_refs: bool = False,
) -> list[dict]:
    dll = ctypes.CDLL(str(main_dll))
    dll.uecap_verify_ue4ss_pe_abi.argtypes = [ctypes.c_wchar_p, ctypes.c_char_p, ctypes.c_int]
    dll.uecap_verify_ue4ss_pe_abi.restype = ctypes.c_int

    def run_check(label: str, target: Path, expect_level: int, expect_slots: int | None = None) -> dict:
        if not target.is_file():
            raise AssertionError(f"{label}: required UE4SS binary not found: {target}")
        buf = ctypes.create_string_buffer(4096)
        rc = dll.uecap_verify_ue4ss_pe_abi(str(target), buf, len(buf))
        payload = json.loads(buf.value.decode("utf-8"))
        if expect_profile:
            assert payload["abi_profile"] == expect_profile, (
                f"{label}: abi_profile mismatch: got {payload['abi_profile']!r}, expected {expect_profile!r}"
            )
        assert rc == expect_level, f"{label}: expected rc={expect_level}, got rc={rc}, payload={payload}"
        assert payload["bridge_level"] == expect_level, f"{label}: mismatch payload={payload}"
        assert payload["load_abi_ok"] == (expect_level >= 1), f"{label}: load_abi_ok mismatch: {payload}"
        assert payload["level2_reflection_ok"] == (expect_level >= 2), f"{label}: level2_reflection_ok mismatch: {payload}"
        if expect_slots is not None and expect_level >= 1:
            assert payload["verified_vtable_slots"] == expect_slots, (
                f"{label}: expected verified_vtable_slots={expect_slots}, got {payload}"
            )
        return {"label": label, "path": str(target), **payload}

    bin_dir = repo_root / "build/bin"
    if not (bin_dir / "mock_ue4ss_exp.dll").is_file() and (bin_dir / "Release/mock_ue4ss_exp.dll").is_file():
        bin_dir = bin_dir / "Release"

    results = [
        run_check("mock_ue4ss_exp", bin_dir / "mock_ue4ss_exp.dll", 2, 16),
        run_check("mock_ue4ss_v301_dev", bin_dir / "mock_ue4ss_v301_dev.dll", 2, 16),
        run_check("mock_ue4ss_v301_official", bin_dir / "mock_ue4ss_v301.dll", 1, 10),
        run_check("mock_ue4ss_level1", bin_dir / "mock_ue4ss_level1.dll", 1, 16),
        run_check("mock_ue4ss_bad_abi", bin_dir / "mock_ue4ss_bad_abi.dll", 0, None),
    ]

    for spec in require_ue4ss:
        # Format: <path>:<expected_level>[:<expected_slots>]  (handle Windows drive letter C:\...)
        parts = spec.rsplit(":", 2)
        if len(parts) == 3 and parts[1].isdigit() and parts[2].isdigit():
            p_str, lvl_str, slots_str = parts
            exp_slots = int(slots_str)
        else:
            p_str, lvl_str = spec.rsplit(":", 1)
            exp_slots = None
        exp_lvl = int(lvl_str)
        target_p = Path(p_str)
        results.append(run_check(f"required:{target_p.parent.name}/{target_p.name}", target_p, exp_lvl, exp_slots))

    for label, ref_path, expect_lvl, expect_slots in _parse_env_local_reference_ue4ss_dlls():
        if skip_local_refs:
            continue
        if ref_path.is_file():
            results.append(run_check(label, ref_path, expect_lvl, expect_slots))
    return results


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dll", default=None, help="Path to built main.dll (defaults to Mods/UECapture/dlls/main.dll)")
    ap.add_argument("--map", default=None, help="Path to linker main.map (defaults to build/main.map)")
    ap.add_argument("--obj-dir", default=None, help="Optional directory containing archived plugin .obj files")
    ap.add_argument("--expect-profile", default=None, help="Assert compiled ABI profile name")
    ap.add_argument(
        "--require-ue4ss",
        action="append",
        default=[],
        help="Required UE4SS.dll offline ABI assertion: <path>:<expected_level>[:<expected_slots>]",
    )
    ap.add_argument(
        "--skip-local-refs",
        action="store_true",
        help="Skip probing optional external machine-local UE4SS reference DLLs",
    )
    args = ap.parse_args()

    repo_root = Path(__file__).resolve().parents[1]
    main_dll = Path(args.dll).resolve() if args.dll else (repo_root / "Mods/UECapture/dlls/main.dll")
    map_path = Path(args.map).resolve() if args.map else None
    obj_dir = Path(args.obj_dir).resolve() if args.obj_dir else None
    assert main_dll.is_file(), f"Missing built DLL: {main_dll}"

    pe = parse_pe64(main_dll)
    norm_lower = {i.lower() for i in pe["imports"]}
    delay_lower = {i.lower() for i in pe["delay_imports"]}
    all_imports = norm_lower | delay_lower

    bad = sorted(all_imports & FORBIDDEN_IMPORTS)
    assert not bad, f"Forbidden static/delay imports present in {main_dll}: {bad}"
    assert "msvcp140.dll" in norm_lower and "vcruntime140.dll" in norm_lower, (
        f"Expected Release /MD dynamic CRT imports (MSVCP140.dll + VCRUNTIME140.dll), got {pe['imports']}"
    )
    assert "msvcp140d.dll" not in norm_lower and "vcruntime140d.dll" not in norm_lower, (
        f"Unexpected Debug CRT imports in {main_dll}: {pe['imports']}"
    )

    exp_set = set(pe["exports"])
    missing_exp = sorted(REQUIRED_EXPORTS - exp_set)
    assert not missing_exp, f"Missing required exports: {missing_exp}"
    lua_exp = sorted(e for e in exp_set if e.startswith("uecap_lua_"))
    assert not lua_exp, f"Legacy Lua exports still present: {lua_exp}"

    avx = verify_vex_evex_isolation(repo_root, main_dll, map_path, obj_dir)
    abi_results = verify_offline_abi(main_dll, repo_root, args.expect_profile, args.require_ue4ss, args.skip_local_refs)

    summary = {
        "ok": True,
        "dll": str(main_dll),
        "size": pe["size"],
        "imports": pe["imports"],
        "delay_imports": pe["delay_imports"],
        "exports": pe["exports"],
        "avx2_isolation": avx,
        "offline_abi_checks": abi_results,
    }
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

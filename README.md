<div align="center">

<img src="docs/assets/logo.svg" width="160" height="160" alt="UECapture Logo" />

# UECapture

**Universal Pure-C++ RE-UE4SS Mod for Deterministic Video & Sample-Exact Audio Capture in Unreal Engine (RE-UE4SS Target: `UE 4.7 – 5.8`)**

<p>
  <a href="README.md"><strong>English</strong></a> &nbsp;|&nbsp;
  <a href="README.zh-CN.md">简体中文</a>
</p>

<p>
  <img src="https://img.shields.io/badge/License-GPL--3.0-111111?style=flat-square&logo=gnu&logoColor=white" alt="GPL-3.0 License" />
  <img src="https://img.shields.io/badge/Platform-Windows%20x64-111111?style=flat-square" alt="Windows x64" />
  <img src="https://img.shields.io/badge/Engine-UE%204.7%20--%205.8-111111?style=flat-square&logo=unrealengine&logoColor=white" alt="Unreal Engine 4.7 - 5.8" />
  <img src="https://img.shields.io/badge/Loader-RE--UE4SS%20%2F%20Proxy%20DLL-111111?style=flat-square" alt="RE-UE4SS or Proxy DLL Loader" />
  <img src="https://img.shields.io/badge/Graphics-D3D12%20%2F%20D3D11%20Zero--Copy-111111?style=flat-square" alt="D3D12 / D3D11 Zero-Copy" />
</p>

</div>

---

> [!IMPORTANT]
> **In-Process Mod / DLL Loader Required**: **UECapture is an in-process pure C++ DLL (`Mods/UECapture/dlls/main.dll`)**, not a standalone desktop `.exe` recorder.
> - **Recommended (`Level 2`, full features)**: Load into the target Unreal Engine game via a **16-slot [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) v3 dev/experimental or v4.0+ build** that passes reflection symbol and callback registration checks — this enables built-in GameThread slow-render/fast-render lockstep (`engine_capture_options`), Camera (`camera_ctl`), and Sequencer (`sequence_ctl`) reflection.
> - **Compatible fallback (`Level 1`, video/audio capture)**: Official 10-slot RE-UE4SS `v3.0.1` (or 16-slot builds missing required reflection symbols) loads in `Level 1` mode for DXGI SwapChain video & audio capture without GameThread reflection.
> - **Standalone C API via custom plugin / proxy DLL (`bridge_level = 0`)**: Because `main.dll` has no static `UE4SS.dll` import coupling, another custom x64 plugin or proxy DLL with equivalent in-process loading capability can load it directly for **standalone DXGI SwapChain video/audio capture & RPC** (see [Custom Loader / Proxy DLL C API](#option-c--standalone-c-api-via-custom-plugin--proxy-dll-bridge_level--0); note that standalone C loading does **not** attach the built-in UE4SS `Level 2` reflection bridge).

> **Capture native 4K (or higher) high-quality Unreal Engine footage at target framerates from `1` to `240 FPS` even on a laptop or mid-range GPU — as long as VRAM fits the scene — or accelerate lightweight batch captures above real-time speed.**

Unlike external screen recorders that passively sample wall-clock frames at whatever speed your GPU runs in real time, **UECapture** runs inside the UE4/UE5 process to bind fixed-step simulation (`FixedFrameRate`), RHI presentation (`--pacing game_tick`), and deterministic virtual audio (`virtual_wasapi`) when running on a `Level 2` RE-UE4SS host — turning shipped games into controllable capture pipelines without game source code or `.pdb` symbols.

---

## Table of Contents

- [Quick Start & Installation (RE-UE4SS / Custom Loader)](#quick-start--installation-re-ue4ss--custom-loader)
- [Core Capabilities & Highlights](#core-capabilities--highlights)
- [Architecture Overview](#architecture-overview)
- [Problems UECapture Solves](#problems-uecapture-solves)
- [Current Limitations & Unsolved Problems](#current-limitations--unsolved-problems)
- [Usage & Invocation Recipes](#usage--invocation-recipes)
  - [Non-Intrusive Background Launch and Capture (Recommended for Agents)](#1-non-intrusive-background-launch-and-capture-recommended-for-agents)
- [Direct Named Pipe JSON RPC](#direct-named-pipe-json-rpc)
- [Building from Source & Verification](#building-from-source--verification)
- [License & Third-Party Notices](#license--third-party-notices)

---

## Quick Start & Installation (RE-UE4SS / Custom Loader)

### 1. Prerequisites
- **OS**: Windows 10/11 x64 (**Windows 11 or Windows Server 2022 `Build 20348+`** is required for `Tier 3` WASAPI Process-Tree Loopback; standard Windows 10 22H2 is `Build 19045`).
- **In-Process Loader (RE-UE4SS Recommended, or Custom Plugin / Proxy DLL)**:
  - **Recommended (`Level 2` built-in reflection)**: Install a 16-slot [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) v3 dev/experimental or **v4.0+** build (upstream RE-UE4SS v4.0.0 targets `UE 4.7 – 5.8`). Always verify live `bridge_level` (`2`) and `capture_ready` (`true`) via `status`, since a 16-slot build missing required reflection exports still drops to `Level 1`.
  - **Compatible fallback (`Level 1`)**: Official 10-slot RE-UE4SS `v3.0.1` loads in `Level 1` (SwapChain video/audio capture without GameThread reflection).
  - **Standalone C API (`bridge_level = 0`)**: See Option C below for custom x64 plugins / proxy DLLs.
- **Python (x64)**: **64-bit (x64) Python `3.10+`** (required by `deploy.ps1` to load 64-bit `main.dll` for offline PE ABI preflight, and used by `host/uecap_agent.py`).
- **FFmpeg (Visible to the Game Process)**: `ffmpeg.exe` and `ffprobe.exe` must be discoverable on the **system/game-process `PATH`** (or via `UECAP_FFMPEG_PATH` pointing to `ffmpeg.exe`). Note that **even NVIDIA Zero-Copy capture spawns `ffmpeg.exe` for container muxing**, so when attaching to an already-running game, make sure FFmpeg is in that game process's environment.
- **GPU & Runtime**: MSVC x64 `/MD` runtime (`vcruntime140.dll` / `msvcp140.dll`). NVIDIA **NVENC API `13.0+`** driver & GPU (plus device/codec/shared-resource support and sufficient DXGI VRAM budget) are required for In-VRAM Zero-Copy; otherwise UECapture falls back through vendor-sorted FFmpeg hardware encoders (`nvenc` / `amf` / `qsv` / `mf`) and `libx264`.

### 2. Deploy UECapture into Your Game

#### Option A — 1-Command Transactional Deployment for RE-UE4SS (Recommended)
Run `deploy.ps1` pointing to either your game's root folder or its `ue4ss` directory:

```powershell
powershell -ExecutionPolicy Bypass -File .\deploy.ps1 -GameOrUe4ssDir "C:\Games\MyUE5Game"
```

What `deploy.ps1` does automatically:
1. Locates the game's `Binaries\Win64\ue4ss` (or flat `Binaries\Win64`) UE4SS installation.
2. When a target `UE4SS.dll` is present, runs a **read-only offline PE ABI preflight** via x64 Python (`uecap_verify_ue4ss_pe_abi`), reporting `Level 2` vs `Level 1` and refusing incompatible `UE4SS.dll` binaries unless `-Force` is specified (`-Force` only bypasses this preflight, never filesystem transaction safety checks).
3. Atomically copies `Mods\UECapture\dlls\main.dll` and `Mods\UECapture\enabled.txt` with rollback-safe backup.

#### Option B — Manual RE-UE4SS Mod Placement
Copy `Mods\UECapture\` into your game's UE4SS `Mods\` directory:

```text
<GameRoot>\<Project>\Binaries\Win64\ue4ss\Mods\UECapture\
├── dlls\
│   └── main.dll
└── enabled.txt
```
*(For flat UE4SS installs where `UE4SS.dll` sits directly in `Binaries\Win64\`, place `UECapture\` under `Binaries\Win64\Mods\`.)*

#### Option C — Standalone C API via Custom Plugin / Proxy DLL (`bridge_level = 0`)
Because `Mods/UECapture/dlls/main.dll` has zero static `UE4SS.dll` import dependency, an external x64 loader or proxy DLL can load it directly for **standalone DXGI SwapChain capture, audio capture, and Named Pipe RPC** (without built-in UE4SS `Level 2` reflection):
- Load `main.dll` inside the target x64 game process and call `uecap_initialize()` **only after leaving `DllMain`** (initialization spawns and waits on worker/probe threads, and the module pins itself for the process lifetime).
- Verify `uecap_initialize()` returns success and poll `status` until `capture_ready == true`.
- See [native/ue_capture_api.h](native/ue_capture_api.h) for the exact C signatures (`uecap_initialize`, `uecap_shutdown`, `uecap_command_json`, `uecap_notify_game_tick`): call `uecap_shutdown()` on a control thread before teardown, and check `uecap_command_json()`'s returned full response byte length against your buffer size to detect truncation.
- Note: `uecap_notify_game_tick()` only signals tick cadence/sync; it does **not** wire UE4SS reflection objects, so `engine_capture_options`, `camera_ctl`, and `sequence_ctl` require an active UE4SS **`Level 2`** host.

### 3. Verify Loading
Launch your game normally (with RE-UE4SS or your custom loader active), then run:

```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
```

Confirm `"capture_ready": true` and check `"bridge_level"` (`2` for full GameThread/director features, `1` for UE4SS SwapChain-only, `0` for standalone C API).

---

## Core Capabilities & Highlights

<div align="center">
  <img src="docs/assets/time-dilation-en.svg" width="960" alt="UECapture Deterministic Slow-Render and Fast-Render Time Dilation" />
</div>

### 1. Deterministic Slow-Render & Fast-Render Time Dilation (Requires Active UE4SS `Level 2`)
- **Slow-Render (Offline-Grade Quality on Sufficient-VRAM GPUs)**: Locks Unreal's simulation step (`GEngine->bUseFixedFrameRate` / `FixedFrameRate`) to your target output framerate (`1–240 FPS`, clamped in `capture_manager.cpp`). When capturing with `--pacing game_tick`, UECapture enforces fixed-step CFR output and runs a bounded `GT ↔ RHI` catch-up gate (plus `r.GTSyncType=1` where supported by the engine) while auditing `tick_delta_mismatches`, timeouts, and `dropped_frames` in final telemetry. Even a laptop or mid-range GPU rendering heavy native 4K Lumen or Path-Traced scenes at `5–15 FPS` can record smooth `60 FPS` or `120 FPS` masters — **provided physical GPU VRAM holds the scene buffers and wall-clock wait budgets are sized accordingly** (for very long low-FPS takes, use `start` + polling `wait` because `record` enforces an automatic ~15× target-duration wait budget).
- **Fast-Render (Super-Realtime Batch Capture)**: On lightweight scenes, motion-reference datasets, or automated previews, set `super_realtime: "on"`, `super_realtime_mult` (up to `6.0×`, e.g., `3.0×`), `vsync: 0`, `max_fps: 0` (and `unfocused_fps_limit: 0` for background runs) with `--pacing game_tick`. When the GPU sustains `180–240` submitted FPS (and no `MovieSceneSlomoTrack` object is found in the loaded world, which clamps the effective multiplier back to `1.0×`), a 10-second 60 FPS clip takes an estimated ~`2.5–3.3` wall-clock seconds. Fast-render explicitly rejects **deterministic** audio combinations (video-only is recommended so sped-up video does not mismatch wall-clock audio).

### 2. Audio Backends & Honest Tier 1 / 2 / 3 Verification
- **`virtual_wasapi` Deterministic Clock (`Tier 1` & `Tier 2`)**: Intercepts `IAudioClient` / `IAudioRenderClient` in-process and advances an exact rational sample accumulator per rendered frame (for example, `48 kHz / 60 FPS` advances `800` integer samples/frame).
  - **`Tier 1` (`tier1_verified_deterministic`)**: Achieved on `--pacing game_tick` with an active `Level 2` bridge, an observed virtualizable WASAPI stream (such as Unreal's `AudioMixerXAudio2`), verified `r.OneFrameThreadLag=0` readback, and per-frame step binding — producing normal-pitch, zero-cumulative-drift audio eligible for `.mp4` / `.mkv` muxing (`--audio-delivery mux` or `both`), with optional live speaker monitoring (`--no-suppress-speakers`).
  - **`Tier 2` (Unverified Deterministic Candidate)**: Reported by `virtual_wasapi` or a `c_abi_provider` when strict `Tier 1` proof conditions are not all satisfied (e.g., mid-session stream resets or multi-stream middleware). Explicit `--audio-mode deterministic` defaults to requiring `Tier 1`, so falling back to `Tier 2` fails the session unless `--audio-max-tier tier2` is passed (and muxing `Tier 2` additionally requires `--allow-unverified-audio-mux`). `--allow-video-only-on-audio-unavailable` covers the case where no active render stream is observed; if observed streams exist but none are virtualizable, deterministic start still refuses. Mixing multiple tracks into a single audio stream requires `--audio-mix-policy explicit_mix`.
- **`process_loopback` Wall-Clock Reference (`Tier 3`)**: Selected when `--audio-mode realtime` is requested, or automatically when `--audio-mode auto` is combined with `--pacing realtime`, via Windows Process-Tree Loopback (**Windows 11 / Server 2022 `Build 20348+`**). Requires `--allow-unverified-audio-mux` when muxing (`--audio-delivery mux`/`both`).
- **Audio Deliverables by `--audio-delivery`**:
  - `wav` (default): keeps standalone `<output>.master.wav` (deterministic) or `<output>.proc_audio.wav` (process loopback) + `<output>.audio.json`.
  - `mux`: muxes audio into the video container with explicit `--audio-codec` and removes the intermediate `.wav` on success (keeps `<output>.audio.json`).
  - `both`: keeps both the muxed container and the standalone `.wav` + `<output>.audio.json`.

### 3. Single-Binary Zero-Coupling Pure C++ DLL (`UE 4.7 – 5.8` via RE-UE4SS)
- One compiled DLL (`Mods/UECapture/dlls/main.dll`) requires zero game source code, zero `.pdb` symbols, and zero static `UE4SS.dll` / `d3d12.dll` / `dxgi.dll` import coupling.
- Scans `10..32` `CppUserModBase` vtable slots and verifies reflection exports & callback registration at load time (`Level 2` when all checks pass; automatic `Level 1` otherwise).
- AVX2 pixel-packing kernels are compiled into an isolated translation unit behind runtime CPUID/XGETBV checks (`0` leaked VEX/EVEX instructions outside AVX2 code).

### 4. D3D12/D3D11 Hardware Encoding & Color-Space Verification
- **In-VRAM NVENC Zero-Copy (NVIDIA)**: Requires **NVENC API `13.0+`** plus device/codec/shared-resource support and sufficient live DXGI VRAM budget. Keeps raw frames in GPU memory (GPU-side copy/format conversion may still occur) for `AV1`, `HEVC 10-bit`, and `H.264` (`4:2:0` / `4:4:4`).
- **Vendor-Sorted Readback Fallback**: When Zero-Copy is unavailable or disabled, the readback pipeline probes encoders sorted by active adapter vendor (including FFmpeg NVENC on NVIDIA, AMF on AMD, QSV on Intel, Media Foundation, and software `libx264`).
- **Dual-Active `DIRECT` Queue Proof (DLSS-G Streamline / FSR3)**: Binds SwapChain presentation queues via creation, `ResizeBuffers1`, or live `Present` queue proof; if multi-queue ownership cannot be proven safely, fails honestly with `ambiguous_multi_active_direct_queues` rather than risking unsafe synchronization.
- **HDR10 vs. 10-Bit SDR Signal Priority**: Resolves source color space in strict priority order: manual `--source-color-space` override → observed `IDXGISwapChain3::SetColorSpace1` → engine HDR CVar probe (when available) → pixel-format default. `--preserve-hdr10` requests ST.2084 PQ (`BT.2020`) preservation when the source is classified as HDR10 and a 10-bit encoder initializes (readback falls back to NV12 SDR if 10-bit encoder init fails).

### 5. Non-Intrusive Background Automation, Director Controls & Reversible LIFO Restore
- **Background Launch & Window Guard**: `--launch-mode background` starts the game without activating foreground focus; `--window-mode unocclude_bottom` applies `SW_SHOWNOACTIVATE` + `HWND_BOTTOM` (note that `HWND_BOTTOM` alone does not guarantee an unobstructed window if another maximized foreground window covers it; combine with `t.IdleWhenNotForeground=0` in `Level 2` sessions).
- **Camera & Sequencer Director API (`Level 2`)**: Supports `tripod` (automatically suppresses camera cuts), `wide`, `fixed`, `follow`, piecewise keyframe interpolation with optional `ease` curves, and `LevelSequence` `[start_frame, end_frame)` clipping (matching via `filter` / `sequence` / `actor_name` / `asset_name`, both on currently playing matched sequences and on future plays when `on_new_play: true`). Session-scoped `--camera-ctl-json` / `--sequence-ranges-json` auto-restore on session end; standalone `camera-ctl` / `sequence-ctl` overrides persist until explicitly restored.
- **Reversible LIFO Restore**: Session stop and `restore-all` restore EngineGT and Camera/Sequencer overrides in strict LIFO order while the GameThread is active (`restore-all` returns camera/sequencer status and fails with `restore_all_incomplete` if incomplete; query `status` for session-level `host_restored`, `engine_restore_pending`, and `camseq_restore_failed`; `clear_camera_fade: "force_clear"` invokes `StopCameraFade` and restores readable pre-override fields). Window placement and host-saved WASAPI process mute are restored separately via `window-ctl --mode restore` and `mute-process --mode restore`.

---

## Architecture Overview

<div align="center">
  <img src="docs/assets/architecture-en.svg" width="960" alt="UECapture Architecture Diagram" />
</div>

### End-to-End Capture Session Lifecycle

```mermaid
sequenceDiagram
    autonumber
    participant Agent as uecap_agent.py / RPC Client
    participant Pipe as main.dll (Message Named Pipe)
    participant GT as GameThread (Level 2 Bridge)
    participant GPU as DXGI Hook & NVENC/FFmpeg
    participant Aud as virtual_wasapi / Loopback

    Agent->>Pipe: {"op":"start", pacing:"game_tick", fps, codec, engine_capture_options, capture_audio}
    Pipe->>GT: Enqueue Apply (FixedFrameRate, r.GTSyncType=1, CVars, Camera/Seq)
    GT-->>Pipe: Cross-frame WorldDeltaSeconds & HDR Ack
    Pipe->>Aud: Arm deterministic virtual clock (or Tier 3 loopback)
    loop Every Frame (game_tick Lockstep)
        GT->>GPU: Bounded GT↔RHI catch-up gate (audits tick_delta & drops)
        GPU->>GPU: In-VRAM Zero-Copy / Readback -> Encode Frame N
        GPU->>Aud: Advance rational sample accumulator (e.g. 800 @ 48kHz/60fps)
    end
    Agent->>Pipe: {"op":"wait"} / {"op":"stop"}
    Pipe->>GPU: Drain encoder ring & close video container
    Pipe->>Aud: Flush WAV / emit .audio.json (+ native mux per audio_delivery)
    Pipe->>GT: LIFO Restore (CVars, FixedFrameRate, Camera, Seq, HUD)
    Pipe-->>Agent: Final telemetry JSON (host_restored, frames, drops, audio tier)
```

---

## Problems UECapture Solves

| Real-World Pain Point | Root Cause in Standard Recorders / Unreal | How UECapture Solves It |
| :--- | :--- | :--- |
| **4K Ultra / Path Tracing stutters & drops frames** | External recorders (OBS, ShadowPlay) sample wall-clock time; when the GPU renders at 12 FPS, recordings duplicate frames or stutter. | Locks `GEngine->FixedFrameRate` + `--pacing game_tick` bounded `GT ↔ RHI` lockstep (`1–240 FPS`) with explicit drop & tick-delta telemetry. |
| **`slomo` ruins game audio pitch or breaks sync** | Unreal's real-time audio mixer drains against wall-clock WASAPI buffers, causing pitched-down, choppy, or silent soundtracks. | `virtual_wasapi` steps Win32 WASAPI per rendered frame on `game_tick` (`Tier 1` on verified single-stream `AudioMixerXAudio2`, normal pitch). |
| **UE 5.4+ mid-session `tick_delta=2` coalescing** | Under GPU saturation with `r.VSync=0` & `r.GTSyncType=0`, `r.OneFrameThreadLag=0` only waits on RenderThread, allowing RHIThread overlap where 2 GameTicks coalesce into 1 Present. | Layer-1 bounded `NotifyGameTick ↔ OnPresent` catch-up gate (in `game_tick` mode) + Layer-2 conditional `r.GTSyncType=1` CVar guard. |
| **DLSS Frame Gen / FSR3 dual-queue capture errors** | Streamline (`sl.interposer`) & FSR3 introduce a second active `DIRECT` queue after late mod attach, breaking naive SwapChain queue assumptions. | Binds queues via creation / `ResizeBuffers1` / live `Present` proof and fails explicitly with `ambiguous_multi_active_direct_queues` if ownership cannot be proven. |
| **Dim/dark recordings on Windows HDR desktops** | Many games create `R10G10B10A2_UNORM` 10-bit SDR SwapChains while Windows HDR is enabled; blind format heuristics falsely tag them as HDR10 PQ. | Evaluates explicit `--source-color-space` → `SetColorSpace1` → engine HDR probe → format default before requesting PQ (`--preserve-hdr10`). |
| **Background capture throttles or steals focus** | Minimizing/occluding a DXGI window triggers `DXGI_STATUS_OCCLUDED` and `t.IdleWhenNotForeground`, slowing rendering. | `--launch-mode background` + `--window-mode unocclude_bottom` + `t.IdleWhenNotForeground=0` avoids focus stealing while keeping rendering active. |
| **Dirty game state left after recording** | Manual console commands (`r.SetRes`, `FixedFrameRate`, HUD toggle, camera overrides) stay stuck after recording stops. | LIFO undo stack restores EngineGT and Camera/Sequencer overrides on live GameThread stop or `restore-all` (reporting `host_restored` / `engine_restore_pending`). |

---

## Current Limitations & Unsolved Problems

UECapture reports **honest telemetry** instead of masking edge cases. Review what is **not** solved yet before deploying:

1. **Physical GPU VRAM Capacity Ceiling**:
   - Slow-render removes GPU *compute throughput (FPS)* bottlenecks, **not physical VRAM capacity limits**. If native 4K/8K textures, virtual shadow maps, Lumen, or Path Tracing G-Buffers exceed physical VRAM and cause paging stalls or `DXGI_ERROR_DEVICE_REMOVED`, UECapture cannot add VRAM (`--low-vram` and dynamic `r.Streaming.PoolSize` capping reduce capture-side footprint, but the scene still must fit).
2. **Wwise / FMOD Multi-Stream Audio & Constant Mixer Pipeline Offset**:
   - Titles using third-party middleware (`Wwise` / `FMOD`) with multiple concurrent streams or mid-session stream resets cannot currently be stepped cleanly through single-stream `virtual_wasapi`. Deterministic capture reports **`Tier 2`** (unverified deterministic candidate) or fails cleanly if no virtualizable stream exists; realtime capture uses **`Tier 3` (`process_loopback`)**. The public C ABI (`uecap_audio_register_provider`) is implemented, while concrete Wwise / FMOD / AudioMixer provider plugins are not yet bundled in this repository.
   - Even on verified `Tier 1` `AudioMixerXAudio2` captures (with exact sample counts across slow-render takes), a constant initial mixer-buffer latency offset (commonly observed around ~`70–90 ms` depending on mixer configuration) can remain before dedicated native provider calibration is added.
3. **Fast-Render (`super_realtime_mult > 1.0`) Rejects Deterministic Audio**:
   - Deterministic audio requires `super_realtime_mult <= 1.0` (rejected up front with `deterministic_audio_conflicts_with_super_realtime_dilation`). Explicit realtime audio uses wall-clock loopback and does not match sped-up video speed, so fast-render recipes are video-only.
4. **Platform, Graphics API, Loader & Anti-Cheat Scope**:
   - **Windows 10/11 x64 only** (**Windows 11 / Windows Server 2022 `Build 20348+`** required for `Tier 3` Process-Tree Loopback).
   - **D3D11 and D3D12 only** (no Vulkan, OpenGL, Linux/Proton, or console support).
   - **Single-player / offline Unreal Engine titles permitting in-process mod or proxy-DLL loading** — do **not** use with online multiplayer games protected by kernel anti-cheat (EAC, BattlEye, Vanguard, etc.).
   - Official **10-slot UE4SS `v3.0.1`** runs in **`Level 1`**, and standalone proxy-DLL C loading runs at **`bridge_level = 0`** (neither provides built-in `Level 2` GameThread slow-render/camera/sequencer reflection).
5. **Non-Engine Wall-Clock Game Timers**:
   - Custom game logic reading OS wall clocks (`QueryPerformanceCounter` / `std::chrono::steady_clock`) directly instead of Unreal's `WorldDeltaSeconds` will advance at real wall-clock speed during slow-render.
6. **HUD / Custom Slate Overlays**:
   - Captures the final presented SwapChain backbuffer. `hide_hud: true` requires a readable standard Unreal `AHUD` (missing/unreadable `AHUD` fails start when `hide_hud: true` is requested), and custom Slate/UMG widgets bypassing `AHUD::bShowHUD` remain visible unless disabled in-game.

---

## Usage & Invocation Recipes

> [!NOTE]
> **Shell Quoting & Argument Order**:
> - Inline JSON examples below require **PowerShell 7.3+ (`pwsh`)** using its default `Windows` or `Standard` native argument-passing mode. **Windows PowerShell 5.1 (`powershell.exe`) strips double quotes inside single-quoted JSON strings** when invoking `python.exe` — if you are on PowerShell 5.1, either switch to `pwsh`, escape internal quotes as `\"`, or call `pipe_rpc` from Python.
> - Global target flags (`--pid <PID>`, `--pipe \\.\pipe\ue4ss_capture_<PID>`, `--launch-mode`, `--exe`) must appear **before** the subcommand (`doctor`, `status`, `record`, `camera-ctl`, etc.).

### 1. Non-Intrusive Background Launch and Capture (Recommended for Agents)

This workflow is cross-verified across UE4/UE5 Shipping builds for unattended background automation and coding/testing agents.

#### Step 1 — Background Launch (`--launch-mode background`)
```powershell
python -X utf8 .\host\uecap_agent.py `
  --launch-mode background `
  --exe "C:\Games\MyUEGame\MyGame\Binaries\Win64\MyGame-Win64-Shipping.exe" `
  --launch-args "-Windowed -ResX=3840 -ResY=2160 -NoVSync" `
  --wait-pipe 120 `
  status
```
- **Target the Shipping binary directly**: Point `--exe` at `<Project>-Win64-Shipping.exe` rather than a launcher stub wrapper (stubs can strip `STARTUPINFO` `SW_SHOWNOACTIVATE` or show launcher confirmation dialogs). For Steam games, pass `--steam-app-id <AppId>` (or rely on `steam_appid.txt` auto-detection) so Steamworks attaches to the running client without relaunching.
- **Windowed args & `GameUserSettings.ini`**: Pass `-Windowed -ResX=... -ResY=... -NoVSync` (add `-ForceRes` if the game ignores resolution flags). Check whether the game's `GameUserSettings.ini` saves borderless fullscreen (`FullscreenMode=1`), which can create a desktop-sized `WS_POPUP` window that covers the screen if Z-order shifts; prefer true windowed mode (`FullscreenMode=2`) for unattended background runs.
- **Process audio muting (single-command vs. multi-step)**:
  - *Single-command launch + capture*: pass `--mute-boot` for video-only runs (mutes during boot/capture and restores on exit) or `--mute-until-record` together with `record ... --capture-audio` (mutes during boot, unmutes before recording starts; deterministic `virtual_wasapi` still silences physical speakers by default unless `--no-suppress-speakers` is passed).
  - *Multi-step sessions (launch via `status`, prepare scene, then run multiple `record`/`start` calls)*: `--mute-boot` on a standalone `status` call automatically restores WASAPI mute when `status` exits. For persistent silence across commands, either pass `--no-sound` at launch for strictly video-only runs, or run `uecap_agent.py --pid <PID> mute-process --mode mute` after launch (then unmute before audio capture via `--mute-until-record` or `mute-process --mode unmute`, re-mute between takes, and finish with `mute-process --mode restore`). Never pass `--no-sound` / `-nosound` if the session will capture audio.

#### Step 2 — Choose Recording Mode (Omit `--restore-window`)

- **Mode A — Standard Background Preview / Live Capture (`every_present`, works at `Level 0 / 1 / 2`)**:
  Lightweight, no GameThread `FixedFrameRate` handshake wait:
  ```powershell
  python -X utf8 .\host\uecap_agent.py --pid <PID> record `
    -o ".\captures\bg_preview.mp4" --duration 10 --fps 60 `
    --window-mode unocclude_bottom
  ```
- **Mode B — Deterministic Slow-Render & Optional `Tier 1` Audio in Background (`game_tick`, requires active `Level 2`)**:
  Include `"unfocused_fps_limit":0` (`t.IdleWhenNotForeground=0`) so Unreal does not throttle background rendering, and add `"disable_frame_gen":true` if the game has DLSS-G/FSR3 enabled:
  ```powershell
  python -X utf8 .\host\uecap_agent.py --pid <PID> record `
    -o ".\captures\bg_slowrender_4k60.mp4" `
    --pacing game_tick --fps 60 --duration 15 `
    --codec hevc --qp 20 --faststart `
    --window-mode unocclude_bottom `
    --capture-audio --audio-mode deterministic --audio-delivery mux --audio-codec aac `
    --engine-opts-json '{"fixed_fps":60,"max_fps":0,"vsync":0,"unfocused_fps_limit":0}'
  ```
  *(Omit `--capture-audio` and `--audio-*` for video-only capture; `--pid <PID>` can be omitted when only one UE game is running. For scripted triggers or heavy slow-render clips exceeding `record`'s ~15× wall-clock wait budget, use `start` + `wait`/`stop` instead. You can also combine Step 1 and Step 2 into one command by putting `--launch-mode background --exe ... --mute-until-record` before `record`.)*

#### Background Automation Guardrails
1. **Omit `--restore-window` on background `record` / `start`**: `--restore-window` restores prior Z-order when capture stops, which can bring the game window back over the desktop between takes. Call `window-ctl --mode restore` explicitly only when you want the window restored.
2. **Do not poll `window-ctl --mode unocclude_bottom --force-if-foreground` in a loop or run a custom single-HWND `SetWindowPos` timer**: `window-ctl` runs on the Named Pipe RPC thread (cross-thread with `SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS`, returning `zorder_applied: false`) and only targets the main game HWND, while single-HWND timers miss sibling UE4SS debug/console windows and do not restore the user's prior foreground window (`fg_before`). Rely on `--launch-mode background` at launch and `--window-mode unocclude_bottom` on `record`/`start`.
3. **Avoid `-NoSplash` with enabled UE4SS debug windows, and never pass `-UseFixedTimeStep`**: `-NoSplash` can let SwapChain initialize before late-spawning sibling UE4SS debug windows finish creating, causing `--launch-mode background` to return before those windows are pushed to `HWND_BOTTOM` (with default launch timing, UE4SS debug windows can stay enabled without editing `UE4SS-settings.ini`). `-UseFixedTimeStep` locks UE Shipping to `1/30 s` and breaks `FixedFrameRate`.
4. **Keep `--clear-camera-fade` omitted by default**: Some UE Shipping builds lack `UPROPERTY` reflection metadata on `PlayerCameraManager` fade fields, causing `true` / `assert_not_fading` to fail start. Only pass `--clear-camera-fade force_clear` when an actual cutscene/teleport camera fade dims the capture.
5. **Verify real background isolation across the full process tree**: Do not check only `GetForegroundWindow() == <MainGameHWND>`; confirm `GetForegroundWindow()` does not belong to **any** window in the game's process tree (including UE4SS debug/console windows), no desktop-sized borderless window from that tree covers the active window in Z-order, and (when capturing audio) `silent_due_to_session_mute` is `false`.

### 2. Health Audit & Hardware Encoder Probe
```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
python -X utf8 .\host\uecap_agent.py probe
```

### 3. Flagship Slow-Render: Native 4K 60 FPS Ultra + `Tier 1` Lockstep Audio Mux
Requires active UE4SS **`Level 2`**, `--pacing game_tick`, an observed virtualizable WASAPI audio stream (e.g., `AudioMixerXAudio2`), and verified `r.OneFrameThreadLag=0` readback + per-frame binding:
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\cinematic_4k60.mp4" `
  --pacing game_tick --fps 60 --duration 20 `
  --codec av1 --quality-mode master_uhq --cq 18 `
  --capture-audio --audio-mode deterministic --audio-delivery mux --audio-codec aac `
  --engine-opts-json '{"profile":"master_4k_native","fixed_fps":60,"hide_hud":true,"clear_camera_fade":"force_clear"}'
```
> **Tips**:
> - Pass `--no-suppress-speakers` to monitor live audio during capture; use `--audio-delivery wav` (default, outputs `<output>.master.wav`) or `--audio-delivery both` with `--audio-codec flac` (`.mkv`, lossless compressed) for archival.
> - `record` waits up to ~`15×` target clip duration in wall-clock time; for ultra-long or very slow takes (e.g., `5 FPS` live → `120 FPS` output), use `start` + repeated `wait` polling instead.

### 4. Fast-Render: Super-Realtime 3× Batch Video Capture (Video-Only, `Level 2`)
Unlocks VSync and `t.MaxFPS` under `--pacing game_tick` (add `"unfocused_fps_limit":0` when running in background; effective multiplier falls back to `1.0×` if a `MovieSceneSlomoTrack` object is found):
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\fast_batch_60fps.mp4" `
  --pacing game_tick --fps 60 --max-frames 600 `
  --codec hevc --quality-mode turbo_ull `
  --engine-opts-json '{"fixed_fps":60,"super_realtime":"on","super_realtime_mult":3.0,"vsync":0,"max_fps":0}'
```

### 5. Real-Time Zero-Copy Gameplay Capture (HDR10 Passthrough Request + `Tier 3` Audio)
Requests ST.2084 PQ (`BT.2020`) when the SwapChain is classified as HDR10 and a 10-bit encoder initializes (verify actual encoder in top-level `active_encoder` and final `bt2020` / `smpte2084` / 10-bit pixel format in the output JSON `ffprobe` block; `Tier 3` process loopback requires Windows 11 / Server 2022 `Build 20348+`):
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\gameplay_hdr10.mp4" `
  --pacing realtime --fps 60 --duration 30 `
  --codec hevc --preserve-hdr10 `
  --capture-audio --audio-mode realtime --audio-delivery mux --audio-codec aac --allow-unverified-audio-mux
```

### 6. Camera Lock, Sequencer Range Clipping & State Restoration (`Level 2`)
- **Standalone overrides** persist until restored: `restore-camera` restores only persistent `camera-ctl` overrides (leaving `sequence-ctl` ranges active), while `restore-all` restores both EngineGT and Camera/Sequencer overrides.
- **Session-scoped overrides** (`--camera-ctl-json` object / `--sequence-ranges-json` array or object passed to `start`/`record`) automatically restore when that capture session finishes.

```powershell
# Standalone: lock tripod camera (tripod automatically suppresses camera cuts;
# for explicit anti-cut outside tripod, set "disable_camera_cuts":true in --engine-opts-json)
python -X utf8 .\host\uecap_agent.py camera-ctl --json '{"mode":"tripod","fov":65}'

# Standalone: clip LevelSequence playback to [30, 180) using filter (also accepts sequence/actor_name/asset_name).
# Matches both currently playing sequences immediately and future starts when on_new_play is true.
python -X utf8 .\host\uecap_agent.py sequence-ctl --json '[{"filter":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# Session-scoped: apply camera & sequence overrides only for one recording session
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\directed_take.mp4" --pacing game_tick --fps 60 --duration 10 `
  --camera-ctl-json '{"mode":"tripod","fov":65}' `
  --sequence-ranges-json '[{"filter":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# Restore both EngineGT and Camera/Sequencer overrides (check ok: true; returns restore_all_incomplete on partial failure)
python -X utf8 .\host\uecap_agent.py restore-all
# Optional: query session status to inspect host_restored / engine_restore_pending
python -X utf8 .\host\uecap_agent.py status
# Restore window placement or host-saved WASAPI process mute separately when used
python -X utf8 .\host\uecap_agent.py window-ctl --mode restore
python -X utf8 .\host\uecap_agent.py mute-process --mode restore
```

---

## Direct Named Pipe JSON RPC

UECapture exposes a Win32 **message-mode** Named Pipe (`PIPE_TYPE_MESSAGE`) at `\\.\pipe\ue4ss_capture_<PID>`:
- **One connection = one request/response exchange**: connect, write one UTF-8 JSON message (`<= 64 KiB`), switch client handle to `PIPE_READMODE_MESSAGE`, read until the full message completes (looping on `ERROR_MORE_DATA`), and close the handle. Responses do **not** terminate with `\n` — do **not** use `readline()`.

In Python, import `pipe_rpc` from `host/uecap_agent.py` directly:

```python
import time
from host.uecap_agent import pipe_rpc

PIPE = r"\\.\pipe\ue4ss_capture_12345"  # Replace with target game PID

st = pipe_rpc(PIPE, {"op": "status"})
assert st.get("capture_ready"), f"Plugin not ready: {st}"

start = pipe_rpc(PIPE, {
    "op": "start",
    "output_path": r"C:\Captures\rpc_4k60.mp4",
    "fps": 60.0,
    "codec": "hevc",
    "pacing": "game_tick",
    "max_frames": 300,
    "capture_audio": True,
    "audio_mode": "deterministic",
    "audio_delivery": "wav",
    "engine_capture_options": {
        "profile": "master_4k_native",
        "fixed_fps": 60.0,
        "hide_hud": True,
    },
}, timeout_s=60.0)
assert start.get("ok"), f"Start failed: {start}"
sid = start["session_id"]

deadline = time.monotonic() + 300.0
while time.monotonic() < deadline:
    cur = pipe_rpc(PIPE, {"op": "wait", "timeout_ms": 5000}, timeout_s=15.0)
    if cur.get("session_id") != sid:
        raise RuntimeError(f"Session {sid} replaced by {cur.get('session_id')}: {cur}")
    state = cur.get("state")
    if state == "completed" and cur.get("ok"):
        print(cur)
        break
    if state in ("failed", "idle") or (state == "completed" and not cur.get("ok")):
        raise RuntimeError(f"Capture session {sid} did not succeed: {cur}")
    time.sleep(0.1)
else:
    raise TimeoutError(f"Timed out waiting for session {sid}")
```

Core RPC operations: `status`, `probe_encoders`, `start`, `wait`, `stop`, `window_ctl`, `camera_ctl`, `camera_status`, `sequence_ctl`, `trigger_timeline`, `restore_camera`, `restore_all`, `audio_start`, `audio_stop`, `audio_status`.

---

## Building from Source & Verification

Requires Visual Studio 2022 / 2026+ (MSVC x64 C++20 toolset), **CMake `3.22+`** (uses Ninja when present, or falls back to the x64 Visual Studio generator), **x64 Python `3.10+`**, and **FFmpeg (`libx264` + `libx265`) + `ffprobe`** on `PATH` for the control/audio test suites:

```powershell
# Build universal Release pure C++ DLL (/MD, /W4 /WX) + test targets
.\build.ps1 -Config Release

# 1. Offline PE import/export, AVX2 VEX/EVEX isolation & UE4SS ABI gate
python -X utf8 .\tests\verify_pe_and_abi.py --expect-profile ue4ss_v3_msvc143_md

# 2. Pure C++ GameThread, Camera/Sequencer, and Deterministic Audio regression suites
.\build\bin\verify_game_thread_cpp.exe
.\build\bin\verify_deterministic_audio_cpp.exe

# 3. Host agent protocol & Named Pipe control suites (requires FFmpeg with libx264/libx265 + ffprobe)
python -X utf8 .\tests\verify_host_layer1.py
python -X utf8 .\tests\verify_capture_control.py .\build\ci_control
```

> To include your own machine-local `UE4SS.dll` binaries in `verify_pe_and_abi.py`, set `UECAP_LOCAL_UE4SS_REFS` (semicolon-separated `[label=]<path>:<expected_level>[:<expected_slots>]`) or pass `--require-ue4ss <path>:<level>[:<slots>]`.

---

## License & Third-Party Notices

- **License**: Distributed under the **GNU General Public License v3.0 (`GPL-3.0`)**. See [LICENSE](LICENSE) for full terms.
- **Third-Party Headers**: `native/third_party/nvEncodeAPI.h` is redistributed under NVIDIA Corporation's MIT license notice retained in the header.
- **Trademarks**: Built for interoperability with [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) and [FFmpeg](https://ffmpeg.org/). Unreal® is a trademark or registered trademark of Epic Games, Inc. UECapture is an independent open-source project and is not affiliated with or endorsed by Epic Games, Inc.

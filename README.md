<div align="center">

<img src="docs/assets/logo.svg" width="160" height="160" alt="UECapture Logo" />

# UECapture

**Pure-C++ In-Process Deterministic Video & Lockstep Audio Capture Plugin for Unreal Engine (RE-UE4SS Target: `UE 4.7 – 5.8`)**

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

**UECapture** is an in-process pure-C++ capture plugin for shipped Unreal Engine (UE4 / UE5) titles—requiring no game source code or `.pdb` symbols—with unified CLI and Named Pipe JSON RPC control for high-fidelity recording and automation.

> [!TIP]
> **Key Features:**
> - **Deterministic Slow-Render & Fast-Render (`1–240 FPS`)**: Locks GameThread simulation to frame presentation, decoupling output frame rate from real-time GPU throughput (producing smooth 60 / 120 FPS high-resolution footage whenever VRAM fits the scene) and accelerating lightweight batch captures faster than real time.
> - **Non-Intrusive Background Capture & Automation**: Cold-launch, control, and record Unreal Engine games from CLI scripts or AI agents without interrupting normal desktop use—using in-process DWM window cloaking, taskbar suppression, and optional unfocused input isolation.
> - **Oversized & Multi-Monitor Source Capture**: Capture native backbuffer resolutions higher than the active monitor (such as 4K on a 2K display or 5K on a 4K display) in windowed mode, with automatic window restoration after capture stops.

> [!IMPORTANT]
> **Loader Modes**: UECapture ships as an in-process pure-C++ DLL (`Mods/UECapture/dlls/main.dll`) loaded into the target game process:
> - **`Level 2` (Full Features, Recommended)**: Load via a **16-slot [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) v3 dev/experimental or v4.0+ build** passing reflection symbol and callback checks to enable GameThread lockstep pacing (`engine_capture_options`), Camera (`camera_ctl`), and Sequencer (`sequence_ctl`) control.
> - **`Level 1` (Capture Only)**: Official 10-slot RE-UE4SS `v3.0.1` (or builds without required reflection symbols) automatically runs in `Level 1`, providing DXGI SwapChain video and audio capture without GameThread reflection.
> - **Standalone C API (`bridge_level = 0`)**: `main.dll` has no static `UE4SS.dll` dependency; custom x64 plugins or proxy DLLs can load it directly via [native/ue_capture_api.h](native/ue_capture_api.h) for DXGI video/audio capture and Named Pipe RPC (without the built-in UE4SS `Level 2` reflection bridge).

---

## Table of Contents

- [Quick Start & Installation](#quick-start--installation)
- [Core Features](#core-features)
- [Architecture](#architecture)
- [Usage & CLI Examples](#usage--cli-examples)
  - [Full Parameter & Reference Script Guide](docs/CLI_REFERENCE.md)
- [Direct Named Pipe JSON RPC](#direct-named-pipe-json-rpc)
- [Known Limitations & Troubleshooting](#known-limitations--troubleshooting)
- [Building from Source & Tests](#building-from-source--tests)
- [License & Third-Party Notices](#license--third-party-notices)

---

## Quick Start & Installation

### 1. Prerequisites

- **OS**: Windows 10/11 x64 (**Windows 11 or Windows Server 2022 `Build 20348+`** is required for `Tier 3` WASAPI Process-Tree Loopback).
- **In-Process Loader**:
  - Recommended: 16-slot [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) v3 dev/experimental or **v4.0+** (targeting `UE 4.7 – 5.8`). Verify live `bridge_level` and `capture_ready` via `status`.
  - Compatible: Official 10-slot RE-UE4SS `v3.0.1` (`Level 1`), or a custom x64 proxy DLL via the standalone C API (`bridge_level = 0`).
- **Python (x64)**: **64-bit Python `3.10+`** (used by `deploy.ps1` for offline ABI preflight and by `host/uecap_agent.py`).
- **FFmpeg (Visible to the Game Process)**: Ensure `ffmpeg.exe` and `ffprobe.exe` are on the system/game-process `PATH` (or set `UECAP_FFMPEG_PATH` to `ffmpeg.exe`). NVIDIA Zero-Copy capture also invokes `ffmpeg.exe` from the game process for container muxing.
- **GPU & Runtime**: MSVC x64 `/MD` runtime (`vcruntime140.dll` / `msvcp140.dll`). NVIDIA In-VRAM Zero-Copy requires **NVENC API `13.0+`** plus compatible hardware and live DXGI VRAM budget; otherwise UECapture falls back by adapter vendor to FFmpeg hardware encoders (`nvenc` / `amf` / `qsv` / `mf`) and software `libx264`.

### 2. Deployment

#### Option A — Transactional RE-UE4SS Deployment (Recommended)

Run `deploy.ps1` targeting either the game root or its `ue4ss` directory:

```powershell
powershell -ExecutionPolicy Bypass -File .\deploy.ps1 -GameOrUe4ssDir "<GameOrUE4SSDirectory>"
```

The script automatically:
1. Locates the `Binaries\Win64\ue4ss` (or flat `Binaries\Win64`) directory.
2. Runs a read-only offline PE ABI check (`uecap_verify_ue4ss_pe_abi`) via x64 Python when `UE4SS.dll` is present, reporting the expected level (`Level 2` vs `Level 1`) and aborting on incompatible binaries (`-Force` bypasses this preflight only).
3. Atomically installs `Mods\UECapture\dlls\main.dll` and `Mods\UECapture\enabled.txt` with rollback protection.

#### Option B — Manual Placement in RE-UE4SS `Mods`

Copy `Mods\UECapture\` into your game's UE4SS `Mods\` folder:

```text
<GameRoot>\<Project>\Binaries\Win64\ue4ss\Mods\UECapture\
├── dlls\
│   └── main.dll
└── enabled.txt
```

*(For flat UE4SS layouts where `UE4SS.dll` resides directly in `Binaries\Win64\`, copy `UECapture\` into `Binaries\Win64\Mods\`.)*

#### Option C — Standalone C API via Custom Plugin / Proxy DLL (`bridge_level = 0`)

- Load `Mods/UECapture/dlls/main.dll` in the target x64 game process and call `uecap_initialize()` **after leaving `DllMain`** (initialization starts and waits on worker threads and pins the module for the process lifetime).
- Verify `uecap_initialize()` succeeds and poll `status` until `capture_ready == true`.
- See [native/ue_capture_api.h](native/ue_capture_api.h) for C signatures and response buffer truncation checks; call `uecap_shutdown()` on a control thread before teardown.
- `uecap_notify_game_tick()` signals tick pacing only and does not attach UE4SS reflection objects; `engine_capture_options`, `camera_ctl`, and `sequence_ctl` require an active UE4SS `Level 2` host.

### 3. Verify Loading

Launch the game with RE-UE4SS (or your custom loader) active, then run:

```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
```

Confirm `"capture_ready": true` and check `"bridge_level"` (`2` = full control, `1` = UE4SS capture only, `0` = standalone C API).

---

## Core Features

<div align="center">
  <img src="docs/assets/time-dilation-en.svg" width="960" alt="UECapture Deterministic Slow-Render and Fast-Render Time Dilation" />
</div>

### 1. Deterministic Slow-Render & Fast-Render (Requires `Level 2`)

- **Slow-Render**: `--pacing game_tick --fps <N>` enables one-frame-per-GameTick admission, constant-frame-rate timestamps (`1–240 FPS`), and bounded `GT ↔ RHI` synchronization. To lock Unreal's simulation step (`GEngine->bUseFixedFrameRate` / `FixedFrameRate`), include `"fixed_fps": <N>` or a matching `profile` in `--engine-opts-json`. Final telemetry reports `tick_delta_mismatches`, `first_tick_mismatch`, `gt_rhi_sync_wait_*`, and `dropped_frames`. When deterministic audio is enabled, `r.GTSyncType=1` and `r.OneFrameThreadLag=0` are injected automatically.
- **Fast-Render**: For lightweight scenes or automated batch capture, combine `--pacing game_tick` with `super_realtime: "on"`, `super_realtime_mult` (up to `6.0×`, commonly `3.0×`), `vsync: 0`, and `max_fps: 0` (plus `unfocused_fps_limit: 0` in background mode). When the GPU sustains `180–240 FPS` and no `MovieSceneSlomoTrack` is active, a 10-second 60 FPS clip takes roughly `2.5–3.3` wall-clock seconds. Fast-render is intended for video-only capture and rejects deterministic audio at startup.

### 2. Tiered Audio Capture & Synchronization (`Tier 1 / 2 / 3`)

- **`virtual_wasapi` Deterministic Audio (`Tier 1` / `Tier 2`)**: Intercepts `IAudioClient` / `IAudioRenderClient` in-process and advances a rational sample clock per captured frame (for example, `800` integer samples/frame at `48 kHz / 60 FPS`).
  - **`Tier 1` (`tier1_verified_deterministic`)**: Requires `--pacing game_tick`, `Level 2`, a virtualizable WASAPI render stream (such as `AudioMixerXAudio2`), verified `r.OneFrameThreadLag=0` readback, and per-frame step binding. Produces normal-pitch, drift-free audio suitable for `.mp4` / `.mkv` muxing, with optional speaker monitoring via `--no-suppress-speakers`.
  - **`Tier 2` (Unverified Deterministic Candidate)**: Reported when not all `Tier 1` proof conditions are met (such as multi-stream middleware recreating streams mid-session). Explicit `--audio-mode deterministic` requires `Tier 1` by default; pass `--audio-max-tier tier2` to accept `Tier 2` (plus `--allow-unverified-audio-mux` if muxing). Downmixing multiple tracks into a single track requires `--audio-mix-policy explicit_mix`.
- **`process_loopback` Process-Tree Loopback (`Tier 3`)**: Selected via `--audio-mode realtime`, or `--audio-mode auto` with `--pacing realtime` (requires Windows 11 / Server 2022 `Build 20348+`). Muxing requires `--allow-unverified-audio-mux`. Combining `--pacing realtime` with `--audio-mode deterministic` is rejected at preflight.
- **Deliverables (`--audio-delivery`)**:
  - `wav` (default): writes standalone `<output>.master.wav` (deterministic) or `<output>.proc_audio.wav` (loopback) alongside `<output>.audio.json`.
  - `mux`: muxes audio into the video container using explicit `--audio-codec`, removes temporary `.wav` files on success, and keeps `<output>.audio.json`.
  - `both`: retains the muxed video, standalone `.wav`, and `<output>.audio.json`.

### 3. D3D12 / D3D11 Hardware Encoding & Color-Space Detection

- **In-VRAM NVENC Zero-Copy (NVIDIA)**: Requires **NVENC API `13.0+`** with compatible device/codec support and live DXGI VRAM budget. Supports `AV1`, `HEVC 10-bit`, and `H.264` (`4:2:0`, plus `4:2:2` / `4:4:4` where supported; `AV1` Zero-Copy and semi-planar readback output `4:2:0`—inspect `requested_chroma`, `effective_chroma`, and `chroma_fallback_reason` in `status`).
- **VRAM & System Memory Budgeting**: Uses live DXGI VRAM budgets (`vram_budget_mib`, `vram_usage_mib`), UMA detection (`uma`, `uma_known`), and system memory snapshots to size capture rings safely while preparing encoders off the control lock to minimize startup and Present stalls.
- **Vendor-Sorted Readback Fallback**: When Zero-Copy is unavailable or disabled, the readback path probes FFmpeg hardware encoders sorted by adapter vendor (NVENC / AMF / QSV / Media Foundation) before falling back to software `libx264`.
- **Multi-Queue Presentation Support**: Handles multi-`DIRECT`-queue environments (such as DLSS Frame Generation or FSR3) by proving presentation queue ownership via creation, `ResizeBuffers1`, and `Present` observation, accurately reporting an error rather than synchronizing unsafely if ownership cannot be established.
- **HDR10 vs. 10-Bit SDR Classification**: Evaluates source color space in order: explicit `--source-color-space` → SwapChain `SetColorSpace1` → engine HDR probe → pixel-format default. When classified as HDR10 and a 10-bit encoder initializes, `--preserve-hdr10` preserves ST.2084 PQ (`BT.2020`).

### 4. Non-Intrusive Background Automation & Unfocused Input Guard

- **Silent Background Execution**: Launching with `--launch-mode background --exe <path>` cloaks game and debug windows via DWM and suppresses taskbar buttons while keeping rendering active; call `window-ctl --mode restore` when handing the window back to the user. When attaching to a running process whose main window is already in the foreground, `--window-mode unocclude_bottom` preserves foreground focus by default (override with `window-ctl --force-if-foreground`).
- **Unfocused Input & Focus Guard (`--unfocused-guard`)**: Enable at launch via `--unfocused-guard` (or `UECAP_UNFOCUSED_GUARD=1`) or toggle at runtime with `window-ctl --unfocused-guard` / `--no-unfocused-guard`. Prevents unfocused games from stealing foreground focus or confining/warping the cursor (`ClipCursor` / `SetCursorPos`), while passing input through transparently whenever the user focuses the game.
- **Opt-In Process Muting**: Audio muting is disabled by default. Single commands support `--mute-boot` (mute through exit and restore) or `--mute-until-record` (mute during startup, unmute before recording). For multi-step workflows, prefer [examples/standard_capture.py](examples/standard_capture.py) (`--mute-mode wasapi --close-on-exit`) or a long-lived `WasapiMuteWatcher`, which tracks lazily created sessions via Windows event callbacks and restores Windows Volume Mixer via held COM handles *after* `WM_CLOSE` exits (avoiding shutdown audio bursts); standalone short-lived CLI commands support `--mute-boot --keep-boot-mute` plus pre-close `mute-process --mode restore`, and strictly video-only runs can pass `--no-sound`.

### 5. Oversized Source Capture & Multi-Monitor Routing

- Enumerate displays with `monitors`, select a target display via `--monitor auto|current|<id>|\\.\DISPLAYx`, and request native capture dimensions larger than the desktop via `--source-size WxH` (such as 4K on a 2K display or 5K on a 4K display).
- UECapture adjusts windowed size limits for the session without changing the Windows desktop resolution (raising the default handshake budget to `--engine-ack-timeout-ms 15000` when `--source-size` is set), verifies actual captured frames fail-closed (`source.source_size_verified == true`, `source.source_size_mismatch_count == 0`, matching `first/last_source_width/height`, and `ffprobe` stream dimensions across `record`, `stop`, `wait`, and `examples/standard_capture.py`), and restores original window style and geometry on stop or error—preserving user geometry if the user manually selects a different resolution mid-session.

### 6. Camera & Sequencer Control with Reversible Restore (`Level 2`)

- **Director Controls**: Supports `tripod` (automatic anti-cut), `wide`, `fixed`, `follow`, keyframe interpolation with easing, and `LevelSequence` `[start_frame, end_frame)` range clipping (matching by `filter` / `sequence` / `actor_name` / `asset_name`, with `on_new_play: true` extending to subsequent plays).
- **Reversible LIFO Restore**: Session-scoped overrides (`--camera-ctl-json`, `--sequence-ranges-json`, `--engine-opts-json`) restore automatically in LIFO order on stop; standalone commands (`camera-ctl`, `sequence-ctl`) persist until `restore-camera` or `restore-all` is called. Restoration status is reported via `host_restored`, `engine_restore_pending`, and `camseq_restore_failed`.

### 7. Single-Binary Zero-Coupling Architecture

- Ships as one binary (`Mods/UECapture/dlls/main.dll`) with zero static import coupling to `UE4SS.dll`, `d3d12.dll`, or `dxgi.dll`.
- Dynamically inspects `CppUserModBase` vtable slots and reflection exports at load time to enter `Level 2` or `Level 1`.
- Isolates AVX2 pixel-packing kernels in a separate translation unit behind runtime CPUID / XGETBV checks, ensuring zero VEX/EVEX instructions outside AVX2 code paths.

---

## Architecture

<div align="center">
  <img src="docs/assets/architecture-en.svg" width="960" alt="UECapture Architecture Diagram" />
</div>

### Capture Session Lifecycle

```mermaid
sequenceDiagram
    autonumber
    participant Agent as uecap_agent.py / RPC Client
    participant Pipe as main.dll (Message Named Pipe)
    participant GT as GameThread (Level 2 Bridge)
    participant GPU as DXGI Hook & NVENC/FFmpeg
    participant Aud as virtual_wasapi / Loopback

    Agent->>Pipe: {"op":"start", pacing:"game_tick", fps, codec, engine_capture_options, capture_audio}
    Pipe->>GT: Enqueue Apply (FixedFrameRate, CVars, Camera/Seq)
    GT-->>Pipe: Cross-frame WorldDeltaSeconds & HDR Ack
    Pipe->>Aud: Arm deterministic virtual clock (or Tier 3 loopback)
    loop Every Frame (game_tick Lockstep)
        GT->>GPU: Bounded GT↔RHI catch-up gate (audits tick_delta & drops)
        GPU->>GPU: In-VRAM Zero-Copy / Readback -> Encode Frame N
        GPU->>Aud: Advance rational sample accumulator (e.g. 800 @ 48kHz/60fps)
    end
    Agent->>Pipe: {"op":"wait"} / {"op":"stop"}
    Pipe->>GPU: Drain encoder ring & close video container
    Pipe->>Aud: Flush WAV / emit .audio.json (+ mux per audio_delivery)
    Pipe->>GT: LIFO Restore (CVars, FixedFrameRate, Camera, Seq, HUD)
    Pipe-->>Agent: Final telemetry JSON (host_restored, frames, drops, audio tier)
```

---

## Usage & CLI Examples

> [!TIP]
> **Reference Script & Full Parameter Guide**: For automation and AI agents, consider starting from [examples/standard_capture.py](examples/standard_capture.py) (stdlib-only wrapper handling hidden subprocesses, JSON file arguments, process keepalive, event-driven WASAPI muting with post-exit restore, `--source-size` verification, and cleanup). All CLI subcommands and flags are documented in [docs/CLI_REFERENCE.md](docs/CLI_REFERENCE.md) ([简体中文](docs/CLI_REFERENCE.zh-CN.md)).

> [!NOTE]
> **Shell Quoting & Flag Order**:
> - Inline JSON examples below require **PowerShell 7.3+ (`pwsh`)**. Windows PowerShell 5.1 strips double quotes inside single-quoted JSON strings when calling `python.exe`; on 5.1, use `pwsh`, escape inner quotes, or pass JSON files via `examples/standard_capture.py`.
> - Global target and launch options (`--pid`, `--pipe`, `--launch-mode`, `--exe`, `--launch-args`, `--launch-env`, `--launch-unset-env`, `--unfocused-guard`) must precede the subcommand.

### 1. Non-Intrusive Background Launch & Capture

#### Step 1 — Background Cold Launch

```powershell
python -X utf8 .\host\uecap_agent.py `
  --launch-mode background `
  --unfocused-guard `
  --exe "<GameRoot>\<Project>\Binaries\Win64\<Project>-Win64-Shipping.exe" `
  --launch-args "-Windowed -ResX=3840 -ResY=2160 -NoVSync" `
  --wait-pipe 120 `
  status
```

- Launch the `Shipping` game executable directly when possible (outer launchers may ignore hidden window flags or open visible windows before the plugin loads). With Steam titles, pass `--steam-app-id <AppId>` or rely on auto-detection.
- **Do not rely on `-ResX/-ResY` alone for 4K or above-desktop capture**: Launch flags only provide an initial window hint; many games re-apply borderless settings or clamp the window back to the active desktop size (for example, `2560×1600`) after menu or level loads. Pass `--source-size 3840x2160` explicitly on `record` / `start` (or `examples/standard_capture.py`) whenever exact native 4K capture is required regardless of desktop resolution.
- To customize per-launch environment variables, repeat `--launch-env "KEY=VALUE"` and `--launch-unset-env KEY` before the subcommand.
- Keep the game cloaked across background takes and omit `window-ctl --mode restore` right before exiting to avoid a brief window flash; invoke `restore` only when handing a running window back to the user.

#### Step 2 — Choose Recording Mode

- **Standard Background Capture (`every_present`, `Level 0 / 1 / 2`)**:
  ```powershell
  python -X utf8 .\host\uecap_agent.py --pid <PID> record `
    -o ".\captures\bg_preview.mp4" --duration 10 --fps 60 `
    --window-mode unocclude_bottom
  ```

- **Background Deterministic Slow-Render + `Tier 1` Audio (`game_tick`, `Level 2`)**:
  ```powershell
  python -X utf8 .\host\uecap_agent.py --pid <PID> record `
    -o ".\captures\bg_slowrender_4k60.mp4" `
    --source-size 3840x2160 `
    --pacing game_tick --fps 60 --duration 15 `
    --codec hevc --qp 20 --faststart `
    --window-mode unocclude_bottom `
    --capture-audio --audio-mode deterministic --audio-delivery mux --audio-codec aac `
    --engine-opts-json '{"fixed_fps":60,"max_fps":0,"vsync":0,"unfocused_fps_limit":0,"optional_cvars":{"t.IdleWhenNotForeground":0}}'
  ```
  *(Pass `--source-size 3840x2160` when exact native 4K is required regardless of desktop size, or omit it to record at the game's current SwapChain resolution. Omit `--capture-audio` and `--audio-*` for video-only capture; `--pid <PID>` may be omitted when only one UE game is running. You can also combine launch flags and `record` into one command.)*

### 2. Health Check, Display Enumeration & Encoder Probe

```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
python -X utf8 .\host\uecap_agent.py monitors
python -X utf8 .\host\uecap_agent.py probe
```

### 3. Deterministic Slow-Render: Native 4K 60 FPS Ultra + `Tier 1` Lockstep Audio

Requires active UE4SS `Level 2`, `--pacing game_tick`, and a virtualizable WASAPI render stream (such as `AudioMixerXAudio2`):

```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\cinematic_4k60.mp4" `
  --source-size 3840x2160 `
  --pacing game_tick --fps 60 --duration 20 `
  --codec av1 --quality-mode master_uhq --cq 18 `
  --capture-audio --audio-mode deterministic --audio-delivery mux --audio-codec aac `
  --engine-opts-json '{"profile":"master_4k_native","fixed_fps":60,"hide_hud":true}'
```

- Pass `--no-suppress-speakers` to keep live audio monitoring enabled during capture.
- For lossless archival, use the default `--audio-delivery wav` (`<output>.master.wav`) or `--audio-delivery both --audio-codec flac` (`.mkv`).

### 4. Oversized & Multi-Monitor Source Capture

Capture strict native 4K on a 2K display (optionally targeting a specific monitor with `--monitor`, restoring window geometry automatically on stop):

```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\oversized_4k60.mp4" `
  --source-size 3840x2160 --monitor auto --engine-ack-timeout-ms 15000 `
  --pacing realtime --fps 60 --duration 15 `
  --codec hevc --qp 20 --faststart

# Equivalent reference runner invocation (safe when pre-capture desktop is 2560x1600)
python -X utf8 .\examples\standard_capture.py `
  --pid <PID> --recipe slow-render --duration 10 `
  --source-size 3840x2160 --expect-width 3840 --expect-height 2160 `
  -o ".\captures\oversized_4k60.mp4"
```

Resolution control quick reference:

| Goal | Configuration & Verification |
|---|---|
| Strict oversized / exact source size | Pass `--source-size 3840x2160` (and optional `--monitor auto\|current\|m2\|\\.\DISPLAY2`, `--engine-ack-timeout-ms 15000`) on `start` / `record` or `examples/standard_capture.py`; verify `source.source_size_verified == true`, `source.source_size_mismatch_count == 0`, and delivered `ffprobe` stream dimensions (checked automatically by `record`, `stop`, and `wait`). |
| Set windowed resolution via engine | Pass `"res_cmd":"r.SetRes 1920x1080w"` inside `--engine-opts-json` (`w` windowed, `wf` borderless, `f` fullscreen). |
| Apply 4K quality profile at current size | Pass `{"profile":"master_4k_native","set_res_4k":false,"fixed_fps":60}`. |
| Allow optional CVars to be clamped | Pass `"strict_cvars":false` to relax eligible caller `cvars` entries (required options remain strictly checked). |
| Resample encoded output only | Set `"output_width":3840,"output_height":2160` at the top level of the `start` RPC (GPU-scales the current backbuffer without increasing native render detail). |

### 5. Fast-Render: 3× Super-Realtime Batch Video Capture (Video-Only, `Level 2`)

```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\fast_batch_60fps.mp4" `
  --pacing game_tick --fps 60 --max-frames 600 `
  --codec hevc --quality-mode turbo_ull `
  --engine-opts-json '{"fixed_fps":60,"super_realtime":"on","super_realtime_mult":3.0,"vsync":0,"max_fps":0}'
```

### 6. Real-Time Zero-Copy Gameplay Capture (HDR10 Passthrough + `Tier 3` Audio)

Preserves ST.2084 PQ (`BT.2020`) when the SwapChain is classified as HDR10 and a 10-bit encoder initializes (verify `active_encoder` and `ffprobe` color metadata in the output JSON; `Tier 3` process loopback requires Windows 11 / Server 2022 `Build 20348+`):

```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\gameplay_hdr10.mp4" `
  --pacing realtime --fps 60 --duration 30 `
  --codec hevc --preserve-hdr10 `
  --capture-audio --audio-mode realtime --audio-delivery mux --audio-codec aac --allow-unverified-audio-mux
```

### 7. Camera Lock, Sequencer Clipping & State Restore (`Level 2`)

```powershell
# Persistent override: lock tripod camera (automatically suppresses camera cuts)
python -X utf8 .\host\uecap_agent.py camera-ctl --json '{"mode":"tripod","fov":65}'

# Persistent override: clip matching LevelSequence to [30, 180) (on_new_play:true extends to future plays)
python -X utf8 .\host\uecap_agent.py sequence-ctl --json '[{"filter":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# Session-scoped override: active for one recording session and auto-restored on stop
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\directed_take.mp4" --pacing game_tick --fps 60 --duration 10 `
  --engine-opts-json '{"fixed_fps":60,"unfocused_fps_limit":0}' `
  --camera-ctl-json '{"mode":"tripod","fov":65}' `
  --sequence-ranges-json '[{"filter":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# Restore EngineGT, camera, and sequencer overrides in LIFO order
python -X utf8 .\host\uecap_agent.py restore-all
# Restore window placement or host-saved WASAPI process mute separately when used
python -X utf8 .\host\uecap_agent.py window-ctl --mode restore
python -X utf8 .\host\uecap_agent.py mute-process --mode restore
```

---

## Direct Named Pipe JSON RPC

UECapture exposes a Win32 **message-mode** Named Pipe (`PIPE_TYPE_MESSAGE`) at `\\.\pipe\ue4ss_capture_<PID>`:
- **One connection per request/response**: connect → write one UTF-8 JSON message (`<= 64 KiB`) → switch the client handle to `PIPE_READMODE_MESSAGE` → loop reads until the full message completes (handling `ERROR_MORE_DATA`) → close the handle. Responses are not newline-delimited; do not use `readline()`.

In Python, import `pipe_rpc` from `host/uecap_agent.py`:

```python
import time
from pathlib import Path
from host.uecap_agent import pipe_rpc

PIPE = r"\\.\pipe\ue4ss_capture_12345"  # Replace with target game PID

st = pipe_rpc(PIPE, {"op": "status"})
assert st.get("capture_ready"), f"Plugin not ready: {st}"
assert (st.get("capabilities") or {}).get("source_size") is True, f"DLL lacks source_size capability: {st}"

start = pipe_rpc(PIPE, {
    "op": "start",
    "output_path": str(Path("rpc_4k60.mp4").resolve()),
    "source_size": "3840x2160",
    "engine_ack_timeout_ms": 15000,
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
        src = cur.get("source") or {}
        if (
            src.get("source_size_verified") is not True
            or src.get("source_size_mismatch_count") != 0
            or (cur.get("output_width"), cur.get("output_height")) != (3840, 2160)
        ):
            raise RuntimeError(f"Native 4K source/output verification failed: {cur}")
        print(cur)  # Also verify delivered file streams with ffprobe when archiving.
        break
    if state in ("failed", "idle") or (state == "completed" and not cur.get("ok")):
        raise RuntimeError(f"Capture session {sid} did not succeed: {cur}")
    time.sleep(0.1)
else:
    raise TimeoutError(f"Timed out waiting for session {sid}")
```

Supported RPC operations: `status`, `monitors`, `probe_encoders`, `start`, `wait`, `stop`, `window_ctl`, `camera_ctl`, `camera_status`, `sequence_ctl`, `trigger_timeline`, `restore_camera`, `restore_all`, `audio_start`, `audio_stop`, `audio_status`.

---

## Known Limitations & Troubleshooting

### Known Limitations

1. **Physical GPU VRAM Ceiling**: Slow-render removes real-time GPU compute (FPS) bottlenecks, not physical VRAM capacity limits. High-resolution scenes must still fit within available VRAM (`--low-vram` and dynamic `r.Streaming.PoolSize` capping reduce capture-side overhead).
2. **Wwise / FMOD Multi-Stream Middleware & Constant Mixer Offset**: Games using multi-stream third-party audio middleware or mid-session stream recreation fall back to `Tier 2` in deterministic mode (or fail if no virtualizable stream exists); realtime mode uses `Tier 3` process loopback. The external provider C ABI (`uecap_audio_register_provider`) is implemented, while concrete Wwise / FMOD providers are not yet bundled. Even in verified `Tier 1` captures with exact sample counts, initial mixer buffering may introduce a constant ~`70–90 ms` offset.
3. **Fast-Render Rejects Deterministic Audio**: `super_realtime_mult > 1.0` cannot be paired with deterministic audio (fails with `deterministic_audio_conflicts_with_super_realtime_dilation`).
4. **Platform, Graphics API & Anti-Cheat Scope**: Windows 10/11 x64 and D3D11 / D3D12 only (no Vulkan, OpenGL, Linux/Proton, or consoles). Intended for single-player / offline Unreal Engine titles permitting in-process mod loading—do not use with kernel anti-cheat multiplayer games (EAC, BattlEye, Vanguard, etc.).
5. **Non-Engine Wall-Clock Logic & Custom Overlays**: Game logic reading OS wall clocks directly rather than `WorldDeltaSeconds` advances at real-time speed during slow-render. `hide_hud: true` requires a readable standard `AHUD`; custom Slate / UMG widgets bypassing `AHUD::bShowHUD` remain visible in the final backbuffer.

### Troubleshooting

| Symptom / Error Code | Cause | Resolution |
|---|---|---|
| `source_size_timeout` / `source_size_mismatch` / `swapchain_res_pending` | The game or display mode hard-clamps window or SwapChain dimensions below the `--source-size` target. | Ensure windowed mode and sufficient VRAM, or select a lower target resolution. System desktop resolution does not need to be changed. |
| 4K capture silently drops to desktop size (e.g., `2560×1600`) | Only `-ResX/-ResY` launch arguments were passed; the game clamped the window or borderless SwapChain back to desktop size after menu or map loads. | Pass `--source-size 3840x2160` explicitly on `record` / `start` (or `examples/standard_capture.py`) and verify `source.source_size_verified == true` plus `ffprobe` stream dimensions. |
| `cvar_mismatch` or console resolution ignored | Shipping builds may strip console commands or lock specific CVars (such as `t.MaxFPS`). | Configure base resolution/FPS in-game first and start from minimal options `{"fixed_fps":60,"strict_cvars":false}`; omit locked `max_fps` or profiles. Avoid `-SaveWinPos` when dynamically resizing windows if you do not want Unreal to save window coordinates. |
| Unexpected SwapChain resize or interrupted capture | Desktop or display resolution changed mid-session (e.g., remote desktop dynamic scaling or display switch). | Keep desktop resolution and DPI scaling fixed throughout the recording. |
| `total_presents` stops advancing while rendering continues | Third-party graphics hooks or overlays are interfering with the DXGI presentation chain. | Disable third-party overlays or exclude the game executable from external graphics hooking, then relaunch. |
| Brief window flash on exit or rising `occluded_presents` | `window-ctl --mode restore` was called right before termination, or the game ran on an inactive Windows desktop (`DXGI_STATUS_OCCLUDED`). | Leave background-launched windows cloaked until exit without calling `restore`, and run on the active Windows desktop. |
| Game stays muted after exit, leaks brief shutdown audio, or reports `silent_due_to_session_mute` | WASAPI process mute was not restored, was restored before `WM_CLOSE` (leaving a close window), or the game lazily opened a new audio stream. | Prefer `examples/standard_capture.py --mute-mode wasapi --close-on-exit` (holds COM handles across `WM_CLOSE` and restores Windows Volume Mixer post-exit); for standalone CLI scripts, call `mute-process --mode restore` before exit; never pass `--no-sound` / `-nosound` when capturing audio, and use `--mute-until-record` for audio takes. |
| Start fails with `--clear-camera-fade` | Some Shipping builds lack `UPROPERTY` reflection metadata on `PlayerCameraManager` fade fields. | Omit `--clear-camera-fade` by default; pass `--clear-camera-fade force_clear` only when a fade actually obscures footage. |
| `ambiguous_multi_active_direct_queues` | Frame Generation (DLSS-G / FSR3) created multiple active `DIRECT` queues whose presentation owner cannot be proven safely. | Disable Frame Generation in-game (or pass `"disable_frame_gen":true` at `Level 2`) and retry. |
| `host_deadline_reached` on long slow-render takes | `record` enforces an automatic ~`15×` target-duration wall-clock wait limit. | Use `start` followed by repeated `wait` polling for very long or low-FPS captures. |
| Frame generation or screen percentage changed in A/B benchmarks | Built-in quality profiles disable frame generation by default and may override `r.ScreenPercentage`. | Omit profiles for performance comparisons, or pass `"disable_frame_gen":false` explicitly. |

---

## Building from Source & Tests

Requires Visual Studio 2022 / 2026+ (MSVC x64 C++20 toolset), **CMake `3.22+`** (uses Ninja when available, or falls back to the Visual Studio x64 generator), **x64 Python `3.10+`**, and **FFmpeg (`libx264` + `libx265`) + `ffprobe`** on `PATH` for control and audio test suites:

```powershell
# Build universal Release pure-C++ DLL (/MD, /W4 /WX) + test targets
.\build.ps1 -Config Release

# 1. PE import/export, AVX2 instruction isolation & UE4SS ABI gate
python -X utf8 .\tests\verify_pe_and_abi.py --expect-profile ue4ss_v3_msvc143_md

# 2. C++ GameThread, Camera/Sequencer, and Deterministic Audio regression suites
.\build\bin\verify_game_thread_cpp.exe
.\build\bin\verify_deterministic_audio_cpp.exe .\Mods\UECapture\dlls\main.dll .\build\det_audio_out

# 3. Host agent protocol, reference script & Named Pipe control suites
python -X utf8 .\tests\verify_host_layer1.py
python -X utf8 .\tests\verify_standard_capture.py
python -X utf8 .\tests\verify_capture_control.py .\build\ci_control
```

> To validate additional local `UE4SS.dll` builds in `verify_pe_and_abi.py`, set `UECAP_LOCAL_UE4SS_REFS` (semicolon-separated `[label=]<path>:<level>[:<slots>]`) or pass `--require-ue4ss <path>:<level>[:<slots>]`.

---

## License & Third-Party Notices

- **License**: Distributed under the **GNU General Public License v3.0 (`GPL-3.0`)**. See [LICENSE](LICENSE) for full terms.
- **Third-Party Headers**: `native/third_party/nvEncodeAPI.h` retains NVIDIA Corporation's original MIT license notice.
- **Trademarks**: Built for interoperability with [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) and [FFmpeg](https://ffmpeg.org/). Unreal® is a trademark or registered trademark of Epic Games, Inc. UECapture is an independent open-source project and is not affiliated with or endorsed by Epic Games, Inc.

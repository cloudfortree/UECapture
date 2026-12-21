# UECapture CLI & Parameter Reference

> Language: **English** | [简体中文](CLI_REFERENCE.zh-CN.md)  
> Host CLI: [host/uecap_agent.py](../host/uecap_agent.py) | Reference Runner: [examples/standard_capture.py](../examples/standard_capture.py)

This reference documents every CLI global option, all 19 subcommands, JSON payloads, Named Pipe RPC-only `start` fields, exit codes, key telemetry fields, and common wrapper-script pitfalls, verified directly against the repository source. For automation or AI agents, **prefer using or importing [examples/standard_capture.py](../examples/standard_capture.py)** instead of writing ad-hoc wrappers from scratch.

---

## Table of Contents

1. [Quick Decision Matrix](#1-quick-decision-matrix)
2. [Reference Runner Quick Start](#2-reference-runner-quick-start)
3. [Global Options (Must Precede the Subcommand)](#3-global-options-must-precede-the-subcommand)
4. [All 19 Subcommands & Control Flags](#4-all-19-subcommands--control-flags)
5. [`start` / `record` Capture Options](#5-start--record-capture-options)
6. [`stop` / `wait` Options](#6-stop--wait-options)
7. [`--engine-opts-json` Fields & Built-In Profiles](#7---engine-opts-json-fields--built-in-profiles)
8. [`--camera-ctl-json` & `--sequence-ranges-json` Fields](#8---camera-ctl-json--sequence-ranges-json-fields)
9. [Named Pipe `start` RPC-Only Top-Level Fields](#9-named-pipe-start-rpc-only-top-level-fields)
10. [Exit Codes & Key Telemetry Fields](#10-exit-codes--key-telemetry-fields)
11. [Common Caller Script Pitfalls](#11-common-caller-script-pitfalls)

---

## 1. Quick Decision Matrix

| Goal | Subcommand / Workflow | `--pacing` | Audio | `--window-mode` | Min `bridge_level` |
|---|---|---|---|---|---|
| Lightweight preview / generic capture | `record` | `every_present` | None, or `--capture-audio --audio-mode realtime` | Background launch: `unocclude_bottom`; attach: `keep` | `0` |
| Standard slow-render (wall time ≤ 15× clip) | `record` | `game_tick` (+ `fixed_fps` in `--engine-opts-json`) | None, or `--capture-audio --audio-mode deterministic` | Same as above | `2` |
| Long / very slow-render take (or external trigger) | `start` + polling `wait` (+ `stop`) | `game_tick` (+ `fixed_fps`) | Same as above | Same as above | `2` |
| Fast-render super-realtime batch (e.g. 3×) | `record` or `start`+`wait` | `game_tick` (+ `super_realtime:"on"`) | **Video-only** (rejects deterministic audio) | Same as above | `2` |
| Real-time gameplay / perf bench (VFR) | `record` or `start`+`wait` | `realtime` | None, or `--capture-audio --audio-mode realtime` (Win11 20348+) | Same as above | `0` |
| Native 4K / above-desktop capture (e.g. 4K on a 2K monitor) | `record`, `start`+`wait`, or `standard_capture.py` with `--source-size 3840x2160` | Any (`game_tick` / `realtime` / `every_present`) | Same as pacing row | Same as above (optional `--monitor`, `--engine-ack-timeout-ms`) | `0` (or `2` for `game_tick` lockstep) |

**Process audio muting (strictly opt-in; never forced by `--launch-mode background`)**:

| Scenario | Recommended Flags |
|---|---|
| Single command: launch + video-only `record` | Global `--mute-boot` (auto-restored on exit) |
| Single command: launch + audio `record` | Global `--mute-until-record` (muted at boot, restored right before recording) |
| Multi-step session (launch → prep → takes), keeping UE audio init | Prefer [standard_capture.py](../examples/standard_capture.py) `--workflow keepalive --mute-mode wasapi --close-on-exit` (or a long-lived `WasapiMuteWatcher` in Python) to mute lazily created sessions and restore after `WM_CLOSE`; standalone short-lived CLI commands require `--mute-boot --keep-boot-mute` and fall back to pre-close `mute-process --mode restore` (brief shutdown audio window) |
| Multi-step video-only session where skipping UE audio init is acceptable | Launch with `--no-sound` (zero audio leakage, zero Windows Volume Mixer changes; forbidden with `--capture-audio`) |

---

## 2. Reference Runner Quick Start

[examples/standard_capture.py](../examples/standard_capture.py) uses Python 3.10+ stdlib only and bundles 5 explicit recipes (`preview`, `slow-render`, `fast-render`, `realtime`, `hdr10-realtime`). It enforces `CREATE_NO_WINDOW`, `shell=False`, argv/file JSON passing (avoiding PowerShell 5.1 quote stripping), opt-in event-driven WASAPI mute watching + post-exit Volume Mixer restore on `--close-on-exit` (with explicit pre-close CLI fallback when COM is unavailable), closing cloaked processes without calling `restore` before `WM_CLOSE`, and a Windows 11 `CoreWindow`-aware (`fg_z = -1`) background isolation audit.

> [!IMPORTANT]
> **Native 4K or above-desktop capture**: Do **not** rely on `-ResX/-ResY` launch arguments or the system desktop resolution — games commonly clamp windows or borderless SwapChains back to the active desktop size (for example, `2560×1600`) after menu or level transitions. Pass `--source-size 3840x2160` explicitly (optionally with `--monitor` and `--engine-ack-timeout-ms`) and verify `source.source_size_verified == true` together with actual `ffprobe` video stream dimensions.

```powershell
# 1. Inspect the redacted command plan without launching or contacting the target
python -X utf8 .\examples\standard_capture.py `
  --exe "<GameRoot>\<Project>\Binaries\Win64\<Project>-Win64-Shipping.exe" `
  --launch-args "-Windowed -NoVSync" `
  --source-size 3840x2160 --monitor auto --engine-ack-timeout-ms 15000 `
  --recipe slow-render --duration 10 -o ".\captures\take01.mp4" `
  --mute-mode wasapi --audit-background --close-on-exit --dry-run

# 2. Background launch -> wait ready -> native 4K slow-render (even on a 2K desktop) -> audit -> WM_CLOSE while cloaked -> post-exit mute restore
python -X utf8 .\examples\standard_capture.py `
  --exe "<GameRoot>\<Project>\Binaries\Win64\<Project>-Win64-Shipping.exe" `
  --launch-args "-Windowed -NoVSync" `
  --source-size 3840x2160 --expect-width 3840 --expect-height 2160 `
  --recipe slow-render --duration 10 -o ".\captures\take01.mp4" `
  --mute-mode wasapi --audit-background --close-on-exit `
  --summary-json ".\captures\take01.summary.json"

# 3. Attach to running game for a long slow-render take (start-wait + JSON file + external trigger)
python -X utf8 .\examples\standard_capture.py `
  --pid 12345 --workflow start-wait --max-wall-sec 1800 `
  --recipe slow-render --max-frames 1800 -o ".\captures\long_take.mp4" `
  --engine-opts-file ".\my_engine_opts.json" `
  --trigger-cmd "python -X utf8 .\my_trigger.py --pid {pid}"

# 4. Real-time VFR capture + Tier 3 loopback audio mux
python -X utf8 .\examples\standard_capture.py `
  --pid 12345 --recipe realtime --duration 30 -o ".\captures\live.mp4" `
  --capture-audio --audio-mode realtime --audio-delivery mux --audio-codec aac --allow-unverified-audio-mux

# 5. Keep-alive runner for agent shells wrapped in a Windows Job Object
python -X utf8 .\examples\standard_capture.py `
  --exe "<GameRoot>\<Project>\Binaries\Win64\<Project>-Win64-Shipping.exe" `
  --launch-args "-Windowed -ResX=3840 -ResY=2160 -NoVSync" `
  --workflow keepalive --mute-mode wasapi --close-on-exit `
  --pid-file ".\captures\game.pid" --ready-json ".\captures\game.ready.json" --stop-file ".\captures\game.stop"
# Create .\captures\game.stop after all takes finish to WM_CLOSE while cloaked and restore mute post-exit
```

Reusable helpers exported for Python callers: `run_agent_cli`, `WasapiMuteKeeper`, `audit_background_isolation`, `evaluate_background_snapshot`, `close_process_gracefully`, `execute_workflow`.

**Runner defaults and receipts**

- With `--exe`, the runner defaults to `background`, `--wait-pipe 120`, `--wait-ready-sec 30` and `unocclude_bottom`. Attach uses `keep`. The host defaults in sections 3–6 are `attach`, 45 seconds for launch and `keep`. Use `--launch-args=-Windowed` for a single dash-prefixed option. Windows hooks follow `CommandLineToArgvW` and expand only `{pid}` and `{pipe}`.
- `--workflow record` is the default. For `start-wait`, `--wait-chunk-sec` defaults to 10 and `--max-wall-sec` to 600. The runner checks `session_id`, `request_id` and `output_path` on each reply. A forced stop before the requested frame, duration or idle target preserves the partial file and returns `2` with `host_deadline_reached=true`. With no automatic target a successful timed stop returns `0`.
- `--recipe` is optional. For `slow-render` and `fast-render` the runner copies `--fps` (1–240) to `fixed_fps` unless the engine JSON explicitly sets it. After prep or settling, the runner checks a fresh status before applying `--expect-width` and `--expect-height` when `--source-size` is omitted. On capture workflows (`record` / `start-wait`), when `--source-size` is specified (optionally with `--monitor` and `--engine-ack-timeout-ms` in `100..60000`), the runner does **not** reject a smaller pre-capture SwapChain (such as `2560×1600` on a 2K desktop); instead, it fails fast if `pre_status.capabilities.source_size` is explicitly `false`, forwards `--source-size` / `--monitor` / `--engine-ack-timeout-ms` to `record` or `start`, and fails closed after capture if `source.source_size_verified` is not `true`, `source_size_mismatch_count != 0`, `first/last` source dimensions differ from the request, or final output / `ffprobe` dimensions disagree with `--expect-width`/`--expect-height` (or expected downscaled output size). Non-capture workflows (`keepalive` / `launch-only`) reject `--source-size` and non-`auto` `--monitor`. A bare `game_tick` at bridge level 0 needs external `uecap_notify_game_tick` calls.
- For `keepalive`, use a fresh `--stop-file` path. An existing file prevents launch. After signal registration the runner publishes `--pid-file` and sends `keepalive_ready` to stderr and optional `--ready-json`. Create the stop file after the last take, send SIGINT/SIGTERM, or set `--keepalive-max-sec` (default 0, unlimited). Stdout contains one final JSON receipt. `--summary-json` saves the same receipt. Command displays redact `--launch-env` assignments, and `--dry-run` separates `in_process_steps` from `conditional_fallback_commands`.
- With `--mute-mode wasapi`, the default Windows runner holds one continuous in-process `WasapiMuteWatcher` across launch or attach (`wait_ready` / `settle`), late/recreated sessions, and shutdown; with `--close-on-exit`, it closes the target first and restores Windows Volume Mixer via held COM handles after confirmed exit (falling back to pre-close CLI restore with `mute_degraded_pre_close_fallback=true` if COM is unavailable). Before unmuted audio recording, the runner restores held sessions under an active audio-capture pause lease (or stops the local watcher and passes `--mute-until-record` on the CLI fallback path) and re-arms closing mute before `WM_CLOSE` on normal or failed capture unless a foreign session `owner_mismatch` occurred (note that an unmuted window remains around pre-start setup and post-capture verification before re-arming). `--keep-mute-on-exit` requires WASAPI and a live handoff. `--close-on-exit` excludes both keeping mute and restoring the window.
- `--audit-background` requires cloaked non-minimized visible target windows and checks the main window's `cloaked` and `sticky_bottom`. `capture_ok` reports recording verification and `cleanup_ok` reports cleanup separately. Cleanup failure returns nonzero even after successful capture. On the CLI fallback path, three failed mute restores leave the process open for recovery; on the COM path, a failed close still rolls back mute with `mute_restore_mode="close_failed_rollback_held_com"` and `cleanup_ok=false`. Closing checks surviving process-tree members, including after `--force-kill-on-timeout`.

---

## 3. Global Options (Must Precede the Subcommand)

All global options must appear **before** the subcommand (`status`, `record`, `start`, etc.).

| Flag | Type / Choices | Default | Notes & Constraints |
|---|---|---|---|
| `--pid` | `int` | Auto-discover | Target game PID; always pass explicitly when multiple UE processes run. |
| `--pipe` | `str` | Derived | Explicit Named Pipe path (e.g. `\\.\pipe\ue4ss_capture_1234`). Cross-checked when `--pid` is also given. |
| `--launch-mode` | `attach` \| `background` \| `foreground` | `attach` | `attach` to running process; `background` launches `--exe` without stealing focus; `foreground` launches normally. |
| `--exe` | `str` | None | Target game executable. **Point directly at `*-Win64-Shipping.exe`**, not a wrapper launcher. |
| `--launch-args` | `str` | `""` | UE arguments passed as **one string** (quote paths with spaces, e.g. `-basedir="C:\My Game\..."`; resolvable absolute 8.3 `-basedir` paths are auto-expanded). Avoid `-UseFixedTimeStep`. |
| `--unfocused-guard` | flag | `False` | Sets `UECAP_UNFOCUSED_GUARD=1` when launching `--exe` (and uses `SW_SHOWNOACTIVATE` for foreground launch) so the game cannot steal focus or lock/move the cursor while unfocused; fails closed if unsupported or zero IAT hook coverage. |
| `--launch-env` | `KEY=VALUE` (repeatable) | `[]` | Valid only with `background`/`foreground` + `--exe`. Case-insensitive; applied in order (last wins); `KEY=` sets empty string. Rejected by `doctor` and `mute-process`. |
| `--launch-unset-env` | `KEY` (repeatable) | `[]` | Removes inherited environment variables before `--launch-env` is applied. |
| `--steam-app-id` | `str` | `""` | Explicit `SteamAppId` / `SteamGameId` / `SteamOverlayGameId` override. |
| `--wait-pipe` | `float` (sec) | `45.0` | Seconds to wait for the Named Pipe after launching `--exe`. Use `120`–`180` for heavy UE5 cold boots. |
| `--no-sound` | flag | `False` | Passes `-nosound` when launching `--exe`. **Forbidden** with audio capture. Does not touch Windows Volume Mixer. |
| `--mute-boot` | flag | `False` | WASAPI-mutes the process tree during boot/prep. Conflicts with `--capture-audio` (unless paired with `--allow-session-mute` on deterministic audio). |
| `--keep-boot-mute` | flag | `False` | Requires `--mute-boot`; conflicts with `--mute-until-record`. Persists mute snapshot when the RPC returns `ok: true`, until `mute-process --mode restore`. **Unsupported** for `doctor`, `mute-process`, `record`, `stop`, and `wait`. |
| `--mute-until-record` | flag | `False` | WASAPI-mutes during boot/prep and restores session mute right before recording starts. |

---

## 4. All 19 Subcommands & Control Flags

| Subcommand | Purpose | Subcommand Flags (Defaults) |
|---|---|---|
| `doctor` | Audit GPU VRAM, DXGI budget, hardware encoders, CLI, and `Engine.ini` | None |
| `status` | Query live SwapChain RHI, size, format, FPS, and counters | None (prints JSON to stdout and exits `0` even if a prior failed session yields `ok: false`) |
| `probe` | Probe available hardware encoders (NVENC / AMF / QSV / MF / CPU) | None (`20s` RPC timeout) |
| `monitors` | List active display monitors, virtual desktop rects, physical mode, refresh rate, DPI, and HDR state | None (`5s` RPC timeout; fails closed if DLL lacks `monitors` RPC) |
| `window-ctl` | Query or adjust occlusion/cloaking or unfocused input guard without stealing focus | `--mode`: `query` (default) \| `keep` \| `unocclude_bottom` \| `unocclude_noactivate` \| `restore`; `--force-if-foreground`; `--unfocused-guard` / `--no-unfocused-guard` (`None` default) |
| `mute-process` | Query, apply, or restore WASAPI mute (per-PID mutex + atomic snapshot tracking `orig_muted` & `applied_muted`) | `--mode`: `query` (default) \| `mute` \| `unmute` \| `restore` |
| `audio-start` | Start standalone Tier 3 process-tree loopback WAV (Win11 `20348+`) | `-o/--output` (required); `--duration` (`3600.0`); `--start-timeout` (default `30s`) |
| `audio-stop` | Stop standalone loopback WAV and return QPC sync stats | None |
| `audio-status` | Query standalone loopback WAV stats | None |
| `camera-ctl` | Set persistent camera lock/follow/tripod (`Level 2`) | `--json` (`""`); `--mode` (`keep` \| `native_seq` \| `restore` \| `tripod` \| `wide` \| `fixed` \| `follow`); `--wait-ms` (`3000`) |
| `sequence-ctl` | Set persistent `LevelSequence` playback ranges (`Level 2`) | `--json` (required, array or object); `--wait-ms` (`3000`) |
| `trigger-timeline` | Trigger armed `camera_ctl` keyframe timeline (`Level 2`) | `--source` (`"manual"`); `--wait-ms` (`3000`) |
| `camera-status` | Query `CameraSequencerController` status | None |
| `restore-camera` | LIFO restore persistent `camera-ctl` overrides (keeps `sequence-ctl`) | `--wait-ms` (`3000`) |
| `restore-all` | LIFO restore all camera/sequencer and EngineGT overrides (`restore_all_incomplete` on failure) | `--wait-ms` (`3000`) |
| `start` | Start non-blocking capture; waits for terminal state if GT handshake enters `draining` | See [Section 5](#5-start--record-capture-options) |
| `record` | Start capture, wait up to auto wall budget, verify deliverables & optional contact sheet | See [Section 5](#5-start--record-capture-options) |
| `stop` | Stop active capture, drain GPU ring, and verify deliverables | See [Section 6](#6-stop--wait-options) |
| `wait` | Wait for active capture to finish and verify deliverables | See [Section 6](#6-stop--wait-options) |

---

## 5. `start` / `record` Capture Options

### 5.1 Output, Pacing & Auto-Stop

| Flag | Type / Choices | Default | Notes |
|---|---|---|---|
| `-o`, `--output` | `str` (required) | None | Output `.mp4` or `.mkv` path. |
| `--fps` | `float` | `60.0` | Target output video FPS (clamped `1–240`). **Note**: `--pacing game_tick --fps N` alone does **not** lock `GEngine->FixedFrameRate`; also pass `"fixed_fps": N` (or a `profile`) inside `--engine-opts-json`. |
| `--pacing` | `every_present` \| `game_tick` \| `realtime` | `every_present` | `every_present`: capture every Present; `game_tick`: one frame per GameTick + CFR timestamps + bounded `GT↔RHI` catch-up gate; `realtime`: microsecond VFR timeline. |
| `--duration` | `float` (sec) | `0.0` | Auto-stop after N **video** seconds (`0` = manual stop). Same-frame precedence: frames > duration > idle. |
| `--max-frames` | `int` | `0` | Auto-stop after exact frame count (`0` = unlimited). |
| `--skip-initial` | `int` | `0` | Skip initial N frames (native cap `10000`). |
| `--trigger-on-motion` | flag | `False` | Wait until frame MAD reaches motion threshold (default `1.2`) before encoding. |
| `--stop-on-idle` | `int` | `0` | Auto-stop after N consecutive idle frames (`0` = disabled). |
| `--faststart` | flag | `False` | Emit `+faststart` MP4 instead of fragmented MP4 (default). |
| `--contact-sheet` | flag | `False` | `record` generates a sheet after verification. For split capture request it on `stop` or `wait`. `start` accepts the flag but does not generate a sheet. |
| `--start-timeout` | `float` (sec) | `>= 60.0` | `start` RPC deadline (includes cold-start warmup). |
| `--source-size` | `str` (`WxH`) | `None` (omitted; explicit empty value rejected) | Require actual SwapChain capture source size (positive even dimensions within `64..8192` and area `≤ 8192×4320`, e.g. `3840x2160` or `5120x2880`); enables oversized windowed capture without changing OS desktop resolution, verifies `source.source_size_verified` and `ffprobe` stream dimensions fail-closed, and restores window geometry on stop unless changed by the user mid-session. |
| `--monitor` | `str` | `None` (defaults to `auto`; explicit empty value rejected) | Display routing target: `auto` \| `current` \| `<monitor_id>` \| `\\.\DISPLAYx` (prechecks `capabilities.monitor_routing` when not `auto`/`current`). |
| `--engine-ack-timeout-ms` | `int` (ms) | `None` (`5000`; `15000` with `--source-size`) | GameThread / `source_size` handshake timeout (clamped `100–60000` in `uecap_agent.py`; validated `100–60000` in `standard_capture.py`). |
| `--request-id` | `str` | `""` | Optional caller-generated `request_id` for idempotent `start` and pre-ack ownership reconciliation. |

### 5.2 Encoder, Quality, Chroma & Color Space

| Flag | Type / Choices | Default | Notes |
|---|---|---|---|
| `--codec` | `auto` \| `hevc` \| `h264` \| `av1` | `auto` | Target video codec. |
| `--chroma` | `420` \| `422` \| `444` | `420` | Requested chroma subsampling. `AV1` Zero-Copy and semi-planar `NV12`/`P010` readback emit `4:2:0`; inspect `requested_chroma` / `effective_chroma` / `chroma_fallback_reason` in `status`. |
| `--quality-mode` | `turbo_ull` \| `balanced` \| `master_uhq` | `balanced` | `master_uhq` enables Lookahead UHQ when VRAM budget allows; `turbo_ull` favors speed. |
| `--encoder` | `str` | `auto` | Selects a backend or candidate order. Check `active_encoder` and the final stream codec. |
| `--no-zero-copy` | flag | `False` | Disable In-VRAM NVENC Zero-Copy and force the readback pipe. |
| `--split-strips` | `0` \| `2` \| `3` \| `4` | `0` | Multi-engine NVENC split-frame strip count (`0` = auto). |
| `--downscale` | `1` \| `2` | `1` | Downscale factor (`2` halves width and height). |
| `--qp` / `--cq` | `int` | `--qp 20` / `--cq None` | QP / VBR constant-quality target (`0–51`; lower is higher quality; `--cq` overrides `--qp`). |
| `--preset` | `str` | `""` | Explicit HW encoder preset (e.g. NVENC `p1..p7`). |
| `--rc` | `""` \| `constqp` \| `vbr` \| `cbr` | `""` | Rate-control mode. |
| `--bitrate-kbps` / `--maxrate-kbps` | `int` | `0` | Target / max bitrate in kbps (`0` = auto). |
| `--multipass` | `""` \| `disabled` \| `qres` \| `fullres` | `""` | Multipass mode. |
| `--bframes` | `int` | `-1` | B-frames (`-1` = auto; NVENC Zero-Copy fixes `frameIntervalP=1` with no reordering). |
| `--spatial-aq` / `--no-spatial-aq` | flag | `None` | Explicitly enable/disable spatial AQ. |
| `--temporal-aq` | flag | `None` | Explicitly enable temporal AQ. |
| `--low-vram` | flag | `False` | Tighter ring slot budgeting for constrained VRAM. |
| `--no-10bit` | flag | `False` | Disable 10-bit output (force 8-bit `NV12`). |
| `--preserve-hdr10` | flag | `False` | Preserve ST.2084 PQ (`BT.2020`) when source is classified as HDR10 and a 10-bit encoder initializes. |
| `--source-color-space` | `auto` \| `sdr` \| `hdr10_pq` \| `scrgb` | `auto` | Override source SwapChain color space (`auto`: `SetColorSpace1 → engine HDR probe → format default`). |

`auto`, `zerocopy`, and `nvenc` permit NVENC Zero-Copy unless disabled. The CLI validates `--encoder` against the supported list (`auto`, `zerocopy`, `nvenc`, `amf`, `qsv`, `mf`, `software`, `cpu`, `h264/hevc/av1_{nvenc,amf,qsv,mf}`, `libx264`, `libx265`) and fails fast with `unsupported_encoder` on unknown values. AV1 can fall back to HEVC, and hardware candidates can fall back to CPU. Arbitrary FFmpeg encoder names are not forwarded verbatim.

### 5.3 Window & Mute Flags

| Flag | Type / Choices | Default | Notes |
|---|---|---|---|
| `--window-mode` | `keep` \| `unocclude_bottom` \| `unocclude_noactivate` | `keep` | Use `unocclude_bottom` for background launches. On attach when the main window is foreground, the tree is skipped (`host_window.skipped_foreground_main: true`). |
| `--restore-window` | flag | `False` | Auto-restore windows on stop. **Omit** during background batches or before closing the process. |
| `--restore-mute` | flag | `False` | Parsed by `start`/`record` but consumed only on `stop`/`wait`. A one-command `record` cleans up its own boot mute separately. |

### 5.4 Audio Flags

| Flag | Type / Choices | Default | Notes |
|---|---|---|---|
| `--capture-audio` | flag | `False` | Enable session audio capture. |
| `--audio-wav` | `str` | `""` | Explicit master `.wav` path (default `<output>.master.wav` or `<output>.proc_audio.wav`). |
| `--audio-mode` | `auto` \| `deterministic` \| `realtime` \| `calibration` | `auto` | `auto` chooses deterministic audio for CFR and loopback for realtime pacing. `realtime` and `calibration` use loopback. Explicit deterministic audio requires CFR. |
| `--audio-max-tier` | `""` \| `tier1` \| `tier2` \| `tier3` | `""` | Defaults to Tier 1 for explicit deterministic mode, Tier 2 for `auto` + CFR. Loopback requires Tier 3. |
| `--audio-delivery` | `wav` \| `mux` \| `both` | `wav` | `wav` keeps standalone `.wav` + `.audio.json`; `mux` muxes and deletes temp `.wav`; `both` keeps both. |
| `--audio-codec` | `str` | `""` | **Required** when `--audio-delivery` is `mux` or `both` (e.g. `aac`, `flac`, `alac`, `pcm_s24le`, `pcm_f32le`). |
| `--audio-mix-policy` | `native_tracks` \| `explicit_mix` | `native_tracks` | `native_tracks` splits lossless tracks; `explicit_mix` downmixes with anti-aliased FIR. |
| `--audio-mix-rate` / `--audio-mix-channels` | `int` | `0` | Target sample rate / channel count for `explicit_mix` (`--audio-mix-channels` accepts `0`, `1`, `2`, `4`, `6`, `8`). |
| `--no-suppress-speakers` | flag | `False` | Keep live physical speaker output during deterministic capture (muted by default while capturing upstream). |
| `--allow-video-only-on-audio-unavailable` | flag | `False` | The deterministic path can return `video_only` when no active render stream exists, with a verified sidecar and `audio_muxed=false` for all three delivery modes. |
| `--allow-session-mute` | flag | `False` | Permit `--mute-boot` / session mute alongside deterministic capture (still audited via `silent_due_to_session_mute`). |
| `--allow-unverified-audio-mux` | flag | `False` | **Required** to mux Tier 2 or Tier 3 audio. |

Deterministic audio uses `virtual_wasapi` or a registered `c_abi_provider`. Loopback uses `process_loopback` and rejects `--allow-session-mute`. Multiple delivered tracks require `--audio-mix-policy explicit_mix` for single-track mux. For `wav` or `both` the host checks the individual tracks and the derived master when `explicit_mix_generated=true`.

### 5.5 `Level 2` Engine & Director JSON Flags

| Flag | Type | Default | Notes |
|---|---|---|---|
| `--engine-opts-json` | JSON object | `""` | Session-scoped reversible GameThread options; see [Section 7](#7---engine-opts-json-fields--built-in-profiles). |
| `--clear-camera-fade` | `false` \| `true` \| `force_clear` \| `assert_not_fading` | `""` (omitted) | **Omit by default.** Some Shipping builds lack fade `UPROPERTY` reflection metadata; pass `force_clear` only when a fade actually dims the shot. |
| `--camera-ctl-json` | JSON object | `""` | Session-scoped camera override (auto-restored on stop). |
| `--sequence-ranges-json` | JSON array or object | `""` | Session-scoped `LevelSequence` clipping (auto-restored on stop). |

---

## 6. `stop` / `wait` Options

| Flag | Type | Default | Notes |
|---|---|---|---|
| `--timeout` | `float` (sec) | `stop`: `30.0`; `wait`: `300.0` | Native stop drain budget / max wait polling duration (`2s` RPC steps). |
| `--restore-mute` | flag | `False` | Restore saved WASAPI mute state for target PID after completion. |
| `--contact-sheet` | flag | `False` | Emit contact sheet after completion. |

`stop` alone accepts optional `--expected-session-id` (integer) and `--expected-request-id` (string). Forward both values from `start`. The native owner check rejects a replacement without stopping it. An ownership mismatch returns `1`. A short `wait` may return `2` with an active session. When the completed status includes `source.requested`, both `stop` and `wait` automatically enforce `source.source_size_verified == true`, `source_size_mismatch_count == 0`, matching `first/last_source_width/height`, and matching `ffprobe` stream dimensions (using `output_width`/`output_height` when present, compatible with `--downscale 2`). On standard captures without `source.requested`, `stop` and `wait` also reject mismatches when both `output_width`/`output_height` and `ffprobe` stream dimensions are reported. See section 10.

---

## 7. `--engine-opts-json` Fields & Built-In Profiles

Requires `bridge_level == 2`. Restored in LIFO order on stop (never calls `SaveSettings()`).

| Field | Type | Notes |
|---|---|---|
| `profile` | `str` | See the 5 profiles below. **Note**: profiles default to `disable_frame_gen: true` and set `r.ScreenPercentage`; omit `profile` for untouched performance/quality benchmarks. |
| `fixed_fps` | `number` | Locks `GEngine->bUseFixedFrameRate` / `FixedFrameRate`. |
| `res_cmd` | `str` | e.g. `"r.SetRes 1920x1080w"` (`w` windowed, `wf` borderless, `f` fullscreen). Takes precedence over `set_res_4k`. |
| `set_res_4k` | `bool` | For `master_4k_native`: set `false` to skip its default `r.SetRes 3840x2160w`. |
| `vsync` / `max_fps` | `number` | Controls `r.VSync` / `t.MaxFPS` (`0` = uncapped). Omit `max_fps` if locked by the game. |
| `unfocused_fps_limit` | `number` | Controls `t.UnfocusedFrameRateLimit` only (`0` recommended in background). For idle throttling, also add `"optional_cvars":{"t.IdleWhenNotForeground":0}`. |
| `screen_percentage` | `number` | Controls `r.ScreenPercentage`. |
| `disable_frame_gen` | `bool` | `true` disables DLSS-G / FSR3 FI / XeFG; set `false` when using a profile without altering frame generation. |
| `strict_cvars` | `bool` | `false` relaxes eligible entries in `cvars` (required profile keys, dedicated options, thread-lag, and frame-gen checks remain strict). |
| `cvars` / `optional_cvars` | `object` (`{name: number}`) | Required vs. clamp/missing-tolerant numeric CVars (restored on stop). |
| `hide_hud` | `bool` | Requires a readable standard `AHUD` (otherwise fails start). |
| `clear_camera_fade` | `bool` \| `str` | `false` / `none` / `true` / `assert_not_fading` / `force_clear`. |
| `disable_camera_cuts` | `bool` | Suppresses camera cuts (already implicit in `tripod`). |
| `one_frame_thread_lag` | `number` | Used by deterministic audio. Its default is 0 and `r.GTSyncType` defaults to 1 unless explicit CVar entries override them. For video only, set `r.OneFrameThreadLag` in `cvars`. |
| `super_realtime` | `str` | `"auto"` can select a profile multiplier. `"on"` alone does not set a multiplier and conflicts with deterministic audio. `"off"` does not cancel an explicit multiplier above 1. |
| `super_realtime_mult` | `number` | Target fast-render multiplier (capped `6.0`; clamped to `1.0` if `MovieSceneSlomoTrack` exists; `> 1.0` rejects deterministic audio). |
| `allow_unverified_delta` | `bool` | Skips strict cross-frame `WorldDeltaSeconds` readback check when unreadable. |

**Built-in Profiles (`native/engine_gt_controller.cpp:925–963`)**:

| Profile | `r.ScreenPercentage` | `super_realtime:"auto"` mult | Key Extras |
|---|---|---|---|
| `agent_fast` | `67` | `3.0×` | `r.SkeletalMeshLODBias=0` |
| `balanced_hq` | `67` | `2.0×` | `MaterialQualityLevel=3`, optional `Lumen.Reflections.DownsampleFactor=2`, caps `r.Streaming.PoolSize` (`0.40` budget) when VRAM is tight |
| `master_4k_native` | `100` | `2.0×` | Default `r.SetRes 3840x2160w` (unless `set_res_4k:false`), optional Lumen CVars, caps `PoolSize` (`0.40`) when tight |
| `flagship_max` | `100` | `4.0×` | Sets `r.Streaming.PoolSize` (`0.55` budget), optional Lumen CVars |
| `low_vram_safe` | `58` | `2.0×` | Tight `r.Streaming.PoolSize` (`0.25` budget), `Lumen.Reflections.DownsampleFactor=2` |

The multiplier column applies only with `super_realtime="auto"` and a requested multiplier ≤ 1. Deterministic audio and a detected slomo track limit the automatic multiplier to 1. All five profiles default to fixed FPS (60 without an FPS override), disable frame generation and set `r.VSync`, `t.MaxFPS` and `t.UnfocusedFrameRateLimit` to 0. Explicit `fixed_fps` wins over the nested alias `fps`. With a profile and no `fixed_fps`, a supplied top-level `fps` is promoted. Direct RPC defaults `agent_fast` to `downscale_factor=2` and `low_vram_safe` to `low_vram=true` only if those respective fields are absent. The CLI sends both fields even with its defaults of 1 and false.

---

## 8. `--camera-ctl-json` & `--sequence-ranges-json` Fields

### `camera_ctl`

- `mode` accepts `keep` (default), `native_seq` (alias `native`), `restore`, `tripod`, `wide`, `fixed` and `follow`. Lens and smoothing fields are `fov`, `aspect_ratio`, `constrain_aspect_ratio` and `smooth_hz`.
- Use `location`, `rotation`, `offset`, `look_at_offset` and `relative_to_target`. Direct `dx`, `dy`, `dz` change the offset. Put `pitch`, `yaw` and `roll` inside `rotation` at the root. A keyframe can also specify those angles directly.
- Select the target with `target_actor` or `target_actor_name`, `target_class`, `socket` or `bone`. `target_yaw_mode` accepts `follow_actor` (default), `lock_initial` and `lock_on`.
- `keyframes` use `t`, `t_sec` or `time_s` in seconds and support `ease`, pose, offset and FOV. `trigger` accepts `immediate` (default), `on_capture_start`, `on_new_level_sequence_play` and `manual`. `sequence_filter` restricts the new-play camera trigger.
- `async` and `wait_ms` control standalone RPC scheduling. Explicit `wait_ms` takes precedence and the CLI supplies 3000 by default. Use `--wait-ms 0` for asynchronous dispatch. Nested session camera JSON does not set RPC waiting.

### `sequence_playback_ranges`

Supply an array, a single rule, or an object containing a `ranges` or `rules` array. Each rule uses the first string among `sequence`, `actor_name`, `asset_name` and `filter` for a case-insensitive substring match. An empty filter or `*` matches all. `start_frame` is required, followed by a positive `duration_frames` or exclusive `end_frame`. Duration wins if both are present. `play` and `on_new_play` default to false. Set `on_new_play` to apply the same rule to later matching plays. The runner rejects a camera trigger filter in range rules to prevent unintentional global clipping.

```json
[{"filter":"Opening","start_frame":30,"end_frame":120,"on_new_play":true}]
```

---

## 9. Named Pipe `start` RPC-Only Top-Level Fields

Direct `pipe_rpc` requests are limited to one UTF-8 message of 64 KiB. Each raw nested `engine_capture_options`, `camera_ctl` and `sequence_playback_ranges` value has a separate 16,384-byte limit.
- `request_id` / `client_request_id` (`str`, ≤ 4096 B; rejects `\u0000` and malformed escapes; `request_id` is also available via `--request-id` on `start`/`record`)
- `source_width` / `source_height` (`int`, alternative to `source_size` `"WxH"`; rejects mismatches/conflicts)
- `ffmpeg_path` (`str`)
- `output_width` / `output_height` set the encoded canvas without resizing the SwapChain. Set both dimensions. Zero selects automatic sizing. Parsing clamps to 0–16384, then start rejects either side above 8192 or an area above `8192 × 4320` pixels.
- `motion_threshold` (`float`, `0.05–255.0`, default `1.2`)
- `strict_no_drop` / `allow_frame_drop` / `fail_on_drop` (`bool`)
- `allow_present_fallback` (`bool` — opt-in Present fallback on `game_tick` stall; recorded in `tick_delta_mismatches`)
- `crash_safe_mp4` (`bool`), `hdr_white_nits` (`float`, `80–1000`, default `200`), `probe_engine_hdr` (`bool`)
- `allow_late_queue_heuristic` / `require_proven_queue` / `disable_dxgi_witness` (`bool`)
- `audio_max_step_lookahead` / `audio_step_progress_timeout_ms` (`int`)
- `engine_ack_timeout_ms` / `game_tick_timeout_ms` (`int`; `engine_ack_timeout_ms` is also exposed via `--engine-ack-timeout-ms`)

---

## 10. Exit Codes & Key Telemetry Fields

- `0` means success. `record`, `stop` and `wait` verify delivery. `status` and `probe` retain exit 0 for a returned JSON reply even when `ok=false`.
- `1` covers validation, RPC, ownership and handshake errors. The runner also reports cleanup failures with a nonzero code.
- `2` can mean an argparse error (usage text), a delivery failure (terminal JSON with `verification_error`) or an expired `wait` polling interval. Continue only for the same active `session_id`, `request_id` and `output_path` with a valid `starting`, `recording` or `draining` response. Do not retry a failed terminal verification.
- **Liveness & capabilities**: `service_ok`, `capture_ready`, `bridge_level`, `state` (`idle`/`starting`/`recording`/`draining`/`completed`/`failed`), `capabilities` (`source_size`, `monitor_routing`, `background_input_guard`, `two_stage_startup`).
- **Source & window routing (`source` object)**: `requested`, `actual`, `client`, `phase`, `route` (`already_matched`/`secondary_monitor`/`oversized_windowed`/`unchanged`), `monitor`, `requested_monitor`, `monitor_verified`, `monitor_matched`, `dpi`, `used_popup_fallback`, `source_size_verified`, `first_source_width`/`height`, `last_source_width`/`height`, `source_size_mismatch_count`, `unexpected_scaling_count`, `first_mismatch_frame`, `restore_pending`.
- **Unfocused / background input guard (`background_input` object)**: `active`, `active_effective`, `unfocused_guard`, `unfocused_guard_requested`, `unfocused_guard_effective`, `unfocused_guard_persistent`, `unfocused_guard_session`, `scope`, `installed`, `coverage` (`none`/`partial`), `blocked_focus_steals`, `blocked_clip_requests`, `blocked_cursor_moves`, `blocked_capture_requests`.
- Canvas, encoding & GPU budgets include `swapchain_width`, `swapchain_height`, `output_width`, `output_height`, `active_encoder`, `zero_copy_active`, `active_ring_slots`, `requested_chroma`, `effective_chroma`, `chroma_fallback_reason`, and `gpu_capabilities` (`vram_mib`, `vram_budget_mib`, `vram_usage_mib`, `vram_tier`, `uma`, `uma_known`).
- **Pacing & perf**: `encoded_frames`, `dropped_frames`, `ring_skips`, `tick_delta_mismatches` (committed frames only, including degraded `tick_delta=0`), `first_tick_mismatch`, `present_hook_cost_avg_us` / `present_hook_cost_max_us` / `present_hook_cost_samples`, `orig_present_total_us` / `orig_present_max_us` / `orig_present_samples`, `perf_diag` (`startup_ms`, `first_frame_gap_ms`, `first_10_max_gap_ms`, `steady_capture_fps`, `present_cpu_p50_us`/`p95`/`p99`, `ctrl_lock_wait_*`, `ring_wait_*`, `mux_queue_high_watermark`, `drain_ms`, `verify_ms`, `delivery_ms`), `split_encode_mode`/`split_reconfig_attempts`/`split_reconfig_successes`/`split_reconfig_last_status`. *(Note: `luma_mean`, `motion_mad`, and `present_hook_cost_us` are latest-frame values.)*
- Native delivery and restore fields include `deliverable_ready`, `video_finalized`, `audio_finalized`, `host_restored`, `engine_restore_pending`, `stop_reason` and `last_error`. The host or runner adds `host_deadline_reached` and `verification_error` when applicable.
- **Audio (`audio` object)**: `ok`, `backend` (`virtual_wasapi`, `c_abi_provider`, `process_loopback` or `video_only`), `tier`, `silent_due_to_session_mute`, `output_path`, `sidecar_path`, `last_error` (appends `; sidecar_write_failed: ...` when sidecar write fails on top of an existing error).

---

## 11. Common Caller Script Pitfalls

| Pitfall | Symptom | Fix |
|---|---|---|
| Single-quoted inline JSON in Windows PowerShell 5.1 | Quotes stripped; JSON parse error | Use PowerShell 7+ (`pwsh`), `--engine-opts-file` in `examples/standard_capture.py`, or Python argv lists |
| Placing `--pid` / `--launch-mode` / `--exe` after the subcommand | Unknown-argument error or ignored flag | Always place global flags **before** the subcommand |
| Launching a wrapper `.exe` instead of `*-Win64-Shipping.exe` | Drops `SW_HIDE` / `--launch-env` or pops a window early | Launch `*-Win64-Shipping.exe` directly |
| Converting `-basedir` to an 8.3 short path | Missing localized fonts or content | Pass the full quoted path (host also expands resolvable absolute 8.3 `-basedir`) |
| Spawning subprocesses without `CREATE_NO_WINDOW` | Brief console windows flash on desktop | Always pass `creationflags=subprocess.CREATE_NO_WINDOW` and `shell=False` |
| Calling `window-ctl --mode restore` right before `WM_CLOSE` | Main window & debug console flash on screen/taskbar | Leave cloaked until exit; only call `restore` when handing a running window to the user |
| Multi-step launch with only `--mute-boot`, pre-close `restore` before `WM_CLOSE`, or exiting without restoring | Unmutes when `status` exits, leaks brief shutdown audio, or leaves Volume Mixer muted | Prefer `standard_capture.py --workflow keepalive --mute-mode wasapi --close-on-exit` (or a long-lived `WasapiMuteWatcher`) for post-exit restore; standalone CLI commands fall back to pre-close `restore` (or `--no-sound` for video-only) |
| Failing background audit whenever `EnumWindows` returns `fg_z == -1` | False failure on Windows 11 shell-cloaked `CoreWindow` (e.g. `cloaked=2`) | Use `audit_background_isolation()` from `examples/standard_capture.py` |
| Using `record` for very slow, long takes | Truncated at `max(30, target*15)` s wall-clock (`exit 2`, `host_deadline_reached`) | Use `start` + polling `wait` (`standard_capture.py --workflow start-wait`) |
| `--pacing game_tick --fps 60` without `fixed_fps` | Paces by tick without locking `FixedFrameRate` | Also pass `"fixed_fps": 60` in `--engine-opts-json` |
| Copying an old preview snippet omitting both `--pacing game_tick` and `fixed_fps` | Defaults to `every_present`; outputs play 2×–6× fast when GPU < target FPS | Pass `--pacing game_tick` + `fixed_fps` (or use `standard_capture.py --recipe slow-render`) |
| Launching with a short `status` call inside a `KILL_ON_JOB_CLOSE` Job Object | OS kills the game as soon as `status` exits (`No live UECapture pipe found`) | Run `standard_capture.py --workflow keepalive --pid-file ... --stop-file ... --close-on-exit` in a background task, or run in one command |
| Launching or editing shared configs without checking for an active instance | Collides with another running session | Check running processes first; `standard_capture.py` fails fast on duplicate `.exe` basenames (override with `--allow-duplicate-exe`) |
| Chaining `mute-process`/`window-ctl`/`status` after a non-zero launch exit | Wastes ~15 s per dead RPC and feeds empty output to parsers | Fail fast and inspect `stderr` JSON plus loader logs |
| Launching a Steam `.bind` stub executable | Triggers Steam custom-argument confirmation popup and breaks background launch | Launch `*-Win64-Shipping.exe` directly with `--steam-app-id <AppId>` when needed |
| Leaving `ConsoleEnabled=1` / `GuiConsoleEnabled=1` / `GuiConsoleVisible=1` in `UE4SS-settings.ini` | Console/ImGui can briefly blink before `UECapture` attaches | Set all three to `0` for background-only setups |
| Passing `disable_frame_gen: true` (or a `profile`) when frame-gen CVars are locked | Fails with `cvar_mismatch` | Set `"disable_frame_gen": false` or omit `profile` when already disabled in-game |
| Passing `-vsync 0` to recent `ffmpeg` in custom scripts | Fails with `Unrecognized option 'vsync'` | Use `-fps_mode passthrough` |
| `--pacing realtime --audio-mode deterministic` | Rejected at preflight (VFR vs. CFR conflict) | Use `--audio-mode realtime` or `auto` (+ `--allow-unverified-audio-mux` for `mux`/`both`) |
| Relying on `-ResX=3840 -ResY=2160` launch args or desktop resolution for native 4K on a smaller (e.g. `2560×1600`) display | Game clamps window/SwapChain back to desktop resolution after menu or map load, silently recording lower resolution | Pass `--source-size 3840x2160` (and optional `--monitor` / `--engine-ack-timeout-ms`) on `record` / `start` or `examples/standard_capture.py`, and verify `source.source_size_verified == true` plus `ffprobe` stream dimensions |
| Remote desktop auto-resizing (2K ↔ 4K) or using a `profile` during perf benchmarks | SwapChain rebuild / `swapchain_res_pending`, or altered `r.ScreenPercentage` / frame gen | Lock desktop resolution and check `swapchain_width/height`; omit `profile` for untouched perf runs |
| Passing `--clear-camera-fade true` by default on Shipping builds | Start rejected when fade reflection metadata is absent | Omit by default; pass `force_clear` only when a fade actually occurs |

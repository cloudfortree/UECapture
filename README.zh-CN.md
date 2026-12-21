<div align="center">

<img src="docs/assets/logo.svg" width="160" height="160" alt="UECapture 图标" />

# UECapture

**面向虚幻引擎（RE-UE4SS 目标范围：`UE 4.7 – 5.8`）的纯 C++ 进程内确定性变速录屏与锁步音频采集插件**

<p>
  <a href="README.md">English</a> &nbsp;|&nbsp;
  <a href="README.zh-CN.md"><strong>简体中文</strong></a>
</p>

<p>
  <img src="https://img.shields.io/badge/License-GPL--3.0-111111?style=flat-square&logo=gnu&logoColor=white" alt="GPL-3.0 协议" />
  <img src="https://img.shields.io/badge/Platform-Windows%20x64-111111?style=flat-square" alt="Windows x64" />
  <img src="https://img.shields.io/badge/Engine-UE%204.7%20--%205.8-111111?style=flat-square&logo=unrealengine&logoColor=white" alt="Unreal Engine 4.7 - 5.8" />
  <img src="https://img.shields.io/badge/Loader-RE--UE4SS%20%2F%20Proxy%20DLL-111111?style=flat-square" alt="通过 RE-UE4SS 或代理 DLL 加载" />
  <img src="https://img.shields.io/badge/Graphics-D3D12%20%2F%20D3D11%20Zero--Copy-111111?style=flat-square" alt="D3D12 / D3D11 显存零拷贝" />
</p>

</div>

---

**UECapture** 是一个运行在虚幻引擎（UE4 / UE5）进程内部的纯 C++ 采集模块，面向已发行构建（无需游戏源码或 `.pdb` 符号），通过统一 CLI 与命名管道 JSON RPC 提供高画质录制与自动化控制能力。

> [!TIP]
> **核心特性：**
> - **确定性慢渲染与快渲染（`1–240 FPS`）**：将游戏主线程仿真步进与画面呈现锁步，在显存满足目标场景的前提下解除实时算力对输出帧率的限制（如在实时帧率较低的高画质场景下流畅输出 60 / 120 FPS 成片），亦支持轻负载场景超实时批量加速采集。
> - **非侵入式后台录制与自动化**：支持由 CLI 脚本或 AI Agent 全程后台冷启动、操控与录制游戏；通过进程内 DWM 隐藏、任务栏抑制与可选失焦输入隔离，避免窗口抢占前台焦点或干扰正常桌面操作。
> - **超桌面分辨率与多显示器采集**：支持在较小或非主显示器上以窗口模式捕获高于桌面分辨率的原生画面（如 2K 屏录制原生 4K、4K 屏录制原生 5K），并在录制结束后自动还原窗口状态。

> [!IMPORTANT]
> **加载模式说明**：UECapture 交付为进程内纯 C++ DLL（`Mods/UECapture/dlls/main.dll`），需通过支持进程内加载的宿主运行：
> - **`Level 2`（完整功能，推荐）**：由 **16 槽 [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) v3 开发/实验版或 v4.0+** 加载并通过反射符号与回调校验，启用 GameThread 锁步变速（`engine_capture_options`）、镜头（`camera_ctl`）与序列（`sequence_ctl`）控制。
> - **`Level 1`（仅采集）**：官方 10 槽 RE-UE4SS `v3.0.1`（或缺少反射导出符号的构建）自动降级为 `Level 1`，提供 DXGI SwapChain 视频与音频采集，不含 GameThread 反射控制。
> - **独立 C 接口（`bridge_level = 0`）**：`main.dll` 不静态依赖 `UE4SS.dll`，自定义 x64 插件或代理 DLL 可直接加载并调用 [native/ue_capture_api.h](native/ue_capture_api.h) 使用 DXGI 音视频采集与命名管道 RPC（不装配内置 UE4SS `Level 2` 反射桥）。

---

## 目录

- [快速安装与部署](#快速安装与部署)
- [核心功能详解](#核心功能详解)
- [系统架构](#系统架构)
- [使用方式与命令示例](#使用方式与命令示例)
  - [完整参数与脚本参考](docs/CLI_REFERENCE.zh-CN.md)
- [直接调用命名管道 JSON RPC](#直接调用命名管道-json-rpc)
- [已知限制与常见问题排错](#已知限制与常见问题排错)
- [源码编译与测试](#源码编译与测试)
- [开源协议与第三方声明](#开源协议与第三方声明)

---

## 快速安装与部署

### 1. 环境要求

- **操作系统**：Windows 10/11 x64（`Tier 3` 进程树回环音频需要 **Windows 11 或 Windows Server 2022 `Build 20348+`**）。
- **进程内加载器**：
  - 推荐：16 槽 [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) v3 开发/实验版或 **v4.0+**（目标引擎 `UE 4.7 – 5.8`）。加载后请通过 `status` 核对 `bridge_level` 与 `capture_ready`。
  - 兼容：官方 10 槽 RE-UE4SS `v3.0.1`（`Level 1`），或通过自定义 x64 代理 DLL 调用独立 C 接口（`bridge_level = 0`）。
- **Python（x64）**：**64 位 Python `3.10+`**（用于 `deploy.ps1` 离线 ABI 预检与运行 `host/uecap_agent.py`）。
- **FFmpeg（需对目标游戏进程可见）**：将 `ffmpeg.exe` 与 `ffprobe.exe` 置于系统/游戏进程可见的 `PATH` 中，或通过环境变量 `UECAP_FFMPEG_PATH` 指定 `ffmpeg.exe` 路径。使用 NVIDIA 显存零拷贝时，容器封装仍需通过游戏进程调用 `ffmpeg.exe`。
- **图形与运行库**：MSVC x64 `/MD` 运行库（`vcruntime140.dll` / `msvcp140.dll`）。NVIDIA 显存零拷贝需要 **NVENC API `13.0+`** 及对应硬件与实时显存预算支持；不满足条件时自动按显卡厂商回退至 FFmpeg 硬件编码（`nvenc` / `amf` / `qsv` / `mf`）及软件 `libx264`。

### 2. 部署方式

#### 方式一：RE-UE4SS 一键部署（推荐）

指向目标游戏根目录或 `ue4ss` 目录执行 `deploy.ps1`：

```powershell
powershell -ExecutionPolicy Bypass -File .\deploy.ps1 -GameOrUe4ssDir "<GameOrUE4SSDirectory>"
```

脚本将自动完成以下操作：
1. 定位目标游戏中的 `Binaries\Win64\ue4ss`（或扁平 `Binaries\Win64`）目录；
2. 检测到 `UE4SS.dll` 时，通过 x64 Python 执行只读离线 PE ABI 预检（`uecap_verify_ue4ss_pe_abi`），报告预期运行等级（`Level 2` / `Level 1`），不兼容时中止部署（`-Force` 仅跳过此预检）；
3. 以可回滚的事务方式部署 `Mods\UECapture\dlls\main.dll` 与 `Mods\UECapture\enabled.txt`。

#### 方式二：手动放入 RE-UE4SS `Mods` 目录

将仓库中的 `Mods\UECapture\` 复制到游戏的 UE4SS `Mods\` 目录：

```text
<GameRoot>\<Project>\Binaries\Win64\ue4ss\Mods\UECapture\
├── dlls\
│   └── main.dll
└── enabled.txt
```

*若目标游戏使用扁平布局（`UE4SS.dll` 直接位于 `Binaries\Win64\`），则放置于 `Binaries\Win64\Mods\UECapture\`。*

#### 方式三：通过自定义插件 / 代理 DLL 调用独立 C 接口（`bridge_level = 0`）

- 在目标 x64 游戏进程内加载 `Mods/UECapture/dlls/main.dll`，在**离开 `DllMain` 之后**调用 `uecap_initialize()`（初始化会启动并等待内部工作线程，并将模块引用计数固定至进程生命周期）。
- 校验 `uecap_initialize()` 返回值并轮询 `status` 至 `capture_ready == true`。
- 完整函数签名与缓冲区截断检查约定见 [native/ue_capture_api.h](native/ue_capture_api.h)；退出前在控制线程调用 `uecap_shutdown()`。
- `uecap_notify_game_tick()` 仅汇报帧步进计数与同步节拍，不初始化 UE4SS 反射对象；`engine_capture_options`、`camera_ctl`、`sequence_ctl` 需要已激活的 UE4SS `Level 2` 宿主。

### 3. 验证加载状态

启动已加载 RE-UE4SS（或自定义加载器）的目标游戏后，执行：

```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
```

确认返回 `"capture_ready": true`，并通过 `"bridge_level"` 核对当前等级（`2` = 完整控制，`1` = UE4SS 仅采集，`0` = 独立 C 接口）。

---

## 核心功能详解

<div align="center">
  <img src="docs/assets/time-dilation-zh.svg" width="960" alt="UECapture 确定性慢渲染与快渲染变速管线" />
</div>

### 1. 确定性慢渲染与快渲染（需 `Level 2`）

- **慢渲染**：`--pacing game_tick --fps <N>` 启用逐 GameTick 采帧、恒定帧率时间轴（`1–240 FPS`）以及有界 `GT ↔ RHI` 同步门控。如需锁定引擎仿真步长（`GEngine->bUseFixedFrameRate` / `FixedFrameRate`），在 `--engine-opts-json` 中传入 `"fixed_fps": <N>` 或指定预设 `profile`。会话终态遥测会输出 `tick_delta_mismatches`、`first_tick_mismatch`、`gt_rhi_sync_wait_*` 与 `dropped_frames` 以便核验帧步进一致性。启用确定性音频时，插件会自动注入 `r.GTSyncType=1` 与 `r.OneFrameThreadLag=0`。
- **快渲染**：在轻负载或批量回归采集场景中，配合 `--pacing game_tick` 设置 `super_realtime: "on"`、`super_realtime_mult`（最高 `6.0×`，常用 `3.0×`）、`vsync: 0`、`max_fps: 0`（后台可附加 `unfocused_fps_limit: 0`）。当 GPU 持续输出 `180–240 FPS` 且场景中不存在 `MovieSceneSlomoTrack` 时，10 秒 60 FPS 成片约需 `2.5–3.3` 秒实际耗时。快渲染仅推荐用于纯视频采集（启动时会拒绝搭配确定性音频）。

### 2. 分级音频采集与同步（`Tier 1 / 2 / 3`）

- **`virtual_wasapi` 确定性音频（`Tier 1` / `Tier 2`）**：进程内拦截 `IAudioClient` / `IAudioRenderClient`，按每帧画面的有理数采样预算推进虚拟时钟（例如 `48 kHz / 60 FPS` 精确推进 `800` 样本/帧）。
  - **`Tier 1`（`tier1_verified_deterministic`）**：需满足 `--pacing game_tick`、`Level 2`、可虚拟化 WASAPI 渲染流（如虚幻原生 `AudioMixerXAudio2`）、`r.OneFrameThreadLag=0` 回读与逐帧绑定校验。产出原速不变调、无累计漂移的音轨，可直接混流至 `.mp4` / `.mkv`，并支持 `--no-suppress-speakers` 保留本机监听。
  - **`Tier 2`（未验证确定性候选）**：部分严格 `Tier 1` 条件未满足时（如多流中间件中途重建流）产出。显式 `--audio-mode deterministic` 默认要求 `Tier 1`；如需放行 `Tier 2`，须传入 `--audio-max-tier tier2`（混流需额外传 `--allow-unverified-audio-mux`）。多轨合并为单音轨需显式指定 `--audio-mix-policy explicit_mix`。
- **`process_loopback` 进程树回环（`Tier 3`）**：通过 `--audio-mode realtime` 或 `--audio-mode auto` 搭配 `--pacing realtime` 启用（要求 Windows 11 / Server 2022 `Build 20348+`）。混流至容器需显式传 `--allow-unverified-audio-mux`。`--pacing realtime` 与 `--audio-mode deterministic` 在预检期互斥拒绝。
- **交付模式（`--audio-delivery`）**：
  - `wav`（默认）：输出独立 `<output>.master.wav`（确定性）或 `<output>.proc_audio.wav`（回环）及 `<output>.audio.json` 校验元数据。
  - `mux`：使用显式指定的 `--audio-codec` 混流至视频容器，成功后清理临时 `.wav` 并保留 `<output>.audio.json`。
  - `both`：同时保留混流成片、独立 `.wav` 与 `<output>.audio.json`。

### 3. D3D12 / D3D11 硬件编码与色彩空间识别

- **显存内 NVENC 零拷贝（NVIDIA）**：要求 **NVENC API `13.0+`** 及对应设备、编解码能力与实时 DXGI 显存预算，支持 `AV1`、`HEVC 10-bit`、`H.264`（`4:2:0`，及硬件与编解码器支持时的 `4:2:2` / `4:4:4`；`AV1` 零拷贝与半平面回读固定输出 `4:2:0`，可在 `status` 中核对 `requested_chroma`、`effective_chroma` 与 `chroma_fallback_reason`）。
- **显存与系统内存预算控制**：依据实时 DXGI 显存预算（`vram_budget_mib`、`vram_usage_mib`）、UMA 探测（`uma`、`uma_known`）与系统内存快照动态调整环形槽位，并在控制锁外完成编码器初始化，降低首帧及 Present 抖动。
- **回读编码回退链**：零拷贝不可用或禁用时，按当前显卡厂商顺序探测 FFmpeg 硬件编码器（NVENC / AMF / QSV / Media Foundation），最终回退至软件 `libx264`。
- **多队列呈现场景支持**：针对 DLSS 帧生成 / FSR3 等多 `DIRECT` 队列环境，通过队列创建、`ResizeBuffers1` 与 `Present` 观测绑定呈现队列；若无法准确确认归属，会如实返回错误而非强行同步。
- **HDR10 与 10-bit SDR 判定**：按 `手动 --source-color-space → SwapChain SetColorSpace1 → 引擎 HDR 探测 → 像素格式默认值` 顺序解析。源被判为 HDR10 且 10-bit 编码器就绪时，`--preserve-hdr10` 保留 ST.2084 PQ（`BT.2020`）。

### 4. 后台非侵入录制与失焦输入保护

- **后台静默运行**：通过 `--launch-mode background --exe <path>` 启动游戏后，插件利用 DWM 隐藏游戏与调试窗口并抑制任务栏按钮，同时维持正常渲染提交；需交还前台交互时可执行 `window-ctl --mode restore` 还原。对已运行的进程附加时，若主窗口正处于前台，`--window-mode unocclude_bottom` 会默认保护前台不将其压底（可用 `window-ctl --force-if-foreground` 覆盖）。
- **失焦输入与焦点保护（`--unfocused-guard`）**：启动时传 `--unfocused-guard`（或设置 `UECAP_UNFOCUSED_GUARD=1`），或在运行期通过 `window-ctl --unfocused-guard` / `--no-unfocused-guard` 切换。在游戏未聚焦期间拦截前台焦点抢占、光标限制与强制移位（`ClipCursor` / `SetCursorPos`）；用户主动切入游戏前台时完全透明放行。
- **按需进程静音**：默认不修改游戏音量。单次命令可传 `--mute-boot`（全程静音并退出还原）或 `--mute-until-record`（启动期静音、开录前取消）。多步工作流推荐优先使用 [examples/standard_capture.py](examples/standard_capture.py)（`--mute-mode wasapi --close-on-exit`）或长期持有的 `WasapiMuteWatcher`，通过 Windows 事件回调拦截晚建/重建音频会话，并跨 `WM_CLOSE` 持有 COM 句柄、在确认进程退出后再还原音量合成器（避免关闭瞬间漏音）；独立短进程 CLI 支持 `--mute-boot --keep-boot-mute` 配合关闭前 `mute-process --mode restore`，纯视频场景也可直接传 `--no-sound`。

### 5. 超桌面分辨率与多显示器路由

- 使用 `monitors` 查询当前显示器拓扑；在 `start` / `record` 或 `examples/standard_capture.py` 中通过 `--monitor auto|current|<id>|\\.\DISPLAYx` 指定目标显示器，并通过 `--source-size WxH` 请求高于当前桌面的原生渲染尺寸（如 2K 桌面录 4K、4K 桌面录 5K）。
- 录制启动时插件在不修改 Windows 系统桌面分辨率的前提下调整窗口尺寸上限（传 `--source-size` 时默认将握手等待 `--engine-ack-timeout-ms` 提升至 `15000` ms），在 `record`、`stop`、`wait` 与 `examples/standard_capture.py` 中按 fail-closed 口径核验 `source.source_size_verified == true`、`source.source_size_mismatch_count == 0`、`first/last_source_width/height` 与 `ffprobe` 实际视频流尺寸，并在停录或异常回滚时自动恢复原窗口样式与位置；若录制中途用户手动切换到其他分辨率，则保留用户设定。

### 6. 镜头与 Sequencer 控制及可逆还原（`Level 2`）

- **镜头与序列控制**：支持 `tripod`（自动防切镜）、`wide`、`fixed`、`follow`、关键帧插值与缓动曲线，以及 `LevelSequence` 的 `[start_frame, end_frame)` 区间裁剪（支持按 `filter` / `sequence` / `actor_name` / `asset_name` 匹配，开启 `on_new_play: true` 可持续生效于后续播放）。
- **可逆 LIFO 还原**：会话级参数（`--camera-ctl-json`、`--sequence-ranges-json`、`--engine-opts-json`）在停录时按 LIFO 顺序自动还原；独立命令（`camera-ctl`、`sequence-ctl`）持续生效直至调用 `restore-camera` 或 `restore-all`。还原结果通过 `host_restored`、`engine_restore_pending`、`camseq_restore_failed` 报告。

### 7. 单文件零耦合架构

- 单一产物 `Mods/UECapture/dlls/main.dll`，静态导入表零耦合 `UE4SS.dll`、`d3d12.dll`、`dxgi.dll`。
- 加载时自动扫描 `CppUserModBase` 虚表槽位与反射导出符号，决定运行在 `Level 2` 或 `Level 1`。
- AVX2 像素打包代码隔离在独立编译单元并受运行时 CPUID / XGETBV 门控，非 AVX2 代码段零 VEX/EVEX 指令泄漏。

---

## 系统架构

<div align="center">
  <img src="docs/assets/architecture-zh.svg" width="960" alt="UECapture 系统架构图" />
</div>

### 录制会话生命周期

```mermaid
sequenceDiagram
    autonumber
    participant Agent as uecap_agent.py / 外部调用方
    participant Pipe as main.dll (消息模式命名管道)
    participant GT as 游戏主线程 (Level 2 桥接)
    participant GPU as DXGI 拦截与硬件编码
    participant Aud as virtual_wasapi / 进程回环

    Agent->>Pipe: {"op":"start", pacing:"game_tick", fps, codec, engine_capture_options, capture_audio}
    Pipe->>GT: 派发 Apply（FixedFrameRate、CVar、镜头/序列）
    GT-->>Pipe: 跨帧回读验证 WorldDeltaSeconds 与色彩空间 Ack
    Pipe->>Aud: 挂载确定性虚拟音频时钟（或 Tier 3 进程回环）
    loop 逐帧步进（game_tick 锁步）
        GT->>GPU: 有界 GT↔RHI 追赶门控（审计 tick_delta 与掉帧）
        GPU->>GPU: 显存零拷贝 / 回读管线 -> 编码第 N 帧
        GPU->>Aud: 按有理数样本预算推进虚拟时钟（如 48kHz/60fps=800）
    end
    Agent->>Pipe: {"op":"wait"} / {"op":"stop"}
    Pipe->>GPU: 排空编码队列并封口视频容器
    Pipe->>Aud: 落盘 WAV / 写出 .audio.json（按 audio_delivery 决定是否混流）
    Pipe->>GT: LIFO 还原 CVar / 帧率 / 分辨率 / 镜头 / 序列 / HUD
    Pipe-->>Agent: 返回终态遥测 JSON（host_restored、帧数、掉帧、音频等级）
```

---

## 使用方式与命令示例

> [!TIP]
> **标准示例脚本与参数文档**：编写自动化或 Agent 集成脚本时，推荐优先参考或复用 [examples/standard_capture.py](examples/standard_capture.py)（仅依赖 Python 标准库，内置静默子进程启动、JSON 文件传参、进程保活、事件驱动 WASAPI 静音与退出后还原、`--source-size` 核验及自动清理）。全部子命令与参数说明见 [docs/CLI_REFERENCE.zh-CN.md](docs/CLI_REFERENCE.zh-CN.md)（[English](docs/CLI_REFERENCE.md)）。

> [!NOTE]
> **命令行传参提示**：
> - 含内嵌 JSON 的示例需在 **PowerShell 7.3+（`pwsh`）** 中运行。Windows PowerShell 5.1 在调用 `python.exe` 时会剥离单引号内的双引号，如使用 5.1 请改用 `pwsh`、转义双引号，或通过 `examples/standard_capture.py` / JSON 文件传参。
> - 全局目标与启动参数（`--pid`、`--pipe`、`--launch-mode`、`--exe`、`--launch-args`、`--launch-env`、`--launch-unset-env`、`--unfocused-guard`）须位于子命令之前。

### 1. 后台无干扰启动与录制

#### 第一步：后台冷启动游戏

```powershell
python -X utf8 .\host\uecap_agent.py `
  --launch-mode background `
  --unfocused-guard `
  --exe "<GameRoot>\<Project>\Binaries\Win64\<Project>-Win64-Shipping.exe" `
  --launch-args "-Windowed -ResX=3840 -ResY=2160 -NoVSync" `
  --wait-pipe 120 `
  status
```

- 建议直接启动 `Shipping` 主程序可执行文件（外层启动器可能会忽略隐藏窗口参数或在插件加载前弹窗）。使用 Steam 客户端时可传 `--steam-app-id <AppId>` 或依赖自动检测。
- **不要仅靠 `-ResX/-ResY` 保证 4K 或超桌面分辨率录制**：启动参数仅作为初始窗口提示，许多游戏在进菜单或切图后会重新应用无边框设置并将窗口钳制回当前桌面尺寸（如 `2560×1600`）。需要不受桌面尺寸限制的原生 4K 录制时，请在 `record` / `start`（或 `examples/standard_capture.py`）中显式传入 `--source-size 3840x2160`。
- 如需为单次启动设置或清除环境变量，可在子命令前重复传 `--launch-env "KEY=VALUE"` 与 `--launch-unset-env KEY`。
- 后台多步录制时，保持窗口隐藏直至退出（退出前无需调用 `window-ctl --mode restore`，避免窗口短暂闪现）；仅在需要人工接管窗口时调用 `restore`。

#### 第二步：选择录制模式

- **常规后台录制（`every_present`，`Level 0 / 1 / 2` 通用）**：
  ```powershell
  python -X utf8 .\host\uecap_agent.py --pid <PID> record `
    -o ".\captures\bg_preview.mp4" --duration 10 --fps 60 `
    --window-mode unocclude_bottom
  ```

- **后台确定性慢渲染 + `Tier 1` 锁步音频（`game_tick`，需 `Level 2`）**：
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
  *需要不受桌面分辨率限制的严格原生 4K 时显式传 `--source-size 3840x2160`，若按当前 SwapChain 尺寸录制则省略；纯视频录制省略 `--capture-audio` 与 `--audio-*`；仅运行单个目标游戏时可省略 `--pid <PID>`。也可将启动参数直接写在 `record` 之前合并为单条命令。*

### 2. 环境检查、显示器查询与编码器探测

```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
python -X utf8 .\host\uecap_agent.py monitors
python -X utf8 .\host\uecap_agent.py probe
```

### 3. 确定性慢渲染：原生 4K 60 FPS 高画质 + `Tier 1` 锁步音频

需激活 UE4SS `Level 2`、`--pacing game_tick` 以及可虚拟化 WASAPI 渲染流（如 `AudioMixerXAudio2`）：

```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\cinematic_4k60.mp4" `
  --source-size 3840x2160 `
  --pacing game_tick --fps 60 --duration 20 `
  --codec av1 --quality-mode master_uhq --cq 18 `
  --capture-audio --audio-mode deterministic --audio-delivery mux --audio-codec aac `
  --engine-opts-json '{"profile":"master_4k_native","fixed_fps":60,"hide_hud":true}'
```

- 传 `--no-suppress-speakers` 可在录制期间保留物理扬声器监听。
- 需要无损音频归档时，可使用默认的 `--audio-delivery wav`（产出 `<output>.master.wav`）或 `--audio-delivery both --audio-codec flac`（`.mkv`）。

### 4. 超桌面分辨率与多屏指定采集

在 2K 显示器上录制严格原生 4K（可配合 `--monitor` 选择目标显示器，结束后自动还原窗口几何）：

```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\oversized_4k60.mp4" `
  --source-size 3840x2160 --monitor auto --engine-ack-timeout-ms 15000 `
  --pacing realtime --fps 60 --duration 15 `
  --codec hevc --qp 20 --faststart

# 通过标准示例脚本录制原生 4K（开录前桌面为 2560x1600 时不误报，录完后 fail-closed 核验 3840x2160）
python -X utf8 .\examples\standard_capture.py `
  --pid <PID> --recipe slow-render --duration 10 `
  --source-size 3840x2160 --expect-width 3840 --expect-height 2160 `
  -o ".\captures\oversized_4k60.mp4"
```

常用分辨率控制对照：

| 使用目标 | 参数配置与核对方式 |
|---|---|
| 严格超桌面 / 指定源尺寸 | 在 `start` / `record` 或 `examples/standard_capture.py` 传 `--source-size 3840x2160`（可选 `--monitor auto\|current\|m2\|\\.\DISPLAY2`、`--engine-ack-timeout-ms 15000`），核对 `source.source_size_verified == true`、`source.source_size_mismatch_count == 0` 与 `ffprobe` 实际流宽高（`record`、`stop`、`wait` 均会自动执行核验）。 |
| 通过引擎指定窗口分辨率 | 在 `--engine-opts-json` 传 `"res_cmd":"r.SetRes 1920x1080w"`（`w` 窗口、`wf` 无边框、`f` 全屏）。 |
| 使用 4K 预设但保持当前尺寸 | 传 `{"profile":"master_4k_native","set_res_4k":false,"fixed_fps":60}`。 |
| 放宽非必需 CVar 钳制 | 传 `"strict_cvars":false` 允许调用方 `cvars` 映射中的可选调优项被引擎钳制（专用必需项仍严格核验）。 |
| 仅在编码阶段缩放输出 | 在 `start` RPC 顶层设置 `"output_width":3840,"output_height":2160`（对现有后缓冲做 GPU 重采样，不增加原生渲染细节）。 |

### 5. 快渲染：3 倍速超实时批量视频采集（纯视频，`Level 2`）

```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\fast_batch_60fps.mp4" `
  --pacing game_tick --fps 60 --max-frames 600 `
  --codec hevc --quality-mode turbo_ull `
  --engine-opts-json '{"fixed_fps":60,"super_realtime":"on","super_realtime_mult":3.0,"vsync":0,"max_fps":0}'
```

### 6. 实时游玩零拷贝录屏（HDR10 直通 + `Tier 3` 进程音频）

当源画面判为 HDR10 且 10-bit 编码器就绪时保留 ST.2084 PQ（`BT.2020`），可在返回 JSON 的 `active_encoder` 与 `ffprobe` 字段中核对结果（`Tier 3` 进程回环需 Windows 11 / Server 2022 `Build 20348+`）：

```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\gameplay_hdr10.mp4" `
  --pacing realtime --fps 60 --duration 30 `
  --codec hevc --preserve-hdr10 `
  --capture-audio --audio-mode realtime --audio-delivery mux --audio-codec aac --allow-unverified-audio-mux
```

### 7. 镜头锁定、Sequencer 区间裁剪与状态还原（`Level 2`）

```powershell
# 持久覆盖：锁定三脚架机位（tripod 模式自动防切镜）
python -X utf8 .\host\uecap_agent.py camera-ctl --json '{"mode":"tripod","fov":65}'

# 持久覆盖：将匹配的 LevelSequence 裁剪至 [30, 180) 帧（on_new_play:true 持续覆盖后续播放）
python -X utf8 .\host\uecap_agent.py sequence-ctl --json '[{"filter":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# 会话级覆盖：仅在本次录制期间生效，停录后自动还原
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\directed_take.mp4" --pacing game_tick --fps 60 --duration 10 `
  --engine-opts-json '{"fixed_fps":60,"unfocused_fps_limit":0}' `
  --camera-ctl-json '{"mode":"tripod","fov":65}' `
  --sequence-ranges-json '[{"filter":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# 按 LIFO 顺序还原引擎与镜头/序列覆盖
python -X utf8 .\host\uecap_agent.py restore-all
# 如有需要，分别还原窗口与进程静音状态
python -X utf8 .\host\uecap_agent.py window-ctl --mode restore
python -X utf8 .\host\uecap_agent.py mute-process --mode restore
```

---

## 直接调用命名管道 JSON RPC

UECapture 在 `\\.\pipe\ue4ss_capture_<PID>` 上提供 Windows **消息模式（`PIPE_TYPE_MESSAGE`）**命名管道：
- **单次连接处理单次请求-响应**：连接管道 → 写入单条不超过 `64 KiB` 的 UTF-8 JSON → 切换句柄为 `PIPE_READMODE_MESSAGE` → 循环读取至完整消息（处理 `ERROR_MORE_DATA`）→ 关闭句柄。响应末尾不含 `\n`，请勿使用 `readline()`。

Python 调用方可直接复用 `host/uecap_agent.py` 中的 `pipe_rpc`：

```python
import time
from pathlib import Path
from host.uecap_agent import pipe_rpc

PIPE = r"\\.\pipe\ue4ss_capture_12345"  # 替换为目标游戏 PID

st = pipe_rpc(PIPE, {"op": "status"})
assert st.get("capture_ready"), f"插件未就绪: {st}"
assert (st.get("capabilities") or {}).get("source_size") is True, f"DLL 不支持 source_size 能力: {st}"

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
assert start.get("ok"), f"启动失败: {start}"
sid = start["session_id"]

deadline = time.monotonic() + 300.0
while time.monotonic() < deadline:
    cur = pipe_rpc(PIPE, {"op": "wait", "timeout_ms": 5000}, timeout_s=15.0)
    if cur.get("session_id") != sid:
        raise RuntimeError(f"会话 {sid} 已被 {cur.get('session_id')} 替换: {cur}")
    state = cur.get("state")
    if state == "completed" and cur.get("ok"):
        src = cur.get("source") or {}
        if (
            src.get("source_size_verified") is not True
            or src.get("source_size_mismatch_count") != 0
            or (cur.get("output_width"), cur.get("output_height")) != (3840, 2160)
        ):
            raise RuntimeError(f"原生 4K 源尺寸或输出尺寸校验未通过: {cur}")
        print(cur)  # 归档验收时另用 ffprobe 核对成片视频流实际宽高。
        break
    if state in ("failed", "idle") or (state == "completed" and not cur.get("ok")):
        raise RuntimeError(f"录制会话 {sid} 未成功完成: {cur}")
    time.sleep(0.1)
else:
    raise TimeoutError(f"等待会话 {sid} 超时")
```

支持的核心 RPC 操作：`status`、`monitors`、`probe_encoders`、`start`、`wait`、`stop`、`window_ctl`、`camera_ctl`、`camera_status`、`sequence_ctl`、`trigger_timeline`、`restore_camera`、`restore_all`、`audio_start`、`audio_stop`、`audio_status`。

---

## 已知限制与常见问题排错

### 已知限制

1. **物理显存（VRAM）容量上限**：慢渲染解除的是实时 GPU 算力（FPS）瓶颈，无法突破物理显存容量限制。高分辨率场景资源仍需在物理显存容量范围内（`--low-vram` 与动态 `r.Streaming.PoolSize` 封顶可降低采集端显存开销）。
2. **Wwise / FMOD 多流中间件与混音器固定延迟**：使用多条并发音频流或中途重建流的游戏在确定性模式下会降级标记为 `Tier 2`（或在无可用流时失败），实时模式使用 `Tier 3` 进程回环。公开的扩展音频 Provider C ABI（`uecap_audio_register_provider`）已就绪，但具体的 Wwise / FMOD Provider 尚未内置。此外，`Tier 1` 录制虽然样本总数精确，受混音器初始缓冲影响，音轨相对画面可能存在约 `70–90 ms` 的固定常值偏移。
3. **快渲染不支持确定性音频**：`super_realtime_mult > 1.0` 时拒绝启用确定性音频（返回 `deterministic_audio_conflicts_with_super_realtime_dilation`）。
4. **平台、图形 API 与反作弊范围**：仅支持 Windows 10/11 x64 与 D3D11 / D3D12（不支持 Vulkan、OpenGL、Linux/Proton 或主机平台）。面向允许进程内加载插件的单机或离线虚幻作品，请勿用于带内核反作弊（EAC / BattlEye / Vanguard 等）的联机游戏。
5. **非引擎墙钟逻辑与自定义 UI**：绕过 `WorldDeltaSeconds` 直接读取系统墙钟的自定义特效/逻辑在慢渲染期间仍按现实时间推进；`hide_hud: true` 依赖标准 `AHUD`，绕过 `AHUD::bShowHUD` 的自定义 Slate / UMG 界面仍会保留在最终后缓冲画面中。

### 常见问题排错

| 现象 / 错误码 | 原因说明 | 处理建议 |
|---|---|---|
| `source_size_timeout` / `source_size_mismatch` / `swapchain_res_pending` | 目标游戏或显示模式强制钳制了窗口或 SwapChain 尺寸，未能达到 `--source-size` 请求值。 | 确认游戏处于窗口模式、物理显存充足，或降低目标分辨率后重试；无需修改系统桌面分辨率。 |
| 4K 录制悄然降为桌面分辨率（如 `2560×1600`） | 仅依赖 `-ResX/-ResY` 启动参数，游戏在进菜单或切图后将窗口或无边框 SwapChain 钳制回桌面尺寸。 | 在 `record` / `start`（或 `examples/standard_capture.py`）中显式传入 `--source-size 3840x2160`，并核验 `source.source_size_verified == true` 与 `ffprobe` 视频流宽高。 |
| `cvar_mismatch` 或分辨率命令行不生效 | 部分 Shipping 构建限制了控制台命令或锁定了部分 CVar（如 `t.MaxFPS`）。 | 先在游戏菜单设置基础分辨率与帧率，从精简参数 `{"fixed_fps":60,"strict_cvars":false}` 开始逐项添加覆盖；省略被锁定的 `max_fps` 与画质预设。另避免在启用 `-SaveWinPos` 时做窗口缩放以免引擎写回配置。 |
| 录制期间画面意外重建或中断 | 桌面或显示分辨率在录制中途发生变化（例如远程桌面自动缩放或切屏）。 | 录制全程固定系统桌面分辨率与缩放设置。 |
| `total_presents` 停滞但游戏仍在渲染 | 第三方图形 Hook 或性能叠加层（Overlay）拦截了呈现链。 | 关闭第三方叠加层或禁用其对目标进程的注入后重新启动游戏。 |
| 后台录制退出前闪窗或 `occluded_presents` 增长 | 退出前调用了 `window-ctl --mode restore`，或在非活动 Windows 桌面上运行导致 `DXGI_STATUS_OCCLUDED`。 | 后台进程退出前保持 DWM 隐藏、不调用 `restore`；始终在当前活动桌面下运行后台录制。 |
| 进程退出后音量合成器残留静音、关闭瞬间短暂漏音，或 `silent_due_to_session_mute` 报错 | 使用了 WASAPI 静音但未还原、在 `WM_CLOSE` 前过早还原，或游戏延迟创建了新的 WASAPI 音频会话。 | 优先使用 `examples/standard_capture.py --mute-mode wasapi --close-on-exit`（跨 `WM_CLOSE` 持有 COM 句柄并在退出后还原）；独立短进程 CLI 在退出前调用 `mute-process --mode restore`；录音会话禁止传入 `--no-sound` / `-nosound`，需录声音时使用 `--mute-until-record`。 |
| 开启 `--clear-camera-fade` 启动失败 | 部分 Shipping 构建缺失 `PlayerCameraManager` 淡出字段的 `UPROPERTY` 反射元数据。 | 默认省略 `--clear-camera-fade`；仅在过场淡入淡出实际遮挡画面时按需传入 `--clear-camera-fade force_clear`。 |
| `ambiguous_multi_active_direct_queues` | DLSS 帧生成 / FSR3 等注入了多个活跃 `DIRECT` 队列，无法安全确认呈现队列归属。 | 关闭帧生成（或在 `Level 2` 下传 `"disable_frame_gen":true`）后重试。 |
| 超长慢渲染返回 `host_deadline_reached` | `record` 默认按目标片长约 `15×` 墙钟时间等待，极低实时帧率录制长片段可能超时截断。 | 改用 `start` + 循环调用 `wait` 替代单次 `record`。 |
| 性能对照时帧生成或渲染比例被改写 | 画质预设默认关闭帧生成并可能改写 `r.ScreenPercentage`。 | 做性能对比时省略预设，或显式设置 `"disable_frame_gen":false`。 |

---

## 源码编译与测试

需要 Visual Studio 2022 / 2026+（MSVC x64 C++20 工具链）、**CMake `3.22+`**（优先使用 Ninja，缺失时自动回退 Visual Studio x64 生成器）、**x64 Python `3.10+`**，以及带 `libx264` / `libx265` 的 **FFmpeg 与 `ffprobe`**（用于控制与音频回归测试）：

```powershell
# 编译 Release 纯 C++ DLL（/MD, /W4 /WX）与离线测试集
.\build.ps1 -Config Release

# 1. PE 导入/导出表、AVX2 指令隔离与 UE4SS ABI 门禁
python -X utf8 .\tests\verify_pe_and_abi.py --expect-profile ue4ss_v3_msvc143_md

# 2. C++ 游戏主线程、镜头序列与确定性音频回归测试
.\build\bin\verify_game_thread_cpp.exe
.\build\bin\verify_deterministic_audio_cpp.exe .\Mods\UECapture\dlls\main.dll .\build\det_audio_out

# 3. 宿主协议、标准示例与命名管道控制测试
python -X utf8 .\tests\verify_host_layer1.py
python -X utf8 .\tests\verify_standard_capture.py
python -X utf8 .\tests\verify_capture_control.py .\build\ci_control
```

> 如需在 `verify_pe_and_abi.py` 中附加校验本地额外的 `UE4SS.dll`，可通过环境变量 `UECAP_LOCAL_UE4SS_REFS`（分号分隔 `[label=]<path>:<level>[:<slots>]`）或参数 `--require-ue4ss <path>:<level>[:<slots>]` 指定。

---

## 开源协议与第三方声明

- **开源协议**：本项目基于 **GNU General Public License v3.0（`GPL-3.0`）** 开源，完整条款见 [LICENSE](LICENSE)。
- **第三方头文件**：`native/third_party/nvEncodeAPI.h` 保留 NVIDIA Corporation 原始 MIT 许可声明。
- **商标说明**：本项目面向 [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) 与 [FFmpeg](https://ffmpeg.org/) 生态提供互操作支持；Unreal® 为 Epic Games, Inc. 的注册商标，UECapture 为独立开源项目，与 Epic Games, Inc. 无任何隶属或官方背书关系。

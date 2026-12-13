<div align="center">

<img src="docs/assets/logo.svg" width="160" height="160" alt="UECapture 图标" />

# UECapture

**面向虚幻引擎（RE-UE4SS 目标范围：`UE 4.7 – 5.8`）的通用纯 C++ 确定性变速录屏与逐帧锁步音频插件**

<p>
  <a href="README.md">English</a> &nbsp;|&nbsp;
  <a href="README.zh-CN.md"><strong>简体中文</strong></a>
</p>

<p>
  <img src="https://img.shields.io/badge/License-GPL--3.0-111111?style=flat-square&logo=gnu&logoColor=white" alt="GPL-3.0 协议" />
  <img src="https://img.shields.io/badge/Platform-Windows%20x64-111111?style=flat-square" alt="Windows x64" />
  <img src="https://img.shields.io/badge/Engine-UE%204.7%20--%205.8-111111?style=flat-square&logo=unrealengine&logoColor=white" alt="Unreal Engine 4.7 - 5.8" />
  <img src="https://img.shields.io/badge/Loader-RE--UE4SS%20%2F%20Proxy%20DLL-111111?style=flat-square" alt="推荐通过 RE-UE4SS 或代理 DLL 加载" />
  <img src="https://img.shields.io/badge/Graphics-D3D12%20%2F%20D3D11%20Zero--Copy-111111?style=flat-square" alt="D3D12 / D3D11 显存零拷贝" />
</p>

</div>

---

> [!IMPORTANT]
> **加载方式说明**：**UECapture 是一个进程内纯 C++ DLL（`Mods/UECapture/dlls/main.dll`）**，并非独立运行的桌面录屏软件。
> - **推荐（`Level 2` 全功能）**：通过 **16 槽 [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) v3 开发/实验版或 v4.0+** 加载（需同时通过反射符号校验与回调注册），以启用内置的 GameThread 慢渲染/快渲染锁步（`engine_capture_options`）、镜头（`camera_ctl`）与序列（`sequence_ctl`）反射控制。
> - **兼容回退（`Level 1` 仅采集）**：官方 10 槽 RE-UE4SS `v3.0.1`（或缺少反射导出符号的 16 槽构建）会降级至 `Level 1`，提供 DXGI SwapChain 视频与音频采集，不启用 GameThread 反射。
> - **通过自定义插件 / 代理 DLL 调用独立 C 接口（`bridge_level = 0`）**：`main.dll` 静态导入表不耦合 `UE4SS.dll`，其他具备同等进程内加载能力的 x64 自定义插件或代理 DLL 也可直接加载并用于**独立 DXGI 画面/音频采集与 RPC**（见下文 [方式三：独立 C 接口](#方式三通过自定义插件--代理-dll-加载独立-c-接口bridge_level--0)；独立 C 入口不会装配内置 UE4SS `Level 2` 反射桥）。

> **让你的笔记本或中端显卡也能录制原生 4K（乃至更高规格）高画质、目标帧率 `1–240 FPS` 的虚幻引擎成片（只要显存足够）；也能在轻负载场景下以高于实时的速率批量出片。**

与只能被动跟随现实墙钟抓屏的外部录屏软件不同，**UECapture** 运行在 UE4/UE5 进程内部：在激活 `Level 2` RE-UE4SS 宿主并启用 `--pacing game_tick` 时，可将固定步长仿真（`FixedFrameRate`）、RHI 画面呈现与确定性虚拟音频（`virtual_wasapi`）绑定为可控管线，无需游戏源码或 `.pdb` 符号即可服务已发行的虚幻作品。

---

## 目录

- [快速安装与部署（RE-UE4SS / 代理 DLL 加载）](#快速安装与部署re-ue4ss--代理-dll-加载)
- [核心能力与最大特色](#核心能力与最大特色)
- [系统架构一览](#系统架构一览)
- [解决了哪些痛点问题](#解决了哪些痛点问题)
- [尚未解决的问题与能力边界](#尚未解决的问题与能力边界)
- [典型调用方式与命令示例](#典型调用方式与命令示例)
  - [后台无抢焦启动与录屏规范（自动化与 Agent 推荐）](#1-后台无抢焦启动与录屏规范自动化与-agent-推荐)
- [直接通过命名管道 JSON RPC 调用](#直接通过命名管道-json-rpc-调用)
- [源码编译与离线门禁校验](#源码编译与离线门禁校验)
- [开源协议与第三方声明](#开源协议与第三方声明)

---

## 快速安装与部署（RE-UE4SS / 代理 DLL 加载）

### 1. 前置环境要求
- **操作系统**：Windows 10/11 x64（`Tier 3` 进程树回环音频需要 **Windows 11 或 Windows Server 2022 `Build 20348+`**；常规 Windows 10 22H2 为 `Build 19045`）。
- **进程内加载宿主（推荐 RE-UE4SS，亦可由自定义插件 / 代理 DLL 加载）**：
  - **推荐（`Level 2` 内置反射）**：安装 16 槽 [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) v3 开发/实验版或 **v4.0+**（上游 RE-UE4SS v4.0.0 目标引擎范围为 `UE 4.7 – 5.8`）。启动后请以 `status` 返回的实时 `bridge_level`（`2`）与 `capture_ready`（`true`）为准——缺少反射导出符号的 16 槽构建仍会回落到 `Level 1`。
  - **兼容回退（`Level 1`）**：官方 10 槽 RE-UE4SS `v3.0.1` 以 `Level 1` 加载（SwapChain 音视频采集，不含 GameThread 反射）。
  - **独立 C 接口（`bridge_level = 0`）**：详见下文方式三。
- **Python（x64）**：需安装 **64 位（x64）Python `3.10+`**（`deploy.ps1` 离线 ABI 预检需加载 64 位 `main.dll`，`host/uecap_agent.py` 也依赖 Python 运行）。
- **FFmpeg（须对目标游戏进程可见）**：将 `ffmpeg.exe` 与 `ffprobe.exe` 加入**系统/目标游戏进程可见的 `PATH`**（或设置环境变量 `UECAP_FFMPEG_PATH` 指向 `ffmpeg.exe`）。注意：**即便走 NVIDIA 显存零拷贝，容器封装仍需游戏进程拉起 `ffmpeg.exe`**；附加到已启动游戏时，请确保该游戏进程环境中能找到 FFmpeg。
- **显卡与运行库**：需要 MSVC x64 `/MD` 运行库（`vcruntime140.dll` / `msvcp140.dll`）。启用 NVIDIA 显存内零拷贝要求 **NVENC API `13.0+`** 驱动及硬件（且受设备、编解码能力、共享资源与实时 DXGI 显存预算门控）；否则按当前显卡厂商排序回退至 FFmpeg 硬件编码（`nvenc` / `amf` / `qsv` / `mf`）与软件 `libx264`。

### 2. 部署 UECapture 到目标游戏

#### 方式一：RE-UE4SS 一键事务化部署（推荐）
指向目标游戏根目录或 `ue4ss` 目录执行 `deploy.ps1`：

```powershell
powershell -ExecutionPolicy Bypass -File .\deploy.ps1 -GameOrUe4ssDir "C:\Games\MyUE5Game"
```

脚本会自动完成：
1. 自动定位游戏内的 `Binaries\Win64\ue4ss`（或扁平 `Binaries\Win64`）UE4SS 目录；
2. 当目标目录存在 `UE4SS.dll` 时，通过 x64 Python 执行**只读离线 PE ABI 预检**（`uecap_verify_ue4ss_pe_abi`），报告 `Level 2` / `Level 1` 并在不兼容时拒装（`-Force` 仅绕过部署预检，不绕过文件事务恢复校验）；
3. 带回滚保护地原子部署 `Mods\UECapture\dlls\main.dll` 与 `Mods\UECapture\enabled.txt`。

#### 方式二：手动放入 RE-UE4SS `Mods` 目录
将本仓库的 `Mods\UECapture\` 复制到游戏的 UE4SS `Mods\` 目录下：

```text
<游戏根目录>\<项目名>\Binaries\Win64\ue4ss\Mods\UECapture\
├── dlls\
│   └── main.dll
└── enabled.txt
```
*（若目标游戏使用扁平 UE4SS 布局即 `UE4SS.dll` 直接位于 `Binaries\Win64\`，则放到 `Binaries\Win64\Mods\UECapture\` 下。）*

#### 方式三：通过自定义插件 / 代理 DLL 加载独立 C 接口（`bridge_level = 0`）
因 `Mods/UECapture/dlls/main.dll` 不静态导入 `UE4SS.dll`，具备进程内加载能力的自定义 x64 插件或代理 DLL 也可直接加载，用于**独立 DXGI SwapChain 画面/音频采集与命名管道 RPC**（不含内置 UE4SS `Level 2` 反射）：
- 在目标 x64 游戏进程内加载 `main.dll`，并**务必在离开 `DllMain` 后**再调用 `uecap_initialize()`（初始化会创建并等待工作/探测线程，且模块会将自身引用计数固定到进程生命周期）。
- 检查 `uecap_initialize()` 返回值并轮询 `status` 直到 `capture_ready == true`。
- 完整签名与缓冲约定见 [native/ue_capture_api.h](native/ue_capture_api.h)：在控制线程调用 `uecap_shutdown()`，并按 `uecap_command_json()` 返回的完整响应字节数对照调用方缓冲容量检查是否截断。
- 注意：`uecap_notify_game_tick()` 仅汇报 Tick 计数与同步节拍，不会装配 UE4SS 反射对象，因此 `engine_capture_options`、`camera_ctl`、`sequence_ctl` 仍需在已激活的 UE4SS **`Level 2`** 宿主下使用。

### 3. 验证加载状态
正常启动已挂载 RE-UE4SS（或自定义加载器）的游戏后，在终端执行：

```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
```

确认返回 `"capture_ready": true`，并查看 `"bridge_level"`（`2` = 完整 GameThread/导演功能，`1` = UE4SS 仅采集，`0` = 独立 C 接口）。

---

## 核心能力与最大特色

<div align="center">
  <img src="docs/assets/time-dilation-zh.svg" width="960" alt="UECapture 确定性慢渲染与快渲染变速管线" />
</div>

### 1. 确定性慢渲染与快渲染（需已激活的 UE4SS `Level 2`）
- **慢渲染（离线级升格母带）**：通过 `GEngine->bUseFixedFrameRate` / `FixedFrameRate` 锁定固定仿真步长，输出目标帧率支持 `1–240 FPS`（源码上限钳制）。在 `--pacing game_tick` 模式下，插件按固定步长输出 CFR 成片，并启用有界 `GT ↔ RHI` 追赶门控（引擎支持时附加 `r.GTSyncType=1`），同时在终态遥测中如实记录 `tick_delta_mismatches`、等待超时与 `dropped_frames`。即使笔记本或中端显卡在重负载原生 4K Lumen / 路径追踪下实时只有 `5–15 FPS`，只要**显卡物理显存容纳得下目标场景与渲染缓冲**并配置好等待预算，也能产出流畅的 `60 FPS` / `120 FPS` 母带（提示：`record` 对普通定长会话默认按目标片长约 15 倍等待，超长超慢镜头请改用 `start` + 轮询 `wait`）。
- **快渲染（超实时批处理采集）**：在轻负载场景、动作素材库或批量回归预览中，搭配 `--pacing game_tick` 设置 `super_realtime: "on"`、`super_realtime_mult`（最高 `6.0×`，常用 `3.0×`）、`vsync: 0`、`max_fps: 0`（后台按需加 `unfocused_fps_limit: 0`）。当硬件实际能持续提交 `180–240 FPS`（且场景中未发现 `MovieSceneSlomoTrack` 对象，否则有效倍率会自动回退为 `1.0×`）时，录制 10 秒 60 FPS 视频估算仅需约 `2.5–3.3` 秒现实时间。快渲染显式拒绝**确定性音频**组合（推荐纯视频，以免墙钟音频与加速画面失配）。

### 2. 音频后端与诚实分级校验（Tier 1 / 2 / 3）
- **`virtual_wasapi` 确定性虚拟时钟（`Tier 1` 与 `Tier 2`）**：进程内拦截 `IAudioClient` / `IAudioRenderClient`，按每帧画面的有理数累计预算步进音频采样（例如 `48 kHz / 60 FPS` 整数步进 `800` 样本/帧）。
  - **`Tier 1`（`tier1_verified_deterministic`）**：需要 `--pacing game_tick` + 已激活 `Level 2` + 已观测到的可虚拟化 WASAPI 渲染流（如虚幻原生 `AudioMixerXAudio2`）+ 通过 `r.OneFrameThreadLag=0` 回读与逐帧绑定校验——产出原速不变调、0 累计漂移的音频，可直接用于 `.mp4` / `.mkv` 混流（`--audio-delivery mux` 或 `both`），并可通过 `--no-suppress-speakers` 保留本机监听。
  - **`Tier 2`（未验证确定性候选）**：由 `virtual_wasapi` 或 `c_abi_provider` 在未满足全部严格 `Tier 1` 条件时产出（例如多流中间件中途重建流）。显式 `--audio-mode deterministic` 默认只接受 `Tier 1`，落到 `Tier 2` 会导致会话失败；接受 `Tier 2` 需传入 `--audio-max-tier tier2`，若要混流还需加 `--allow-unverified-audio-mux`。`--allow-video-only-on-audio-unavailable` 仅处理“未观察到活跃渲染流”的分支；若已观察到流但全部不可虚拟化，确定性启动仍会拒绝。多轨混成单音轨需显式传入 `--audio-mix-policy explicit_mix`。
- **`process_loopback` 墙钟参考（`Tier 3`）**：显式传入 `--audio-mode realtime`，或 `--audio-mode auto` 搭配 `--pacing realtime` 时自动选择 Windows 进程树回环（需 **Windows 11 / Server 2022 `Build 20348+`**）；若要混流（`mux`/`both`）需显式传入 `--allow-unverified-audio-mux`。
- **按 `--audio-delivery` 区分的交付产物**：
  - `wav`（默认）：保留独立 `<output>.master.wav`（确定性）或 `<output>.proc_audio.wav`（进程回环）+ `<output>.audio.json`。
  - `mux`：使用显式指定的 `--audio-codec` 混流进视频容器，成功后删除临时 `.wav`（保留 `<output>.audio.json`）。
  - `both`：同时保留混流成片、独立 `.wav` 与 `<output>.audio.json`。

### 3. 单文件零耦合纯 C++ DLL（`UE 4.7 – 5.8`）
- 单一交付文件 `Mods/UECapture/dlls/main.dll`，不依赖游戏源码与 `.pdb`，静态/延迟导入表零耦合 `UE4SS.dll`、`d3d12.dll`、`dxgi.dll`。
- 启动期扫描 `10..32` 个 `CppUserModBase` 虚表槽并校验反射导出符号及回调注册（全通过进入 `Level 2`，否则安全运行于 `Level 1`）。
- AVX2 像素打包隔离在独立编译单元，受运行时 CPUID/XGETBV 门控（非 AVX2 代码段 0 条 VEX/EVEX 泄漏）。

### 4. D3D12/D3D11 硬件编码与色彩空间判定
- **显存内 NVENC 零拷贝（NVIDIA）**：要求 **NVENC API `13.0+`** 及对应设备/编解码/共享资源能力与实时 DXGI 显存预算；原始画面留在显存内（仍可能执行 GPU 内复制与格式转换），支持 `AV1`、`HEVC 10-bit`、`H.264`（`4:2:0` / `4:4:4`）。
- **按厂商排序的回读回退链**：零拷贝不可用或关闭时，回读管线按当前显卡厂商排序探测 FFmpeg 硬件编码器（NVIDIA 仍优先尝试 FFmpeg NVENC，其余厂商对应 AMD AMF / Intel QSV / Media Foundation），软件兜底为 `libx264`。
- **双活跃 `DIRECT` 队列见证（DLSS-G Streamline / FSR3）**：优先基于创建、`ResizeBuffers1` 或实时 `Present` 见证绑定呈现队列；若无法安全证明归属，则诚实返回 `ambiguous_multi_active_direct_queues`。
- **HDR10 与 10-bit SDR 判定优先级**：严格按 `手动 --source-color-space → 已观测 SetColorSpace1 → 引擎 HDR 探测（可用时）→ 像素格式默认值` 判定。`--preserve-hdr10` 仅在源被判为 HDR10 且 10-bit 编码器成功启动时保留 ST.2084 PQ（`BT.2020`）（回读 10-bit 初始化失败可回落至 NV12 SDR）。

### 5. 后台非侵入自动化、导演控制与可逆 LIFO 还原
- **后台拉起与窗口防遮挡**：`--launch-mode background` 不抢占前台焦点启动游戏；`--window-mode unocclude_bottom` 执行 `SW_SHOWNOACTIVATE` + `HWND_BOTTOM`（注意 `HWND_BOTTOM` 本身无法保证不被最大化前台窗口遮挡，建议在 `Level 2` 会话中结合 `t.IdleWhenNotForeground=0`）。
- **镜头与 Sequencer 导演控制（`Level 2`）**：支持 `tripod`（自带防切镜）、`wide`、`fixed`、`follow`、分段关键帧插值与可选 `ease` 缓动，以及 `LevelSequence` 的 `[start_frame, end_frame)` 区间裁剪（通过 `filter` / `sequence` / `actor_name` / `asset_name` 匹配，同时作用于当前匹配播放器及开启 `on_new_play: true` 后的后续播放）。会话级 `--camera-ctl-json` / `--sequence-ranges-json` 随会话结束自动还原；独立 `camera-ctl` / `sequence-ctl` 覆盖持续至显式还原。
- **可逆 LIFO 状态还原**：在游戏主线程仍在线时，停录或 `restore-all` 按 LIFO 顺序还原 EngineGT 与镜头/序列覆盖（`restore-all` 返回镜头与序列状态并在未完全还原时报错 `restore_all_incomplete`；会话级的 `host_restored`、`engine_restore_pending`、`camseq_restore_failed` 可通过 `status` 查看；`clear_camera_fade: "force_clear"` 可调用 `StopCameraFade` 并依赖改前可读反射字段回滚）。窗口状态与宿主保存的 WASAPI 进程静音分别由 `window-ctl --mode restore` 与 `mute-process --mode restore` 还原。

---

## 系统架构一览

<div align="center">
  <img src="docs/assets/architecture-zh.svg" width="960" alt="UECapture 系统架构图" />
</div>

### 完整录制会话生命周期

```mermaid
sequenceDiagram
    autonumber
    participant Agent as uecap_agent.py / 外部调用方
    participant Pipe as main.dll (消息模式命名管道)
    participant GT as 游戏主线程 (Level 2 桥接)
    participant GPU as DXGI 拦截与硬件编码
    participant Aud as virtual_wasapi / 进程回环

    Agent->>Pipe: {"op":"start", pacing:"game_tick", fps, codec, engine_capture_options, capture_audio}
    Pipe->>GT: 派发 Apply（FixedFrameRate、r.GTSyncType=1、CVar、镜头/序列）
    GT-->>Pipe: 跨帧回读验证 WorldDeltaSeconds 与色彩空间 Ack
    Pipe->>Aud: 挂载确定性虚拟音频时钟（或 Tier 3 进程回环）
    loop 逐帧步进（game_tick 锁步）
        GT->>GPU: 有界 GT↔RHI 追赶门控（校验 tick_delta 与掉帧）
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

## 解决了哪些痛点问题

| 实际录制痛点 | 传统方案 / 虚幻引擎底层成因 | UECapture 的工程解法 |
| :--- | :--- | :--- |
| **原生 4K 高画质录制卡顿、掉帧** | OBS / 显卡录屏按现实墙钟抓屏，GPU 实时只有 12 FPS 时成片必然重复帧或抽搐。 | 锁定 `FixedFrameRate` + `--pacing game_tick` 有界 `GT ↔ RHI` 锁步（输出 `1–240 FPS`），并如实报告掉帧与 `tick_delta` 遥测。 |
| **用 `slomo` 慢录导致声音变调或脱节** | 游戏音频按现实系统时钟填充 WASAPI 缓冲，慢放时音画速率失配。 | 在 `game_tick` 下通过进程内 `virtual_wasapi` 逐帧推进采样，经验证的单流 `AudioMixerXAudio2` 作品可产出原速 `Tier 1` 同步音轨。 |
| **UE 5.4+ 满载录屏中段 `tick_delta=2` 合并跳帧** | `r.VSync=0` 且 `r.GTSyncType=0` 时，`r.OneFrameThreadLag=0` 仅等待 RenderThread，高负载尖峰下 RHIThread 滞后会合并 2 个逻辑 Tick。 | 在 `game_tick` 下启用 Layer-1 有界 `NotifyGameTick ↔ OnPresent` 追赶门控 + Layer-2 条件性 `r.GTSyncType=1` 防护。 |
| **DLSS 帧生成 / FSR3 双队列抓屏异常** | Streamline（`sl.interposer`）与 FSR3 会在晚注入时引入双活跃 `DIRECT` 队列，朴素抓屏易误绑队列。 | 通过创建 / `ResizeBuffers1` / 实时 `Present` 见证锁定真实呈现队列，无法安全证明时显式报 `ambiguous_multi_active_direct_queues`。 |
| **Windows 开启 HDR 下 10-bit SDR 录暗发灰** | 许多游戏在 HDR 桌面下创建 `R10G10B10A2_UNORM` 却输出 SDR，仅按像素格式猜测会误套 PQ 曲线。 | 按 `显式参数 → SetColorSpace1 → 引擎 HDR 探测 → 格式默认值` 优先级判定，再结合 `--preserve-hdr10` 请求 PQ 直通。 |
| **后台录屏停帧或抢占桌面焦点** | 窗口被遮挡或最小化会触发 `DXGI_STATUS_OCCLUDED` 与引擎后台限帧。 | `--launch-mode background` + `--window-mode unocclude_bottom` + `t.IdleWhenNotForeground=0` 避免抢焦点并维持后台渲染。 |
| **停录后游戏画质/镜头残留污染** | 手动改分辨率、锁镜头或关 HUD 后容易留下脏状态。 | 游戏主线程在线时通过 LIFO 撤销栈按逆序还原引擎与导演覆盖，并用 `host_restored` / `engine_restore_pending` 显式回报。 |

---

## 尚未解决的问题与能力边界

UECapture 坚持**诚实遥测、不掩盖边界**原则。使用前请了解当前尚未解决的问题与限制：

1. **物理显存（VRAM）容量硬上限**：
   - 慢渲染消除的是 GPU **算力吞吐（实时 FPS）**瓶颈，但**无法突破物理显存容量**。如果原生 4K/8K 贴图、虚拟阴影贴图、Lumen 或路径追踪 G-Buffer 超出显存导致换页卡顿或 `DXGI_ERROR_DEVICE_REMOVED`，插件无法凭空增加显存（`--low-vram` 与动态 `r.Streaming.PoolSize` 封顶可降低录制端占用，但场景本身仍须放得进显存）。
2. **Wwise / FMOD 多流中间件音频与混音器常值管线偏移**：
   - 使用 `Wwise` / `FMOD` 且开启多条音频流或中途重建流的游戏，目前难以仅靠单流 `virtual_wasapi` 完成全流验证：确定性模式会如实标为 **`Tier 2`**（未验证确定性候选）或在无可用流时报错；实时模式则使用 **`Tier 3`（`process_loopback`）**。公开 C ABI（`uecap_audio_register_provider`）已在代码树实现，但具体的 Wwise / FMOD / AudioMixer Provider 插件尚未内置。
   - 即便是在已通过 `Tier 1` 校验的 `AudioMixerXAudio2` 录制中（样本总数精确），受混音器初始缓冲延迟影响，音轨相对画面仍可能存在固定常值偏移（典型观测值约 `70–90 ms`，视具体混音器配置而异），有待后续原生 Provider 级校准消除。
3. **快渲染（`super_realtime_mult > 1.0`）拒绝搭配确定性音频**：
   - 确定性音频要求 `super_realtime_mult <= 1.0`（否则启动期以 `deterministic_audio_conflicts_with_super_realtime_dilation` 拒绝）；显式实时音频走墙钟回环、与加速画面不匹配，因此快渲染示例采用纯视频模式。
4. **平台、图形接口、加载器与反作弊边界**：
   - **仅支持 Windows 10/11 x64**（`Tier 3` 进程树回环要求 **Windows 11 / Windows Server 2022 `Build 20348+`**）。
   - **仅支持 D3D11 / D3D12**，不支持 Vulkan、OpenGL、Linux/Proton 或主机平台。
   - **面向允许进程内加载插件/代理 DLL 的单机或离线虚幻作品**，请勿用于带内核反作弊（EAC / BattlEye / Vanguard 等）的联机网游。
   - 官方 **10 槽 UE4SS `v3.0.1`** 运行在 **`Level 1`**，独立代理 DLL C 接口运行在 **`bridge_level = 0`**，二者均不提供内置的 `Level 2` GameThread 慢渲染/镜头/序列反射控制。
5. **脱离引擎 `WorldDeltaSeconds` 的外部墙钟逻辑**：
   - 极少数游戏自定义逻辑若绕过虚幻引擎时间步长、直接读取操作系统 `QueryPerformanceCounter` / `steady_clock`，在慢渲染期间仍会按现实墙钟推进。
6. **HUD / 自定义 Slate 浮层**：
   - 采集点位于最终 SwapChain 后缓冲。请求 `hide_hud: true` 要求游戏存在可读的标准 `AHUD`（缺失或不可读会导致启动失败）；绕过 `AHUD::bShowHUD` 的自定义 Slate/UMG 界面仍会出现在画面中。

---

## 典型调用方式与命令示例

> [!NOTE]
> **终端传参与参数顺序提示**：
> - 下方含内嵌 JSON 的命令行示例需在 **PowerShell 7.3+（`pwsh`）** 默认 `Windows` 或 `Standard` 原生参数传递模式下执行。**Windows PowerShell 5.1（`powershell.exe`）在调用 `python.exe` 时会剥掉单引号内 JSON 的双引号导致解析报错**——若使用 5.1，请改用 `pwsh`、对内部双引号做 `\"` 转义，或直接通过 Python 调用 `pipe_rpc`。
> - 目标选择参数（`--pid <PID>`、`--pipe \\.\pipe\ue4ss_capture_<PID>`、`--launch-mode`、`--exe`）须写在子命令（`doctor`、`status`、`record`、`camera-ctl` 等）**之前**。

### 1. 后台无抢焦启动与录屏规范（自动化与 Agent 推荐）

以下参数已在多款 UE4/UE5 发行版实机自动化录屏中交叉验证，适合无人值守脚本与 Agent 直接复用。

#### 第一步：后台无抢焦启动（`--launch-mode background`）
```powershell
python -X utf8 .\host\uecap_agent.py `
  --launch-mode background `
  --exe "C:\Games\MyUEGame\MyGame\Binaries\Win64\MyGame-Win64-Shipping.exe" `
  --launch-args "-Windowed -ResX=3840 -ResY=2160 -NoVSync" `
  --wait-pipe 120 `
  status
```
- **直接指向 Shipping 主程序**：`--exe` 优先指向 `<Project>-Win64-Shipping.exe`，避免经由平台启动器壳程序（可能丢弃 `STARTUPINFO` 的 `SW_SHOWNOACTIVATE` 或触发平台确认弹窗）。Steam 作品补充 `--steam-app-id <AppId>`（或依赖自动检测 `steam_appid.txt`），即可在不重启客户端的情况下接入已运行的 Steam。
- **窗口化参数与 `GameUserSettings.ini`**：建议传 `-Windowed -ResX=... -ResY=... -NoVSync`（若游戏忽略分辨率参数可追加 `-ForceRes`）。同时需留意游戏配置 `GameUserSettings.ini` 若保存了无边框全屏（`FullscreenMode=1`），即便传了 `-Windowed` 仍可能创建铺满整屏的 `WS_POPUP` 窗口并在 Z 序变动时遮挡桌面；无人值守后台录制建议设为真窗口化（`FullscreenMode=2`）。
- **进程静音策略（单条命令 vs 多步会话）**：
  - *单条命令“启动并录制”*：纯视频可加 `--mute-boot`（启动与录制期静音，结束后自动还原）；需要录声音时将 `--mute-boot` 改为 `--mute-until-record` 并配合 `record ... --capture-audio`（启动期静音、开录前自动取消会话静音；确定性 `virtual_wasapi` 录制期默认仍会静默物理扬声器，除非显式传 `--no-suppress-speakers`）。
  - *多步会话（先 `status` 拉起、再准备场景、再多次 `record`/`start`）*：注意在独立 `status` 子命令上使用 `--mute-boot` 会在 `status` 退出时立刻还原静音。若需跨命令持续保持安静：纯视频多步会话可在启动时加 `--no-sound`，或在启动后执行 `uecap_agent.py --pid <PID> mute-process --mode mute`（持续生效至 `mute-process --mode restore`）；需要录声音的多步会话禁止传 `--no-sound` / `-nosound`，启动后先用 `mute-process --mode mute` 静音准备场景，开录时传 `--mute-until-record` 或显式 `mute-process --mode unmute`，段间再 `mute-process --mode mute`，结束时 `mute-process --mode restore`。

#### 第二步：按录制目标选择模式（后台模式不传 `--restore-window`）

- **模式 A — 常规后台预览 / 画面实拍（`every_present`，`Level 0 / 1 / 2` 通用）**：
  轻量低侵入，无 GameThread `FixedFrameRate` 握手等待：
  ```powershell
  python -X utf8 .\host\uecap_agent.py --pid <PID> record `
    -o ".\captures\bg_preview.mp4" --duration 10 --fps 60 `
    --window-mode unocclude_bottom
  ```
- **模式 B — 后台确定性慢渲染与可选 `Tier 1` 锁步音频（`game_tick`，需已激活 `Level 2`）**：
  在 `--engine-opts-json` 中加入 `"unfocused_fps_limit":0`（关闭后台失焦限帧 / `t.IdleWhenNotForeground=0`），若游戏开启了 DLSS 帧生成或 FSR3 可按需追加 `"disable_frame_gen":true`：
  ```powershell
  python -X utf8 .\host\uecap_agent.py --pid <PID> record `
    -o ".\captures\bg_slowrender_4k60.mp4" `
    --pacing game_tick --fps 60 --duration 15 `
    --codec hevc --qp 20 --faststart `
    --window-mode unocclude_bottom `
    --capture-audio --audio-mode deterministic --audio-delivery mux --audio-codec aac `
    --engine-opts-json '{"fixed_fps":60,"max_fps":0,"vsync":0,"unfocused_fps_limit":0}'
  ```
  *（纯视频录制直接去掉 `--capture-audio` 与 `--audio-*` 即可；本机仅运行单个 UE 游戏时 `--pid <PID>` 可省略。若需配合外部脚本触发或录制超长重负载慢镜头超过 `record` 约 15 倍墙钟等待上限，请改用 `start` + `wait`/`stop`。也可把第一步与第二步合并为单条命令，将 `--launch-mode background --exe ... --mute-until-record` 写在 `record` 之前。）*

#### 后台自动化避坑红线
1. **后台 `record` / `start` 勿传 `--restore-window`**：`--restore-window` 会在停录时还原窗口先前的 Z 序，可能把游戏窗口重新带回前台打断用户；仅在确实需要还原窗口时手动调用 `window-ctl --mode restore`。
2. **禁止循环轮询 `window-ctl --mode unocclude_bottom --force-if-foreground`，也不要自写高频单窗口 `SetWindowPos` 定时器**：`window-ctl` 在命名管道 RPC 线程跨线程执行，带 `SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS`（返回 `zorder_applied: false`）且仅作用于主游戏句柄；单句柄定时器同样会漏压同进程树内的 UE4SS 调试/控制台副窗且不归还原前台焦点 `fg_before`。直接依赖启动期 `--launch-mode background` 与录制期 `--window-mode unocclude_bottom` 即可。
3. **开启 UE4SS 调试窗时避免随意注入 `-NoSplash`，且切勿传入 `-UseFixedTimeStep`**：`-NoSplash` 可能让游戏 SwapChain 抢在晚创建的 UE4SS 副窗之前初始化，导致 `--launch-mode background` 提前返回而漏压副窗（按正常启动时序即可，无需通过改 `UE4SS-settings.ini` 关调试窗来规避）；`-UseFixedTimeStep` 会把 UE Shipping 锁死在 `1/30 s` 并破坏 `FixedFrameRate`。
4. **默认省略 `--clear-camera-fade`**：部分 UE Shipping 构建的 `PlayerCameraManager` 淡入淡出字段缺少 `UPROPERTY` 反射元数据，传 `true` / `assert_not_fading` 会直接拒绝启动；仅当过场或传送黑屏淡出实际影响画面时再按需传入 `--clear-camera-fade force_clear`。
5. **按完整进程树校验后台无遮挡与音频状态**：不要只拿 `GetForegroundWindow() == <主游戏句柄>` 作为未抢焦依据；应确认当前前台窗口不属于目标进程树的**任何**窗口（含 UE4SS 调试窗/控制台）、目标进程树不存在盖在当前活动窗口之上的全屏无边框窗口，且录音频时遥测 `silent_due_to_session_mute` 为 `false`。

### 2. 环境体检与硬件编码器探测
```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
python -X utf8 .\host\uecap_agent.py probe
```

### 3. 招牌慢渲染：原生 4K 60 FPS 高画质 + `Tier 1` 锁步音频直出成片
需已激活的 UE4SS **`Level 2`**、`--pacing game_tick`、已观测到的可虚拟化 WASAPI 音频流（如 `AudioMixerXAudio2`），并通过 `r.OneFrameThreadLag=0` 回读与逐帧绑定校验：
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\cinematic_4k60.mp4" `
  --pacing game_tick --fps 60 --duration 20 `
  --codec av1 --quality-mode master_uhq --cq 18 `
  --capture-audio --audio-mode deterministic --audio-delivery mux --audio-codec aac `
  --engine-opts-json '{"profile":"master_4k_native","fixed_fps":60,"hide_hud":true,"clear_camera_fade":"force_clear"}'
```
> **提示**：
> - 加上 `--no-suppress-speakers` 可在录制期保留本机监听；需要无损归档可使用默认的 `--audio-delivery wav`（产出 `<output>.master.wav`）或 `--audio-delivery both --audio-codec flac`（`.mkv`，无损压缩）。
> - `record` 对普通定长会话按目标片长约 `15×` 墙钟时间等待；极低实时帧率录制超长高帧率成片（如实时 `5 FPS` 录 `120 FPS`）请改用 `start` + 轮询 `wait`。

### 4. 快渲染：3 倍速超实时批量视频采集（仅视频，`Level 2`）
在 `--pacing game_tick` 下解除垂直同步与 `t.MaxFPS` 限制（后台录制可按需补充 `"unfocused_fps_limit":0`；若场景中发现 `MovieSceneSlomoTrack` 对象，有效倍率会回退至 `1.0×`）：
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\fast_batch_60fps.mp4" `
  --pacing game_tick --fps 60 --max-frames 600 `
  --codec hevc --quality-mode turbo_ull `
  --engine-opts-json '{"fixed_fps":60,"super_realtime":"on","super_realtime_mult":3.0,"vsync":0,"max_fps":0}'
```

### 5. 实时游玩零拷贝录屏（请求 HDR10 直通 + `Tier 3` 进程音频）
源画面判为 HDR10 且 10-bit 编码器启动成功时保留 ST.2084 PQ（`BT.2020`），请在终态 JSON 顶层 `active_encoder` 核对实际编码器，并在 `ffprobe` 字段核对 `bt2020` / `smpte2084` / 10-bit 像素格式（`Tier 3` 进程回环需 Windows 11 / Server 2022 `Build 20348+`）：
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\gameplay_hdr10.mp4" `
  --pacing realtime --fps 60 --duration 30 `
  --codec hevc --preserve-hdr10 `
  --capture-audio --audio-mode realtime --audio-delivery mux --audio-codec aac --allow-unverified-audio-mux
```

### 6. 锁定机位、Sequencer 区间裁剪与状态还原（`Level 2`）
- **独立命令覆盖**会持续生效直至显式还原：`restore-camera` 仅还原持久 `camera-ctl` 镜头覆盖（不会清除 `sequence-ctl` 区间），需连同引擎与镜头/序列一并还原时使用 `restore-all`。
- **会话级覆盖**（随 `start` / `record` 传入 `--camera-ctl-json` 对象或 `--sequence-ranges-json` 数组/对象）会在该录制会话结束时自动还原。

```powershell
# 独立命令：锁定三脚架机位（tripod 模式自带防切镜；若在非 tripod 下显式防切镜，请在 --engine-opts-json 中设 "disable_camera_cuts":true）
python -X utf8 .\host\uecap_agent.py camera-ctl --json '{"mode":"tripod","fov":65}'

# 独立命令：按 filter（亦支持 sequence / actor_name / asset_name）将 LevelSequence 裁剪至 [30, 180) 帧。
# 设置时会立即作用于当前匹配播放器，on_new_play:true 还会继续覆盖后续新播放的匹配序列。
python -X utf8 .\host\uecap_agent.py sequence-ctl --json '[{"filter":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# 会话级覆盖：仅在本次录制期间生效，结束后随会话自动还原
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\directed_take.mp4" --pacing game_tick --fps 60 --duration 10 `
  --camera-ctl-json '{"mode":"tripod","fov":65}' `
  --sequence-ranges-json '[{"filter":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# 按 LIFO 顺序一并还原引擎与镜头/序列覆盖（核对回包 ok: true；未完全还原时报错 restore_all_incomplete）
python -X utf8 .\host\uecap_agent.py restore-all
# 按需查询会话状态核对 host_restored / engine_restore_pending
python -X utf8 .\host\uecap_agent.py status
# 窗口状态与宿主保存的 WASAPI 静音按需分别还原
python -X utf8 .\host\uecap_agent.py window-ctl --mode restore
python -X utf8 .\host\uecap_agent.py mute-process --mode restore
```

---

## 直接通过命名管道 JSON RPC 调用

UECapture 在 `\\.\pipe\ue4ss_capture_<PID>` 上提供 Windows **消息模式（`PIPE_TYPE_MESSAGE`）**命名管道：
- **一次连接处理一问一答**：建立连接 → 单次写入一条不超过 `64 KiB` 的 UTF-8 JSON 消息 → 将客户端句柄切换为 `PIPE_READMODE_MESSAGE` → 循环读取直至完整收包（遇 `ERROR_MORE_DATA` 继续读同一消息）→ 关闭句柄。回包末尾**不含 `\n`**，**切勿使用 `readline()`**。

Python 调用方推荐直接复用 `host/uecap_agent.py` 中的 `pipe_rpc`：

```python
import time
from host.uecap_agent import pipe_rpc

PIPE = r"\\.\pipe\ue4ss_capture_12345"  # 替换为目标游戏 PID

st = pipe_rpc(PIPE, {"op": "status"})
assert st.get("capture_ready"), f"插件未就绪: {st}"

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
assert start.get("ok"), f"启动失败: {start}"
sid = start["session_id"]

deadline = time.monotonic() + 300.0
while time.monotonic() < deadline:
    cur = pipe_rpc(PIPE, {"op": "wait", "timeout_ms": 5000}, timeout_s=15.0)
    if cur.get("session_id") != sid:
        raise RuntimeError(f"会话 {sid} 已被 {cur.get('session_id')} 替换: {cur}")
    state = cur.get("state")
    if state == "completed" and cur.get("ok"):
        print(cur)
        break
    if state in ("failed", "idle") or (state == "completed" and not cur.get("ok")):
        raise RuntimeError(f"录制会话 {sid} 未成功完成: {cur}")
    time.sleep(0.1)
else:
    raise TimeoutError(f"等待会话 {sid} 超时")
```

核心 RPC 指令包括：`status`、`probe_encoders`、`start`、`wait`、`stop`、`window_ctl`、`camera_ctl`、`camera_status`、`sequence_ctl`、`trigger_timeline`、`restore_camera`、`restore_all`、`audio_start`、`audio_stop`、`audio_status`。

---

## 源码编译与离线门禁校验

需准备 Visual Studio 2022 / 2026+（MSVC x64 C++20 工具链）、**CMake `3.22+`**（有 Ninja 时优先使用，缺失时自动回退 x64 Visual Studio 生成器）、**x64 Python `3.10+`**，以及带 `libx264`、`libx265` 的 **FFmpeg 与 `ffprobe`**（用于控制与音频回归测试）：

```powershell
# 编译通用 Release 纯 C++ DLL（/MD, /W4 /WX）与离线测试集
.\build.ps1 -Config Release

# 1. 离线 PE 导入/导出表、AVX2 VEX/EVEX 隔离与 UE4SS ABI 门禁
python -X utf8 .\tests\verify_pe_and_abi.py --expect-profile ue4ss_v3_msvc143_md

# 2. 纯 C++ 游戏主线程、镜头序列与确定性音频回归测试
.\build\bin\verify_game_thread_cpp.exe
.\build\bin\verify_deterministic_audio_cpp.exe

# 3. 控制端协议与命名管道控制回归测试（依赖含 libx264/libx265 的 ffmpeg 与 ffprobe）
python -X utf8 .\tests\verify_host_layer1.py
python -X utf8 .\tests\verify_capture_control.py .\build\ci_control
```

> 如需在 `verify_pe_and_abi.py` 中附加校验本机额外 `UE4SS.dll`，可设置环境变量 `UECAP_LOCAL_UE4SS_REFS`（分号分隔的 `[标签=]<路径>:<期望等级>[:<期望槽位>]`），或传入命令行参数 `--require-ue4ss <路径>:<等级>[:<槽位>]`。

---

## 开源协议与第三方声明

- **开源协议**：本项目基于 **GNU General Public License v3.0（`GPL-3.0`）** 开源，完整条款见 [LICENSE](LICENSE)。
- **第三方头文件**：`native/third_party/nvEncodeAPI.h` 保留 NVIDIA Corporation 原始 MIT 许可声明。
- **商标说明**：本项目面向 [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) 与 [FFmpeg](https://ffmpeg.org/) 生态提供互操作支持；Unreal® 为 Epic Games, Inc. 的注册商标，UECapture 为独立开源社区项目，与 Epic Games, Inc. 无任何隶属或官方背书关系。

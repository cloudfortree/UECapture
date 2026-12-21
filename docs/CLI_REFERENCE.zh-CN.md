# UECapture 参数详解与调用参考

> 语言：[English](CLI_REFERENCE.md) | **简体中文**  
> 对应控制端：[host/uecap_agent.py](../host/uecap_agent.py) ｜ 标准示例脚本：[examples/standard_capture.py](../examples/standard_capture.py)

本文档按当前源码精确整理全部 CLI 全局参数、19 个子命令、JSON 结构字段、命名管道 RPC 专属字段、退出码、关键遥测字段与调用方高频避坑清单。编写自动化脚本或由 AI Agent 调用时，**推荐直接使用或复用 [examples/standard_capture.py](../examples/standard_capture.py)**，避免重复踩中传参、静音、窗口闪现或后台审计误杀等常见坑。

---

## 目录

1. [快速决策矩阵](#1-快速决策矩阵)
2. [标准示例脚本速用](#2-标准示例脚本速用)
3. [全局参数（必须写在子命令之前）](#3-全局参数必须写在子命令之前)
4. [19 个子命令总览与控制类参数](#4-19-个子命令总览与控制类参数)
5. [`start` / `record` 录制参数详解](#5-start--record-录制参数详解)
6. [`stop` / `wait` 收尾参数](#6-stop--wait-收尾参数)
7. [`--engine-opts-json` 字段与 5 套内置 Profile](#7---engine-opts-json-字段与-5-套内置-profile)
8. [`--camera-ctl-json` 与 `--sequence-ranges-json` 字段](#8---camera-ctl-json-与---sequence-ranges-json-字段)
9. [仅限命名管道 `start` RPC 的顶层高级字段](#9-仅限命名管道-start-rpc-的顶层高级字段)
10. [退出码与关键状态/遥测字段](#10-退出码与关键状态遥测字段)
11. [调用方高频脚本错误与对应解法](#11-调用方高频脚本错误与对应解法)

---

## 1. 快速决策矩阵

| 录制目标 | 推荐子命令 / 工作流 | `--pacing` | 音频方案 | `--window-mode` | 最低 `bridge_level` |
|---|---|---|---|---|---|
| 轻量预览 / 通用抓屏 | `record` | `every_present` | 无，或 `--capture-audio --audio-mode realtime` | 后台自启 `unocclude_bottom`；附加 `keep` | `0` |
| 常规确定性慢渲染（预计耗时 ≤ 15× 目标片长） | `record` | `game_tick`（+ `--engine-opts-json` 的 `fixed_fps`） | 无，或 `--capture-audio --audio-mode deterministic` | 同上 | `2` |
| 超长 / 极低实时 FPS 重负载慢渲染（或需外部脚本触发） | `start` + 轮询 `wait`（+ `stop`） | `game_tick`（+ `fixed_fps`） | 同上 | 同上 | `2` |
| 快渲染超实时批采（如 3×） | `record` 或 `start`+`wait` | `game_tick`（+ `super_realtime:"on"`） | **仅视频**（拒绝确定性音频） | 同上 | `2` |
| 实时游玩 / 性能基准（VFR 原始帧率） | `record` 或 `start`+`wait` | `realtime` | 无，或 `--capture-audio --audio-mode realtime`（Win11 20348+） | 同上 | `0` |
| 原生 4K / 超桌面分辨率采集（如 2K 屏录 4K） | `record`、`start`+`wait` 或 `standard_capture.py` 传 `--source-size 3840x2160` | 任意（`game_tick` / `realtime` / `every_present`） | 同对应节拍行 | 同上（可选 `--monitor`、`--engine-ack-timeout-ms`） | `0`（`game_tick` 锁步需 `2`） |

**进程静音（严格按需，不会因后台启动强制开启）**：

| 场景 | 推荐参数 |
|---|---|
| 单条命令启动 + 纯视频 `record` | 全局加 `--mute-boot`（结束自动还原） |
| 单条命令启动 + 有声 `record` | 全局加 `--mute-until-record`（启动期静音，开录前自动还原） |
| 多步会话（先启动、准备场景、再多次录制，保留音频初始化） | 推荐由 [standard_capture.py](../examples/standard_capture.py) `--workflow keepalive --mute-mode wasapi --close-on-exit`（或 Python 传入 `WasapiMuteWatcher`）持续监听并在 `WM_CLOSE` 退出后还原；纯短进程 CLI 需 `--mute-boot --keep-boot-mute` 且退化为关闭前 `mute-process --mode restore`（可能存在关闭瞬间短时漏音） |
| 多步纯视频会话且可跳过 UE 音频初始化 | 启动加 `--no-sound`（零声音泄露，不改动 Windows 音量合成器；禁止搭配 `--capture-audio`） |

---

## 2. 标准示例脚本速用

[examples/standard_capture.py](../examples/standard_capture.py) 仅依赖 Python 3.10+ 标准库，内置 5 套显式配方（`preview`、`slow-render`、`fast-render`、`realtime`、`hdr10-realtime`），默认使用 `CREATE_NO_WINDOW`、`shell=False`、JSON 文件/argv 传参（避开 PowerShell 5.1 引号剥离）、按需事件驱动 WASAPI 静音监听与 `WM_CLOSE` 退出后还原（无 COM 环境时显式降级为关闭前 CLI 还原）、退出前保持 DWM 隐藏不调 `restore`、以及兼容 Windows 11 隐形 `CoreWindow`（`fg_z = -1`）的后台隔离审计。

> [!IMPORTANT]
> **原生 4K 或高于桌面的录制分辨率**：不要依赖启动参数 `-ResX/-ResY` 或系统桌面分辨率——游戏在进菜单或切图后常将窗口或无边框 SwapChain 钳制回桌面尺寸（如 `2560×1600`）。请显式传入 `--source-size 3840x2160`（按需配 `--monitor` 与 `--engine-ack-timeout-ms`），并核验 `source.source_size_verified == true` 与 `ffprobe` 实际视频流宽高。

```powershell
# 1. 预览脱敏命令计划，不启动进程或连接目标
python -X utf8 .\examples\standard_capture.py `
  --exe "<GameRoot>\<Project>\Binaries\Win64\<Project>-Win64-Shipping.exe" `
  --launch-args "-Windowed -NoVSync" `
  --source-size 3840x2160 --monitor auto --engine-ack-timeout-ms 15000 `
  --recipe slow-render --duration 10 -o ".\captures\take01.mp4" `
  --mute-mode wasapi --audit-background --close-on-exit --dry-run

# 2. 后台启动 -> 等就绪 -> 原生 4K 慢渲染（2K 桌面同样适用） -> 审计 -> 保持隐藏 WM_CLOSE 退出 -> 退出后还原音量
python -X utf8 .\examples\standard_capture.py `
  --exe "<GameRoot>\<Project>\Binaries\Win64\<Project>-Win64-Shipping.exe" `
  --launch-args "-Windowed -NoVSync" `
  --source-size 3840x2160 --expect-width 3840 --expect-height 2160 `
  --recipe slow-render --duration 10 -o ".\captures\take01.mp4" `
  --mute-mode wasapi --audit-background --close-on-exit `
  --summary-json ".\captures\take01.summary.json"

# 3. 附加到已运行游戏 + 超长慢渲染（start-wait，支持 --engine-opts-file 与 --trigger-cmd）
python -X utf8 .\examples\standard_capture.py `
  --pid 12345 --workflow start-wait --max-wall-sec 1800 `
  --recipe slow-render --max-frames 1800 -o ".\captures\long_take.mp4" `
  --engine-opts-file ".\my_engine_opts.json" `
  --trigger-cmd "python -X utf8 .\my_trigger.py --pid {pid}"

# 4. 后台实时 VFR 录屏 + Tier 3 进程树回环音频（需显式 --audio-codec 与 --allow-unverified-audio-mux）
python -X utf8 .\examples\standard_capture.py `
  --pid 12345 --recipe realtime --duration 30 -o ".\captures\live.mp4" `
  --capture-audio --audio-mode realtime --audio-delivery mux --audio-codec aac --allow-unverified-audio-mux

# 5. 在带 Job Object 的 Agent 终端中常驻保活（避免短命令退出后宿主回收游戏进程）
python -X utf8 .\examples\standard_capture.py `
  --exe "<GameRoot>\<Project>\Binaries\Win64\<Project>-Win64-Shipping.exe" `
  --launch-args "-Windowed -ResX=3840 -ResY=2160 -NoVSync" `
  --workflow keepalive --mute-mode wasapi --close-on-exit `
  --pid-file ".\captures\game.pid" --ready-json ".\captures\game.ready.json" --stop-file ".\captures\game.stop"
# 后续各轮录屏结束后创建 .\captures\game.stop 即可保持隐藏 WM_CLOSE 退出并在退出后还原静音
```

也可直接从 Python 导入复用其中辅助函数与类：`run_agent_cli`、`WasapiMuteKeeper`、`audit_background_isolation`、`evaluate_background_snapshot`、`close_process_gracefully`、`execute_workflow`。

**示例脚本默认值与回执**

- 传 `--exe` 时，示例默认使用 `background`、`--wait-pipe 120`、`--wait-ready-sec 30` 和 `unocclude_bottom`。附加时窗口模式默认为 `keep`。第 3–6 节的宿主默认值为 `attach`、启动等待 45 秒和 `keep`。单个带短横线的启动选项写作 `--launch-args=-Windowed`。Windows Hook 按 `CommandLineToArgvW` 解析，仅替换 `{pid}` 和 `{pipe}`。
- 默认工作流为 `record`。`start-wait` 的 `--wait-chunk-sec` 默认 10 秒，`--max-wall-sec` 默认 600 秒。脚本对每次响应复核 `session_id`、`request_id` 和 `output_path`。达到墙钟上限时，若帧数、时长或空闲目标尚未满足，保留部分文件并以 `host_deadline_reached=true` 返回 `2`。未设自动目标时，正常定时停录返回 `0`。
- `--recipe` 可省略。`slow-render` 和 `fast-render` 将 `--fps`（1–240）同步到 `fixed_fps`，引擎 JSON 的显式值优先。未传 `--source-size` 时，准备命令或稳定等待结束后重新取状态并按 `--expect-width` / `--expect-height` 校验开录前 SwapChain 尺寸；在录制工作流（`record` / `start-wait`）中传入 `--source-size`（可选 `--monitor` 与 `100..60000` 区间内的 `--engine-ack-timeout-ms`）时，**不会**因开录前桌面尺寸较小（如 `2560×1600`）误报失败，而是改为在 `pre_status.capabilities.source_size` 明确为 `false` 时快速失败，并将参数透传给 `record` / `start`，录完后对 `source.source_size_verified == true`、`source_size_mismatch_count == 0`、`first/last` 源尺寸以及最终输出 / `ffprobe` 流宽高与 `--expect-width`/`--expect-height`（或按 `--downscale` 推导的预期输出尺寸）执行 fail-closed 核验。非录制工作流（`keepalive` / `launch-only`）拒绝 `--source-size` 与非 `auto` 的 `--monitor`。桥接级别为 0 时，单独使用 `game_tick` 需要外部调用 `uecap_notify_game_tick`。
- `keepalive` 每轮使用新的 `--stop-file` 路径，文件已存在时拒绝启动。先注册信号处理，再发布 `--pid-file`，通过 stderr 和可选 `--ready-json` 发布 `keepalive_ready`。最后一单完成后创建停止文件，也可发送 SIGINT/SIGTERM 或设置 `--keepalive-max-sec`（默认 0，不限时）。stdout 只输出单份最终 JSON，`--summary-json` 保存同一回执。命令展示会遮蔽 `--launch-env` 的赋值，`--dry-run` 会将 `in_process_steps` 与 `conditional_fallback_commands` 分开呈现。
- 使用 `--mute-mode wasapi` 时，Windows 默认运行器会在进程内持有单个事件驱动 `WasapiMuteWatcher` 覆盖拉起或附加（`wait_ready` / `settle`）、运行期晚建/重建会话与关闭阶段；配合 `--close-on-exit` 时先发送 `WM_CLOSE` 待退出确认后再通过持有 COM 句柄还原音量合成器（无 COM 支持时退化为关闭前 CLI 还原并标记 `mute_degraded_pre_close_fallback=true`）。须解静音录制时，脚本会在活动音频采集暂停租约下恢复持有会话（或于 CLI 降级路径停本地监听并传 `--mute-until-record`），并在正常或失败录完后、`WM_CLOSE` 前重新挂起关闭期静音（发生外部会话 `owner_mismatch` 时除外；注意解静音录制前准备与成片后处理完成重挂之间存在短时非静音窗口）。`--keep-mute-on-exit` 仅用于保留运行中的 WASAPI 静音目标，`--close-on-exit` 与保留静音、还原窗口互斥。
- `--audit-background` 要求所有可见且未最小化的目标窗口均已遮罩，并检查主窗 `cloaked` 与 `sticky_bottom`。`capture_ok` 和 `cleanup_ok` 分别报告录制验收与清理结果。清理失败时即使成片通过也返回非零。CLI 降级路径连续三次还原静音失败时保留进程以便恢复；COM 路径关闭失败后仍会执行回滚还原并标记 `mute_restore_mode="close_failed_rollback_held_com"` 与 `cleanup_ok=false`。关闭时检查进程树残余成员，`--force-kill-on-timeout` 后同样复核。

---

## 3. 全局参数（必须写在子命令之前）

所有全局参数必须放在 `status`、`record`、`start` 等子命令**之前**。

| 参数 | 类型 / 可选值 | 默认值 | 说明与约束 |
|---|---|---|---|
| `--pid` | `int` | 自动发现 | 目标游戏进程 PID；本机运行多个 UE 进程时务必显式传入。 |
| `--pipe` | `str` | 自动推导 | 显式命名管道路径（如 `\\.\pipe\ue4ss_capture_1234`）。若同时传 `--pid`，会核验二者一致。 |
| `--launch-mode` | `attach` \| `background` \| `foreground` | `attach` | `attach` 附加已有进程；`background` 无抢焦冷启动（需 `--exe`）；`foreground` 正常前台启动（需 `--exe`）。 |
| `--exe` | `str` | 无 | 待启动的游戏可执行文件。**请直接指向 `*-Win64-Shipping.exe`**，不要指向外层启动器。 |
| `--launch-args` | `str` | `""` | 作为**单个字符串**传给 UE 的启动参数（含空格的值保留双引号，如 `-basedir="C:\My Game\..."`；宿主会自动展开可解析的绝对 8.3 `-basedir`）。避免 `-UseFixedTimeStep`。 |
| `--unfocused-guard` | flag | `False` | 启动 `--exe` 时注入 `UECAP_UNFOCUSED_GUARD=1`（前台启动配合 `SW_SHOWNOACTIVATE`），阻止失焦游戏抢焦、锁鼠或强移光标；若 DLL 不支持或挂钩覆盖率为 `none` 则 fail-closed 报错。 |
| `--launch-env` | `KEY=VALUE`（可重复） | `[]` | 仅在 `background`/`foreground` + `--exe` 时生效。按顺序赋值，同名键（不区分大小写）以最后一次为准；`KEY=` 设为空串。`doctor` / `mute-process` 拒绝此参数。 |
| `--launch-unset-env` | `KEY`（可重复） | `[]` | 在应用 `--launch-env` 之前移除继承的环境变量。先删后设。 |
| `--steam-app-id` | `str` | `""` | 显式覆盖 `SteamAppId` / `SteamGameId` / `SteamOverlayGameId`（未传时尝试自动探测）。 |
| `--wait-pipe` | `float`（秒） | `45.0` | 启动 `--exe` 后等待命名管道就绪的最长时间。大型 UE5 游戏冷启动建议设为 `120`–`180`。 |
| `--no-sound` | flag | `False` | 启动 `--exe` 时追加 `-nosound`。**禁止**搭配音频采集使用。不修改 Windows 音量合成器。 |
| `--mute-boot` | flag | `False` | 启动/准备期间通过 WASAPI 静音进程树。与 `--capture-audio` 冲突（除非配合确定性音频的 `--allow-session-mute`）。 |
| `--keep-boot-mute` | flag | `False` | 须搭配 `--mute-boot`，与 `--mute-until-record` 互斥。在 RPC 返回 `ok: true` 后持久化静音快照，直至 `mute-process --mode restore`。**不支持** `doctor`、`mute-process`、`record`、`stop`、`wait`。 |
| `--mute-until-record` | flag | `False` | 启动/准备期 WASAPI 静音，并在正式开录前自动还原会话静音。 |

---

## 4. 19 个子命令总览与控制类参数

| 子命令 | 作用 | 专属参数（默认值） |
|---|---|---|
| `doctor` | 体检 GPU 显存、DXGI 预算、硬件编码器、CLI 与 `Engine.ini` | 无 |
| `status` | 查询实时 SwapChain RHI、尺寸、格式、FPS 与采集计数 | 无（注意：即使历史会话为 `failed` 导致 `ok: false`，CLI 仍输出 JSON 到 stdout 并返回 `0`） |
| `probe` | 探测可用硬件编码器（NVENC / AMF / QSV / MF / CPU） | 无（RPC 超时 `20s`） |
| `monitors` | 枚举活动显示器拓扑、虚拟桌面矩形、物理分辨率、刷新率、DPI 与 HDR 状态 | 无（RPC 超时 `5s`；DLL 不支持时 fail-closed 报错） |
| `window-ctl` | 无抢焦查询/调整窗口遮挡状态或失焦输入守护 | `--mode`：`query`(默认) \| `keep` \| `unocclude_bottom` \| `unocclude_noactivate` \| `restore`；`--force-if-foreground`；`--unfocused-guard` / `--no-unfocused-guard`（默认 `None`，运行期开关失焦守护） |
| `mute-process` | 查询、应用或还原进程树 WASAPI 静音（按 PID 命名互斥 + 原子快照追踪 `orig_muted` 与 `applied_muted`） | `--mode`：`query`(默认) \| `mute` \| `unmute` \| `restore` |
| `audio-start` | 启动独立 Tier 3 进程树回环 WAV 录制（Win11/Server 2022 `20348+`） | `-o/--output`（必填）；`--duration`（`3600.0`）；`--start-timeout`（默认 `30s`） |
| `audio-stop` | 停止独立进程树回环 WAV 录制并返回 QPC 同步统计 | 无 |
| `audio-status` | 查询独立进程树回环 WAV 状态 | 无 |
| `camera-ctl` | 持久配置镜头锁定/跟随/三脚架（`Level 2`） | `--json`（`""`）；`--mode`（`keep` \| `native_seq` \| `restore` \| `tripod` \| `wide` \| `fixed` \| `follow`）；`--wait-ms`（`3000`） |
| `sequence-ctl` | 持久配置 `LevelSequence` 播放区间（`Level 2`） | `--json`（必填，数组或对象）；`--wait-ms`（`3000`） |
| `trigger-timeline` | 手动触发已武装的 `camera_ctl` 关键帧时间轴（`Level 2`） | `--source`（`"manual"`）；`--wait-ms`（`3000`） |
| `camera-status` | 查询 `CameraSequencerController` 状态 | 无 |
| `restore-camera` | LIFO 还原持久 `camera-ctl` 覆盖（不清除 `sequence-ctl`） | `--wait-ms`（`3000`） |
| `restore-all` | LIFO 还原全部镜头/序列与 EngineGT 覆盖（失败报 `restore_all_incomplete`） | `--wait-ms`（`3000`） |
| `start` | 非阻塞启动录制；若 GT 握手后已进 `draining`，会按同会话等待终态并拦截失败 | 见[第 5 节](#5-start--record-录制参数详解) |
| `record` | 启动录制、等待终态（自动墙钟上限）、核验成片/音轨与可选联系表 | 见[第 5 节](#5-start--record-录制参数详解) |
| `stop` | 停止活动录制、排空 GPU 环并核验交付物 | 见[第 6 节](#6-stop--wait-收尾参数) |
| `wait` | 等待当前录制结束并核验交付物 | 见[第 6 节](#6-stop--wait-收尾参数) |

---

## 5. `start` / `record` 录制参数详解

### 5.1 输出、节拍与自动停录

| 参数 | 类型 / 可选值 | 默认值 | 说明 |
|---|---|---|---|
| `-o`, `--output` | `str`（必填） | 无 | 输出 `.mp4` 或 `.mkv` 路径。 |
| `--fps` | `float` | `60.0` | 目标输出视频帧率（原生钳制至 `1–240`）。**注意**：仅在 `game_tick` 下传 `--fps` **不会**锁定引擎 `FixedFrameRate`，还需在 `--engine-opts-json` 中传 `"fixed_fps"` 或 `profile`。 |
| `--pacing` | `every_present` \| `game_tick` \| `realtime` | `every_present` | `every_present`：每 Present 录一帧（轻量）；`game_tick`：每 GameTick 接纳一帧 + CFR 时间轴 + 有界 `GT↔RHI` 追赶门控；`realtime`：按微秒 VFR 真实时间轴采集。 |
| `--duration` | `float`（秒） | `0.0` | 达到 N 秒**视频时长**后自动停录（`0` = 手动停录）。与 `--max-frames`、`--stop-on-idle` 可组合，同帧优先级为帧数 > 时长 > 空闲。 |
| `--max-frames` | `int` | `0` | 达到精确帧数后自动停录（`0` = 不限）。 |
| `--skip-initial` | `int` | `0` | 跳过初始 N 帧（原生上限 `10000`）。 |
| `--trigger-on-motion` | flag | `False` | 等待画面运动 MAD 达到阈值（默认 `1.2`）后再开始编码入片。 |
| `--stop-on-idle` | `int` | `0` | 连续 N 帧静止（MAD 低于空闲阈值）后自动停录（`0` = 关闭）。 |
| `--faststart` | flag | `False` | 输出 `+faststart` MP4（默认输出抗崩溃的 fragmented MP4）。 |
| `--contact-sheet` | flag | `False` | `record` 验收后生成联系表。分步录制请在 `stop` 或 `wait` 上指定。`start` 接受此参数但不生成联系表。 |
| `--start-timeout` | `float`（秒） | `>= 60.0` | `start` RPC 等待超时（含冷启动预热预算）。 |
| `--source-size` | `str`（`WxH`） | `None`（默认省略；显式空值无效） | 要求实际 SwapChain 采集源尺寸（`64..8192` 正偶数且总面积 `≤ 8192×4320`，如 `3840x2160`、`5120x2880`）；不改系统桌面分辨率实现超桌面窗口化采集，fail-closed 核验 `source.source_size_verified` 与 `ffprobe` 实际尺寸，停录自动还原原窗口几何（除非录制中途用户手动改分辨率）。 |
| `--monitor` | `str` | `None`（默认 `auto`；显式空值无效） | 显示器路由目标：`auto` \| `current` \| `<monitor_id>` \| `\\.\DISPLAYx`（非 `auto`/`current` 时预检 `capabilities.monitor_routing`）。 |
| `--engine-ack-timeout-ms` | `int`（毫秒） | `None`（默认 `5000`；传 `--source-size` 时 `15000`） | GameThread / `source_size` 握手超时（`uecap_agent.py` 钳制至 `100–60000`，`standard_capture.py` 校验区间 `100–60000`）。 |
| `--request-id` | `str` | `""` | 可选调用方生成的 `request_id`，用于幂等启动与 ACK 前所有权对账。 |

### 5.2 编码器、画质、色度与色彩空间

| 参数 | 类型 / 可选值 | 默认值 | 说明 |
|---|---|---|---|
| `--codec` | `auto` \| `hevc` \| `h264` \| `av1` | `auto` | 目标视频编解码器。 |
| `--chroma` | `420` \| `422` \| `444` | `420` | 请求色度抽样。`AV1` 零拷贝与半平面 `NV12`/`P010` 回读仅输出 `4:2:0`；可在 `status` 核对 `requested_chroma` / `effective_chroma` / `chroma_fallback_reason`。 |
| `--quality-mode` | `turbo_ull` \| `balanced` \| `master_uhq` | `balanced` | 编码质量档位。`master_uhq` 在预算充裕时启用 Lookahead UHQ；`turbo_ull` 偏低延迟高吞吐。 |
| `--encoder` | `str` | `auto` | 选择后端或候选顺序，请核对 `active_encoder` 与成片实际编码。 |
| `--no-zero-copy` | flag | `False` | 禁用显存内 NVENC 零拷贝，强制走 GPU/CPU 回读管线。 |
| `--split-strips` | `0` \| `2` \| `3` \| `4` | `0` | 多引擎 NVENC 分帧条带数；`0` 为自动（仅双引擎及以上且高像素率时启用）。 |
| `--downscale` | `1` \| `2` | `1` | 缩放因子（`2` = 宽高各减半）。 |
| `--qp` / `--cq` | `int` | `--qp 20` / `--cq None` | 量化参数 / VBR 恒定质量目标（`0–51`，越小画质越高；`--cq` 覆盖 `--qp`）。 |
| `--preset` | `str` | `""` | 显式硬件编码器 preset（如 NVENC `p1..p7`）。 |
| `--rc` | `""` \| `constqp` \| `vbr` \| `cbr` | `""` | 码控模式；留空由质量档位与编码器决定。 |
| `--bitrate-kbps` / `--maxrate-kbps` | `int` | `0` | 目标码率 / 峰值码率（kbps，`0` = 自动）。 |
| `--multipass` | `""` \| `disabled` \| `qres` \| `fullres` | `""` | 多遍编码模式。 |
| `--bframes` | `int` | `-1` | B 帧数（`-1` = 自动；注意 NVENC Zero-Copy 固定 `frameIntervalP=1` 无 B 帧重排）。 |
| `--spatial-aq` / `--no-spatial-aq` | flag | `None` | 显式开启/关闭空间自适应量化。 |
| `--temporal-aq` | flag | `None` | 显式开启时间自适应量化。 |
| `--low-vram` | flag | `False` | 启用低显存槽位收缩。 |
| `--no-10bit` | flag | `False` | 禁用 10-bit 编码输出（强制 8-bit `NV12`）。 |
| `--preserve-hdr10` | flag | `False` | 当源被判为 HDR10 且 10-bit 编码器初始化成功时，保留 ST.2084 PQ (`BT.2020`)。 |
| `--source-color-space` | `auto` \| `sdr` \| `hdr10_pq` \| `scrgb` | `auto` | 源交换链色彩空间覆盖；`auto` 严格按 `SetColorSpace1 → 引擎 HDR 探测 → 格式默认值` 判定。 |

`auto`、`zerocopy` 和 `nvenc` 在未禁用零拷贝时允许 NVENC Zero-Copy。CLI 会在发包前校验 `--encoder` 必须属于受支持集合（`auto`、`zerocopy`、`nvenc`、`amf`、`qsv`、`mf`、`software`、`cpu`、`h264/hevc/av1_{nvenc,amf,qsv,mf}`、`libx264`、`libx265`），未识别值直接报 `unsupported_encoder`。AV1 可回退至 HEVC，硬件候选可回退至 CPU。任意 FFmpeg 编码器名不会原样透传。

### 5.3 窗口与静音控制

| 参数 | 类型 / 可选值 | 默认值 | 说明 |
|---|---|---|---|
| `--window-mode` | `keep` \| `unocclude_bottom` \| `unocclude_noactivate` | `keep` | 后台自启推荐 `unocclude_bottom`（保持可绘制且 DWM 隐藏）。普通附加且主窗在前台时，`unocclude_bottom` 会安全跳过整棵树（`host_window.skipped_foreground_main: true`）。 |
| `--restore-window` | flag | `False` | 停录后自动还原窗口。**后台连续录屏或随后要关闭进程时请勿传入**（避免闪窗）。 |
| `--restore-mute` | flag | `False` | `start`/`record` 可解析，仅 `stop`/`wait` 实际消费此开关。单命令 `record` 自身的启动静音另行清理。 |

### 5.4 音频采集参数

| 参数 | 类型 / 可选值 | 默认值 | 说明 |
|---|---|---|---|
| `--capture-audio` | flag | `False` | 开启音频采集总开关。 |
| `--audio-wav` | `str` | `""` | 显式指定主 `.wav` 路径（默认 `<output>.master.wav` 或 `<output>.proc_audio.wav`）。 |
| `--audio-mode` | `auto` \| `deterministic` \| `realtime` \| `calibration` | `auto` | `auto` 在 CFR 下选择确定性音频，在 realtime 节奏下选择回环。`realtime` 和 `calibration` 走回环。显式确定性音频要求 CFR。 |
| `--audio-max-tier` | `""` \| `tier1` \| `tier2` \| `tier3` | `""` | 显式确定性模式默认上限 Tier 1，`auto` + CFR 默认上限 Tier 2，回环要求 Tier 3。 |
| `--audio-delivery` | `wav` \| `mux` \| `both` | `wav` | `wav` 仅保留独立 `.wav` + `.audio.json`；`mux` 混流后删临时 `.wav`；`both` 二者均保留。 |
| `--audio-codec` | `str` | `""` | `--audio-delivery` 为 `mux`/`both` 时**必填**（如 `aac`、`flac`、`alac`、`pcm_s24le`、`pcm_f32le`）。 |
| `--audio-mix-policy` | `native_tracks` \| `explicit_mix` | `native_tracks` | 多流策略：`native_tracks` 无损分轨；`explicit_mix` 经抗混叠 FIR 混成单轨。 |
| `--audio-mix-rate` / `--audio-mix-channels` | `int` | `0` | `explicit_mix` 目标采样率 / 声道数（`--audio-mix-channels` 支持 `0`、`1`、`2`、`4`、`6`、`8`）。 |
| `--no-suppress-speakers` | flag | `False` | 确定性采集期间保留本机物理扬声器监听（默认静默扬声器但仍捕获上游样本）。 |
| `--allow-video-only-on-audio-unavailable` | flag | `False` | 确定性音频路径无活跃渲染流时允许 `video_only` 回退，三种交付模式均核验 sidecar 并返回 `audio_muxed=false`。 |
| `--allow-session-mute` | flag | `False` | 允许 `--mute-boot` / 会话静音与上游确定性采集同用（仍会审计 `silent_due_to_session_mute`）。 |
| `--allow-unverified-audio-mux` | flag | `False` | 混流 `Tier 2` / `Tier 3` 音频时**必填**。 |

确定性音频使用 `virtual_wasapi` 或已注册的 `c_abi_provider`。回环使用 `process_loopback`，拒绝 `--allow-session-mute`。多条有效分轨混入单音轨容器时须指定 `--audio-mix-policy explicit_mix`。`wav` 和 `both` 模式在 `explicit_mix_generated=true` 时同时验证各分轨及派生混音主文件。

### 5.5 `Level 2` 引擎与导演 JSON 参数

| 参数 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `--engine-opts-json` | JSON 对象字符串 | `""` | 会话级可逆 GameThread 设置，详见[第 7 节](#7---engine-opts-json-字段与-5-套内置-profile)。 |
| `--clear-camera-fade` | `false` \| `true` \| `force_clear` \| `assert_not_fading` | `""`（省略） | **默认省略**。部分 Shipping 构建缺少 `PlayerCameraManager` 淡入淡出反射元数据，传 `true`/`assert_not_fading` 会拒录；仅在确有黑屏淡出时传 `force_clear`。 |
| `--camera-ctl-json` | JSON 对象字符串 | `""` | 会话级镜头控制（结束自动还原），详见[第 8 节](#8---camera-ctl-json-与---sequence-ranges-json-字段)。 |
| `--sequence-ranges-json` | JSON 数组或对象字符串 | `""` | 会话级 `LevelSequence` 区间裁剪（结束自动还原）。 |

---

## 6. `stop` / `wait` 收尾参数

| 参数 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `--timeout` | `float`（秒） | `stop`: `30.0`；`wait`: `300.0` | `stop` 的原生排空预算；`wait` 的最大轮询等待时长（单次 RPC 以 `2s` 步进）。 |
| `--restore-mute` | flag | `False` | 会话结束后还原目标 PID 已保存的 WASAPI 静音快照。 |
| `--contact-sheet` | flag | `False` | 结束后生成联系表。 |

仅 `stop` 支持可选的 `--expected-session-id`（整数）与 `--expected-request-id`（字符串）。建议同时传入 `start` 返回的两个值。原生会在停录前核对归属，目标被替换时保留新会话并返回 `1`。短时 `wait` 可能在录制仍活动时返回 `2`，判定方式见第 10 节。若终态状态中包含 `source.requested`，`stop` 与 `wait` 会自动执行 `source.source_size_verified == true`、`source_size_mismatch_count == 0`、`first/last_source_width/height` 以及 `ffprobe` 实际流宽高核验（兼容 `--downscale 2` 时的 `output_width`/`output_height`）；普通未传 `--source-size` 的会话在 `output_width`/`output_height` 与 `ffprobe` 流宽高均存在时也会拦截尺寸漂移。

---

## 7. `--engine-opts-json` 字段与 5 套内置 Profile

仅在 `bridge_level == 2` 时生效；停录时按 LIFO 逆序还原（不调用 `SaveSettings()`）。

| 字段 | 类型 | 说明 |
|---|---|---|
| `profile` | `str` | 见下表 5 套内置预设。**注意**：所有预设默认 `disable_frame_gen: true` 且会修改 `r.ScreenPercentage`；做性能/画质对照请省略 `profile`。 |
| `fixed_fps` | `number` | 锁定 `GEngine->bUseFixedFrameRate` / `FixedFrameRate`。 |
| `res_cmd` | `str` | 控制台切分辨率命令，如 `"r.SetRes 1920x1080w"`（`w` 窗口、`wf` 无边框、`f` 全屏）。优先于 `set_res_4k`。 |
| `set_res_4k` | `bool` | 仅对 `master_4k_native`：设为 `false` 可禁止其自动发 `r.SetRes 3840x2160w`。 |
| `vsync` | `number` | 控制 `r.VSync`（`0` 关 / `1` 开）。 |
| `max_fps` | `number` | 控制 `t.MaxFPS`（`0` 不限）。若游戏锁定 `t.MaxFPS` 请省略。 |
| `unfocused_fps_limit` | `number` | 仅控制 `t.UnfocusedFrameRateLimit`（后台推荐 `0`）。如需同时禁失焦空闲，请在 `optional_cvars` 中加 `"t.IdleWhenNotForeground": 0`。 |
| `screen_percentage` | `number` | 控制 `r.ScreenPercentage`。 |
| `disable_frame_gen` | `bool` | `true` 时关闭 DLSS-G / FSR3 FI / XeFG；套用 `profile` 但想保留原插帧设置时显式设 `false`。 |
| `strict_cvars` | `bool` | `false` 时放宽 `cvars` 中允许项的钳制校验（预设必需项、专用字段与插帧/线程延迟仍严格校验）。 |
| `cvars` | `object`（`{name: number}`） | 必须应用的数值型 CVar 映射（停录还原）。 |
| `optional_cvars` | `object`（`{name: number}`） | 可选数值型 CVar 映射（容忍缺失/只读/钳制，停录还原）。 |
| `hide_hud` | `bool` | `true` 需存在可读标准 `AHUD`，否则拒录（不影响绕过 `AHUD` 的自定义 Slate/UMG）。 |
| `clear_camera_fade` | `bool` \| `str` | `false` / `none` / `true` / `assert_not_fading` / `force_clear`。 |
| `disable_camera_cuts` | `bool` | 显式禁止切镜（`tripod` 模式已默认包含）。 |
| `one_frame_thread_lag` | `number` | 仅确定性音频分支使用，默认 0，并默认设置 `r.GTSyncType=1`。显式 CVar 条目优先。纯视频请在 `cvars` 中指定 `r.OneFrameThreadLag`。 |
| `super_realtime` | `str` | `"auto"` 可启用预设倍率。单独设置 `"on"` 不指定倍率，且与确定性音频冲突。`"off"` 不会取消显式传入的大于 1 的倍率。 |
| `super_realtime_mult` | `number` | 快渲染目标倍率（上限 `6.0`；场景存在 `MovieSceneSlomoTrack` 时自动回落 `1.0`；`> 1.0` 拒绝确定性音频）。 |
| `allow_unverified_delta` | `bool` | 允许跳过跨帧 `WorldDeltaSeconds` 严格回读核验（仅在特殊构建确实不可读时使用）。 |

**5 套内置 Profile（源码 `native/engine_gt_controller.cpp:925–963`）**：

| Profile | `r.ScreenPercentage` | `super_realtime:"auto"` 默认倍率 | 其他主要行为 |
|---|---|---|---|
| `agent_fast` | `67` | `3.0×` | `r.SkeletalMeshLODBias=0` |
| `balanced_hq` | `67` | `2.0×` | `MaterialQualityLevel=3`、`Lumen.Reflections.DownsampleFactor=2`（可选）、显存紧张时封顶 `r.Streaming.PoolSize`（`0.40` 预算） |
| `master_4k_native` | `100` | `2.0×` | 默认 `r.SetRes 3840x2160w`（可设 `set_res_4k:false` 取消）、Lumen 可选项、显存紧张时封顶 `PoolSize`（`0.40`） |
| `flagship_max` | `100` | `4.0×` | 始终按 `0.55` 预算设置 `r.Streaming.PoolSize`、Lumen 可选项 |
| `low_vram_safe` | `58` | `2.0×` | 按 `0.25` 预算收紧 `r.Streaming.PoolSize`、`Lumen.Reflections.DownsampleFactor=2` |

表中倍率仅在 `super_realtime="auto"` 且请求倍率不大于 1 时启用。确定性音频或检测到慢动作轨时，自动倍率限制为 1。五套预设均默认锁帧（未覆盖时为 60）、关闭插帧，并将 `r.VSync`、`t.MaxFPS`、`t.UnfocusedFrameRateLimit` 设为 0。显式 `fixed_fps` 优先于嵌套别名 `fps`。使用预设且未指定 `fixed_fps` 时，若提供顶层 `fps` 则自动提升。直接 RPC 仅在对应字段省略时对 `agent_fast` 默认使用 `downscale_factor=2`，对 `low_vram_safe` 默认使用 `low_vram=true`。CLI 即使使用默认值 1 和 false 也会发送这两个字段。

---

## 8. `--camera-ctl-json` 与 `--sequence-ranges-json` 字段

### `camera_ctl`（JSON 对象）

- `mode` 支持 `keep`（默认）、`native_seq`（别名 `native`）、`restore`、`tripod`、`wide`、`fixed` 和 `follow`。镜头与平滑参数有 `fov`、`aspect_ratio`、`constrain_aspect_ratio`、`smooth_hz`。
- 使用 `location`、`rotation`、`offset`、`look_at_offset` 和 `relative_to_target`。直接传 `dx`、`dy`、`dz` 可调整偏移。顶层姿态的 `pitch`、`yaw`、`roll` 写在 `rotation` 内。关键帧也支持直接传这三个角度。
- 目标绑定支持 `target_actor` 或 `target_actor_name`、`target_class`、`socket` 或 `bone`。`target_yaw_mode` 可选 `follow_actor`（默认）、`lock_initial`、`lock_on`。
- `keyframes` 以 `t`、`t_sec` 或 `time_s` 指定秒数，支持 `ease`、位姿、偏移和视角。`trigger` 可选 `immediate`（默认）、`on_capture_start`、`on_new_level_sequence_play`、`manual`。`sequence_filter` 限制新序列播放时的相机触发范围。
- `async`、`wait_ms` 用于独立 RPC 调度，显式 `wait_ms` 优先，CLI 默认发送 3000。异步派发可使用 `--wait-ms 0`。录制内嵌的相机 JSON 不控制 RPC 等待。

### `sequence_playback_ranges`

支持数组、单条规则对象，或含 `ranges` / `rules` 数组的对象。每条规则按 `sequence`、`actor_name`、`asset_name`、`filter` 顺序选第一个字符串做不区分大小写的子串匹配，空过滤器或 `*` 匹配全部。必须提供 `start_frame` 和正数 `duration_frames` 或不包含在片段内的 `end_frame`。两者都提供时优先使用 `duration_frames`。`play` 和 `on_new_play` 默认均为 false。启用 `on_new_play` 后规则也作用于后续匹配的播放。示例脚本拒绝将相机触发过滤字段误填到区间规则，以免意外裁剪所有序列。

```json
[{"filter":"Opening","start_frame":30,"end_frame":120,"on_new_play":true}]
```
---

## 9. 仅限命名管道 `start` RPC 的顶层高级字段

通过 `pipe_rpc` 直接发送单条 UTF-8 请求时总上限为 64 KiB。内嵌 `engine_capture_options`、`camera_ctl`、`sequence_playback_ranges` 各自的原始 JSON 值上限为 16384 字节。

| 字段 | 类型 / 范围 | 说明 |
|---|---|---|
| `request_id` / `client_request_id` | `str`（≤ 4096 B） | 会话所有权标识；拒绝含 `\u0000` 或畸形转义的 JSON 字符串（`request_id` 现亦支持 CLI `--request-id`）。 |
| `source_width` / `source_height` | `int` | `source_size`（`"WxH"`）的数值拆写形式；与 `source_size` 冲突时拒绝。 |
| `ffmpeg_path` | `str` | 显式覆盖游戏进程内 `ffmpeg.exe` 路径。 |
| `output_width` / `output_height` | `int` | 同时指定编码画布宽高，0 表示自动，不改变 SwapChain。解析钳制至 0–16384，启动时单边超过 8192 或总面积超过 `8192 × 4320` 像素均拒绝。 |
| `motion_threshold` | `float`（`0.05–255.0`） | `trigger_on_motion` 的运动 MAD 阈值（默认 `1.2`）。 |
| `strict_no_drop` / `allow_frame_drop` / `fail_on_drop` | `bool` | `game_tick` 丢帧门控；默认严格拒损（任何丢帧报 `frames_dropped`）。 |
| `allow_present_fallback` | `bool` | `game_tick` 下 Tick 停滞时允许显式降级按 Present 接纳（会计入 `tick_delta_mismatches`）。 |
| `crash_safe_mp4` | `bool` | 控制 fragmented MP4（`faststart` 为 `false` 时默认开启）。 |
| `hdr_white_nits` | `float`（`80–1000`） | HDR→SDR 色调映射纸白亮度（默认 `200`）。 |
| `probe_engine_hdr` | `bool` | 是否启用引擎 HDR CVar 探测。 |
| `allow_late_queue_heuristic` / `require_proven_queue` / `disable_dxgi_witness` | `bool` | D3D12 双队列见证严格度控制。 |
| `audio_max_step_lookahead` / `audio_step_progress_timeout_ms` | `int` | 确定性音频步进前瞻与超时阈值。 |
| `engine_ack_timeout_ms` / `game_tick_timeout_ms` | `int` | GameThread 握手 ACK 超时 / Tick 停滞超时（毫秒；`engine_ack_timeout_ms` 现亦可通过 `--engine-ack-timeout-ms` 传入）。 |

---

## 10. 退出码与关键状态/遥测字段

### CLI 退出码（`host/uecap_agent.py`）
- **`0`**：命令成功（且 `record` / `stop` / `wait` 的成片、音轨与 `.audio.json` 校验通过）。
- **`1`**：参数依赖/互斥错误、命名管道/RPC 错误、`start` 阶段 GT 握手拒绝或超时，或 `ok: false`（注意 `status`/`probe` 为保持历史兼容仍返回 `0`）。
- **`2`** 可能是 argparse 语法错误（usage 文本）、交付失败（带 `verification_error` 的终态 JSON），也可能是 `wait` 轮询区间到期。仅在 `session_id`、`request_id`、`output_path` 全部吻合且响应为有效的 `starting`、`recording` 或 `draining` 活动态时继续轮询。终态校验失败立即结束。示例脚本清理失败也返回非零。

### 关键遥测字段（`status` / 终态 JSON）
- **活性与能力声明**：`service_ok`（插件服务在线）、`capture_ready`（SwapChain 与队列证明就绪、空闲可开录）、`bridge_level`（`0/1/2`）、`state`（`idle`/`starting`/`recording`/`draining`/`completed`/`failed`）、`capabilities`（`source_size`、`monitor_routing`、`background_input_guard`、`two_stage_startup`）。
- **源尺寸与多屏窗口会话（`source` 对象）**：`requested`、`actual`、`client`、`phase`、`route`（`already_matched`/`secondary_monitor`/`oversized_windowed`/`unchanged`）、`monitor`、`requested_monitor`、`monitor_verified`、`monitor_matched`、`dpi`、`used_popup_fallback`、`source_size_verified`、`first_source_width`/`height`、`last_source_width`/`height`、`source_size_mismatch_count`、`unexpected_scaling_count`、`first_mismatch_frame`、`restore_pending`。
- **后台/失焦输入守护（`background_input` 对象）**：`active`、`active_effective`、`unfocused_guard`、`unfocused_guard_requested`、`unfocused_guard_effective`、`unfocused_guard_persistent`、`unfocused_guard_session`、`scope`、`installed`、`coverage`（`none`/`partial`）、`blocked_focus_steals`、`blocked_clip_requests`、`blocked_cursor_moves`、`blocked_capture_requests`。
- **画幅、编码与显存预算**：`swapchain_width` / `swapchain_height`（游戏实际后缓冲）、`output_width` / `output_height`（成片尺寸）、`active_encoder`、`zero_copy_active`、`active_ring_slots`（后端实际工作槽数）、`requested_chroma` / `effective_chroma` / `chroma_fallback_reason`，以及 `gpu_capabilities`（`vram_mib`、`vram_budget_mib`、`vram_usage_mib`、`vram_tier`、`uma`、`uma_known`）。
- **帧率与性能**：`encoded_frames`、`dropped_frames`、`ring_skips`、`tick_delta_mismatches`（仅计已提交帧，含降级后 `tick_delta=0`）、`first_tick_mismatch`、`present_hook_cost_avg_us` / `present_hook_cost_max_us` / `present_hook_cost_samples`、`orig_present_total_us` / `orig_present_max_us` / `orig_present_samples`、`perf_diag`（`startup_ms`、`first_frame_gap_ms`、`first_10_max_gap_ms`、`steady_capture_fps`、`present_cpu_p50_us`/`p95`/`p99`、`ctrl_lock_wait_*`、`ring_wait_*`、`mux_queue_high_watermark`、`drain_ms`、`verify_ms`、`delivery_ms`）、`split_encode_mode` / `split_reconfig_attempts` / `split_reconfig_successes` / `split_reconfig_last_status`。*（注：`luma_mean`、`motion_mad`、`present_hook_cost_us` 为最近单帧瞬时值。）*
- 原生交付与还原字段包括 `deliverable_ready`、`video_finalized`、`audio_finalized`、`host_restored`、`engine_restore_pending`、`stop_reason`、`last_error`。`host_deadline_reached` 与 `verification_error` 由宿主或示例脚本视情况补充。
- **音频（`audio` 对象）**：`ok`、`backend`（`virtual_wasapi`/`c_abi_provider`/`process_loopback`/`video_only`）、`tier`、`silent_due_to_session_mute`、`output_path`、`sidecar_path`、`last_error`（若中止且 `.audio.json` 写入失败，会保留首错并追加 `; sidecar_write_failed: ...`）。

---

## 11. 调用方高频脚本错误与对应解法

| 常见错误写法 | 实际后果 | 正确做法 |
|---|---|---|
| 在 Windows PowerShell 5.1 中写 `--engine-opts-json '{"fixed_fps":60}'` | 5.1 剥掉双引号导致 JSON 解析失败 | 改用 PowerShell 7+（`pwsh`），或通过 `examples/standard_capture.py --engine-opts-file` / Python `argv` 列表传参 |
| 把 `--pid` / `--launch-mode` / `--exe` 写在 `record` 后面 | `argparse` 报未知参数或忽略 | 所有全局参数**必须**写在子命令之前 |
| 启动外层 launcher `.exe` 而非 `*-Win64-Shipping.exe` | 丢弃 `SW_HIDE`、丢弃 `--launch-env` 或早于插件弹窗抢焦 | 直接指向 `*-Win64-Shipping.exe` |
| 为绕过空格把 `-basedir` 改成 8.3 短路径 | 可能导致游戏本地化字体/资源路径失配 | 传完整带双引号路径（宿主亦会自动展开可解析绝对 8.3 `-basedir`） |
| 子进程不加 `CREATE_NO_WINDOW` 或用 `shell=True` | 桌面反复闪出黑色控制台窗口 | 始终传 `creationflags=subprocess.CREATE_NO_WINDOW` 且 `shell=False` |
| 关闭后台进程（`WM_CLOSE`）前调用 `window-ctl --mode restore` | 游戏主窗与调试控制台在桌面/任务栏短暂闪现 | **直接保持 DWM 隐藏发 `WM_CLOSE`**；仅交还运行中窗口给用户时才 `restore` |
| 后台多步启动只传 `--mute-boot`、退出前先 `restore` 再 `WM_CLOSE`，或直接退出不还原 | `status` 退出即解静音；先还原再关闭在退出瞬间漏音；不还原导致音量合成器残留静音 | 优先用 `standard_capture.py --workflow keepalive --mute-mode wasapi --close-on-exit`（或传入长期 `WasapiMuteWatcher`）在 `WM_CLOSE` 退出后还原；无长期监听的短进程 CLI 仅能关闭前 `restore`（纯视频可用 `--no-sound`） |
| 外层脚本因 `EnumWindows` 查不到前景（`fg_z == -1`）直接判定后台审计失败 | Windows 11 常驻隐形壳窗（如 `SearchHost` `CoreWindow`, `cloaked=2`）引发误杀 | 复用 `examples/standard_capture.py` 的 `audit_background_isolation()`，综合校验 `cloaked`、`fg_is_target` 与桌面网格命中 |
| 用 `record` 录极低实时 FPS 的超长慢渲染 | 触达 `max(30, target*15)` 秒墙钟上限，截断并返回退出码 `2`（`host_deadline_reached`） | 改用 `start` + 轮询 `wait`（或 `standard_capture.py --workflow start-wait`） |
| 传 `--pacing game_tick --fps 60` 却漏传 `fixed_fps` | 只按 Tick 接纳，不锁定引擎 `FixedFrameRate` | 同时在 `--engine-opts-json` 传 `"fixed_fps": 60` |
| 照抄旧预览命令同时漏传 `--pacing game_tick` 与 `fixed_fps` | 默认走 `every_present`，GPU 低于目标帧率时成片出现 2×–6× 倍速快放 | 显式传 `--pacing game_tick` + `fixed_fps`（或用 `standard_capture.py --recipe slow-render`） |
| 在带 `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` 的终端中用短命令 `status` 拉起游戏 | 短命令一 `exit 0`，游戏进程立即被 Windows Job Object 回收，后续报 `No live UECapture pipe found` | 在后台任务中使用 `standard_capture.py --workflow keepalive --pid-file ... --stop-file ... --close-on-exit` 保活，或单命令完成 |
| 未检查同名游戏是否已在运行就直接启动或修改共享配置 | 与其他会话的运行中实例冲突 | 启动前先查进程；`standard_capture.py` 默认拒绝重复启动同名 `.exe`（可用 `--allow-duplicate-exe` 显式覆盖） |
| 启动返回非零后继续串行调用 `mute-process`/`window-ctl`/`status` | 每次死管道 RPC 阻塞约 15 秒并把空输出喂给解析器 | 失败后立即止损（Fail-Fast），先查 `stderr` JSON 与加载器日志 |
| 启动带 `.bind` 壳层的 Steam 启动器 `.exe` | 触发 Steam 自定义参数确认弹窗，破坏后台启动 | 直接启动 `*-Win64-Shipping.exe` 并按需传 `--steam-app-id <AppId>` |
| 后台专用环境下 `UE4SS-settings.ini` 保持 `ConsoleEnabled=1` / `GuiConsoleEnabled=1` / `GuiConsoleVisible=1` | 插件挂载前控制台/ImGui 窗口可能短暂闪现 | 后台专用配置将三项设为 `0` |
| 在零售版控制台拒写插帧 CVar 时传 `disable_frame_gen: true` 或套用 `profile` | 触发 `cvar_mismatch` 拒录 | 游戏内已关闭插帧或 CVar 被锁时设 `"disable_frame_gen": false` 或省略 `profile` |
| 自定义后处理脚本给新版 `ffmpeg` 传 `-vsync 0` | 报错 `Unrecognized option 'vsync'` | 改用 `-fps_mode passthrough` |
| 传 `--pacing realtime --audio-mode deterministic` | 预检直接拒绝（VFR 与 CFR 样本预算冲突） | `realtime` 搭配 `--audio-mode realtime` 或 `auto`（混流需加 `--allow-unverified-audio-mux`） |
| 在较小显示器（如 `2560×1600`）上仅依赖启动参数 `-ResX=3840 -ResY=2160` 或桌面分辨率录 4K | 进菜单或切图后窗口/SwapChain 被钳制回桌面尺寸，成片悄悄降为 2K | 在 `record` / `start` 或 `examples/standard_capture.py` 显式传 `--source-size 3840x2160`（按需配 `--monitor` / `--engine-ack-timeout-ms`），并核验 `source.source_size_verified == true` 与 `ffprobe` 实际尺寸 |
| 录屏期间远程桌面在 2K/4K 间自动缩放，或套用 `profile` 做性能对照 | 触发 SwapChain 重建或 `swapchain_res_pending`；`profile` 暗改 `r.ScreenPercentage` 与插帧 | 锁定桌面分辨率并核对 `swapchain_width/height`；性能对照省略 `profile` |
| 在 Shipping 构建默认传 `--clear-camera-fade true` | 缺少反射字段直接拒录 | 默认省略，仅确有黑屏淡出时传 `force_clear` |

# InstantReplay

[![Platform](https://img.shields.io/badge/Platform-Windows%2010%20%2F%2011%20x64-0078D6?logo=windows)](https://github.com)
[![Standard](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus)](https://isocpp.org/)
[![Dependencies](https://img.shields.io/badge/Dependencies-Zero%20External%20Deps-22C55E)](#)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

> **超轻量级原生 Windows 游戏即时重放工具（C++20 / Win32 / DXGI / WGC / Media Foundation / WASAPI）**
> **Ultra-lightweight native Windows instant replay recorder with zero external runtime dependencies.**

[中文说明](#-核心特性) · [English Guide](#-key-features) · [Architecture](#-architecture--系统架构) · [Build & Test](#-build--test--编译与测试) · [Configuration](#-configuration-instantreplayini--配置参考)

---

## 🏗 Architecture / 系统架构

```mermaid
flowchart LR
    CAP["DXGI Desktop Duplication<br/>/ WGC Auto-Fallback"] -->|"Dynamic Res & HDR<br/>(1440p↔1080p, FP16/10-bit)"| VP["D3D11 VideoProcessor<br/>GPU Color Space & Scale (NV12)"]
    VP -->|"Same-GPU Zero-Copy"| VENC["MF Hardware Encoder<br/>QSV / NVENC / AMF<br/>(H.264 / HEVC / AV1)"]
    VENC --> VRING["GOP-Aligned Video<br/>Packet Ring Buffer"]

    SYS["WASAPI Loopback<br/>(Auto-Reconnect)"] -->|"48kHz Stereo + Sync"| SYSAAC["MF AAC Encoder"] --> SRING["System Audio<br/>Ring Buffer"]
    MIC["WASAPI Mic Capture<br/>(Auto-Reconnect)"] -->|"80Hz HPF + RMS Gate<br/>+ Smooth Mute DSP"| MICAAC["MF AAC Encoder"] --> MRING["Mic Audio<br/>Ring Buffer"]

    VRING -->|"Full (Alt+F10) / Short (Alt+F11)"| MUX["Zero-Reencode MP4 Muxer<br/>(On-Demand Track 1 Mix + Track 2/3)"]
    SRING --> MUX
    MRING --> MUX
    MUX --> OUT["&lt;OutputDir&gt;\&lt;GameName&gt;\*.mp4<br/>+ Click-Through Toast Pill"]
```

---

## ✨ 核心特性

- **零拷贝 GPU 极低占用 & 动态分辨率/HDR 自适应**
  - 默认使用 **DXGI Desktop Duplication**（跨显卡冲突时自动无缝回退 **Windows.Graphics.Capture (WGC)**）→ **D3D11 VideoProcessor** 硬件缩放与色域转换 → **Intel QSV / NVIDIA NVENC / AMD AMF** 硬件编码，同 GPU 零拷贝直通。
  - **动态分辨率与 HDR 自适应**：全屏游戏切换分辨率（如 1440p ↔ 1080p）或开启/关闭 HDR（`R16G16B16A16_FLOAT` / `R10G10B10A2_UNORM`）时自动重建输入视图与 `ID3D11VideoContext1` 色彩空间（含 GPU 着色器色调映射兜底），**绝不卡死黑屏**。
  - 双显卡笔记本默认自动绑定核显零拷贝编码，几乎不抢占游戏独显性能；内存仅保存已压缩码流，后台零硬盘写入，保存重放仅需十几至几十毫秒。
- **双时长一键快存（零额外内存开销）**
  - 支持主重放保存（默认 `Alt+F10`，如 30 秒）与短片快存（默认 `Alt+F11`，如 15 秒），直接从同一个 GOP 对齐环形缓冲区截取最后 N 秒，内存占用不翻倍。
- **3 音轨录制 + WASAPI 断线自愈 + 麦克风轻量 DSP**
  - **耳机热插拔 / 切换默认设备自动重连**：检测到 `AUDCLNT_E_DEVICE_INVALIDATED` / 音频服务重启 / 默认设备切换时自动释放并重连，重连期间平滑填充静音帧，音画始终 100% 同步。
  - **内置麦克风轻量 DSP**（零外部依赖，实时生效）：可配置 2 阶巴特沃斯 **80 Hz 高通滤波**（滤除风扇轰鸣/桌面震动）+ 带滞回平滑起落 **RMS 降噪门**（默认 `-42 dB`，`0` 为关闭，抑制机械键盘与散热风扇底噪），同时作用于混音轨（Track 1）与独立麦轨（Track 3）；支持自定义**麦克风静音热键**（无爆音淡入淡出）。
  - **3 种音轨模式**：`混音+独立双轨 (3轨，默认)` / `仅混合单音轨 (1轨)` / `仅独立双音轨 (2轨)`。
- **专为竞技游戏设计的无干扰体验**
  - **自动按前台游戏分文件夹**：保存时自动识别前台游戏进程/窗口标题（兼容 BattlEye / EAC 反作弊标题兜底，如 `RainbowSix*.exe` → `Rainbow Six Siege`，`r5apex*.exe` → `Apex Legends`，`Overwatch.exe` → `Overwatch`），自动归档到 `<OutputDir>\<GameName>\`（自动防重复嵌套）。
  - **无钩子悬浮保存提示条（Toast Pill）**：纯 Win32 分层穿透窗口（`WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_LAYERED`），不注入游戏、不抢焦点，显示 `Saved 15s · Rainbow Six Siege` 2.5 秒后平滑淡出。
  - **托盘常驻 & 开机自启动**：右键托盘菜单一键开关 `开机自启动 (Start with Windows)`（安全读写 `HKCU\...\Run\InstantReplay` 并以 `--minimized` 静默启动）。

---

## ✨ Key Features

- **Zero-Copy GPU Pipeline with Dynamic Resolution & HDR Handling**: DXGI Desktop Duplication (with automatic WGC fallback on hybrid/Optimus GPU mismatches) → D3D11 VideoProcessor scaling & color conversion → MF hardware encoder (QSV / NVENC / AMF). Dynamically rebuilds input textures, VideoProcessor views, and `ID3D11VideoContext1` color spaces (with GPU shader tone-map fallback) across exclusive fullscreen resolution switches (1440p ↔ 1080p) and SDR ↔ HDR transitions without freezing.
- **Dual-Duration Quick-Save (Zero Extra RAM)**: Trigger full replay (`Alt+F10`, default 30s) or short highlight (`Alt+F11`, default 15s) directly from the same GOP-aligned compressed ring buffer.
- **3-Track WASAPI Audio + Auto-Reconnect + Lightweight Mic DSP**:
  - Automatic recovery from `AUDCLNT_E_DEVICE_INVALIDATED`, headset hot-plug, audio service restarts, and default-device switches while filling exact QPC-timed silence to keep A/V locked in sync.
  - Built-in **2nd-order Butterworth HPF** (`mic_hpf_hz = 80`) + **smooth attack/hold/release RMS noise gate** (`mic_noise_gate_db = -42`, `0` to disable) + click-free **mic mute toggle hotkey** (`mic_mute_hotkey`).
  - Default 3-track MP4: Track 1 = soft-limited System+Mic mix (instant dual-audio playback in any player), Track 2 = clean System audio, Track 3 = clean Mic audio.
- **Pro Gaming Quality-of-Life**:
  - **Auto Per-Game Subfolders** (`auto_game_subfolder = true`): Routes clips into `<OutputDir>\<GameName>\` using process + anti-cheat-safe window title resolution, preventing duplicate folder nesting.
  - **Borderless/Fullscreen-Safe Save Toast Pill** (`show_toast = true`): Click-through layered Win32 pill (`Saved 15s · Rainbow Six Siege`) for 2.5s with zero DLL injection and zero focus stealing.
  - **Tray Menu "Start with Windows"**: Clean opt-in toggle in the system tray menu (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run\InstantReplay`).

---

## 🛠 Build & Test / 编译与测试

**Requirements / 环境要求**: Windows 10 (2004+) / Windows 11 x64, Visual Studio 2022 (Desktop development with C++), CMake 3.20+.

```powershell
# Configure (x64)
cmake -S . -B build -G "Visual Studio 17 2022" -A x64

# Build Release
cmake --build build --config Release --parallel

# Run full automated test suite (unit tests + live capture/mux E2E)
.\build\Release\test_replay.exe

# Run deterministic unit tests only (CI / headless friendly)
.\build\Release\test_replay.exe --unit-only
```

Generated binaries / 生成产物:
- Main app / 主程序: `build\Release\InstantReplay.exe` (reads/writes `InstantReplay.ini` beside the executable)
- Test runner / 测试程序: `build\Release\test_replay.exe`

---

## ⚙ Configuration (`InstantReplay.ini`) / 配置参考

`InstantReplay.ini` is stored next to `InstantReplay.exe` and can be edited either through the GUI or directly in a text editor:

| Section | Key | Default | Description / 说明 |
| :--- | :--- | :--- | :--- |
| `[Time]` | `ReplayDurationSec` | `30` | Primary full replay duration in seconds (`5..600`) / 主重放缓冲时长（秒） |
| `[Time]` | `short_replay_seconds` | `15` | Secondary quick-save clip length in seconds (`3..600`) / 快速短片保存时长（秒） |
| `[Time]` | `FPS` | `60` | Target capture FPS (`15..120`) / 目标帧率 |
| `[Time]` | `KeyframeIntervalSec` | `2` | GOP / IDR keyframe interval in seconds (`1..10`) / 关键帧间隔（秒） |
| `[Time]` | `AutoSaveIntervalSec` | `0` | Periodic auto-save interval in seconds (`0` = off) / 定时自动保存（0 为关闭） |
| `[Video]` | `BitrateMbps` | `15` | Video bitrate in Mbps (`2..100`) / 视频码率 |
| `[Video]` | `Codec` | `0` | `0` = H.264, `1` = HEVC (H.265), `2` = AV1 |
| `[Video]` | `Resolution` | `0` | `0` = Native, `1` = 1080p, `2` = 720p |
| `[Video]` | `EncoderPref` | `0` | `0` = Auto Same-GPU Zero-Copy, `1` = Any HW, `2` = CPU Software |
| `[Audio]` | `TrackMode` | `0` | `0` = Mix + Dual (3 tracks), `1` = Mix Only (1 track), `2` = Dual Only (2 tracks) |
| `[Audio]` | `BitrateKbps` | `192` | AAC bitrate per track (`128` / `160` / `192`) / 单轨 AAC 码率 |
| `[Audio]` | `mic_hpf_hz` | `80` | Mic Butterworth high-pass cutoff Hz (`0` = disabled, `20..300`) / 麦克风高通滤波 |
| `[Audio]` | `mic_noise_gate_db` | `-42` | Mic RMS noise gate threshold dB (`0` = disabled, `-80..-1`) / 麦克风降噪门限 |
| `[Hotkey]` | `SaveMods` / `SaveVk` | `Alt + F10` | Primary full replay save hotkey / 完整重放保存热键 |
| `[Hotkey]` | `short_save_hotkey` | `Alt+F11` | Short-clip quick-save hotkey (e.g. `Alt+F11`, `Ctrl+Shift+S`) / 短片快存热键 |
| `[Hotkey]` | `ToggleMods` / `ToggleVk` | `Alt + F9` | Start / Stop replay buffer hotkey / 启停缓冲热键 |
| `[Hotkey]` | `mic_mute_hotkey` | *(unset)* | Optional mic mute toggle hotkey (e.g. `Alt+M`) / 麦克风静音切换热键 |
| `[Output]` | `Directory` | `%USERPROFILE%\Videos\InstantReplay` | Base output directory / 保存根目录 |
| `[Output]` | `FilenamePrefix` | `Replay` | Clip filename prefix (`Prefix_YYYY-MM-DD_HH-MM-SS.mp4`) / 文件名前缀 |
| `[Output]` | `auto_game_subfolder` | `true` | Auto-route clips into `<Directory>\<GameName>\` / 自动按游戏建子文件夹 |
| `[Output]` | `show_toast` | `true` | Show click-through save toast pill (2.5s) / 无干扰悬浮保存提示条 |
| `[Output]` | `PlaySoundOnSave` | `1` | Play subtle synthesized chime on save / 保存提示音 |
| `[General]` | `AutoStartCapture` | `0` | Auto-start replay buffer on app launch / 打开软件自动开始缓冲 |
| `[General]` | `MinimizeToTray` | `1` | Minimize to system tray on window close / 关闭窗口最小化到托盘 |

---

## 📄 License

Distributed under the **MIT License**. See [LICENSE](LICENSE) for details.

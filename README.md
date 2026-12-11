# InstantReplay — 轻量级 Windows 即时重放工具

基于纯原生 C++20 + Win32 + DXGI Desktop Duplication + Direct3D 11 Video Processor + Windows Media Foundation 硬件编码 + WASAPI 双音轨打造的轻量级即时重放软件，无第三方运行库依赖。

## 核心特性

- **极低资源占用 & 流畅捕获**
  - DXGI Desktop Duplication 桌面捕获 → Direct3D 11 Video Processor GPU 硬件色域转换（BGRA → NV12）与缩放 → 硬件 Media Foundation 编码器（Intel QSV / NVIDIA NVENC / AMD AMF）**同 GPU 零拷贝直通**。
  - 在双显卡笔记本（如 Intel 核显 + NVIDIA 独显）上，默认自动匹配显示器所在核显进行零拷贝编码，游戏运行时几乎不占用独立显卡资源。
  - 高精度可等待定时器（`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`）配合 MMCSS 线程优先级，画面稳定流畅。
  - 内存仅缓存**已压缩**的视频与 AAC 音频数据包（环形缓冲区），不持续写硬盘；触发保存时后台零重编码直接封装 MP4，通常耗时仅十几至几十毫秒。
- **可调参数**
  - **时间设置**：重放捕获时长（5–600 秒）、捕获帧率（30 / 60 / 90 / 120 FPS）、关键帧间隔（1–5 秒）、可选定时自动保存间隔（秒，0 为关闭）、文件精确时间戳命名。
  - **码率与分辨率**：视频码率（2–100 Mbps）、AAC 单轨音频码率（128 / 160 / 192 kbps）、原生分辨率 / 1080p / 720p GPU 硬件缩放。
  - **编码方式**：H.264 (AVC)、H.265 (HEVC)、AV1；支持自动同 GPU 零拷贝、硬件加速优先、指定编码器及 CPU 软件编码降级。
- **双音轨录制 & 混音同播**
  - **系统声音**：WASAPI Loopback，支持自由选择播放设备、开关及 0–200% 实时音量调节，静音时段自动补齐静音帧确保音画完全同步。
  - **麦克风**：WASAPI Capture，支持自由选择麦克风设备、开关及 0–200% 实时音量调节。
  - **3 种音轨模式自由切换**：
    - **混音 + 独立双轨（3 音轨，默认）**：音轨 1 为系统+麦克风实时对齐混音（带防爆音软限幅，任何播放器双击直接同时听见两路声音），音轨 2 为纯系统声音，音轨 3 为纯麦克风声音（剪辑软件可独立调节/降噪）。混音仅在保存瞬间按需完成，后台缓冲零额外占用。
    - **仅混合单音轨（1 音轨）**：直接合并输出，最省空间。
    - **仅独立双音轨（2 音轨）**：音轨 1 系统声音 + 音轨 2 麦克风。
- **全局快捷键 & 系统托盘常驻**
  - 默认 `Alt + F10` 立即保存重放，`Alt + F9` 启动/停止重放缓冲（均可在界面自定义）。
  - 支持关闭窗口最小化到系统托盘、保存成功气泡提示与提示音、开机/打开软件自动开始缓冲。

## 编译运行

需要 Visual Studio 2022（C++ 桌面开发组件）与 CMake：

```powershell
cmake -S d:\ANTIGRAVITY\InstantReplay -B d:\ANTIGRAVITY\InstantReplay\build -G "Visual Studio 17 2022" -A x64
cmake --build d:\ANTIGRAVITY\InstantReplay\build --config Release --parallel
```

生成文件：
- 主程序：`build\Release\InstantReplay.exe`（配置文件 `InstantReplay.ini` 自动保存在程序同目录）
- 端到端测试：`build\Release\test_replay.exe`

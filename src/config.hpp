#pragma once

#include "common.hpp"

namespace ir {

enum class VideoCodec : int {
    H264 = 0,
    HEVC = 1,
    AV1 = 2,
};

enum class EncoderPreference : int {
    AutoHardware = 0, // Prefer GPU hardware encoder matching capture adapter (zero-copy)
    AnyHardware = 1,  // Allow any GPU hardware encoder (e.g. NVENC / QSV / AMF)
    Software = 2,     // Force CPU software MFT encoder
};

enum class OutputResolution : int {
    Native = 0, // 100% display resolution
    P1080 = 1,  // 1920x1080
    P720 = 2,   // 1280x720
};

enum class AudioTrackMode : int {
    MixPlusDual = 0, // Track 1: System+Mic Mix (default playback), Track 2: System, Track 3: Mic
    MixOnly = 1,     // Track 1: System+Mic Mix only
    DualOnly = 2,    // Track 1: System, Track 2: Mic (separate only)
};

struct AppConfig {
    // Time & Replay settings
    int replayDurationSec = 30;      // Primary replay buffer duration in seconds (5..600)
    int shortReplayDurationSec = 15; // Secondary quick-save duration in seconds (3..600)
    int fps = 60;                    // Target capture frame rate (15..120)
    int keyframeIntervalSec = 2;     // GOP / keyframe interval in seconds (1..10)
    int autoSaveIntervalSec = 0;     // Scheduled auto-save interval in seconds (0 = disabled)

    // Bitrate & Codec settings
    int videoBitrateMbps = 15;       // Video bitrate in Mbps (2..100)
    int audioBitrateKbps = 192;      // AAC audio bitrate per track in kbps (96..320)
    VideoCodec codec = VideoCodec::H264;
    EncoderPreference encoderPref = EncoderPreference::AutoHardware;
    OutputResolution resolution = OutputResolution::Native;
    std::wstring preferredEncoderName; // Optional exact friendly name override

    // Capture source
    int monitorIndex = 0;

    // Dual audio tracks
    AudioTrackMode audioTrackMode = AudioTrackMode::MixPlusDual;
    bool enableSystemAudio = true;
    std::wstring systemAudioDeviceId; // Empty = default playback device (WASAPI loopback)
    int systemAudioVolumePct = 100;   // 0..200%

    bool enableMicAudio = true;
    std::wstring micAudioDeviceId;    // Empty = default microphone device
    int micAudioVolumePct = 100;      // 0..200%
    int micHpfHz = 80;                // High-pass filter cutoff Hz (0 = disabled, 20..300)
    int micNoiseGateDb = -42;         // RMS noise gate threshold dB (0 = disabled, -80..-1)

    // Global hotkeys (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN, VK_*)
    UINT saveHotkeyMods = MOD_ALT;
    UINT saveHotkeyVk = VK_F10;

    UINT shortSaveHotkeyMods = MOD_ALT;
    UINT shortSaveHotkeyVk = VK_F11;

    UINT toggleHotkeyMods = MOD_ALT;
    UINT toggleHotkeyVk = VK_F9;

    UINT micMuteHotkeyMods = 0;
    UINT micMuteHotkeyVk = 0;         // Unset by default

    // Output & behavior
    std::wstring outputDir;           // Default: <Videos>\InstantReplay
    std::wstring filenamePrefix = L"Replay";
    bool autoGameSubfolder = true;    // Route clips into <OutputDir>\<GameName>\ automatically
    bool showToast = true;            // Borderless/fullscreen-safe click-through save toast pill
    bool playSoundOnSave = true;
    bool autoStartCapture = false;
    bool minimizeToTray = true;
};

std::wstring GetDefaultOutputDir();
std::wstring GetConfigPath();
AppConfig LoadConfigFromPath(const std::wstring& path);
bool SaveConfigToPath(const AppConfig& cfg, const std::wstring& path);
AppConfig LoadConfig();
bool SaveConfig(const AppConfig& cfg);
std::wstring FormatHotkey(UINT mods, UINT vk);
std::wstring FormatHotkeyIni(UINT mods, UINT vk);
bool ParseHotkey(const std::wstring& text, UINT& outMods, UINT& outVk);

// Per-game subfolder detection & path sanitization
std::wstring SanitizePathSegment(const std::wstring& raw);
std::wstring ResolveGameNameFromProcessAndTitle(const std::wstring& exeName, const std::wstring& windowTitle);
std::wstring DetectForegroundGameName();
std::wstring ResolveOutputDirectory(const std::wstring& baseDir, const std::wstring& gameName, bool autoGameSubfolder);
std::wstring FormatOutputFilePath(const AppConfig& cfg, std::wstring* outGameName = nullptr);

// Windows startup registry toggle (HKCU\Software\Microsoft\Windows\CurrentVersion\Run\InstantReplay)
bool IsStartWithWindowsEnabled();
bool SetStartWithWindowsEnabled(bool enable);

const wchar_t* CodecToString(VideoCodec codec);

} // namespace ir

#include "config.hpp"

#include <shlobj.h>
#include <shlwapi.h>

#include <algorithm>
#include <filesystem>

namespace ir {

std::wstring GetDefaultOutputDir() {
    PWSTR videosPath = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videosPath)) && videosPath) {
        result = std::wstring(videosPath) + L"\\InstantReplay";
        CoTaskMemFree(videosPath);
    } else {
        result = GetExeDir() + L"\\Replays";
    }
    return result;
}

std::wstring GetConfigPath() {
    return GetExeDir() + L"\\InstantReplay.ini";
}

static int ReadIniInt(const wchar_t* sec, const wchar_t* key, int def, const std::wstring& path) {
    return GetPrivateProfileIntW(sec, key, def, path.c_str());
}

static std::wstring ReadIniStr(const wchar_t* sec, const wchar_t* key, const wchar_t* def, const std::wstring& path) {
    wchar_t buf[1024]{};
    GetPrivateProfileStringW(sec, key, def, buf, 1024, path.c_str());
    return buf;
}

static void WriteIniInt(const wchar_t* sec, const wchar_t* key, int val, const std::wstring& path) {
    wchar_t buf[32];
    swprintf_s(buf, L"%d", val);
    WritePrivateProfileStringW(sec, key, buf, path.c_str());
}

static void WriteIniStr(const wchar_t* sec, const wchar_t* key, const std::wstring& val, const std::wstring& path) {
    WritePrivateProfileStringW(sec, key, val.c_str(), path.c_str());
}

AppConfig LoadConfig() {
    AppConfig cfg;
    cfg.outputDir = GetDefaultOutputDir();
    const std::wstring path = GetConfigPath();
    if (!PathFileExistsW(path.c_str())) {
        return cfg;
    }

    cfg.replayDurationSec = std::clamp(ReadIniInt(L"Time", L"ReplayDurationSec", 30, path), 5, 600);
    cfg.fps = std::clamp(ReadIniInt(L"Time", L"FPS", 60, path), 15, 120);
    cfg.keyframeIntervalSec = std::clamp(ReadIniInt(L"Time", L"KeyframeIntervalSec", 2, path), 1, 10);
    cfg.autoSaveIntervalSec = std::clamp(ReadIniInt(L"Time", L"AutoSaveIntervalSec", 0, path), 0, 3600);

    cfg.videoBitrateMbps = std::clamp(ReadIniInt(L"Video", L"BitrateMbps", 15, path), 2, 100);
    cfg.audioBitrateKbps = std::clamp(ReadIniInt(L"Audio", L"BitrateKbps", 192, path), 96, 320);
    cfg.codec = static_cast<VideoCodec>(std::clamp(ReadIniInt(L"Video", L"Codec", 0, path), 0, 2));
    cfg.encoderPref = static_cast<EncoderPreference>(std::clamp(ReadIniInt(L"Video", L"EncoderPref", 0, path), 0, 2));
    cfg.resolution = static_cast<OutputResolution>(std::clamp(ReadIniInt(L"Video", L"Resolution", 0, path), 0, 2));
    cfg.preferredEncoderName = ReadIniStr(L"Video", L"PreferredEncoder", L"", path);
    cfg.monitorIndex = std::max(0, ReadIniInt(L"Video", L"MonitorIndex", 0, path));

    cfg.audioTrackMode = static_cast<AudioTrackMode>(std::clamp(ReadIniInt(L"Audio", L"TrackMode", 0, path), 0, 2));
    cfg.enableSystemAudio = ReadIniInt(L"Audio", L"EnableSystem", 1, path) != 0;
    cfg.systemAudioDeviceId = ReadIniStr(L"Audio", L"SystemDeviceId", L"", path);
    cfg.systemAudioVolumePct = std::clamp(ReadIniInt(L"Audio", L"SystemVolumePct", 100, path), 0, 200);

    cfg.enableMicAudio = ReadIniInt(L"Audio", L"EnableMic", 1, path) != 0;
    cfg.micAudioDeviceId = ReadIniStr(L"Audio", L"MicDeviceId", L"", path);
    cfg.micAudioVolumePct = std::clamp(ReadIniInt(L"Audio", L"MicVolumePct", 100, path), 0, 200);

    cfg.saveHotkeyMods = static_cast<UINT>(ReadIniInt(L"Hotkey", L"SaveMods", MOD_ALT, path));
    cfg.saveHotkeyVk = static_cast<UINT>(ReadIniInt(L"Hotkey", L"SaveVk", VK_F10, path));
    cfg.toggleHotkeyMods = static_cast<UINT>(ReadIniInt(L"Hotkey", L"ToggleMods", MOD_ALT, path));
    cfg.toggleHotkeyVk = static_cast<UINT>(ReadIniInt(L"Hotkey", L"ToggleVk", VK_F9, path));

    std::wstring dir = ReadIniStr(L"Output", L"Directory", cfg.outputDir.c_str(), path);
    if (!dir.empty()) cfg.outputDir = dir;
    std::wstring prefix = ReadIniStr(L"Output", L"FilenamePrefix", L"Replay", path);
    if (!prefix.empty()) cfg.filenamePrefix = prefix;
    cfg.playSoundOnSave = ReadIniInt(L"Output", L"PlaySoundOnSave", 1, path) != 0;
    cfg.autoStartCapture = ReadIniInt(L"General", L"AutoStartCapture", 0, path) != 0;
    cfg.minimizeToTray = ReadIniInt(L"General", L"MinimizeToTray", 1, path) != 0;

    return cfg;
}

bool SaveConfig(const AppConfig& cfg) {
    const std::wstring path = GetConfigPath();
    WriteIniInt(L"Time", L"ReplayDurationSec", cfg.replayDurationSec, path);
    WriteIniInt(L"Time", L"FPS", cfg.fps, path);
    WriteIniInt(L"Time", L"KeyframeIntervalSec", cfg.keyframeIntervalSec, path);
    WriteIniInt(L"Time", L"AutoSaveIntervalSec", cfg.autoSaveIntervalSec, path);

    WriteIniInt(L"Video", L"BitrateMbps", cfg.videoBitrateMbps, path);
    WriteIniInt(L"Audio", L"BitrateKbps", cfg.audioBitrateKbps, path);
    WriteIniInt(L"Video", L"Codec", static_cast<int>(cfg.codec), path);
    WriteIniInt(L"Video", L"EncoderPref", static_cast<int>(cfg.encoderPref), path);
    WriteIniInt(L"Video", L"Resolution", static_cast<int>(cfg.resolution), path);
    WriteIniStr(L"Video", L"PreferredEncoder", cfg.preferredEncoderName, path);
    WriteIniInt(L"Video", L"MonitorIndex", cfg.monitorIndex, path);

    WriteIniInt(L"Audio", L"TrackMode", static_cast<int>(cfg.audioTrackMode), path);
    WriteIniInt(L"Audio", L"EnableSystem", cfg.enableSystemAudio ? 1 : 0, path);
    WriteIniStr(L"Audio", L"SystemDeviceId", cfg.systemAudioDeviceId, path);
    WriteIniInt(L"Audio", L"SystemVolumePct", cfg.systemAudioVolumePct, path);

    WriteIniInt(L"Audio", L"EnableMic", cfg.enableMicAudio ? 1 : 0, path);
    WriteIniStr(L"Audio", L"MicDeviceId", cfg.micAudioDeviceId, path);
    WriteIniInt(L"Audio", L"MicVolumePct", cfg.micAudioVolumePct, path);

    WriteIniInt(L"Hotkey", L"SaveMods", static_cast<int>(cfg.saveHotkeyMods), path);
    WriteIniInt(L"Hotkey", L"SaveVk", static_cast<int>(cfg.saveHotkeyVk), path);
    WriteIniInt(L"Hotkey", L"ToggleMods", static_cast<int>(cfg.toggleHotkeyMods), path);
    WriteIniInt(L"Hotkey", L"ToggleVk", static_cast<int>(cfg.toggleHotkeyVk), path);

    WriteIniStr(L"Output", L"Directory", cfg.outputDir, path);
    WriteIniStr(L"Output", L"FilenamePrefix", cfg.filenamePrefix, path);
    WriteIniInt(L"Output", L"PlaySoundOnSave", cfg.playSoundOnSave ? 1 : 0, path);
    WriteIniInt(L"General", L"AutoStartCapture", cfg.autoStartCapture ? 1 : 0, path);
    WriteIniInt(L"General", L"MinimizeToTray", cfg.minimizeToTray ? 1 : 0, path);
    return true;
}

std::wstring FormatHotkey(UINT mods, UINT vk) {
    if (vk == 0) return L"未设置";
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl + ";
    if (mods & MOD_ALT) s += L"Alt + ";
    if (mods & MOD_SHIFT) s += L"Shift + ";
    if (mods & MOD_WIN) s += L"Win + ";

    if (vk >= VK_F1 && vk <= VK_F24) {
        wchar_t buf[16];
        swprintf_s(buf, L"F%u", vk - VK_F1 + 1);
        s += buf;
        return s;
    }

    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    switch (vk) {
        case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN:
        case VK_PRIOR: case VK_NEXT: case VK_END: case VK_HOME:
        case VK_INSERT: case VK_DELETE: case VK_DIVIDE: case VK_NUMLOCK:
            scan |= 0x100;
            break;
        default:
            break;
    }
    wchar_t keyName[64]{};
    if (GetKeyNameTextW(static_cast<LONG>(scan << 16), keyName, 64) > 0) {
        s += keyName;
    } else {
        wchar_t buf[32];
        swprintf_s(buf, L"VK_%02X", vk);
        s += buf;
    }
    return s;
}

std::wstring FormatOutputFilePath(const AppConfig& cfg) {
    std::error_code ec;
    std::filesystem::create_directories(cfg.outputDir, ec);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t fname[256];
    const std::wstring prefix = cfg.filenamePrefix.empty() ? L"Replay" : cfg.filenamePrefix;
    swprintf_s(fname, L"%ls_%04d-%02d-%02d_%02d-%02d-%02d.mp4",
               prefix.c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring full = cfg.outputDir;
    if (!full.empty() && full.back() != L'\\' && full.back() != L'/') {
        full += L'\\';
    }
    full += fname;
    return full;
}

const wchar_t* CodecToString(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::H264: return L"H.264 (AVC)";
        case VideoCodec::HEVC: return L"H.265 (HEVC)";
        case VideoCodec::AV1:  return L"AV1";
    }
    return L"H.264 (AVC)";
}

} // namespace ir

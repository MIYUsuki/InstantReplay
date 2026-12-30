#include "config.hpp"

#include <shlobj.h>
#include <shlwapi.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>

namespace ir {

namespace {

constexpr wchar_t kRunRegSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunRegValueName[] = L"InstantReplay";

std::wstring ToLowerCopy(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

std::wstring TrimWhitespace(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) --end;
    return s.substr(start, end - start);
}

bool StartsWithInsensitive(const std::wstring& text, const std::wstring& prefix) {
    if (prefix.size() > text.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(text[i]) != std::towlower(prefix[i])) return false;
    }
    return true;
}

bool ContainsInsensitive(const std::wstring& text, const std::wstring& needle) {
    if (needle.empty()) return true;
    const std::wstring t = ToLowerCopy(text);
    const std::wstring n = ToLowerCopy(needle);
    return t.find(n) != std::wstring::npos;
}

bool EqualsInsensitive(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

bool HasIniKey(const wchar_t* sec, const wchar_t* key, const std::wstring& path) {
    static constexpr wchar_t kSentinel[] = L"\x01__MISSING__\x01";
    wchar_t buf[64]{};
    GetPrivateProfileStringW(sec, key, kSentinel, buf, 64, path.c_str());
    return wcscmp(buf, kSentinel) != 0;
}

int ReadIniInt(const wchar_t* sec, const wchar_t* key, int def, const std::wstring& path) {
    return static_cast<int>(GetPrivateProfileIntW(sec, key, def, path.c_str()));
}

std::wstring ReadIniStr(const wchar_t* sec, const wchar_t* key, const wchar_t* def, const std::wstring& path) {
    wchar_t buf[1024]{};
    GetPrivateProfileStringW(sec, key, def, buf, 1024, path.c_str());
    return buf;
}

bool ReadIniBool(const wchar_t* sec, const wchar_t* key, bool def, const std::wstring& path) {
    if (!HasIniKey(sec, key, path)) return def;
    const std::wstring val = ToLowerCopy(TrimWhitespace(ReadIniStr(sec, key, def ? L"true" : L"false", path)));
    if (val == L"1" || val == L"true" || val == L"yes" || val == L"on") return true;
    if (val == L"0" || val == L"false" || val == L"no" || val == L"off") return false;
    return def;
}

void WriteIniInt(const wchar_t* sec, const wchar_t* key, int val, const std::wstring& path) {
    wchar_t buf[32];
    swprintf_s(buf, L"%d", val);
    WritePrivateProfileStringW(sec, key, buf, path.c_str());
}

void WriteIniBool(const wchar_t* sec, const wchar_t* key, bool val, const std::wstring& path) {
    WritePrivateProfileStringW(sec, key, val ? L"true" : L"false", path.c_str());
}

void WriteIniStr(const wchar_t* sec, const wchar_t* key, const std::wstring& val, const std::wstring& path) {
    WritePrivateProfileStringW(sec, key, val.c_str(), path.c_str());
}

std::wstring StripExeExtension(const std::wstring& exeName) {
    size_t slash = exeName.find_last_of(L"\\/");
    std::wstring base = (slash != std::wstring::npos) ? exeName.substr(slash + 1) : exeName;
    if (base.size() > 4 && EqualsInsensitive(base.substr(base.size() - 4), L".exe")) {
        base.resize(base.size() - 4);
    }
    return base;
}

bool IsReservedDeviceName(const std::wstring& name) {
    const std::wstring lower = ToLowerCopy(name);
    if (lower == L"con" || lower == L"prn" || lower == L"aux" || lower == L"nul") return true;
    if (lower.size() == 4 &&
        (StartsWithInsensitive(lower, L"com") || StartsWithInsensitive(lower, L"lpt")) &&
        lower[3] >= L'1' && lower[3] <= L'9') {
        return true;
    }
    return false;
}

bool IsSystemOrShellProcess(const std::wstring& stemLower) {
    static const wchar_t* kIgnored[] = {
        L"instantreplay",
        L"explorer",
        L"shellexperiencehost",
        L"searchhost",
        L"searchapp",
        L"startmenuexperiencehost",
        L"lockapp",
        L"dwm",
        L"taskmgr",
        L"textinputhost",
        L"systemsettings",
    };
    for (const wchar_t* s : kIgnored) {
        if (stemLower == s) return true;
    }
    return false;
}

} // namespace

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

AppConfig LoadConfigFromPath(const std::wstring& path) {
    AppConfig cfg;
    cfg.outputDir = GetDefaultOutputDir();
    if (!PathFileExistsW(path.c_str())) {
        return cfg;
    }

    cfg.replayDurationSec = std::clamp(ReadIniInt(L"Time", L"ReplayDurationSec", 30, path), 5, 600);
    if (HasIniKey(L"Time", L"short_replay_seconds", path)) {
        cfg.shortReplayDurationSec = std::clamp(ReadIniInt(L"Time", L"short_replay_seconds", 15, path), 3, 600);
    } else {
        cfg.shortReplayDurationSec = std::clamp(ReadIniInt(L"Time", L"ShortReplayDurationSec", 15, path), 3, 600);
    }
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
    cfg.enableSystemAudio = ReadIniBool(L"Audio", L"EnableSystem", true, path);
    cfg.systemAudioDeviceId = ReadIniStr(L"Audio", L"SystemDeviceId", L"", path);
    cfg.systemAudioVolumePct = std::clamp(ReadIniInt(L"Audio", L"SystemVolumePct", 100, path), 0, 200);

    cfg.enableMicAudio = ReadIniBool(L"Audio", L"EnableMic", true, path);
    cfg.micAudioDeviceId = ReadIniStr(L"Audio", L"MicDeviceId", L"", path);
    cfg.micAudioVolumePct = std::clamp(ReadIniInt(L"Audio", L"MicVolumePct", 100, path), 0, 200);
    if (HasIniKey(L"Audio", L"mic_hpf_hz", path)) {
        cfg.micHpfHz = std::clamp(ReadIniInt(L"Audio", L"mic_hpf_hz", 80, path), 0, 300);
    } else {
        cfg.micHpfHz = std::clamp(ReadIniInt(L"Audio", L"MicHpfHz", 80, path), 0, 300);
    }
    if (HasIniKey(L"Audio", L"mic_noise_gate_db", path)) {
        cfg.micNoiseGateDb = std::clamp(ReadIniInt(L"Audio", L"mic_noise_gate_db", -42, path), -80, 0);
    } else {
        cfg.micNoiseGateDb = std::clamp(ReadIniInt(L"Audio", L"MicNoiseGateDb", -42, path), -80, 0);
    }

    cfg.saveHotkeyMods = static_cast<UINT>(ReadIniInt(L"Hotkey", L"SaveMods", MOD_ALT, path));
    cfg.saveHotkeyVk = static_cast<UINT>(ReadIniInt(L"Hotkey", L"SaveVk", VK_F10, path));
    if (HasIniKey(L"Hotkey", L"short_save_hotkey", path)) {
        UINT mods = 0, vk = 0;
        if (ParseHotkey(ReadIniStr(L"Hotkey", L"short_save_hotkey", L"Alt+F11", path), mods, vk)) {
            cfg.shortSaveHotkeyMods = mods;
            cfg.shortSaveHotkeyVk = vk;
        }
    } else if (HasIniKey(L"Hotkey", L"ShortSaveVk", path)) {
        cfg.shortSaveHotkeyMods = static_cast<UINT>(ReadIniInt(L"Hotkey", L"ShortSaveMods", MOD_ALT, path));
        cfg.shortSaveHotkeyVk = static_cast<UINT>(ReadIniInt(L"Hotkey", L"ShortSaveVk", VK_F11, path));
    }
    cfg.toggleHotkeyMods = static_cast<UINT>(ReadIniInt(L"Hotkey", L"ToggleMods", MOD_ALT, path));
    cfg.toggleHotkeyVk = static_cast<UINT>(ReadIniInt(L"Hotkey", L"ToggleVk", VK_F9, path));
    if (HasIniKey(L"Hotkey", L"mic_mute_hotkey", path)) {
        UINT mods = 0, vk = 0;
        if (ParseHotkey(ReadIniStr(L"Hotkey", L"mic_mute_hotkey", L"", path), mods, vk)) {
            cfg.micMuteHotkeyMods = mods;
            cfg.micMuteHotkeyVk = vk;
        }
    } else if (HasIniKey(L"Hotkey", L"MicMuteVk", path)) {
        cfg.micMuteHotkeyMods = static_cast<UINT>(ReadIniInt(L"Hotkey", L"MicMuteMods", 0, path));
        cfg.micMuteHotkeyVk = static_cast<UINT>(ReadIniInt(L"Hotkey", L"MicMuteVk", 0, path));
    }

    std::wstring dir = ReadIniStr(L"Output", L"Directory", cfg.outputDir.c_str(), path);
    if (!dir.empty()) cfg.outputDir = dir;
    std::wstring prefix = ReadIniStr(L"Output", L"FilenamePrefix", L"Replay", path);
    if (!prefix.empty()) cfg.filenamePrefix = prefix;
    if (HasIniKey(L"Output", L"auto_game_subfolder", path)) {
        cfg.autoGameSubfolder = ReadIniBool(L"Output", L"auto_game_subfolder", true, path);
    } else {
        cfg.autoGameSubfolder = ReadIniBool(L"Output", L"AutoGameSubfolder", true, path);
    }
    if (HasIniKey(L"Output", L"show_toast", path)) {
        cfg.showToast = ReadIniBool(L"Output", L"show_toast", true, path);
    } else {
        cfg.showToast = ReadIniBool(L"Output", L"ShowToast", true, path);
    }
    cfg.playSoundOnSave = ReadIniBool(L"Output", L"PlaySoundOnSave", true, path);
    cfg.autoStartCapture = ReadIniBool(L"General", L"AutoStartCapture", false, path);
    cfg.minimizeToTray = ReadIniBool(L"General", L"MinimizeToTray", true, path);

    return cfg;
}

bool SaveConfigToPath(const AppConfig& cfg, const std::wstring& path) {
    WriteIniInt(L"Time", L"ReplayDurationSec", cfg.replayDurationSec, path);
    WriteIniInt(L"Time", L"short_replay_seconds", cfg.shortReplayDurationSec, path);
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
    WriteIniInt(L"Audio", L"mic_hpf_hz", cfg.micHpfHz, path);
    WriteIniInt(L"Audio", L"mic_noise_gate_db", cfg.micNoiseGateDb, path);

    WriteIniInt(L"Hotkey", L"SaveMods", static_cast<int>(cfg.saveHotkeyMods), path);
    WriteIniInt(L"Hotkey", L"SaveVk", static_cast<int>(cfg.saveHotkeyVk), path);
    WriteIniStr(L"Hotkey", L"short_save_hotkey", FormatHotkeyIni(cfg.shortSaveHotkeyMods, cfg.shortSaveHotkeyVk), path);
    WriteIniInt(L"Hotkey", L"ToggleMods", static_cast<int>(cfg.toggleHotkeyMods), path);
    WriteIniInt(L"Hotkey", L"ToggleVk", static_cast<int>(cfg.toggleHotkeyVk), path);
    WriteIniStr(L"Hotkey", L"mic_mute_hotkey", FormatHotkeyIni(cfg.micMuteHotkeyMods, cfg.micMuteHotkeyVk), path);

    WriteIniStr(L"Output", L"Directory", cfg.outputDir, path);
    WriteIniStr(L"Output", L"FilenamePrefix", cfg.filenamePrefix, path);
    WriteIniBool(L"Output", L"auto_game_subfolder", cfg.autoGameSubfolder, path);
    WriteIniBool(L"Output", L"show_toast", cfg.showToast, path);
    WriteIniInt(L"Output", L"PlaySoundOnSave", cfg.playSoundOnSave ? 1 : 0, path);
    WriteIniInt(L"General", L"AutoStartCapture", cfg.autoStartCapture ? 1 : 0, path);
    WriteIniInt(L"General", L"MinimizeToTray", cfg.minimizeToTray ? 1 : 0, path);
    return true;
}

AppConfig LoadConfig() {
    return LoadConfigFromPath(GetConfigPath());
}

bool SaveConfig(const AppConfig& cfg) {
    return SaveConfigToPath(cfg, GetConfigPath());
}

static std::wstring FormatVkName(UINT vk) {
    if (vk >= VK_F1 && vk <= VK_F24) {
        wchar_t buf[16];
        swprintf_s(buf, L"F%u", vk - VK_F1 + 1);
        return buf;
    }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }
    switch (vk) {
        case VK_SPACE:    return L"Space";
        case VK_TAB:      return L"Tab";
        case VK_INSERT:   return L"Insert";
        case VK_DELETE:   return L"Delete";
        case VK_HOME:     return L"Home";
        case VK_END:      return L"End";
        case VK_PRIOR:    return L"PageUp";
        case VK_NEXT:     return L"PageDown";
        case VK_PAUSE:    return L"Pause";
        case VK_SCROLL:   return L"ScrollLock";
        case VK_SNAPSHOT: return L"PrintScreen";
        default: break;
    }

    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    switch (vk) {
        case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN:
        case VK_DIVIDE: case VK_NUMLOCK:
            scan |= 0x100;
            break;
        default:
            break;
    }
    wchar_t keyName[64]{};
    if (GetKeyNameTextW(static_cast<LONG>(scan << 16), keyName, 64) > 0) {
        return keyName;
    }
    wchar_t buf[32];
    swprintf_s(buf, L"VK_%02X", vk);
    return buf;
}

std::wstring FormatHotkey(UINT mods, UINT vk) {
    if (vk == 0) return L"未设置";
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl + ";
    if (mods & MOD_ALT) s += L"Alt + ";
    if (mods & MOD_SHIFT) s += L"Shift + ";
    if (mods & MOD_WIN) s += L"Win + ";
    s += FormatVkName(vk);
    return s;
}

std::wstring FormatHotkeyIni(UINT mods, UINT vk) {
    if (vk == 0) return L"";
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl+";
    if (mods & MOD_ALT) s += L"Alt+";
    if (mods & MOD_SHIFT) s += L"Shift+";
    if (mods & MOD_WIN) s += L"Win+";
    s += FormatVkName(vk);
    return s;
}

bool ParseHotkey(const std::wstring& text, UINT& outMods, UINT& outVk) {
    outMods = 0;
    outVk = 0;
    const std::wstring trimmed = TrimWhitespace(text);
    if (trimmed.empty() || EqualsInsensitive(trimmed, L"none") || EqualsInsensitive(trimmed, L"unset")) {
        return true;
    }

    size_t pos = 0;
    while (pos <= trimmed.size()) {
        size_t plus = trimmed.find(L'+', pos);
        std::wstring tok = TrimWhitespace(
            (plus == std::wstring::npos) ? trimmed.substr(pos) : trimmed.substr(pos, plus - pos));
        if (!tok.empty()) {
            const std::wstring low = ToLowerCopy(tok);
            if (low == L"ctrl" || low == L"control") {
                outMods |= MOD_CONTROL;
            } else if (low == L"alt") {
                outMods |= MOD_ALT;
            } else if (low == L"shift") {
                outMods |= MOD_SHIFT;
            } else if (low == L"win" || low == L"windows") {
                outMods |= MOD_WIN;
            } else if (low.size() >= 2 && low[0] == L'f') {
                int fn = _wtoi(low.c_str() + 1);
                if (fn >= 1 && fn <= 24) {
                    outVk = static_cast<UINT>(VK_F1 + fn - 1);
                } else {
                    return false;
                }
            } else if (tok.size() == 1 && ((tok[0] >= L'a' && tok[0] <= L'z') ||
                                           (tok[0] >= L'A' && tok[0] <= L'Z') ||
                                           (tok[0] >= L'0' && tok[0] <= L'9'))) {
                outVk = static_cast<UINT>(std::towupper(tok[0]));
            } else if (low == L"space") {
                outVk = VK_SPACE;
            } else if (low == L"tab") {
                outVk = VK_TAB;
            } else if (low == L"insert" || low == L"ins") {
                outVk = VK_INSERT;
            } else if (low == L"delete" || low == L"del") {
                outVk = VK_DELETE;
            } else if (low == L"home") {
                outVk = VK_HOME;
            } else if (low == L"end") {
                outVk = VK_END;
            } else if (low == L"pageup" || low == L"pgup") {
                outVk = VK_PRIOR;
            } else if (low == L"pagedown" || low == L"pgdn") {
                outVk = VK_NEXT;
            } else if (low == L"pause") {
                outVk = VK_PAUSE;
            } else if (low == L"scrolllock") {
                outVk = VK_SCROLL;
            } else if (low == L"printscreen" || low == L"prtsc") {
                outVk = VK_SNAPSHOT;
            } else if (StartsWithInsensitive(low, L"vk_") && low.size() >= 4) {
                outVk = static_cast<UINT>(wcstoul(low.c_str() + 3, nullptr, 16));
            } else {
                return false;
            }
        }
        if (plus == std::wstring::npos) break;
        pos = plus + 1;
    }

    return outVk != 0;
}

std::wstring SanitizePathSegment(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    bool lastWasSpace = false;

    for (wchar_t ch : raw) {
        if (ch < 0x20 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            if (!lastWasSpace && !out.empty()) {
                out.push_back(L' ');
                lastWasSpace = true;
            }
            continue;
        }
        if (std::iswspace(ch)) {
            if (!lastWasSpace && !out.empty()) {
                out.push_back(L' ');
                lastWasSpace = true;
            }
            continue;
        }
        out.push_back(ch);
        lastWasSpace = false;
    }

    while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) {
        out.pop_back();
    }
    while (!out.empty() && (out.front() == L' ' || out.front() == L'.')) {
        out.erase(out.begin());
    }

    if (out.size() > 64) {
        out.resize(64);
        while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) {
            out.pop_back();
        }
    }

    if (out.empty()) return {};
    if (IsReservedDeviceName(out)) {
        out += L"_Game";
    }
    return out;
}

std::wstring ResolveGameNameFromProcessAndTitle(const std::wstring& exeName, const std::wstring& windowTitle) {
    const std::wstring stem = StripExeExtension(exeName);
    const std::wstring stemLower = ToLowerCopy(stem);

    if (!stemLower.empty() && IsSystemOrShellProcess(stemLower)) {
        return {};
    }

    // Known competitive & popular game executable mappings (prefix or exact match).
    struct ExeMapping {
        const wchar_t* pattern;
        bool prefixMatch;
        const wchar_t* friendlyName;
    };
    static const ExeMapping kExeMap[] = {
        { L"rainbowsix",         true,  L"Rainbow Six Siege" },
        { L"r5apex",             true,  L"Apex Legends" },
        { L"overwatch",          true,  L"Overwatch" },
        { L"valorant",           true,  L"VALORANT" },
        { L"cs2",                false, L"Counter-Strike 2" },
        { L"csgo",               false, L"CSGO" },
        { L"tslgame",            false, L"PUBG" },
        { L"fortniteclient",     true,  L"Fortnite" },
        { L"league of legends",  false, L"League of Legends" },
        { L"dota2",              false, L"Dota 2" },
        { L"yuanshen",           false, L"Genshin Impact" },
        { L"genshinimpact",      false, L"Genshin Impact" },
        { L"narakabladepoint",   true,  L"Naraka Bladepoint" },
        { L"escapefromtarkov",   true,  L"Escape from Tarkov" },
        { L"deltaforceclient",   true,  L"Delta Force" },
        { L"marvel-win64",       true,  L"Marvel Rivals" },
        { L"cod",                false, L"Call of Duty" },
        { L"modernwarfare",      true,  L"Call of Duty" },
        { L"eldenring",          false, L"Elden Ring" },
        { L"cyberpunk2077",      false, L"Cyberpunk 2077" },
        { L"gta5",               true,  L"GTA V" },
        { L"gtav",               true,  L"GTA V" },
        { L"helldivers2",        false, L"Helldivers 2" },
        { L"bf2042",             false, L"Battlefield 2042" },
        { L"deadbydaylight",     true,  L"Dead by Daylight" },
        { L"destiny2",           false, L"Destiny 2" },
        { L"rocketleague",       false, L"Rocket League" },
        { L"project8",           false, L"Deadlock" },
        { L"minecraft",          true,  L"Minecraft" },
    };

    if (!stemLower.empty()) {
        for (const auto& m : kExeMap) {
            if (m.prefixMatch ? StartsWithInsensitive(stemLower, m.pattern) : (stemLower == m.pattern)) {
                return m.friendlyName;
            }
        }
    }

    // Window-title matching (crucial fallback when anti-cheat like BattlEye/EAC blocks OpenProcess).
    if (!windowTitle.empty()) {
        struct TitleMapping {
            const wchar_t* keyword;
            const wchar_t* friendlyName;
        };
        static const TitleMapping kTitleMap[] = {
            { L"Rainbow Six",      L"Rainbow Six Siege" },
            { L"Apex Legends",     L"Apex Legends" },
            { L"Overwatch",        L"Overwatch" },
            { L"VALORANT",         L"VALORANT" },
            { L"Counter-Strike 2", L"Counter-Strike 2" },
            { L"THE FINALS",       L"THE FINALS" },
            { L"Marvel Rivals",    L"Marvel Rivals" },
            { L"Minecraft",        L"Minecraft" },
            { L"Genshin Impact",   L"Genshin Impact" },
            { L"EscapeFromTarkov", L"Escape from Tarkov" },
        };
        for (const auto& m : kTitleMap) {
            if (ContainsInsensitive(windowTitle, m.keyword)) {
                return m.friendlyName;
            }
        }
    }

    // Generic fallback: prefer sanitized window title for generic launchers/wrappers, else clean exe stem.
    const bool genericHost =
        stemLower.empty() ||
        stemLower == L"applicationframehost" ||
        stemLower == L"javaw" ||
        stemLower == L"java" ||
        stemLower == L"unityplayer";

    if (genericHost) {
        return SanitizePathSegment(windowTitle);
    }

    // Strip common Unreal/shipping suffixes from exe stem for cleaner folder names.
    std::wstring cleanStem = stem;
    static const wchar_t* kSuffixes[] = {
        L"-Win64-Shipping",
        L"-Win32-Shipping",
        L"_Win64_Shipping",
        L"_x64",
    };
    for (const wchar_t* suf : kSuffixes) {
        const size_t slen = wcslen(suf);
        if (cleanStem.size() > slen && EqualsInsensitive(cleanStem.substr(cleanStem.size() - slen), suf)) {
            cleanStem.resize(cleanStem.size() - slen);
            break;
        }
    }

    std::wstring sanitized = SanitizePathSegment(cleanStem);
    if (!sanitized.empty()) return sanitized;
    return SanitizePathSegment(windowTitle);
}

std::wstring DetectForegroundGameName() {
    HWND fg = GetForegroundWindow();
    if (!fg) return {};

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) {
        return {};
    }

    std::wstring title;
    int titleLen = GetWindowTextLengthW(fg);
    if (titleLen > 0) {
        title.resize(static_cast<size_t>(titleLen));
        int copied = GetWindowTextW(fg, title.data(), titleLen + 1);
        if (copied >= 0) title.resize(static_cast<size_t>(copied));
    }

    std::wstring exeName;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc) {
        wchar_t pathBuf[MAX_PATH * 2]{};
        DWORD sz = static_cast<DWORD>(ARRAYSIZE(pathBuf));
        if (QueryFullProcessImageNameW(proc, 0, pathBuf, &sz) && sz > 0) {
            exeName.assign(pathBuf, sz);
        }
        CloseHandle(proc);
    }

    return ResolveGameNameFromProcessAndTitle(exeName, title);
}

std::wstring ResolveOutputDirectory(const std::wstring& baseDir, const std::wstring& gameName, bool autoGameSubfolder) {
    std::wstring dir = baseDir;
    // Strip trailing slashes (except root like "C:\")
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }
    if (!autoGameSubfolder || gameName.empty()) {
        return dir;
    }

    const std::wstring cleanGame = SanitizePathSegment(gameName);
    if (cleanGame.empty()) {
        return dir;
    }

    // Avoid double-nesting if baseDir already ends with <cleanGame> (case-insensitive on Windows).
    size_t lastSep = dir.find_last_of(L"\\/");
    std::wstring leaf = (lastSep != std::wstring::npos) ? dir.substr(lastSep + 1) : dir;
    if (EqualsInsensitive(leaf, cleanGame)) {
        return dir;
    }

    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') {
        dir += L'\\';
    }
    dir += cleanGame;
    return dir;
}

std::wstring FormatOutputFilePath(const AppConfig& cfg, std::wstring* outGameName) {
    const std::wstring gameName = cfg.autoGameSubfolder ? DetectForegroundGameName() : std::wstring{};
    if (outGameName) {
        *outGameName = gameName;
    }

    const std::wstring targetDir = ResolveOutputDirectory(cfg.outputDir, gameName, cfg.autoGameSubfolder);
    std::error_code ec;
    std::filesystem::create_directories(targetDir, ec);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t fname[256];
    const std::wstring prefix = cfg.filenamePrefix.empty() ? L"Replay" : cfg.filenamePrefix;
    swprintf_s(fname, L"%ls_%04d-%02d-%02d_%02d-%02d-%02d.mp4",
               prefix.c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring full = targetDir;
    if (!full.empty() && full.back() != L'\\' && full.back() != L'/') {
        full += L'\\';
    }
    full += fname;
    return full;
}

bool IsStartWithWindowsEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegSubkey, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD cbData = 0;
    LONG rc = RegQueryValueExW(hKey, kRunRegValueName, nullptr, &type, nullptr, &cbData);
    RegCloseKey(hKey);
    return (rc == ERROR_SUCCESS) && (type == REG_SZ || type == REG_EXPAND_SZ) && (cbData > sizeof(wchar_t));
}

bool SetStartWithWindowsEnabled(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegSubkey, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    LONG rc = ERROR_SUCCESS;
    if (enable) {
        wchar_t exePath[MAX_PATH * 2]{};
        DWORD len = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(ARRAYSIZE(exePath)));
        if (len == 0) {
            RegCloseKey(hKey);
            return false;
        }
        std::wstring cmd = std::wstring(L"\"") + exePath + L"\" --minimized";
        rc = RegSetValueExW(hKey, kRunRegValueName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(cmd.c_str()),
                            static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        rc = RegDeleteValueW(hKey, kRunRegValueName);
        if (rc == ERROR_FILE_NOT_FOUND) {
            rc = ERROR_SUCCESS;
        }
    }
    RegCloseKey(hKey);
    return rc == ERROR_SUCCESS;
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

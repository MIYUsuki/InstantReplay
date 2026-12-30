#include "audio_capture.hpp"
#include "common.hpp"
#include "config.hpp"
#include "dxgi_capture.hpp"
#include "replay_engine.hpp"
#include "toast_overlay.hpp"
#include "video_encoder.hpp"

#include <ShellScalingApi.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <mfapi.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <thread>

namespace {

constexpr wchar_t kWndClass[] = L"InstantReplayMainWindowClass";
constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT WM_SAVE_FINISHED = WM_APP + 2;
constexpr UINT_PTR TIMER_STATS_ID = 1001;

constexpr int HOTKEY_ID_SAVE = 1;
constexpr int HOTKEY_ID_TOGGLE = 2;
constexpr int HOTKEY_ID_SHORT_SAVE = 3;
constexpr int HOTKEY_ID_MIC_MUTE = 4;

enum ControlId : int {
    IDC_BTN_TOGGLE = 101,
    IDC_BTN_SAVE_NOW,
    IDC_BTN_SAVE_SHORT,
    IDC_BTN_OPEN_DIR,
    IDC_BTN_APPLY,

    IDC_LBL_STATUS,
    IDC_LBL_METRICS,
    IDC_LBL_LAST_SAVE,

    IDC_CMB_MONITOR,
    IDC_EDT_DURATION,
    IDC_EDT_SHORT_DURATION,
    IDC_CMB_FPS,
    IDC_CMB_KEYFRAME,
    IDC_EDT_AUTOSAVE,
    IDC_EDT_BITRATE,
    IDC_CMB_RESOLUTION,
    IDC_CMB_CODEC,
    IDC_CMB_ENC_PREF,
    IDC_CMB_ENC_NAME,

    IDC_CHK_SYS_AUDIO,
    IDC_CMB_SYS_DEV,
    IDC_EDT_SYS_VOL,

    IDC_CHK_MIC_AUDIO,
    IDC_CMB_MIC_DEV,
    IDC_EDT_MIC_VOL,
    IDC_EDT_MIC_HPF,
    IDC_EDT_MIC_GATE,
    IDC_CMB_AUDIO_BITRATE,
    IDC_CMB_AUDIO_MODE,

    IDC_HK_SAVE,
    IDC_HK_SHORT_SAVE,
    IDC_HK_TOGGLE,
    IDC_HK_MIC_MUTE,
    IDC_EDT_OUTDIR,
    IDC_BTN_BROWSE,
    IDC_EDT_PREFIX,
    IDC_CHK_GAME_SUBFOLDER,
    IDC_CHK_SOUND,
    IDC_CHK_TOAST,
    IDC_CHK_TRAY,
    IDC_CHK_AUTOSTART,

    IDM_TRAY_SHOW = 2001,
    IDM_TRAY_SAVE,
    IDM_TRAY_SAVE_SHORT,
    IDM_TRAY_TOGGLE,
    IDM_TRAY_MIC_MUTE,
    IDM_TRAY_OPENDIR,
    IDM_TRAY_START_WITH_WIN,
    IDM_TRAY_EXIT,
};

struct AppState {
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    HFONT fontBold = nullptr;
    HFONT fontTitle = nullptr;
    int dpi = 96;

    ir::AppConfig cfg;
    ir::ReplayEngine engine;
    ir::ToastOverlay toast;

    std::vector<ir::MonitorInfo> monitors;
    std::vector<ir::AudioDeviceInfo> sysDevices;
    std::vector<ir::AudioDeviceInfo> micDevices;
    std::vector<ir::EncoderInfo> encoders;

    NOTIFYICONDATAW nid{};
    bool trayAdded = false;
    bool reallyExiting = false;

    std::wstring lastSaveText = L"就绪：点击「启动重放缓冲」开始后台低占用录制，按快捷键随时保存。";
};

AppState* g_app = nullptr;

int S(int px) {
    return MulDiv(px, g_app ? g_app->dpi : 96, 96);
}

UINT HotkeyFlagsToMod(BYTE hkFlags) {
    UINT mod = 0;
    if (hkFlags & HOTKEYF_ALT) mod |= MOD_ALT;
    if (hkFlags & HOTKEYF_CONTROL) mod |= MOD_CONTROL;
    if (hkFlags & HOTKEYF_SHIFT) mod |= MOD_SHIFT;
    return mod;
}

BYTE ModToHotkeyFlags(UINT mod) {
    BYTE f = 0;
    if (mod & MOD_ALT) f |= HOTKEYF_ALT;
    if (mod & MOD_CONTROL) f |= HOTKEYF_CONTROL;
    if (mod & MOD_SHIFT) f |= HOTKEYF_SHIFT;
    return f;
}

HWND MakeCtrl(HWND parent, const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle,
              int x, int y, int w, int h, int id = 0) {
    HWND c = CreateWindowExW(exStyle, cls, text, style | WS_CHILD | WS_VISIBLE,
                             S(x), S(y), S(w), S(h), parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                             GetModuleHandleW(nullptr), nullptr);
    if (c && g_app && g_app->font) {
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->font), TRUE);
    }
    return c;
}

std::wstring GetEditText(HWND parent, int id) {
    HWND h = GetDlgItem(parent, id);
    if (!h) return {};
    int len = GetWindowTextLengthW(h);
    std::wstring s(len, L'\0');
    GetWindowTextW(h, s.data(), len + 1);
    return s;
}

int GetEditInt(HWND parent, int id, int fallback) {
    std::wstring s = GetEditText(parent, id);
    if (s.empty()) return fallback;
    return _wtoi(s.c_str());
}

// Plays a crisp built-in synthesized chime directly via waveOut (process's own audio session),
// completely independent of Windows "System Sounds" mixer mute or sound scheme.
void PlaySaveChime(bool success) {
    static std::atomic<bool> s_playing{ false };
    bool expected = false;
    if (!s_playing.compare_exchange_strong(expected, true)) {
        return;
    }

    std::thread([success]() {
        constexpr DWORD kRate = 48000;
        constexpr double kTwoPi = 6.283185307179586;

        struct Note {
            double startSec;
            double durSec;
            double freqHz;
            double amp;
        };
        const std::vector<Note> notes = success
            ? std::vector<Note>{
                { 0.00, 0.13, 880.0,  0.26 }, // A5
                { 0.08, 0.22, 1318.5, 0.30 }, // E6 (bright crisp ascending chime)
            }
            : std::vector<Note>{
                { 0.00, 0.13, 440.0,  0.26 }, // A4
                { 0.11, 0.20, 311.1,  0.28 }, // D#4 (gentle descending alert)
            };

        const double totalSec = 0.32;
        const size_t totalSamples = static_cast<size_t>(kRate * totalSec);
        std::vector<int16_t> pcm(totalSamples * 2, 0);

        for (size_t i = 0; i < totalSamples; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kRate);
            double sample = 0.0;
            for (const auto& n : notes) {
                if (t < n.startSec || t > n.startSec + n.durSec) continue;
                const double lt = t - n.startSec;
                const double attack = std::min(1.0, lt / 0.008);
                const double decay = std::exp(-lt * (success ? 13.0 : 9.0));
                const double env = attack * decay;
                const double wave = std::sin(kTwoPi * n.freqHz * lt)
                                  + 0.18 * std::sin(kTwoPi * n.freqHz * 2.0 * lt);
                sample += n.amp * env * wave;
            }
            int v = static_cast<int>(std::lround(std::clamp(sample, -1.0, 1.0) * 32767.0));
            int16_t s16 = static_cast<int16_t>(std::clamp(v, -32768, 32767));
            pcm[i * 2] = s16;
            pcm[i * 2 + 1] = s16;
        }

        WAVEFORMATEX wfx{};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 2;
        wfx.nSamplesPerSec = kRate;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = wfx.nChannels * (wfx.wBitsPerSample / 8);
        wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

        HANDLE doneEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HWAVEOUT hwo = nullptr;
        if (doneEvt && waveOutOpen(&hwo, WAVE_MAPPER, &wfx,
                                   reinterpret_cast<DWORD_PTR>(doneEvt), 0, CALLBACK_EVENT) == MMSYSERR_NOERROR) {
            WAVEHDR hdr{};
            hdr.lpData = reinterpret_cast<LPSTR>(pcm.data());
            hdr.dwBufferLength = static_cast<DWORD>(pcm.size() * sizeof(int16_t));
            if (waveOutPrepareHeader(hwo, &hdr, sizeof(hdr)) == MMSYSERR_NOERROR) {
                ResetEvent(doneEvt);
                if (waveOutWrite(hwo, &hdr, sizeof(hdr)) == MMSYSERR_NOERROR) {
                    const DWORD deadline = GetTickCount() + 1000;
                    while (!(hdr.dwFlags & WHDR_DONE) && GetTickCount() < deadline) {
                        WaitForSingleObject(doneEvt, 50);
                    }
                }
                waveOutUnprepareHeader(hwo, &hdr, sizeof(hdr));
            }
            waveOutClose(hwo);
        }
        if (doneEvt) CloseHandle(doneEvt);
        s_playing.store(false);
    }).detach();
}

void ShowTrayBalloon(const std::wstring& title, const std::wstring& msg, DWORD infoFlags = NIIF_INFO) {
    if (!g_app || !g_app->trayAdded) return;
    NOTIFYICONDATAW n = g_app->nid;
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = infoFlags;
    wcsncpy_s(n.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(n.szInfo, msg.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

void UpdateTrayTooltip() {
    if (!g_app || !g_app->trayAdded) return;
    NOTIFYICONDATAW n = g_app->nid;
    n.uFlags = NIF_TIP;
    std::wstring tip = g_app->engine.IsRunning()
        ? (L"InstantReplay - 运行中 (" + ir::FormatHotkey(g_app->cfg.saveHotkeyMods, g_app->cfg.saveHotkeyVk) + L" 保存)")
        : L"InstantReplay - 已停止";
    wcsncpy_s(n.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

void RegisterAppHotkeys(HWND hwnd) {
    UnregisterHotKey(hwnd, HOTKEY_ID_SAVE);
    UnregisterHotKey(hwnd, HOTKEY_ID_SHORT_SAVE);
    UnregisterHotKey(hwnd, HOTKEY_ID_TOGGLE);
    UnregisterHotKey(hwnd, HOTKEY_ID_MIC_MUTE);

    if (g_app->cfg.saveHotkeyVk != 0) {
        RegisterHotKey(hwnd, HOTKEY_ID_SAVE, g_app->cfg.saveHotkeyMods | MOD_NOREPEAT, g_app->cfg.saveHotkeyVk);
    }
    if (g_app->cfg.shortSaveHotkeyVk != 0) {
        RegisterHotKey(hwnd, HOTKEY_ID_SHORT_SAVE, g_app->cfg.shortSaveHotkeyMods | MOD_NOREPEAT, g_app->cfg.shortSaveHotkeyVk);
    }
    if (g_app->cfg.toggleHotkeyVk != 0) {
        RegisterHotKey(hwnd, HOTKEY_ID_TOGGLE, g_app->cfg.toggleHotkeyMods | MOD_NOREPEAT, g_app->cfg.toggleHotkeyVk);
    }
    if (g_app->cfg.micMuteHotkeyVk != 0) {
        RegisterHotKey(hwnd, HOTKEY_ID_MIC_MUTE, g_app->cfg.micMuteHotkeyMods | MOD_NOREPEAT, g_app->cfg.micMuteHotkeyVk);
    }
    UpdateTrayTooltip();
}

void PopulateEncoderCombo(HWND hwnd, ir::VideoCodec codec, const std::wstring& selectedName) {
    HWND cmb = GetDlgItem(hwnd, IDC_CMB_ENC_NAME);
    if (!cmb) return;
    SendMessageW(cmb, CB_RESETCONTENT, 0, 0);
    g_app->encoders = ir::EnumerateVideoEncoders(codec);

    SendMessageW(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"自动选择 (推荐)"));
    int selIdx = 0;
    for (size_t i = 0; i < g_app->encoders.size(); ++i) {
        const auto& e = g_app->encoders[i];
        std::wstring label = e.friendlyName + (e.isHardware ? L" [硬件]" : L" [软件]");
        SendMessageW(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (!selectedName.empty() && e.friendlyName == selectedName) {
            selIdx = static_cast<int>(i + 1);
        }
    }
    SendMessageW(cmb, CB_SETCURSEL, selIdx, 0);
}

void LoadUiFromConfig(HWND hwnd) {
    const auto& c = g_app->cfg;

    // Monitors
    HWND cmbMon = GetDlgItem(hwnd, IDC_CMB_MONITOR);
    SendMessageW(cmbMon, CB_RESETCONTENT, 0, 0);
    g_app->monitors = ir::EnumerateMonitors();
    for (size_t i = 0; i < g_app->monitors.size(); ++i) {
        const auto& m = g_app->monitors[i];
        wchar_t buf[256];
        swprintf_s(buf, L"显示器 %zu: %dx%d (%ls)", i + 1, m.width, m.height, m.adapterName.c_str());
        SendMessageW(cmbMon, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(buf));
    }
    SendMessageW(cmbMon, CB_SETCURSEL, std::clamp(c.monitorIndex, 0, std::max(0, (int)g_app->monitors.size() - 1)), 0);

    // Time & Video fields
    SetDlgItemInt(hwnd, IDC_EDT_DURATION, c.replayDurationSec, FALSE);
    SetDlgItemInt(hwnd, IDC_EDT_SHORT_DURATION, c.shortReplayDurationSec, FALSE);
    SetDlgItemInt(hwnd, IDC_EDT_AUTOSAVE, c.autoSaveIntervalSec, FALSE);
    SetDlgItemInt(hwnd, IDC_EDT_BITRATE, c.videoBitrateMbps, FALSE);

    auto selectByVal = [&](int id, const int* vals, int count, int cur) {
        HWND cmb = GetDlgItem(hwnd, id);
        int idx = 0;
        for (int i = 0; i < count; ++i) {
            if (vals[i] == cur) { idx = i; break; }
        }
        SendMessageW(cmb, CB_SETCURSEL, idx, 0);
    };
    static const int kFpsVals[] = { 30, 60, 90, 120 };
    selectByVal(IDC_CMB_FPS, kFpsVals, 4, c.fps);

    static const int kKfVals[] = { 1, 2, 3, 5 };
    selectByVal(IDC_CMB_KEYFRAME, kKfVals, 4, c.keyframeIntervalSec);

    SendMessageW(GetDlgItem(hwnd, IDC_CMB_RESOLUTION), CB_SETCURSEL, static_cast<int>(c.resolution), 0);
    SendMessageW(GetDlgItem(hwnd, IDC_CMB_CODEC), CB_SETCURSEL, static_cast<int>(c.codec), 0);
    SendMessageW(GetDlgItem(hwnd, IDC_CMB_ENC_PREF), CB_SETCURSEL, static_cast<int>(c.encoderPref), 0);
    PopulateEncoderCombo(hwnd, c.codec, c.preferredEncoderName);

    // Dual Audio
    SendMessageW(GetDlgItem(hwnd, IDC_CHK_SYS_AUDIO), BM_SETCHECK, c.enableSystemAudio ? BST_CHECKED : BST_UNCHECKED, 0);
    SetDlgItemInt(hwnd, IDC_EDT_SYS_VOL, c.systemAudioVolumePct, FALSE);

    HWND cmbSys = GetDlgItem(hwnd, IDC_CMB_SYS_DEV);
    SendMessageW(cmbSys, CB_RESETCONTENT, 0, 0);
    SendMessageW(cmbSys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"默认系统播放设备"));
    g_app->sysDevices = ir::EnumerateAudioDevices(true);
    int sysSel = 0;
    for (size_t i = 0; i < g_app->sysDevices.size(); ++i) {
        SendMessageW(cmbSys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(g_app->sysDevices[i].friendlyName.c_str()));
        if (!c.systemAudioDeviceId.empty() && g_app->sysDevices[i].id == c.systemAudioDeviceId) {
            sysSel = static_cast<int>(i + 1);
        }
    }
    SendMessageW(cmbSys, CB_SETCURSEL, sysSel, 0);

    SendMessageW(GetDlgItem(hwnd, IDC_CHK_MIC_AUDIO), BM_SETCHECK, c.enableMicAudio ? BST_CHECKED : BST_UNCHECKED, 0);
    SetDlgItemInt(hwnd, IDC_EDT_MIC_VOL, c.micAudioVolumePct, FALSE);
    SetDlgItemInt(hwnd, IDC_EDT_MIC_HPF, c.micHpfHz, FALSE);
    SetDlgItemInt(hwnd, IDC_EDT_MIC_GATE, c.micNoiseGateDb, TRUE);

    HWND cmbMic = GetDlgItem(hwnd, IDC_CMB_MIC_DEV);
    SendMessageW(cmbMic, CB_RESETCONTENT, 0, 0);
    SendMessageW(cmbMic, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"默认麦克风设备"));
    g_app->micDevices = ir::EnumerateAudioDevices(false);
    int micSel = 0;
    for (size_t i = 0; i < g_app->micDevices.size(); ++i) {
        SendMessageW(cmbMic, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(g_app->micDevices[i].friendlyName.c_str()));
        if (!c.micAudioDeviceId.empty() && g_app->micDevices[i].id == c.micAudioDeviceId) {
            micSel = static_cast<int>(i + 1);
        }
    }
    SendMessageW(cmbMic, CB_SETCURSEL, micSel, 0);

    static const int kAudBitrates[] = { 128, 160, 192 };
    selectByVal(IDC_CMB_AUDIO_BITRATE, kAudBitrates, 3, c.audioBitrateKbps);
    SendMessageW(GetDlgItem(hwnd, IDC_CMB_AUDIO_MODE), CB_SETCURSEL, static_cast<int>(c.audioTrackMode), 0);

    // Hotkeys
    SendMessageW(GetDlgItem(hwnd, IDC_HK_SAVE), HKM_SETHOTKEY,
                 MAKEWORD(c.saveHotkeyVk, ModToHotkeyFlags(c.saveHotkeyMods)), 0);
    SendMessageW(GetDlgItem(hwnd, IDC_HK_SHORT_SAVE), HKM_SETHOTKEY,
                 MAKEWORD(c.shortSaveHotkeyVk, ModToHotkeyFlags(c.shortSaveHotkeyMods)), 0);
    SendMessageW(GetDlgItem(hwnd, IDC_HK_TOGGLE), HKM_SETHOTKEY,
                 MAKEWORD(c.toggleHotkeyVk, ModToHotkeyFlags(c.toggleHotkeyMods)), 0);
    SendMessageW(GetDlgItem(hwnd, IDC_HK_MIC_MUTE), HKM_SETHOTKEY,
                 MAKEWORD(c.micMuteHotkeyVk, ModToHotkeyFlags(c.micMuteHotkeyMods)), 0);

    // Output
    SetDlgItemTextW(hwnd, IDC_EDT_OUTDIR, c.outputDir.c_str());
    SetDlgItemTextW(hwnd, IDC_EDT_PREFIX, c.filenamePrefix.c_str());
    SendMessageW(GetDlgItem(hwnd, IDC_CHK_GAME_SUBFOLDER), BM_SETCHECK, c.autoGameSubfolder ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, IDC_CHK_SOUND), BM_SETCHECK, c.playSoundOnSave ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, IDC_CHK_TOAST), BM_SETCHECK, c.showToast ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, IDC_CHK_TRAY), BM_SETCHECK, c.minimizeToTray ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, IDC_CHK_AUTOSTART), BM_SETCHECK, c.autoStartCapture ? BST_CHECKED : BST_UNCHECKED, 0);
}

void ReadConfigFromUi(HWND hwnd) {
    auto& c = g_app->cfg;

    int monSel = static_cast<int>(SendMessageW(GetDlgItem(hwnd, IDC_CMB_MONITOR), CB_GETCURSEL, 0, 0));
    c.monitorIndex = std::max(0, monSel);

    c.replayDurationSec = std::clamp(GetEditInt(hwnd, IDC_EDT_DURATION, 30), 5, 600);
    c.shortReplayDurationSec = std::clamp(GetEditInt(hwnd, IDC_EDT_SHORT_DURATION, 15), 3, 600);
    c.autoSaveIntervalSec = std::clamp(GetEditInt(hwnd, IDC_EDT_AUTOSAVE, 0), 0, 3600);
    c.videoBitrateMbps = std::clamp(GetEditInt(hwnd, IDC_EDT_BITRATE, 15), 2, 100);

    static const int kFpsVals[] = { 30, 60, 90, 120 };
    int fpsIdx = std::clamp((int)SendMessageW(GetDlgItem(hwnd, IDC_CMB_FPS), CB_GETCURSEL, 0, 0), 0, 3);
    c.fps = kFpsVals[fpsIdx];

    static const int kKfVals[] = { 1, 2, 3, 5 };
    int kfIdx = std::clamp((int)SendMessageW(GetDlgItem(hwnd, IDC_CMB_KEYFRAME), CB_GETCURSEL, 0, 0), 0, 3);
    c.keyframeIntervalSec = kKfVals[kfIdx];

    c.resolution = static_cast<ir::OutputResolution>(
        std::clamp((int)SendMessageW(GetDlgItem(hwnd, IDC_CMB_RESOLUTION), CB_GETCURSEL, 0, 0), 0, 2));
    c.codec = static_cast<ir::VideoCodec>(
        std::clamp((int)SendMessageW(GetDlgItem(hwnd, IDC_CMB_CODEC), CB_GETCURSEL, 0, 0), 0, 2));
    c.encoderPref = static_cast<ir::EncoderPreference>(
        std::clamp((int)SendMessageW(GetDlgItem(hwnd, IDC_CMB_ENC_PREF), CB_GETCURSEL, 0, 0), 0, 2));

    int encIdx = static_cast<int>(SendMessageW(GetDlgItem(hwnd, IDC_CMB_ENC_NAME), CB_GETCURSEL, 0, 0));
    if (encIdx > 0 && encIdx - 1 < static_cast<int>(g_app->encoders.size())) {
        c.preferredEncoderName = g_app->encoders[encIdx - 1].friendlyName;
    } else {
        c.preferredEncoderName.clear();
    }

    c.enableSystemAudio = (SendMessageW(GetDlgItem(hwnd, IDC_CHK_SYS_AUDIO), BM_GETCHECK, 0, 0) == BST_CHECKED);
    c.systemAudioVolumePct = std::clamp(GetEditInt(hwnd, IDC_EDT_SYS_VOL, 100), 0, 200);
    int sysIdx = static_cast<int>(SendMessageW(GetDlgItem(hwnd, IDC_CMB_SYS_DEV), CB_GETCURSEL, 0, 0));
    c.systemAudioDeviceId = (sysIdx > 0 && sysIdx - 1 < static_cast<int>(g_app->sysDevices.size()))
        ? g_app->sysDevices[sysIdx - 1].id : L"";

    c.enableMicAudio = (SendMessageW(GetDlgItem(hwnd, IDC_CHK_MIC_AUDIO), BM_GETCHECK, 0, 0) == BST_CHECKED);
    c.micAudioVolumePct = std::clamp(GetEditInt(hwnd, IDC_EDT_MIC_VOL, 100), 0, 200);
    c.micHpfHz = std::clamp(GetEditInt(hwnd, IDC_EDT_MIC_HPF, 80), 0, 300);
    c.micNoiseGateDb = std::clamp(GetEditInt(hwnd, IDC_EDT_MIC_GATE, -42), -80, 0);
    int micIdx = static_cast<int>(SendMessageW(GetDlgItem(hwnd, IDC_CMB_MIC_DEV), CB_GETCURSEL, 0, 0));
    c.micAudioDeviceId = (micIdx > 0 && micIdx - 1 < static_cast<int>(g_app->micDevices.size()))
        ? g_app->micDevices[micIdx - 1].id : L"";

    static const int kAudBitrates[] = { 128, 160, 192 };
    int abIdx = std::clamp((int)SendMessageW(GetDlgItem(hwnd, IDC_CMB_AUDIO_BITRATE), CB_GETCURSEL, 0, 0), 0, 2);
    c.audioBitrateKbps = kAudBitrates[abIdx];
    c.audioTrackMode = static_cast<ir::AudioTrackMode>(
        std::clamp((int)SendMessageW(GetDlgItem(hwnd, IDC_CMB_AUDIO_MODE), CB_GETCURSEL, 0, 0), 0, 2));

    WORD hkSave = static_cast<WORD>(SendMessageW(GetDlgItem(hwnd, IDC_HK_SAVE), HKM_GETHOTKEY, 0, 0));
    c.saveHotkeyVk = LOBYTE(hkSave);
    c.saveHotkeyMods = HotkeyFlagsToMod(HIBYTE(hkSave));

    WORD hkShort = static_cast<WORD>(SendMessageW(GetDlgItem(hwnd, IDC_HK_SHORT_SAVE), HKM_GETHOTKEY, 0, 0));
    c.shortSaveHotkeyVk = LOBYTE(hkShort);
    c.shortSaveHotkeyMods = HotkeyFlagsToMod(HIBYTE(hkShort));

    WORD hkTog = static_cast<WORD>(SendMessageW(GetDlgItem(hwnd, IDC_HK_TOGGLE), HKM_GETHOTKEY, 0, 0));
    c.toggleHotkeyVk = LOBYTE(hkTog);
    c.toggleHotkeyMods = HotkeyFlagsToMod(HIBYTE(hkTog));

    WORD hkMute = static_cast<WORD>(SendMessageW(GetDlgItem(hwnd, IDC_HK_MIC_MUTE), HKM_GETHOTKEY, 0, 0));
    c.micMuteHotkeyVk = LOBYTE(hkMute);
    c.micMuteHotkeyMods = HotkeyFlagsToMod(HIBYTE(hkMute));

    std::wstring dir = GetEditText(hwnd, IDC_EDT_OUTDIR);
    if (!dir.empty()) c.outputDir = dir;
    std::wstring pref = GetEditText(hwnd, IDC_EDT_PREFIX);
    if (!pref.empty()) c.filenamePrefix = pref;

    c.autoGameSubfolder = (SendMessageW(GetDlgItem(hwnd, IDC_CHK_GAME_SUBFOLDER), BM_GETCHECK, 0, 0) == BST_CHECKED);
    c.playSoundOnSave = (SendMessageW(GetDlgItem(hwnd, IDC_CHK_SOUND), BM_GETCHECK, 0, 0) == BST_CHECKED);
    c.showToast = (SendMessageW(GetDlgItem(hwnd, IDC_CHK_TOAST), BM_GETCHECK, 0, 0) == BST_CHECKED);
    c.minimizeToTray = (SendMessageW(GetDlgItem(hwnd, IDC_CHK_TRAY), BM_GETCHECK, 0, 0) == BST_CHECKED);
    c.autoStartCapture = (SendMessageW(GetDlgItem(hwnd, IDC_CHK_AUTOSTART), BM_GETCHECK, 0, 0) == BST_CHECKED);
}

void UpdateStatusUi(HWND hwnd) {
    auto st = g_app->engine.GetStats();
    std::wstring saveHk = ir::FormatHotkey(g_app->cfg.saveHotkeyMods, g_app->cfg.saveHotkeyVk);
    std::wstring shortHk = ir::FormatHotkey(g_app->cfg.shortSaveHotkeyMods, g_app->cfg.shortSaveHotkeyVk);

    SetDlgItemTextW(hwnd, IDC_BTN_TOGGLE, st.running ? L"停止重放缓冲" : L"启动重放缓冲");
    std::wstring saveBtnTxt = L"保存完整 (" + saveHk + L")";
    SetDlgItemTextW(hwnd, IDC_BTN_SAVE_NOW, saveBtnTxt.c_str());
    EnableWindow(GetDlgItem(hwnd, IDC_BTN_SAVE_NOW), st.running && !st.saving);

    wchar_t shortBtnBuf[128];
    swprintf_s(shortBtnBuf, L"快存%ds (%ls)", g_app->cfg.shortReplayDurationSec, shortHk.c_str());
    SetDlgItemTextW(hwnd, IDC_BTN_SAVE_SHORT, shortBtnBuf);
    EnableWindow(GetDlgItem(hwnd, IDC_BTN_SAVE_SHORT), st.running && !st.saving);

    if (st.running) {
        wchar_t line1[512];
        const wchar_t* capTag = st.isWgcCapture ? L"WGC " : L"";
        const wchar_t* pathTag = st.isZeroCopyGpu ? L"零拷贝 GPU" : (st.isHardwareEncoder ? L"硬件 GPU" : L"软件 CPU");
        swprintf_s(line1, L"状态: ● 运行中 | %dx%d | 编码器: %ls [%ls%ls]",
                   st.outputWidth, st.outputHeight, st.activeEncoderName.c_str(), capTag, pathTag);
        SetDlgItemTextW(hwnd, IDC_LBL_STATUS, line1);

        const wchar_t* micTag = !st.micAudioActive ? L"✗" : (st.micMuted ? L"静音" : L"✓");
        wchar_t line2[512];
        swprintf_s(line2,
                   L"捕获: %.1f FPS | 编码: %.1f FPS | 缓冲: %.1f / %ds (%.1f MB) | 内存: %.1f MB | 音轨: 系统%ls 麦克风%ls",
                   st.captureFps, st.encodedFps, st.bufferDurationSec,
                   std::max(g_app->cfg.replayDurationSec, g_app->cfg.shortReplayDurationSec),
                   st.bufferMemoryMB, st.processMemoryMB,
                   st.sysAudioActive ? L"✓" : L"✗",
                   micTag);
        SetDlgItemTextW(hwnd, IDC_LBL_METRICS, line2);
    } else {
        SetDlgItemTextW(hwnd, IDC_LBL_STATUS, L"状态: ○ 已停止 (零 GPU 占用)");
        wchar_t line2[256];
        swprintf_s(line2, L"当前内存: %.1f MB | 完整保存: %ls | 快存%ds: %ls",
                   st.processMemoryMB, saveHk.c_str(),
                   g_app->cfg.shortReplayDurationSec, shortHk.c_str());
        SetDlgItemTextW(hwnd, IDC_LBL_METRICS, line2);
    }

    SetDlgItemTextW(hwnd, IDC_LBL_LAST_SAVE, g_app->lastSaveText.c_str());
}

void ToggleEngine(HWND hwnd) {
    if (g_app->engine.IsRunning()) {
        g_app->engine.Stop();
        g_app->lastSaveText = L"即时重放缓冲已停止。";
        UpdateTrayTooltip();
        UpdateStatusUi(hwnd);
    } else {
        ReadConfigFromUi(hwnd);
        ir::SaveConfig(g_app->cfg);
        RegisterAppHotkeys(hwnd);
        std::wstring err;
        if (!g_app->engine.Start(g_app->cfg, err)) {
            MessageBoxW(hwnd, err.c_str(), L"启动即时重放失败", MB_ICONERROR | MB_OK);
            g_app->lastSaveText = L"启动失败: " + err;
        } else {
            auto st = g_app->engine.GetStats();
            g_app->lastSaveText = st.warningMessage.empty()
                ? (L"已启动重放缓冲，按 " + ir::FormatHotkey(g_app->cfg.saveHotkeyMods, g_app->cfg.saveHotkeyVk) + L" 即可保存。")
                : (L"已启动 (提示: " + st.warningMessage + L")");
        }
        UpdateTrayTooltip();
        UpdateStatusUi(hwnd);
    }
}

void TriggerSave(HWND hwnd, int durationOverride = 0) {
    if (!g_app->engine.IsRunning()) {
        g_app->lastSaveText = L"请先启动重放缓冲后再保存。";
        if (g_app->cfg.showToast) {
            g_app->toast.Show(L"Replay not running", ir::ToastTone::Error, 2200);
        }
        UpdateStatusUi(hwnd);
        return;
    }
    if (g_app->engine.TriggerSaveAsync(L"", durationOverride)) {
        g_app->lastSaveText = (durationOverride > 0)
            ? (L"正在极速封装 " + std::to_wstring(durationOverride) + L"s 短片重放...")
            : L"正在极速封装 MP4 重放文件...";
        UpdateStatusUi(hwnd);
    }
}

void ToggleMicMute(HWND hwnd) {
    if (!g_app->engine.IsRunning()) return;
    const bool muted = g_app->engine.ToggleMicMute();
    g_app->lastSaveText = muted ? L"麦克风已静音 (音画仍保持同步)。" : L"麦克风已恢复收音。";
    if (g_app->cfg.showToast) {
        g_app->toast.Show(muted ? L"Mic Muted" : L"Mic Live",
                          muted ? ir::ToastTone::Info : ir::ToastTone::Success, 1800);
    }
    UpdateStatusUi(hwnd);
}

void BrowseOutputFolder(HWND hwnd) {
    ComPtr<IFileOpenDialog> dlg;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dlg->SetTitle(L"选择重放视频保存目录");
        if (SUCCEEDED(dlg->Show(hwnd))) {
            ComPtr<IShellItem> item;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    SetDlgItemTextW(hwnd, IDC_EDT_OUTDIR, path);
                    CoTaskMemFree(path);
                }
            }
        }
    }
}

void BuildControls(HWND hwnd) {
    // Fonts
    g_app->font = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_app->fontBold = CreateFontW(-S(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

    int y = 12;

    // 1. Live Status & Controls Group
    MakeCtrl(hwnd, L"BUTTON", L"运行状态与快捷操作", BS_GROUPBOX, 0, 14, y, 632, 114);
    HWND lblStatus = MakeCtrl(hwnd, L"STATIC", L"状态: ○ 已停止", SS_LEFT | SS_NOPREFIX, 0, 28, y + 22, 604, 20, IDC_LBL_STATUS);
    SendMessageW(lblStatus, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->fontBold), TRUE);
    MakeCtrl(hwnd, L"STATIC", L"就绪", SS_LEFT | SS_NOPREFIX, 0, 28, y + 46, 604, 20, IDC_LBL_METRICS);

    MakeCtrl(hwnd, L"BUTTON", L"启动重放缓冲", BS_PUSHBUTTON, 0, 28, y + 72, 126, 30, IDC_BTN_TOGGLE);
    MakeCtrl(hwnd, L"BUTTON", L"保存完整", BS_PUSHBUTTON, 0, 162, y + 72, 156, 30, IDC_BTN_SAVE_NOW);
    MakeCtrl(hwnd, L"BUTTON", L"快存15s", BS_PUSHBUTTON, 0, 326, y + 72, 146, 30, IDC_BTN_SAVE_SHORT);
    MakeCtrl(hwnd, L"BUTTON", L"打开目录", BS_PUSHBUTTON, 0, 480, y + 72, 72, 30, IDC_BTN_OPEN_DIR);
    MakeCtrl(hwnd, L"BUTTON", L"保存设置", BS_PUSHBUTTON, 0, 560, y + 72, 72, 30, IDC_BTN_APPLY);

    y += 124;

    // 2. Time & Video Settings Group
    MakeCtrl(hwnd, L"BUTTON", L"时间、码率与视频编码设置", BS_GROUPBOX, 0, 14, y, 632, 206);
    int r = y + 24;

    MakeCtrl(hwnd, L"STATIC", L"捕获显示器:", SS_LEFT, 0, 28, r + 3, 86, 20);
    MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 118, r, 512, 200, IDC_CMB_MONITOR);

    r += 34;
    MakeCtrl(hwnd, L"STATIC", L"完整时长(秒):", SS_LEFT, 0, 28, r + 3, 88, 20);
    MakeCtrl(hwnd, L"EDIT", L"30", ES_NUMBER | WS_BORDER | WS_TABSTOP, 0, 118, r, 50, 24, IDC_EDT_DURATION);

    MakeCtrl(hwnd, L"STATIC", L"快存时长(秒):", SS_LEFT, 0, 180, r + 3, 88, 20);
    MakeCtrl(hwnd, L"EDIT", L"15", ES_NUMBER | WS_BORDER | WS_TABSTOP, 0, 270, r, 50, 24, IDC_EDT_SHORT_DURATION);

    MakeCtrl(hwnd, L"STATIC", L"帧率:", SS_LEFT, 0, 334, r + 3, 38, 20);
    HWND cmbFps = MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, 374, r, 64, 160, IDC_CMB_FPS);
    for (const wchar_t* s : { L"30", L"60", L"90", L"120" }) SendMessageW(cmbFps, CB_ADDSTRING, 0, (LPARAM)s);

    MakeCtrl(hwnd, L"STATIC", L"关键帧(秒):", SS_LEFT, 0, 452, r + 3, 80, 20);
    HWND cmbKf = MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, 538, r, 92, 160, IDC_CMB_KEYFRAME);
    for (const wchar_t* s : { L"1", L"2", L"3", L"5" }) SendMessageW(cmbKf, CB_ADDSTRING, 0, (LPARAM)s);

    r += 34;
    MakeCtrl(hwnd, L"STATIC", L"视频码率(Mbps):", SS_LEFT, 0, 28, r + 3, 106, 20);
    MakeCtrl(hwnd, L"EDIT", L"15", ES_NUMBER | WS_BORDER | WS_TABSTOP, 0, 138, r, 64, 24, IDC_EDT_BITRATE);

    MakeCtrl(hwnd, L"STATIC", L"输出分辨率:", SS_LEFT, 0, 218, r + 3, 78, 20);
    HWND cmbRes = MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, 298, r, 150, 160, IDC_CMB_RESOLUTION);
    SendMessageW(cmbRes, CB_ADDSTRING, 0, (LPARAM)L"原生分辨率 (100%)");
    SendMessageW(cmbRes, CB_ADDSTRING, 0, (LPARAM)L"1080p (1920x1080)");
    SendMessageW(cmbRes, CB_ADDSTRING, 0, (LPARAM)L"720p (1280x720)");

    MakeCtrl(hwnd, L"STATIC", L"定时保存(秒,0关):", SS_LEFT, 0, 458, r + 3, 112, 20);
    MakeCtrl(hwnd, L"EDIT", L"0", ES_NUMBER | WS_BORDER | WS_TABSTOP, 0, 572, r, 58, 24, IDC_EDT_AUTOSAVE);

    r += 34;
    MakeCtrl(hwnd, L"STATIC", L"编码方式:", SS_LEFT, 0, 28, r + 3, 72, 20);
    HWND cmbCodec = MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, 104, r, 130, 160, IDC_CMB_CODEC);
    SendMessageW(cmbCodec, CB_ADDSTRING, 0, (LPARAM)L"H.264 (AVC)");
    SendMessageW(cmbCodec, CB_ADDSTRING, 0, (LPARAM)L"H.265 (HEVC)");
    SendMessageW(cmbCodec, CB_ADDSTRING, 0, (LPARAM)L"AV1");

    MakeCtrl(hwnd, L"STATIC", L"加速策略:", SS_LEFT, 0, 248, r + 3, 68, 20);
    HWND cmbPref = MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, 318, r, 312, 160, IDC_CMB_ENC_PREF);
    SendMessageW(cmbPref, CB_ADDSTRING, 0, (LPARAM)L"自动硬件加速 (同GPU零拷贝，最低占用)");
    SendMessageW(cmbPref, CB_ADDSTRING, 0, (LPARAM)L"独立/任意硬件加速 (NVENC/QSV/AMF)");
    SendMessageW(cmbPref, CB_ADDSTRING, 0, (LPARAM)L"软件编码 (CPU)");

    r += 34;
    MakeCtrl(hwnd, L"STATIC", L"指定编码器:", SS_LEFT, 0, 28, r + 3, 86, 20);
    MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 118, r, 512, 200, IDC_CMB_ENC_NAME);

    y += 216;

    // 3. Dual Audio Tracks + Mic DSP Group
    MakeCtrl(hwnd, L"BUTTON", L"音频设置 (混音同播 + 独立分轨 + 麦克风轻量 DSP 降噪)", BS_GROUPBOX, 0, 14, y, 632, 168);
    r = y + 24;

    MakeCtrl(hwnd, L"BUTTON", L"系统声音:", BS_AUTOCHECKBOX | WS_TABSTOP, 0, 28, r + 2, 128, 22, IDC_CHK_SYS_AUDIO);
    MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 160, r, 344, 200, IDC_CMB_SYS_DEV);
    MakeCtrl(hwnd, L"STATIC", L"音量%:", SS_LEFT, 0, 514, r + 3, 48, 20);
    MakeCtrl(hwnd, L"EDIT", L"100", ES_NUMBER | WS_BORDER | WS_TABSTOP, 0, 566, r, 64, 24, IDC_EDT_SYS_VOL);

    r += 36;
    MakeCtrl(hwnd, L"BUTTON", L"麦克风:", BS_AUTOCHECKBOX | WS_TABSTOP, 0, 28, r + 2, 128, 22, IDC_CHK_MIC_AUDIO);
    MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 160, r, 344, 200, IDC_CMB_MIC_DEV);
    MakeCtrl(hwnd, L"STATIC", L"音量%:", SS_LEFT, 0, 514, r + 3, 48, 20);
    MakeCtrl(hwnd, L"EDIT", L"100", ES_NUMBER | WS_BORDER | WS_TABSTOP, 0, 566, r, 64, 24, IDC_EDT_MIC_VOL);

    r += 34;
    MakeCtrl(hwnd, L"STATIC", L"高通滤波(Hz,0关):", SS_LEFT, 0, 28, r + 3, 120, 20);
    MakeCtrl(hwnd, L"EDIT", L"80", ES_NUMBER | WS_BORDER | WS_TABSTOP, 0, 152, r, 58, 24, IDC_EDT_MIC_HPF);
    MakeCtrl(hwnd, L"STATIC", L"降噪门限(dB,0关):", SS_LEFT, 0, 226, r + 3, 124, 20);
    MakeCtrl(hwnd, L"EDIT", L"-42", WS_BORDER | WS_TABSTOP, 0, 354, r, 62, 24, IDC_EDT_MIC_GATE);
    MakeCtrl(hwnd, L"STATIC", L"(滤除风扇底噪/键盘声，实时生效)", SS_LEFT, 0, 426, r + 3, 206, 20);

    r += 34;
    MakeCtrl(hwnd, L"STATIC", L"AAC 码率:", SS_LEFT, 0, 28, r + 3, 72, 20);
    HWND cmbAudBr = MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, 102, r, 96, 160, IDC_CMB_AUDIO_BITRATE);
    for (const wchar_t* s : { L"128 kbps", L"160 kbps", L"192 kbps" }) SendMessageW(cmbAudBr, CB_ADDSTRING, 0, (LPARAM)s);

    MakeCtrl(hwnd, L"STATIC", L"音轨模式:", SS_LEFT, 0, 212, r + 3, 68, 20);
    HWND cmbAudMode = MakeCtrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, 282, r, 348, 160, IDC_CMB_AUDIO_MODE);
    SendMessageW(cmbAudMode, CB_ADDSTRING, 0, (LPARAM)L"混音+独立双轨 (3轨: 默认双声同播 + 剪辑分轨)");
    SendMessageW(cmbAudMode, CB_ADDSTRING, 0, (LPARAM)L"仅混合单音轨 (1轨: 系统+麦克风合并播放)");
    SendMessageW(cmbAudMode, CB_ADDSTRING, 0, (LPARAM)L"仅独立双音轨 (2轨: 音轨1系统 / 音轨2麦克风)");

    y += 178;

    // 4. Hotkeys & Save Path Group
    MakeCtrl(hwnd, L"BUTTON", L"全局快捷键与输出文件设置", BS_GROUPBOX, 0, 14, y, 632, 182);
    r = y + 24;

    MakeCtrl(hwnd, L"STATIC", L"保存完整热键:", SS_LEFT, 0, 28, r + 3, 98, 20);
    MakeCtrl(hwnd, HOTKEY_CLASSW, L"", WS_BORDER | WS_TABSTOP, 0, 130, r, 178, 24, IDC_HK_SAVE);

    MakeCtrl(hwnd, L"STATIC", L"快存短片热键:", SS_LEFT, 0, 326, r + 3, 98, 20);
    MakeCtrl(hwnd, HOTKEY_CLASSW, L"", WS_BORDER | WS_TABSTOP, 0, 428, r, 202, 24, IDC_HK_SHORT_SAVE);

    r += 34;
    MakeCtrl(hwnd, L"STATIC", L"启停缓冲热键:", SS_LEFT, 0, 28, r + 3, 98, 20);
    MakeCtrl(hwnd, HOTKEY_CLASSW, L"", WS_BORDER | WS_TABSTOP, 0, 130, r, 178, 24, IDC_HK_TOGGLE);

    MakeCtrl(hwnd, L"STATIC", L"麦克风静音热键:", SS_LEFT, 0, 326, r + 3, 106, 20);
    MakeCtrl(hwnd, HOTKEY_CLASSW, L"", WS_BORDER | WS_TABSTOP, 0, 434, r, 196, 24, IDC_HK_MIC_MUTE);

    r += 34;
    MakeCtrl(hwnd, L"STATIC", L"保存目录:", SS_LEFT, 0, 28, r + 3, 68, 20);
    MakeCtrl(hwnd, L"EDIT", L"", ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 0, 100, r, 444, 24, IDC_EDT_OUTDIR);
    MakeCtrl(hwnd, L"BUTTON", L"浏览...", BS_PUSHBUTTON | WS_TABSTOP, 0, 552, r, 78, 24, IDC_BTN_BROWSE);

    r += 34;
    MakeCtrl(hwnd, L"STATIC", L"文件前缀:", SS_LEFT, 0, 28, r + 3, 68, 20);
    MakeCtrl(hwnd, L"EDIT", L"Replay", ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 0, 100, r, 120, 24, IDC_EDT_PREFIX);
    MakeCtrl(hwnd, L"BUTTON", L"自动按前台游戏建子文件夹", BS_AUTOCHECKBOX | WS_TABSTOP, 0, 232, r + 1, 206, 22, IDC_CHK_GAME_SUBFOLDER);
    MakeCtrl(hwnd, L"STATIC", L"(如 \\Rainbow Six Siege\\)", SS_LEFT, 0, 440, r + 3, 192, 20);

    r += 30;
    MakeCtrl(hwnd, L"BUTTON", L"保存提示音", BS_AUTOCHECKBOX | WS_TABSTOP, 0, 28, r, 102, 22, IDC_CHK_SOUND);
    MakeCtrl(hwnd, L"BUTTON", L"无干扰悬浮提示", BS_AUTOCHECKBOX | WS_TABSTOP, 0, 138, r, 132, 22, IDC_CHK_TOAST);
    MakeCtrl(hwnd, L"BUTTON", L"关闭最小化到托盘", BS_AUTOCHECKBOX | WS_TABSTOP, 0, 280, r, 146, 22, IDC_CHK_TRAY);
    MakeCtrl(hwnd, L"BUTTON", L"打开自动启动缓冲", BS_AUTOCHECKBOX | WS_TABSTOP, 0, 438, r, 180, 22, IDC_CHK_AUTOSTART);

    y += 190;

    // Footer status line
    MakeCtrl(hwnd, L"STATIC", g_app->lastSaveText.c_str(), SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX,
             0, 18, y, 624, 22, IDC_LBL_LAST_SAVE);
}

void ShowTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    const bool running = g_app->engine.IsRunning();
    const bool micMuted = g_app->engine.IsMicMuted();
    const bool startWithWin = ir::IsStartWithWindowsEnabled();

    std::wstring saveText = L"保存完整重放 (" + ir::FormatHotkey(g_app->cfg.saveHotkeyMods, g_app->cfg.saveHotkeyVk) + L")";
    wchar_t shortTextBuf[128];
    swprintf_s(shortTextBuf, L"快速保存 %ds (%ls)",
               g_app->cfg.shortReplayDurationSec,
               ir::FormatHotkey(g_app->cfg.shortSaveHotkeyMods, g_app->cfg.shortSaveHotkeyVk).c_str());

    AppendMenuW(menu, MF_STRING, IDM_TRAY_SHOW, L"打开主界面");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (running ? 0 : MF_GRAYED), IDM_TRAY_SAVE, saveText.c_str());
    AppendMenuW(menu, MF_STRING | (running ? 0 : MF_GRAYED), IDM_TRAY_SAVE_SHORT, shortTextBuf);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_TOGGLE, running ? L"停止重放缓冲" : L"启动重放缓冲");
    AppendMenuW(menu, MF_STRING | (running ? 0 : MF_GRAYED) | (micMuted ? MF_CHECKED : 0), IDM_TRAY_MIC_MUTE, L"麦克风静音");
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPENDIR, L"打开保存目录");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (startWithWin ? MF_CHECKED : 0), IDM_TRAY_START_WITH_WIN, L"开机自启动 (Start with Windows)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"退出 InstantReplay");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_app->hwnd = hwnd;
            BuildControls(hwnd);
            LoadUiFromConfig(hwnd);
            RegisterAppHotkeys(hwnd);
            g_app->toast.Create(GetModuleHandleW(nullptr));

            // Add System Tray Icon
            g_app->nid.cbSize = sizeof(NOTIFYICONDATAW);
            g_app->nid.hWnd = hwnd;
            g_app->nid.uID = 1;
            g_app->nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
            g_app->nid.uCallbackMessage = WM_TRAYICON;
            g_app->nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
            wcsncpy_s(g_app->nid.szTip, L"InstantReplay", _TRUNCATE);
            g_app->trayAdded = Shell_NotifyIconW(NIM_ADD, &g_app->nid) != FALSE;

            g_app->engine.SetSaveCallback([hwnd](const ir::ReplaySaveResult& res) {
                auto* copy = new ir::ReplaySaveResult(res);
                PostMessageW(hwnd, WM_SAVE_FINISHED, 0, reinterpret_cast<LPARAM>(copy));
            });

            SetTimer(hwnd, TIMER_STATS_ID, 500, nullptr);
            UpdateStatusUi(hwnd);

            if (g_app->cfg.autoStartCapture) {
                ToggleEngine(hwnd);
            }
            return 0;
        }

        case WM_SHOWWINDOW: {
            if (wp) {
                SetTimer(hwnd, TIMER_STATS_ID, 500, nullptr);
            } else {
                // Zero UI timer wakeups while minimized/hidden to system tray!
                KillTimer(hwnd, TIMER_STATS_ID);
            }
            return 0;
        }

        case WM_TIMER: {
            if (wp == TIMER_STATS_ID) {
                if (IsWindowVisible(hwnd)) {
                    UpdateStatusUi(hwnd);
                }
            }
            return 0;
        }

        case WM_HOTKEY: {
            if (wp == HOTKEY_ID_SAVE) {
                TriggerSave(hwnd, 0);
            } else if (wp == HOTKEY_ID_SHORT_SAVE) {
                TriggerSave(hwnd, g_app->cfg.shortReplayDurationSec);
            } else if (wp == HOTKEY_ID_TOGGLE) {
                ToggleEngine(hwnd);
            } else if (wp == HOTKEY_ID_MIC_MUTE) {
                ToggleMicMute(hwnd);
            }
            return 0;
        }

        case WM_SAVE_FINISHED: {
            auto* res = reinterpret_cast<ir::ReplaySaveResult*>(lp);
            if (res) {
                if (res->success) {
                    double mb = static_cast<double>(res->fileSizeBytes) / (1024.0 * 1024.0);
                    wchar_t buf[512];
                    swprintf_s(buf, L"已保存 %.1fs 重放 (%.1f MB, %d 音轨, 封装 %.0fms) -> %ls",
                               res->videoDurationSec, mb, res->audioTrackCount,
                               res->saveElapsedMs, res->outputPath.c_str());
                    g_app->lastSaveText = buf;
                    if (g_app->cfg.playSoundOnSave) {
                        PlaySaveChime(true);
                    }
                    if (g_app->cfg.showToast) {
                        const int shownSec = (res->videoDurationSec >= 0.5)
                            ? std::max(1, static_cast<int>(std::lround(res->videoDurationSec)))
                            : std::max(1, res->requestedDurationSec);
                        std::wstring toastMsg = L"Saved " + std::to_wstring(shownSec) + L"s";
                        if (!res->gameName.empty()) {
                            toastMsg += L" \u00B7 " + res->gameName;
                        }
                        g_app->toast.Show(toastMsg, ir::ToastTone::Success, 2500);
                    } else {
                        ShowTrayBalloon(L"重放保存成功", buf, NIIF_INFO);
                    }
                } else {
                    g_app->lastSaveText = L"保存失败: " + res->errorMessage;
                    if (g_app->cfg.playSoundOnSave) {
                        PlaySaveChime(false);
                    }
                    if (g_app->cfg.showToast) {
                        g_app->toast.Show(L"Save failed \u00B7 " + res->errorMessage, ir::ToastTone::Error, 2500);
                    } else {
                        ShowTrayBalloon(L"重放保存失败", res->errorMessage, NIIF_ERROR);
                    }
                }
                delete res;
                UpdateStatusUi(hwnd);
            }
            return 0;
        }

        case WM_TRAYICON: {
            if (lp == WM_LBUTTONDBLCLK) {
                ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
                UpdateStatusUi(hwnd);
            } else if (lp == WM_RBUTTONUP) {
                ShowTrayMenu(hwnd);
            }
            return 0;
        }

        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);

            if (id == IDC_CMB_CODEC && code == CBN_SELCHANGE) {
                int sel = std::clamp((int)SendMessageW(GetDlgItem(hwnd, IDC_CMB_CODEC), CB_GETCURSEL, 0, 0), 0, 2);
                PopulateEncoderCombo(hwnd, static_cast<ir::VideoCodec>(sel), L"");
                return 0;
            }
            if ((id == IDC_EDT_SYS_VOL || id == IDC_EDT_MIC_VOL) && code == EN_CHANGE && g_app->engine.IsRunning()) {
                int sv = std::clamp(GetEditInt(hwnd, IDC_EDT_SYS_VOL, 100), 0, 200);
                int mv = std::clamp(GetEditInt(hwnd, IDC_EDT_MIC_VOL, 100), 0, 200);
                g_app->engine.UpdateAudioVolumes(sv, mv);
                return 0;
            }
            if ((id == IDC_EDT_MIC_HPF || id == IDC_EDT_MIC_GATE) && code == EN_CHANGE && g_app->engine.IsRunning()) {
                int hpf = std::clamp(GetEditInt(hwnd, IDC_EDT_MIC_HPF, 80), 0, 300);
                int gate = std::clamp(GetEditInt(hwnd, IDC_EDT_MIC_GATE, -42), -80, 0);
                g_app->engine.UpdateMicDsp(hpf, gate);
                return 0;
            }

            switch (id) {
                case IDC_BTN_TOGGLE:
                case IDM_TRAY_TOGGLE:
                    ToggleEngine(hwnd);
                    break;
                case IDC_BTN_SAVE_NOW:
                case IDM_TRAY_SAVE:
                    TriggerSave(hwnd, 0);
                    break;
                case IDC_BTN_SAVE_SHORT:
                case IDM_TRAY_SAVE_SHORT:
                    TriggerSave(hwnd, g_app->cfg.shortReplayDurationSec);
                    break;
                case IDM_TRAY_MIC_MUTE:
                    ToggleMicMute(hwnd);
                    break;
                case IDM_TRAY_START_WITH_WIN: {
                    const bool target = !ir::IsStartWithWindowsEnabled();
                    if (ir::SetStartWithWindowsEnabled(target)) {
                        g_app->lastSaveText = target ? L"已开启 Windows 开机自启动。" : L"已关闭 Windows 开机自启动。";
                        if (g_app->cfg.showToast) {
                            g_app->toast.Show(target ? L"Start with Windows: ON" : L"Start with Windows: OFF",
                                              ir::ToastTone::Info, 1800);
                        }
                    } else {
                        g_app->lastSaveText = L"修改开机自启动注册表项失败。";
                    }
                    UpdateStatusUi(hwnd);
                    break;
                }
                case IDC_BTN_OPEN_DIR:
                case IDM_TRAY_OPENDIR: {
                    ReadConfigFromUi(hwnd);
                    CreateDirectoryW(g_app->cfg.outputDir.c_str(), nullptr);
                    ShellExecuteW(hwnd, L"open", g_app->cfg.outputDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    break;
                }
                case IDC_BTN_BROWSE:
                    BrowseOutputFolder(hwnd);
                    break;
                case IDC_BTN_APPLY: {
                    bool wasRunning = g_app->engine.IsRunning();
                    ReadConfigFromUi(hwnd);
                    ir::SaveConfig(g_app->cfg);
                    RegisterAppHotkeys(hwnd);
                    if (wasRunning) {
                        std::wstring err;
                        if (!g_app->engine.Start(g_app->cfg, err)) {
                            MessageBoxW(hwnd, err.c_str(), L"重新应用配置失败", MB_ICONERROR | MB_OK);
                            g_app->lastSaveText = L"配置重启失败: " + err;
                        } else {
                            g_app->lastSaveText = L"配置已保存并生效！";
                        }
                    } else {
                        g_app->lastSaveText = L"配置已保存。";
                    }
                    UpdateStatusUi(hwnd);
                    break;
                }
                case IDM_TRAY_SHOW:
                    ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                    UpdateStatusUi(hwnd);
                    break;
                case IDM_TRAY_EXIT:
                    g_app->reallyExiting = true;
                    DestroyWindow(hwnd);
                    break;
            }
            return 0;
        }

        case WM_CLOSE: {
            ReadConfigFromUi(hwnd);
            ir::SaveConfig(g_app->cfg);
            if (g_app->cfg.minimizeToTray && !g_app->reallyExiting) {
                ShowWindow(hwnd, SW_HIDE);
                if (g_app->engine.IsRunning()) {
                    ShowTrayBalloon(L"InstantReplay 已最小化到托盘",
                                    L"后台持续低占用缓冲中，按 " +
                                        ir::FormatHotkey(g_app->cfg.saveHotkeyMods, g_app->cfg.saveHotkeyVk) +
                                        L" 保存重放。",
                                    NIIF_INFO);
                }
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;
        }

        case WM_DESTROY: {
            KillTimer(hwnd, TIMER_STATS_ID);
            UnregisterHotKey(hwnd, HOTKEY_ID_SAVE);
            UnregisterHotKey(hwnd, HOTKEY_ID_SHORT_SAVE);
            UnregisterHotKey(hwnd, HOTKEY_ID_TOGGLE);
            UnregisterHotKey(hwnd, HOTKEY_ID_MIC_MUTE);
            g_app->toast.Destroy();
            g_app->engine.Stop();
            if (g_app->trayAdded) {
                Shell_NotifyIconW(NIM_DELETE, &g_app->nid);
                g_app->trayAdded = false;
            }
            if (g_app->font) DeleteObject(g_app->font);
            if (g_app->fontBold) DeleteObject(g_app->fontBold);
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR lpCmdLine, int nCmdShow) {
    ir::EnablePerMonitorV2Dpi();

    // Single instance guard
    HANDLE singleMutex = CreateMutexW(nullptr, TRUE, L"Local\\InstantReplay_SingleInstance_Mutex");
    if (singleMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(kWndClass, nullptr);
        if (existing) {
            ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
        }
        CloseHandle(singleMutex);
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    MFStartup(MF_VERSION);

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_WIN95_CLASSES | ICC_HOTKEY_CLASS | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    AppState app;
    g_app = &app;
    app.cfg = ir::LoadConfig();

    HDC screenDc = GetDC(nullptr);
    app.dpi = screenDc ? GetDeviceCaps(screenDc, LOGPIXELSX) : 96;
    if (screenDc) ReleaseDC(nullptr, screenDc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW);
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rc{ 0, 0, S(660), S(752) };
    AdjustWindowRectEx(&rc, style, FALSE, 0);

    HWND hwnd = CreateWindowExW(
        0, kWndClass, L"InstantReplay - 轻量级即时重放录制工具",
        style, CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInst, nullptr);

    if (hwnd) {
        const bool startMinimized = (lpCmdLine && wcsstr(lpCmdLine, L"--minimized") != nullptr);
        if (startMinimized && app.cfg.minimizeToTray) {
            ShowWindow(hwnd, SW_HIDE);
        } else {
            ShowWindow(hwnd, nCmdShow);
            UpdateWindow(hwnd);
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(hwnd, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }

    g_app = nullptr;
    MFShutdown();
    CoUninitialize();
    if (singleMutex) CloseHandle(singleMutex);
    return 0;
}

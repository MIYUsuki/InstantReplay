#include "audio_capture.hpp"
#include "config.hpp"
#include "dxgi_capture.hpp"
#include "replay_engine.hpp"
#include "ring_buffer.hpp"

#include <mfapi.h>
#include <mfreadwrite.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace {

constexpr double kTwoPi = 6.28318530717958647692;

double MeasureStereoRms(const std::vector<float>& stereo, size_t startFrame, size_t endFrame) {
    if (endFrame <= startFrame) return 0.0;
    double sumSq = 0.0;
    size_t count = 0;
    for (size_t f = startFrame; f < endFrame; ++f) {
        const double l = stereo[f * 2];
        const double r = stereo[f * 2 + 1];
        sumSq += 0.5 * (l * l + r * r);
        ++count;
    }
    return count > 0 ? std::sqrt(sumSq / static_cast<double>(count)) : 0.0;
}

bool TestMicDsp() {
    printf("\n=== UNIT TEST: Mic HPF + Noise Gate + Smooth Mute DSP ===\n");
    constexpr int kRate = 48000;

    // 1. High-pass filter at 80 Hz: strongly attenuates 25 Hz rumble, preserves 500 Hz voice.
    {
        ir::MicDspProcessor dsp(kRate);
        dsp.Configure(80, 0); // HPF=80 Hz, noise gate disabled

        const size_t frames = kRate / 2; // 500 ms
        std::vector<float> lowTone(frames * 2);
        for (size_t i = 0; i < frames; ++i) {
            float s = static_cast<float>(0.5 * std::sin(kTwoPi * 25.0 * static_cast<double>(i) / kRate));
            lowTone[i * 2] = s;
            lowTone[i * 2 + 1] = s;
        }
        const double inLowRms = MeasureStereoRms(lowTone, frames / 2, frames);
        dsp.ProcessStereoInPlace(lowTone.data(), frames);
        const double outLowRms = MeasureStereoRms(lowTone, frames / 2, frames);
        const double lowAttenDb = 20.0 * std::log10((outLowRms + 1e-12) / (inLowRms + 1e-12));

        dsp.Reset();
        std::vector<float> voiceTone(frames * 2);
        for (size_t i = 0; i < frames; ++i) {
            float s = static_cast<float>(0.5 * std::sin(kTwoPi * 500.0 * static_cast<double>(i) / kRate));
            voiceTone[i * 2] = s;
            voiceTone[i * 2 + 1] = s;
        }
        const double inVoiceRms = MeasureStereoRms(voiceTone, frames / 2, frames);
        dsp.ProcessStereoInPlace(voiceTone.data(), frames);
        const double outVoiceRms = MeasureStereoRms(voiceTone, frames / 2, frames);
        const double voiceGainDb = 20.0 * std::log10((outVoiceRms + 1e-12) / (inVoiceRms + 1e-12));

        printf("  HPF 80Hz: 25Hz=%.2f dB, 500Hz=%.2f dB\n", lowAttenDb, voiceGainDb);
        if (lowAttenDb > -15.0 || voiceGainDb < -0.5) {
            printf("  FAIL: HPF frequency response out of bounds\n");
            return false;
        }
    }

    // 2. RMS Noise Gate (-42 dB): blocks -56 dB fan floor, opens for -12 dB speech, closes smoothly after hold+release.
    {
        ir::MicDspProcessor dsp(kRate);
        dsp.Configure(80, -42);

        const size_t quietFrames = kRate / 4; // 250 ms quiet floor (-56 dB ~ 0.00158 amp)
        std::vector<float> quietBuf(quietFrames * 2);
        for (size_t i = 0; i < quietFrames; ++i) {
            float s = static_cast<float>(0.00158 * std::sin(kTwoPi * 300.0 * static_cast<double>(i) / kRate));
            quietBuf[i * 2] = s;
            quietBuf[i * 2 + 1] = s;
        }
        dsp.ProcessStereoInPlace(quietBuf.data(), quietFrames);
        const double quietOutRms = MeasureStereoRms(quietBuf, quietFrames / 2, quietFrames);
        const double gainDuringQuiet = dsp.GetCurrentGateGain();

        const size_t loudFrames = kRate / 4; // 250 ms speech (-12 dB ~ 0.25 amp)
        std::vector<float> loudBuf(loudFrames * 2);
        for (size_t i = 0; i < loudFrames; ++i) {
            float s = static_cast<float>(0.25 * std::sin(kTwoPi * 400.0 * static_cast<double>(i) / kRate));
            loudBuf[i * 2] = s;
            loudBuf[i * 2 + 1] = s;
        }
        dsp.ProcessStereoInPlace(loudBuf.data(), loudFrames);
        const double loudOutRms = MeasureStereoRms(loudBuf, loudFrames / 2, loudFrames);
        const double gainDuringSpeech = dsp.GetCurrentGateGain();

        // 800 ms return to quiet floor (120 ms hold + 680 ms release) -> gate must close smoothly.
        const size_t tailFrames = static_cast<size_t>(kRate * 0.8);
        std::vector<float> tailBuf(tailFrames * 2);
        for (size_t i = 0; i < tailFrames; ++i) {
            float s = static_cast<float>(0.00158 * std::sin(kTwoPi * 300.0 * static_cast<double>(i) / kRate));
            tailBuf[i * 2] = s;
            tailBuf[i * 2 + 1] = s;
        }
        dsp.ProcessStereoInPlace(tailBuf.data(), tailFrames);
        const double gainAfterRelease = dsp.GetCurrentGateGain();

        printf("  NoiseGate -42dB: quietGain=%.4f (rms=%.6f), speechGain=%.4f (rms=%.4f), closedGain=%.4f\n",
               gainDuringQuiet, quietOutRms, gainDuringSpeech, loudOutRms, gainAfterRelease);
        if (gainDuringQuiet > 0.02 || quietOutRms > 0.0001 ||
            gainDuringSpeech < 0.95 || loudOutRms < 0.14 ||
            gainAfterRelease > 0.05) {
            printf("  FAIL: Noise gate state transitions invalid\n");
            return false;
        }
    }

    // 3. Noise Gate disabled (0 dB) + Smooth Mute ramp.
    {
        ir::MicDspProcessor dsp(kRate);
        dsp.Configure(0, 0);
        const size_t frames = kRate / 10; // 100 ms
        std::vector<float> buf(frames * 2, 0.25f);
        dsp.SetMuted(true);
        dsp.ProcessStereoInPlace(buf.data(), frames);
        const double mutedTailRms = MeasureStereoRms(buf, frames / 2, frames);
        const double muteGain = dsp.GetCurrentMuteGain();

        dsp.SetMuted(false);
        std::fill(buf.begin(), buf.end(), 0.25f);
        dsp.ProcessStereoInPlace(buf.data(), frames);
        const double unmutedTailRms = MeasureStereoRms(buf, frames / 2, frames);

        printf("  SmoothMute: mutedTailRms=%.6f (gain=%.4f), unmutedTailRms=%.4f\n",
               mutedTailRms, muteGain, unmutedTailRms);
        if (mutedTailRms > 1e-4 || muteGain > 1e-4 || unmutedTailRms < 0.24) {
            printf("  FAIL: Smooth mute ramp failed\n");
            return false;
        }
    }

    printf("  PASS\n");
    return true;
}

bool TestGameSubfolder() {
    printf("\n=== UNIT TEST: Game Detection, Sanitization & Subfolder Deduplication ===\n");

    auto checkEq = [](const char* label, const std::wstring& actual, const std::wstring& expected) -> bool {
        if (actual != expected) {
            printf("  FAIL [%s]: got='%s' expected='%s'\n",
                   label, ir::WideToUtf8(actual).c_str(), ir::WideToUtf8(expected).c_str());
            return false;
        }
        return true;
    };

    bool ok = true;
    ok &= checkEq("R6 exe", ir::ResolveGameNameFromProcessAndTitle(L"C:\\Games\\RainbowSix_DX12.exe", L""), L"Rainbow Six Siege");
    ok &= checkEq("R6 Vulkan", ir::ResolveGameNameFromProcessAndTitle(L"RainbowSix_Vulkan.exe", L""), L"Rainbow Six Siege");
    ok &= checkEq("Apex exe", ir::ResolveGameNameFromProcessAndTitle(L"r5apex_dx12.exe", L""), L"Apex Legends");
    ok &= checkEq("Overwatch exe", ir::ResolveGameNameFromProcessAndTitle(L"Overwatch.exe", L""), L"Overwatch");
    ok &= checkEq("Anti-cheat R6 title fallback", ir::ResolveGameNameFromProcessAndTitle(L"", L"Tom Clancy's Rainbow Six Siege"), L"Rainbow Six Siege");
    ok &= checkEq("Anti-cheat Apex title fallback", ir::ResolveGameNameFromProcessAndTitle(L"", L"Apex Legends"), L"Apex Legends");
    ok &= checkEq("UE Shipping suffix strip", ir::ResolveGameNameFromProcessAndTitle(L"ReadyOrNot-Win64-Shipping.exe", L""), L"ReadyOrNot");
    ok &= checkEq("Illegal char sanitization", ir::SanitizePathSegment(L"  My:Bad*Game/Name? <1>.. "), L"My Bad Game Name 1");
    ok &= checkEq("Reserved Windows device name", ir::SanitizePathSegment(L"CON"), L"CON_Game");
    ok &= checkEq("Shell process ignored", ir::ResolveGameNameFromProcessAndTitle(L"explorer.exe", L"Program Manager"), L"");
    ok &= checkEq("Self process ignored", ir::ResolveGameNameFromProcessAndTitle(L"InstantReplay.exe", L"InstantReplay"), L"");

    // Subfolder routing & double-nesting prevention
    ok &= checkEq("Append game subfolder",
                  ir::ResolveOutputDirectory(L"D:\\Videos\\InstantReplay", L"Rainbow Six Siege", true),
                  L"D:\\Videos\\InstantReplay\\Rainbow Six Siege");
    ok &= checkEq("No double-nesting (exact)",
                  ir::ResolveOutputDirectory(L"D:\\Videos\\InstantReplay\\Rainbow Six Siege", L"Rainbow Six Siege", true),
                  L"D:\\Videos\\InstantReplay\\Rainbow Six Siege");
    ok &= checkEq("No double-nesting (case + trailing slash)",
                  ir::ResolveOutputDirectory(L"D:\\Videos\\InstantReplay\\rainbow six siege\\", L"Rainbow Six Siege", true),
                  L"D:\\Videos\\InstantReplay\\rainbow six siege");
    ok &= checkEq("Disabled auto subfolder",
                  ir::ResolveOutputDirectory(L"D:\\Videos\\InstantReplay", L"Rainbow Six Siege", false),
                  L"D:\\Videos\\InstantReplay");

    if (ok) printf("  PASS\n");
    return ok;
}

bool TestRingBufferSlicing() {
    printf("\n=== UNIT TEST: Short-Duration Ring-Buffer Slicing (GOP-Aligned) ===\n");
    ir::PacketRingBuffer videoRing(true);
    ir::PacketRingBuffer audioRing(false);
    videoRing.SetMaxDurationSec(30);
    audioRing.SetMaxDurationSec(30);

    constexpr int kFps = 30;
    constexpr int kGopSec = 2;
    constexpr int64_t kFrameDur = 10'000'000LL / kFps;
    constexpr int64_t kBasePts = 1'000'000'000LL; // 100s monotonic offset

    // Push 30 seconds of video (keyframes at 0s, 2s, 4s, ..., 28s; last frame at 29.967s)
    for (int f = 0; f < 30 * kFps; ++f) {
        ir::EncodedPacket pkt;
        pkt.data.resize(64, static_cast<uint8_t>(f & 0xFF));
        pkt.pts100ns = kBasePts + static_cast<int64_t>(f) * kFrameDur;
        pkt.duration100ns = kFrameDur;
        pkt.isKeyframe = (f % (kFps * kGopSec) == 0);
        videoRing.Push(std::move(pkt));
    }

    // Push 30 seconds of synthetic AAC packets (~21.333ms each)
    constexpr int64_t kAacDur = 213'333LL;
    for (int64_t t = 0; t < 300'000'000LL; t += kAacDur) {
        ir::EncodedPacket pkt;
        pkt.data.resize(32, 0xAA);
        pkt.pts100ns = kBasePts + t;
        pkt.duration100ns = kAacDur;
        pkt.isKeyframe = true;
        audioRing.Push(std::move(pkt));
    }

    // Slice last 15s: latest ~ 29.967s, targetStart ~ 14.967s -> must snap to keyframe at 14.0s!
    int64_t start15 = 0, end15 = 0;
    auto slice15 = videoRing.SnapshotVideo(15, start15, end15);
    const double relStart15 = static_cast<double>(start15 - kBasePts) / 10'000'000.0;
    const double dur15 = static_cast<double>(end15 - start15) / 10'000'000.0;
    auto audio15 = audioRing.SnapshotRange(start15 - 600'000LL, end15);

    printf("  15s slice: packets=%zu, firstIsKey=%d, startOffset=%.2fs, span=%.2fs, audioPkts=%zu\n",
           slice15.size(), slice15.empty() ? 0 : (slice15.front().isKeyframe ? 1 : 0),
           relStart15, dur15, audio15.size());

    if (slice15.empty() || !slice15.front().isKeyframe ||
        std::fabs(relStart15 - 14.0) > 0.05 || dur15 < 15.0 || dur15 > 17.0 ||
        audio15.empty()) {
        printf("  FAIL: 15s GOP slice mismatch\n");
        return false;
    }

    // Slice last 5s: targetStart ~ 24.967s -> must snap to keyframe at 24.0s!
    int64_t start5 = 0, end5 = 0;
    auto slice5 = videoRing.SnapshotVideo(5, start5, end5);
    const double relStart5 = static_cast<double>(start5 - kBasePts) / 10'000'000.0;
    printf("  5s slice:  packets=%zu, firstIsKey=%d, startOffset=%.2fs\n",
           slice5.size(), slice5.empty() ? 0 : (slice5.front().isKeyframe ? 1 : 0), relStart5);
    if (slice5.empty() || !slice5.front().isKeyframe || std::fabs(relStart5 - 24.0) > 0.05) {
        printf("  FAIL: 5s GOP slice mismatch\n");
        return false;
    }

    // Slice full 30s -> starts at keyframe 0.0s.
    int64_t start30 = 0, end30 = 0;
    auto slice30 = videoRing.SnapshotVideo(30, start30, end30);
    const double relStart30 = static_cast<double>(start30 - kBasePts) / 10'000'000.0;
    if (slice30.empty() || !slice30.front().isKeyframe || std::fabs(relStart30) > 0.05) {
        printf("  FAIL: 30s full slice mismatch\n");
        return false;
    }

    // Zero/negative duration safely returns empty.
    int64_t s0 = 0, e0 = 0;
    if (!videoRing.SnapshotVideo(0, s0, e0).empty()) {
        printf("  FAIL: zero duration should return empty\n");
        return false;
    }

    printf("  PASS\n");
    return true;
}

bool TestDxgiSurfaceAndReconnectHelpers() {
    printf("\n=== UNIT TEST: Dynamic Resolution/HDR Detection & Audio Reconnect Backoff ===\n");
    const ir::CaptureSurfaceSpec sdr1440{ 2560, 1440, DXGI_FORMAT_B8G8R8A8_UNORM };
    const ir::CaptureSurfaceSpec sdr1080{ 1920, 1080, DXGI_FORMAT_B8G8R8A8_UNORM };
    const ir::CaptureSurfaceSpec hdrFp16{ 2560, 1440, DXGI_FORMAT_R16G16B16A16_FLOAT };
    const ir::CaptureSurfaceSpec hdr10{ 2560, 1440, DXGI_FORMAT_R10G10B10A2_UNORM };
    const ir::CaptureSurfaceSpec invalidZero{ 0, 1080, DXGI_FORMAT_B8G8R8A8_UNORM };
    const ir::CaptureSurfaceSpec invalidFmt{ 1920, 1080, DXGI_FORMAT_UNKNOWN };

    bool ok = true;
    ok &= !ir::NeedsCaptureSurfaceRebuild(sdr1440, sdr1440);
    ok &= ir::NeedsCaptureSurfaceRebuild(sdr1440, sdr1080);
    ok &= ir::NeedsCaptureSurfaceRebuild(sdr1080, sdr1440);
    ok &= ir::NeedsCaptureSurfaceRebuild(sdr1440, hdrFp16);
    ok &= ir::NeedsCaptureSurfaceRebuild(sdr1440, hdr10);
    ok &= !ir::NeedsCaptureSurfaceRebuild(sdr1440, invalidZero);
    ok &= !ir::NeedsCaptureSurfaceRebuild(sdr1440, invalidFmt);

    ok &= (ir::InferInputColorSpace(DXGI_FORMAT_B8G8R8A8_UNORM, false) == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    ok &= (ir::InferInputColorSpace(DXGI_FORMAT_R16G16B16A16_FLOAT, false) == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    ok &= (ir::InferInputColorSpace(DXGI_FORMAT_R10G10B10A2_UNORM, true) == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    ok &= (ir::InferInputColorSpace(DXGI_FORMAT_R10G10B10A2_UNORM, false) == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);

    // Backoff schedule check
    int prev = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        int ms = ir::ComputeAudioReconnectBackoffMs(attempt);
        ok &= (ms >= prev && ms >= 100 && ms <= 2000);
        prev = ms;
    }

    printf("  %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool TestConfigAndHotkeys() {
    printf("\n=== UNIT TEST: Hotkey Parser & INI Config Round-Trip ===\n");
    UINT mods = 0, vk = 0;
    bool ok = true;
    ok &= ir::ParseHotkey(L"Alt+F11", mods, vk) && mods == MOD_ALT && vk == VK_F11;
    ok &= (ir::FormatHotkeyIni(mods, vk) == L"Alt+F11");
    ok &= ir::ParseHotkey(L"Ctrl + Shift + M", mods, vk) && mods == (MOD_CONTROL | MOD_SHIFT) && vk == 'M';
    ok &= ir::ParseHotkey(L"", mods, vk) && mods == 0 && vk == 0;

    auto tmpIni = std::filesystem::temp_directory_path() / L"instantreplay_unit_test.ini";
    std::error_code ec;
    std::filesystem::remove(tmpIni, ec);

    ir::AppConfig orig;
    orig.replayDurationSec = 45;
    orig.shortReplayDurationSec = 12;
    orig.micHpfHz = 95;
    orig.micNoiseGateDb = -38;
    orig.shortSaveHotkeyMods = MOD_CONTROL | MOD_ALT;
    orig.shortSaveHotkeyVk = VK_F12;
    orig.micMuteHotkeyMods = MOD_ALT;
    orig.micMuteHotkeyVk = 'M';
    orig.autoGameSubfolder = false;
    orig.showToast = false;
    orig.outputDir = L"C:\\Captures\\TestDir";

    ok &= ir::SaveConfigToPath(orig, tmpIni.wstring());
    ir::AppConfig loaded = ir::LoadConfigFromPath(tmpIni.wstring());
    std::filesystem::remove(tmpIni, ec);

    ok &= (loaded.replayDurationSec == 45);
    ok &= (loaded.shortReplayDurationSec == 12);
    ok &= (loaded.micHpfHz == 95);
    ok &= (loaded.micNoiseGateDb == -38);
    ok &= (loaded.shortSaveHotkeyMods == (MOD_CONTROL | MOD_ALT) && loaded.shortSaveHotkeyVk == VK_F12);
    ok &= (loaded.micMuteHotkeyMods == MOD_ALT && loaded.micMuteHotkeyVk == 'M');
    ok &= (loaded.autoGameSubfolder == false);
    ok &= (loaded.showToast == false);
    ok &= (loaded.outputDir == L"C:\\Captures\\TestDir");

    printf("  %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool VerifyMp4File(const std::wstring& path, int expectedAudioStreams, int& outAudioStreams, int& outVideoFrames) {
    outAudioStreams = 0;
    outVideoFrames = 0;

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 1);
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);

    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &reader);
    if (FAILED(hr)) {
        printf("  MFCreateSourceReaderFromURL failed: 0x%08X\n", (unsigned)hr);
        return false;
    }

    DWORD videoIdx = MAXDWORD;
    std::vector<DWORD> audioIdxs;

    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> mt;
        hr = reader->GetNativeMediaType(i, 0, &mt);
        if (FAILED(hr)) break;
        GUID major{};
        mt->GetGUID(MF_MT_MAJOR_TYPE, &major);
        if (major == MFMediaType_Video) {
            UINT32 w = 0, h = 0;
            MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h);
            printf("  Stream %u: VIDEO %ux%u\n", i, w, h);
            videoIdx = i;
        } else if (major == MFMediaType_Audio) {
            UINT32 rate = 0, ch = 0;
            mt->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
            mt->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
            printf("  Stream %u: AUDIO %uHz %uch\n", i, rate, ch);
            audioIdxs.push_back(i);
            outAudioStreams++;
        }
    }

    if (videoIdx == MAXDWORD || outAudioStreams != expectedAudioStreams) return false;

    // Decode video frames
    ComPtr<IMFMediaType> nv12Out;
    MFCreateMediaType(&nv12Out);
    nv12Out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    nv12Out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    reader->SetCurrentMediaType(videoIdx, nullptr, nv12Out.Get());

    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(videoIdx, TRUE);
    for (int k = 0; k < 100; ++k) {
        DWORD sIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(videoIdx, 0, &sIdx, &flags, &ts, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (sample) outVideoFrames++;
    }

    // Decode EVERY audio track to PCM to confirm every track (including mixed Track 1) is valid
    for (size_t a = 0; a < audioIdxs.size(); ++a) {
        ComPtr<IMFMediaType> pcmOut;
        MFCreateMediaType(&pcmOut);
        pcmOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        pcmOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        hr = reader->SetCurrentMediaType(audioIdxs[a], nullptr, pcmOut.Get());
        if (FAILED(hr)) {
            printf("  Audio track %zu PCM decode setup failed: 0x%08X\n", a, (unsigned)hr);
            return false;
        }

        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection(audioIdxs[a], TRUE);
        PROPVARIANT zero{};
        zero.vt = VT_I8;
        zero.hVal.QuadPart = 0;
        reader->SetCurrentPosition(GUID_NULL, zero);

        int count = 0;
        for (int k = 0; k < 150; ++k) {
            DWORD sIdx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            hr = reader->ReadSample(audioIdxs[a], 0, &sIdx, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
            if (sample) count++;
        }
        printf("  Audio track %zu decoded PCM packets: %d\n", a, count);
        if (count < 10) return false;
    }

    return outVideoFrames > 10;
}

bool RunAudioModeCase(const char* label, ir::AudioTrackMode mode, int expectedAudioTracks,
                      const std::wstring& outFile, bool forceWgc = false, int durationOverride = 0) {
    printf("\n=== E2E TEST CASE: %s ===\n", label);
    ir::AppConfig cfg;
    cfg.replayDurationSec = 5;
    cfg.shortReplayDurationSec = 2;
    cfg.fps = 60;
    cfg.keyframeIntervalSec = 1;
    cfg.videoBitrateMbps = 12;
    cfg.audioBitrateKbps = 192;
    cfg.codec = ir::VideoCodec::H264;
    cfg.encoderPref = ir::EncoderPreference::AutoHardware;
    cfg.resolution = ir::OutputResolution::P1080;
    cfg.audioTrackMode = mode;
    cfg.enableSystemAudio = true;
    cfg.enableMicAudio = true;
    cfg.micHpfHz = 80;
    cfg.micNoiseGateDb = -42;

    ir::ReplayEngine engine;
    std::wstring err;
    if (!engine.Start(cfg, err, forceWgc)) {
        printf("  Start FAILED: %s\n", ir::WideToUtf8(err).c_str());
        return false;
    }

    Sleep(2500);
    auto st = engine.GetStats();
    printf("  Running: Enc=%s (HW=%d ZC=%d WGC=%d) | CapFPS=%.1f EncFPS=%.1f\n",
           ir::WideToUtf8(st.activeEncoderName).c_str(), st.isHardwareEncoder, st.isZeroCopyGpu, st.isWgcCapture,
           st.captureFps, st.encodedFps);
    auto saveRes = engine.SaveReplaySync(outFile, durationOverride);
    engine.Stop();

    if (!saveRes.success) {
        printf("  Save FAILED: %s\n", ir::WideToUtf8(saveRes.errorMessage).c_str());
        return false;
    }
    printf("  Save OK: Size=%llu bytes | Dur=%.2fs | SaveTime=%.1fms | AudioTracks=%d\n",
           (unsigned long long)saveRes.fileSizeBytes, saveRes.videoDurationSec,
           saveRes.saveElapsedMs, saveRes.audioTrackCount);

    int aStreams = 0, vFrames = 0;
    bool ok = VerifyMp4File(outFile, expectedAudioTracks, aStreams, vFrames);
    printf("  Verify: %s (audioStreams=%d/%d, decodedVideoFrames=%d)\n",
           ok ? "PASS" : "FAIL", aStreams, expectedAudioTracks, vFrames);

    std::error_code ec;
    std::filesystem::remove(outFile, ec);
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    ir::EnablePerMonitorV2Dpi();
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    bool unitOnly = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--unit-only") == 0) {
            unitOnly = true;
        }
    }

    const bool u1 = TestMicDsp();
    const bool u2 = TestGameSubfolder();
    const bool u3 = TestRingBufferSlicing();
    const bool u4 = TestDxgiSurfaceAndReconnectHelpers();
    const bool u5 = TestConfigAndHotkeys();
    const bool allUnitsOk = u1 && u2 && u3 && u4 && u5;

    if (unitOnly) {
        printf("\nUNIT SUMMARY: MicDsp=%d GameSubfolder=%d RingSlice=%d DxgiHdr=%d Config=%d\n",
               u1, u2, u3, u4, u5);
        MFShutdown();
        CoUninitialize();
        return allUnitsOk ? 0 : 1;
    }

    auto outDir = std::filesystem::temp_directory_path() / L"InstantReplay_Test";
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);

    const bool e1 = RunAudioModeCase("MixPlusDual (3 audio tracks: Mix + Sys + Mic + Mic DSP)",
                                     ir::AudioTrackMode::MixPlusDual, 3,
                                     (outDir / L"test_mix_plus_dual.mp4").wstring());
    const bool e2 = RunAudioModeCase("MixOnly (1 audio track: Mix)",
                                     ir::AudioTrackMode::MixOnly, 1,
                                     (outDir / L"test_mix_only.mp4").wstring());
    const bool e3 = RunAudioModeCase("DualOnly (2 audio tracks: Sys + Mic)",
                                     ir::AudioTrackMode::DualOnly, 2,
                                     (outDir / L"test_dual_only.mp4").wstring());
    const bool e4 = RunAudioModeCase("WGC Fallback + Short-Clip Slice (2s)",
                                     ir::AudioTrackMode::MixPlusDual, 3,
                                     (outDir / L"test_wgc_fallback.mp4").wstring(), true, 2);

    printf("\nSUMMARY: Unit=%d (MicDsp=%d GameSub=%d RingSlice=%d DxgiHdr=%d Cfg=%d) | E2E: MixPlusDual=%d MixOnly=%d DualOnly=%d WGC=%d\n",
           allUnitsOk, u1, u2, u3, u4, u5, e1, e2, e3, e4);

    MFShutdown();
    CoUninitialize();
    return (allUnitsOk && e1 && e2 && e3 && e4) ? 0 : 1;
}

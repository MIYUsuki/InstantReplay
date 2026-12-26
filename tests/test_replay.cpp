#include "replay_engine.hpp"

#include <mfapi.h>
#include <mfreadwrite.h>
#include <cstdio>
#include <filesystem>

static bool VerifyMp4File(const std::wstring& path, int expectedAudioStreams, int& outAudioStreams, int& outVideoFrames) {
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

static bool RunAudioModeCase(const char* label, ir::AudioTrackMode mode, int expectedAudioTracks,
                             const std::wstring& outFile, bool forceWgc = false) {
    printf("\n=== TEST CASE: %s ===\n", label);
    ir::AppConfig cfg;
    cfg.replayDurationSec = 5;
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
    auto saveRes = engine.SaveReplaySync(outFile);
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

int main() {
    ir::EnablePerMonitorV2Dpi();
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    std::filesystem::create_directories(L"d:\\ANTIGRAVITY\\InstantReplay\\build");

    bool ok1 = RunAudioModeCase("MixPlusDual (3 audio tracks: Mix + Sys + Mic)",
                                ir::AudioTrackMode::MixPlusDual, 3,
                                L"d:\\ANTIGRAVITY\\InstantReplay\\build\\test_mix_plus_dual.mp4");
    bool ok2 = RunAudioModeCase("MixOnly (1 audio track: Mix)",
                                ir::AudioTrackMode::MixOnly, 1,
                                L"d:\\ANTIGRAVITY\\InstantReplay\\build\\test_mix_only.mp4");
    bool ok3 = RunAudioModeCase("DualOnly (2 audio tracks: Sys + Mic)",
                                ir::AudioTrackMode::DualOnly, 2,
                                L"d:\\ANTIGRAVITY\\InstantReplay\\build\\test_dual_only.mp4");
    bool ok4 = RunAudioModeCase("WGC Fallback (Cross-GPU / 0x887A0004 simulation)",
                                ir::AudioTrackMode::MixPlusDual, 3,
                                L"d:\\ANTIGRAVITY\\InstantReplay\\build\\test_wgc_fallback.mp4", true);

    printf("\nSUMMARY: MixPlusDual=%d MixOnly=%d DualOnly=%d WGC=%d\n", ok1, ok2, ok3, ok4);

    MFShutdown();
    CoUninitialize();
    return (ok1 && ok2 && ok3 && ok4) ? 0 : 1;
}

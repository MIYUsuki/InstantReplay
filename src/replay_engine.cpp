#include "replay_engine.hpp"

#include <avrt.h>
#include <psapi.h>
#include <timeapi.h>

#include <algorithm>

namespace ir {

ReplayEngine::ReplayEngine() = default;

ReplayEngine::~ReplayEngine() {
    Stop();
    std::lock_guard<std::mutex> lk(saveThreadMu_);
    if (saveThread_.joinable()) {
        saveThread_.join();
    }
}

void ReplayEngine::SetSaveCallback(SaveCompleteCallback cb) {
    std::lock_guard<std::mutex> lk(cbMu_);
    onSaveComplete_ = std::move(cb);
}

void ReplayEngine::UpdateAudioVolumes(int sysVolumePct, int micVolumePct) {
    cfg_.systemAudioVolumePct = sysVolumePct;
    cfg_.micAudioVolumePct = micVolumePct;
    sysAudio_.SetVolumePct(sysVolumePct);
    micAudio_.SetVolumePct(micVolumePct);
}

void ReplayEngine::UpdateMicDsp(int hpfHz, int noiseGateDb) {
    cfg_.micHpfHz = std::clamp(hpfHz, 0, 300);
    cfg_.micNoiseGateDb = std::clamp(noiseGateDb, -80, 0);
    micAudio_.SetMicDsp(cfg_.micHpfHz, cfg_.micNoiseGateDb);
}

void ReplayEngine::SetMicMuted(bool muted) {
    micAudio_.SetMuted(muted);
}

bool ReplayEngine::ToggleMicMute() {
    const bool next = !micAudio_.IsMuted();
    micAudio_.SetMuted(next);
    return next;
}

bool ReplayEngine::Start(const AppConfig& cfg, std::wstring& errOut, bool forceWgc) {
    Stop();
    cfg_ = cfg;
    warningMsg_.clear();

    const int maxBufSec = std::max(cfg_.replayDurationSec, cfg_.shortReplayDurationSec);
    videoRing_.Clear();
    sysAudioRing_.Clear();
    micAudioRing_.Clear();
    videoRing_.SetMaxDurationSec(maxBufSec);
    sysAudioRing_.SetMaxDurationSec(maxBufSec);
    micAudioRing_.SetMaxDurationSec(maxBufSec);

    if (!dxgi_.Initialize(cfg_.monitorIndex, cfg_.resolution, errOut, forceWgc)) {
        return false;
    }

    VideoEncoderConfig encCfg;
    encCfg.codec = cfg_.codec;
    encCfg.preference = cfg_.encoderPref;
    encCfg.preferredName = cfg_.preferredEncoderName;
    encCfg.width = dxgi_.GetOutputWidth();
    encCfg.height = dxgi_.GetOutputHeight();
    encCfg.fps = cfg_.fps;
    encCfg.bitrateMbps = cfg_.videoBitrateMbps;
    encCfg.keyframeIntervalSec = cfg_.keyframeIntervalSec;
    encCfg.captureAdapterVendorId = dxgi_.GetDeviceVendorId();

    encodedFrameCounter_.store(0);
    auto onVideoPacket = [this](EncodedPacket&& pkt) {
        encodedFrameCounter_.fetch_add(1, std::memory_order_relaxed);
        videoRing_.Push(std::move(pkt));
    };

    auto videoBufAlloc = [this](const uint8_t* src, size_t len) {
        return videoRing_.AcquireBuffer(src, len);
    };

    if (!videoEnc_.Initialize(encCfg, dxgi_.GetDevice(), onVideoPacket, errOut, videoBufAlloc)) {
        dxgi_.Shutdown();
        return false;
    }

    // Start Audio Track 1: System Audio (WASAPI Loopback)
    if (cfg_.enableSystemAudio) {
        std::wstring aErr;
        if (!sysAudio_.Start(true, cfg_.systemAudioDeviceId, cfg_.audioBitrateKbps,
                             cfg_.systemAudioVolumePct,
                             [this](EncodedPacket&& pkt) { sysAudioRing_.Push(std::move(pkt)); },
                             aErr,
                             0,
                             0,
                             [this](const uint8_t* src, size_t len) { return sysAudioRing_.AcquireBuffer(src, len); })) {
            warningMsg_ += L"系统声音未启动(" + aErr + L") ";
        }
    }

    // Start Audio Track 2: Microphone (WASAPI Capture + lightweight HPF/Noise Gate DSP)
    if (cfg_.enableMicAudio) {
        std::wstring aErr;
        if (!micAudio_.Start(false, cfg_.micAudioDeviceId, cfg_.audioBitrateKbps,
                             cfg_.micAudioVolumePct,
                             [this](EncodedPacket&& pkt) { micAudioRing_.Push(std::move(pkt)); },
                             aErr,
                             cfg_.micHpfHz,
                             cfg_.micNoiseGateDb,
                             [this](const uint8_t* src, size_t len) { return micAudioRing_.AcquireBuffer(src, len); })) {
            warningMsg_ += L"麦克风未启动(" + aErr + L") ";
        }
    }

    running_.store(true);
    captureThread_ = std::thread(&ReplayEngine::VideoCaptureLoop, this);
    return true;
}

void ReplayEngine::Stop() {
    running_.store(false);
    if (captureThread_.joinable()) {
        captureThread_.join();
    }
    sysAudio_.Stop();
    micAudio_.Stop();
    videoEnc_.Shutdown();
    dxgi_.Shutdown();
    captureFps_.store(0.0);
    encodedFps_.store(0.0);
}

void ReplayEngine::VideoCaptureLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Capture", &taskIdx);

    // High-resolution waitable timer for low-CPU, smooth frame pacing
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    bool usedTimeBegin = false;
    if (!timer) {
        timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        timeBeginPeriod(1);
        usedTimeBegin = true;
    }

    const int64_t frameInterval = 10'000'000LL / std::max(1, cfg_.fps);
    int64_t nextFrameDue = Now100ns();
    int64_t lastAutoSave = Now100ns();

    int64_t statWindowStart = Now100ns();
    int64_t capFramesInWindow = 0;
    int64_t lastEncodedCount = encodedFrameCounter_.load();

    std::vector<uint8_t> cpuNv12Buf;
    const bool zeroCopy = videoEnc_.UsesZeroCopyGpu();
    bool gotFirstFrame = false;

    while (running_.load()) {
        const int64_t now = Now100ns();
        const int64_t wait100ns = nextFrameDue - now;
        if (wait100ns > 5'000LL) { // > 0.5 ms
            if (timer) {
                LARGE_INTEGER li{};
                li.QuadPart = -wait100ns;
                SetWaitableTimer(timer, &li, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, 50);
            } else {
                Sleep(static_cast<DWORD>(wait100ns / 10'000LL));
            }
            if (!running_.load()) break;
        }

        const int64_t framePts = Now100ns();
        ComPtr<ID3D11Texture2D> nv12Tex;
        bool isNewDesktop = false;
        // Zero-timeout poll after initial frame: we already waited precisely on the high-res timer!
        const UINT acqTimeout = gotFirstFrame ? 0 : 16;
        if (dxgi_.AcquireNv12Frame(acqTimeout, nv12Tex, isNewDesktop) && nv12Tex) {
            gotFirstFrame = true;
            if (zeroCopy) {
                videoEnc_.SubmitGpuFrame(nv12Tex.Get(), framePts, frameInterval);
            } else {
                if (dxgi_.CopyNv12ToCpu(nv12Tex.Get(), cpuNv12Buf)) {
                    videoEnc_.SubmitCpuFrame(cpuNv12Buf.data(), cpuNv12Buf.size(), framePts, frameInterval);
                }
            }
            capFramesInWindow++;
        }

        // Advance deadline cleanly without burst-catching up after sleep/UAC pauses
        nextFrameDue += frameInterval;
        const int64_t after = Now100ns();
        if (after - nextFrameDue > frameInterval * 3) {
            nextFrameDue = after;
        }

        // Update FPS telemetry once per second
        if (after - statWindowStart >= 10'000'000LL) {
            double dt = static_cast<double>(after - statWindowStart) / 10'000'000.0;
            int64_t curEnc = encodedFrameCounter_.load();
            captureFps_.store(capFramesInWindow / dt);
            encodedFps_.store(static_cast<double>(curEnc - lastEncodedCount) / dt);
            capFramesInWindow = 0;
            lastEncodedCount = curEnc;
            statWindowStart = after;
        }

        // Optional scheduled auto-save timer
        if (cfg_.autoSaveIntervalSec > 0) {
            const int64_t autoSpan = static_cast<int64_t>(cfg_.autoSaveIntervalSec) * 10'000'000LL;
            if (after - lastAutoSave >= autoSpan) {
                lastAutoSave = after;
                TriggerSaveAsync();
            }
        }
    }

    if (timer) CloseHandle(timer);
    if (usedTimeBegin) timeEndPeriod(1);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

ReplaySaveRequest ReplayEngine::BuildSaveRequest(const std::wstring& outputPath, int durationSecOverride) {
    ReplaySaveRequest req;
    const int saveDurationSec = (durationSecOverride > 0) ? durationSecOverride : cfg_.replayDurationSec;
    std::wstring detectedGame;
    req.outputPath = outputPath.empty() ? FormatOutputFilePath(cfg_, &detectedGame) : outputPath;
    req.gameName = detectedGame;
    req.requestedDurationSec = saveDurationSec;
    req.videoMediaType = videoEnc_.GetOutputMediaType();

    int64_t startPts = 0, endPts = 0;
    req.videoPackets = videoRing_.SnapshotVideo(saveDurationSec, startPts, endPts);
    req.basePts100ns = startPts;
    req.audioTrackMode = cfg_.audioTrackMode;
    req.audioBitrateKbps = cfg_.audioBitrateKbps;

    // Grab a tiny 60ms pre-roll before startPts so on-save AAC decoder overlap-add warms up cleanly.
    const int64_t audioStartPts = std::max<int64_t>(0, startPts - 600'000LL);
    if (sysAudio_.IsRunning()) {
        req.hasSystemAudio = true;
        req.systemAudioMediaType = sysAudio_.GetOutputMediaType();
        req.systemAudioPackets = sysAudioRing_.SnapshotRange(audioStartPts, endPts);
    }
    if (micAudio_.IsRunning()) {
        req.hasMicAudio = true;
        req.micAudioMediaType = micAudio_.GetOutputMediaType();
        req.micAudioPackets = micAudioRing_.SnapshotRange(audioStartPts, endPts);
    }
    return req;
}

ReplaySaveResult ReplayEngine::SaveReplaySync(const std::wstring& customOutputPath, int durationSecOverride) {
    ReplaySaveResult res;
    if (!running_.load()) {
        res.errorMessage = L"即时重放尚未启动。";
        return res;
    }
    bool expected = false;
    if (!saving_.compare_exchange_strong(expected, true)) {
        res.errorMessage = L"正在保存上一个重放文件，请稍候。";
        return res;
    }

    ReplaySaveRequest req = BuildSaveRequest(customOutputPath, durationSecOverride);
    res = SaveReplayToMp4(req);
    saving_.store(false);
    return res;
}

bool ReplayEngine::TriggerSaveAsync(const std::wstring& customOutputPath, int durationSecOverride) {
    if (!running_.load()) return false;
    bool expected = false;
    if (!saving_.compare_exchange_strong(expected, true)) {
        return false;
    }

    ReplaySaveRequest req = BuildSaveRequest(customOutputPath, durationSecOverride);

    std::lock_guard<std::mutex> lk(saveThreadMu_);
    if (saveThread_.joinable()) {
        saveThread_.join();
    }
    saveThread_ = std::thread([this, req = std::move(req)]() mutable {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ReplaySaveResult res = SaveReplayToMp4(req);
        saving_.store(false);

        SaveCompleteCallback cb;
        {
            std::lock_guard<std::mutex> cblk(cbMu_);
            cb = onSaveComplete_;
        }
        if (cb) {
            cb(res);
        }
        CoUninitialize();
    });
    return true;
}

EngineStats ReplayEngine::GetStats() const {
    EngineStats s;
    s.running = running_.load();
    s.saving = saving_.load();
    s.isHardwareEncoder = videoEnc_.IsHardwareActive();
    s.isZeroCopyGpu = videoEnc_.UsesZeroCopyGpu();
    s.isWgcCapture = dxgi_.IsUsingWgc();
    s.outputWidth = dxgi_.GetOutputWidth();
    s.outputHeight = dxgi_.GetOutputHeight();
    s.captureFps = captureFps_.load();
    s.encodedFps = encodedFps_.load();
    s.activeEncoderName = videoEnc_.GetActiveEncoderName();
    s.sysAudioActive = sysAudio_.IsRunning();
    s.micAudioActive = micAudio_.IsRunning();
    s.micMuted = micAudio_.IsMuted();
    s.sysAudioDevice = sysAudio_.GetActiveDeviceName();
    s.micAudioDevice = micAudio_.GetActiveDeviceName();
    s.warningMessage = warningMsg_;

    auto vs = videoRing_.GetStats();
    auto sa = sysAudioRing_.GetStats();
    auto ma = micAudioRing_.GetStats();
    s.bufferDurationSec = vs.durationSec;
    s.bufferMemoryMB = static_cast<double>(vs.totalBytes + sa.totalBytes + ma.totalBytes) / (1024.0 * 1024.0);

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.processMemoryMB = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    return s;
}

} // namespace ir

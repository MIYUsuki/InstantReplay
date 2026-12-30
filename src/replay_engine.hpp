#pragma once

#include "audio_capture.hpp"
#include "common.hpp"
#include "config.hpp"
#include "dxgi_capture.hpp"
#include "replay_saver.hpp"
#include "ring_buffer.hpp"
#include "video_encoder.hpp"

#include <thread>

namespace ir {

struct EngineStats {
    bool running = false;
    bool saving = false;
    bool isHardwareEncoder = false;
    bool isZeroCopyGpu = false;
    bool isWgcCapture = false;
    int outputWidth = 0;
    int outputHeight = 0;
    double captureFps = 0.0;
    double encodedFps = 0.0;
    double bufferDurationSec = 0.0;
    double bufferMemoryMB = 0.0;
    double processMemoryMB = 0.0;
    std::wstring activeEncoderName;
    bool sysAudioActive = false;
    bool micAudioActive = false;
    bool micMuted = false;
    std::wstring sysAudioDevice;
    std::wstring micAudioDevice;
    std::wstring warningMessage;
};

class ReplayEngine {
public:
    using SaveCompleteCallback = std::function<void(const ReplaySaveResult&)>;

    ReplayEngine();
    ~ReplayEngine();

    bool Start(const AppConfig& cfg, std::wstring& errOut, bool forceWgc = false);
    void Stop();

    bool IsRunning() const { return running_.load(); }
    bool IsSaving() const { return saving_.load(); }

    void UpdateAudioVolumes(int sysVolumePct, int micVolumePct);
    void UpdateMicDsp(int hpfHz, int noiseGateDb);
    void SetMicMuted(bool muted);
    bool ToggleMicMute();
    bool IsMicMuted() const { return micAudio_.IsMuted(); }
    void SetSaveCallback(SaveCompleteCallback cb);

    // Asynchronous non-blocking save (for UI / global hotkey).
    // durationSecOverride > 0 slices only the last N seconds (e.g., short quick-save) from the existing ring buffer.
    bool TriggerSaveAsync(const std::wstring& customOutputPath = L"", int durationSecOverride = 0);

    // Synchronous save (for automated tests).
    ReplaySaveResult SaveReplaySync(const std::wstring& customOutputPath = L"", int durationSecOverride = 0);

    EngineStats GetStats() const;

private:
    void VideoCaptureLoop();
    ReplaySaveRequest BuildSaveRequest(const std::wstring& outputPath, int durationSecOverride);

    AppConfig cfg_{};
    DxgiCapture dxgi_;
    VideoEncoder videoEnc_;
    AudioTrackCapture sysAudio_;
    AudioTrackCapture micAudio_;

    PacketRingBuffer videoRing_{ true };
    PacketRingBuffer sysAudioRing_{ false };
    PacketRingBuffer micAudioRing_{ false };

    std::atomic<bool> running_{ false };
    std::atomic<bool> saving_{ false };
    std::thread captureThread_;
    std::thread saveThread_;
    std::mutex saveThreadMu_;

    mutable std::mutex cbMu_;
    SaveCompleteCallback onSaveComplete_;

    std::atomic<double> captureFps_{ 0.0 };
    std::atomic<double> encodedFps_{ 0.0 };
    std::atomic<int64_t> encodedFrameCounter_{ 0 };

    std::wstring warningMsg_;
};

} // namespace ir

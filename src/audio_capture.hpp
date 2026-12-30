#pragma once

#include "common.hpp"
#include "ring_buffer.hpp"

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

#include <algorithm>
#include <thread>

namespace ir {

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring friendlyName;
    bool isDefault = false;
};

// Enumerates active WASAPI endpoints.
// isLoopbackRender == true -> Playback devices (for System Audio Loopback)
// isLoopbackRender == false -> Recording devices (for Microphone)
std::vector<AudioDeviceInfo> EnumerateAudioDevices(bool isLoopbackRender);

// Computes short exponential backoff delay (ms) for WASAPI device reconnects.
inline int ComputeAudioReconnectBackoffMs(int attempt) {
    static constexpr int kBackoffMs[] = { 200, 400, 800, 1500, 2000 };
    int idx = std::clamp(attempt, 0, static_cast<int>(ARRAYSIZE(kBackoffMs)) - 1);
    return kBackoffMs[idx];
}

// Lightweight stereo microphone DSP processor:
//  1) 2nd-order Butterworth high-pass filter (e.g. 80 Hz removes fan rumble / desk thumps)
//  2) Smooth attack/hold/release RMS noise gate with 4 dB hysteresis (0 dB = disabled)
//  3) Click-free smooth mute ramp
class MicDspProcessor {
public:
    explicit MicDspProcessor(int sampleRate = 48000);

    // hpfHz: 0 = disabled, otherwise clamped [20..300]
    // noiseGateDb: 0 = disabled, otherwise clamped [-80..-1]
    void Configure(int hpfHz, int noiseGateDb);
    void SetMuted(bool muted) { muted_ = muted; }
    bool IsMuted() const { return muted_; }
    void Reset();

    // Processes interleaved stereo float samples (2 * frameCount floats) in place.
    void ProcessStereoInPlace(float* interleavedStereo, size_t frameCount);

    double GetCurrentGateGain() const { return gateGain_; }
    double GetCurrentMuteGain() const { return muteGain_; }
    int GetHpfHz() const { return hpfHz_; }
    int GetNoiseGateDb() const { return noiseGateDb_; }

private:
    int sampleRate_ = 48000;
    int hpfHz_ = -1;
    int noiseGateDb_ = 1;
    bool muted_ = false;

    // 2nd-order Butterworth HPF (Transposed Direct Form II)
    double b0_ = 1.0, b1_ = 0.0, b2_ = 0.0, a1_ = 0.0, a2_ = 0.0;
    double z1_[2] = { 0.0, 0.0 };
    double z2_[2] = { 0.0, 0.0 };

    // Smooth RMS noise gate
    double openThresh_ = 0.0;
    double closeThresh_ = 0.0;
    double rmsAlpha_ = 0.0;
    double attackCoeff_ = 0.0;
    double releaseCoeff_ = 0.0;
    int holdSamples_ = 0;

    double rmsEnvSq_ = 0.0;
    bool gateOpen_ = false;
    int holdRemaining_ = 0;
    double gateGain_ = 1.0;

    // Click-free mute ramp
    double muteCoeff_ = 0.0;
    double muteGain_ = 1.0;
};

// Captures one WASAPI audio track (System Loopback or Microphone), converts/resamples
// to 48kHz Stereo PCM with volume gain (+ optional Mic DSP & mute), auto-recovers on
// endpoint invalidation/hot-plug while keeping A/V synced, encodes to AAC via Media
// Foundation, and emits QPC-timestamped AAC packets into its callback/ring buffer.
class AudioTrackCapture {
public:
    using PacketCallback = std::function<void(EncodedPacket&&)>;
    using BufferAllocator = std::function<PacketBytes(const uint8_t*, size_t)>;

    AudioTrackCapture() = default;
    ~AudioTrackCapture();

    bool Start(bool isLoopbackRender,
               const std::wstring& deviceId,
               int bitrateKbps,
               int volumePct,
               PacketCallback onPacket,
               std::wstring& errOut,
               int micHpfHz = 0,
               int micNoiseGateDb = 0,
               BufferAllocator bufferAlloc = nullptr);
    void Stop();

    void SetVolumePct(int volumePct) { volumePct_.store(volumePct); }
    void SetMicDsp(int hpfHz, int noiseGateDb) {
        micHpfHz_.store(std::clamp(hpfHz, 0, 300));
        micNoiseGateDb_.store(std::clamp(noiseGateDb, -80, 0));
    }
    void SetMuted(bool muted) { muted_.store(muted); }
    bool IsMuted() const { return muted_.load(); }
    bool IsRunning() const { return running_.load(); }
    std::wstring GetActiveDeviceName() const;
    ComPtr<IMFMediaType> GetOutputMediaType() const;

private:
    bool InitAacEncoder(int bitrateKbps, std::wstring& errOut);
    void CaptureThreadFunc();
    void FeedPcmToAac(const int16_t* stereoSamples, size_t frameCount, int64_t pts100ns);

    bool isLoopback_ = false;
    std::wstring deviceId_;
    int bitrateKbps_ = 192;
    std::atomic<int> volumePct_{ 100 };
    std::atomic<int> micHpfHz_{ 0 };
    std::atomic<int> micNoiseGateDb_{ 0 };
    std::atomic<bool> muted_{ false };
    PacketCallback onPacket_;
    BufferAllocator bufferAlloc_;

    ComPtr<IMFTransform> aacMft_;
    DWORD aacOutBufSize_ = 4096;
    // Reusable AAC input/output samples (eliminates ~190 COM heap allocs/sec)
    ComPtr<IMFSample> aacInSample_;
    ComPtr<IMFMediaBuffer> aacInBuf_;
    ComPtr<IMFSample> aacOutSample_;
    ComPtr<IMFMediaBuffer> aacOutBuf_;
    mutable std::mutex metaMu_;
    std::wstring activeDeviceName_;
    ComPtr<IMFMediaType> aacOutputType_;

    std::atomic<bool> running_{ false };
    HANDLE stopEvent_ = nullptr;
    std::thread thread_;
};

} // namespace ir

#pragma once

#include "common.hpp"
#include "ring_buffer.hpp"

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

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

// Captures one WASAPI audio track (System Loopback or Microphone), converts/resamples
// to 48kHz Stereo 16-bit PCM with volume gain, encodes to AAC via Media Foundation,
// and emits QPC-timestamped AAC packets into its callback/ring buffer.
class AudioTrackCapture {
public:
    using PacketCallback = std::function<void(EncodedPacket&&)>;

    AudioTrackCapture() = default;
    ~AudioTrackCapture();

    bool Start(bool isLoopbackRender,
               const std::wstring& deviceId,
               int bitrateKbps,
               int volumePct,
               PacketCallback onPacket,
               std::wstring& errOut);
    void Stop();

    void SetVolumePct(int volumePct) { volumePct_.store(volumePct); }
    bool IsRunning() const { return running_.load(); }
    std::wstring GetActiveDeviceName() const { return activeDeviceName_; }
    ComPtr<IMFMediaType> GetOutputMediaType() const;

private:
    bool InitAacEncoder(int bitrateKbps, std::wstring& errOut);
    void CaptureThreadFunc();
    void FeedPcmToAac(const int16_t* stereoSamples, size_t frameCount, int64_t pts100ns);

    bool isLoopback_ = false;
    std::wstring deviceId_;
    int bitrateKbps_ = 192;
    std::atomic<int> volumePct_{ 100 };
    PacketCallback onPacket_;
    std::wstring activeDeviceName_;

    ComPtr<IMFTransform> aacMft_;
    DWORD aacOutBufSize_ = 4096;
    mutable std::mutex metaMu_;
    ComPtr<IMFMediaType> aacOutputType_;

    std::atomic<bool> running_{ false };
    std::thread thread_;
};

} // namespace ir

#include "audio_capture.hpp"

#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>
#include <mferror.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ir {

static constexpr int kTargetSampleRate = 48000;
static constexpr int kTargetChannels = 2;
static constexpr int kAacFrameSamples = 1024;
static constexpr int64_t kAacFrameDuration100ns = (10'000'000LL * kAacFrameSamples) / kTargetSampleRate; // 213333
static constexpr double kPi = 3.14159265358979323846;

MicDspProcessor::MicDspProcessor(int sampleRate) : sampleRate_(std::max(8000, sampleRate)) {
    rmsAlpha_ = 1.0 - std::exp(-1.0 / (0.010 * sampleRate_));
    attackCoeff_ = 1.0 - std::exp(-1.0 / (0.004 * sampleRate_));
    releaseCoeff_ = 1.0 - std::exp(-1.0 / (0.120 * sampleRate_));
    holdSamples_ = static_cast<int>(0.120 * sampleRate_);
    muteCoeff_ = 1.0 - std::exp(-1.0 / (0.005 * sampleRate_));
    Configure(80, -42);
}

void MicDspProcessor::Configure(int hpfHz, int noiseGateDb) {
    const int clampedHpf = (hpfHz <= 0) ? 0 : std::clamp(hpfHz, 20, 300);
    const int clampedGate = (noiseGateDb >= 0) ? 0 : std::clamp(noiseGateDb, -80, -1);

    if (clampedHpf != hpfHz_) {
        hpfHz_ = clampedHpf;
        if (hpfHz_ > 0) {
            const double w0 = 2.0 * kPi * static_cast<double>(hpfHz_) / static_cast<double>(sampleRate_);
            const double cosw = std::cos(w0);
            const double sinw = std::sin(w0);
            constexpr double kButterworthQ = 0.7071067811865476;
            const double alpha = sinw / (2.0 * kButterworthQ);
            const double a0 = 1.0 + alpha;
            b0_ = ((1.0 + cosw) * 0.5) / a0;
            b1_ = (-(1.0 + cosw)) / a0;
            b2_ = ((1.0 + cosw) * 0.5) / a0;
            a1_ = (-2.0 * cosw) / a0;
            a2_ = (1.0 - alpha) / a0;
        } else {
            b0_ = 1.0; b1_ = 0.0; b2_ = 0.0; a1_ = 0.0; a2_ = 0.0;
        }
        z1_[0] = z1_[1] = 0.0;
        z2_[0] = z2_[1] = 0.0;
    }

    if (clampedGate != noiseGateDb_) {
        const bool wasDisabled = (noiseGateDb_ >= 0);
        noiseGateDb_ = clampedGate;
        if (noiseGateDb_ < 0) {
            openThresh_ = std::pow(10.0, static_cast<double>(noiseGateDb_) / 20.0);
            closeThresh_ = std::pow(10.0, static_cast<double>(noiseGateDb_ - 4) / 20.0);
            if (wasDisabled) {
                gateOpen_ = false;
                holdRemaining_ = 0;
                gateGain_ = 0.0;
                rmsEnvSq_ = 0.0;
            }
        } else {
            openThresh_ = 0.0;
            closeThresh_ = 0.0;
            gateOpen_ = true;
            holdRemaining_ = 0;
            gateGain_ = 1.0;
        }
    }
}

void MicDspProcessor::Reset() {
    z1_[0] = z1_[1] = 0.0;
    z2_[0] = z2_[1] = 0.0;
    rmsEnvSq_ = 0.0;
    holdRemaining_ = 0;
    gateOpen_ = (noiseGateDb_ >= 0);
    gateGain_ = gateOpen_ ? 1.0 : 0.0;
    muteGain_ = muted_ ? 0.0 : 1.0;
}

void MicDspProcessor::ProcessStereoInPlace(float* interleavedStereo, size_t frameCount) {
    if (!interleavedStereo || frameCount == 0) return;

    const bool hpfActive = (hpfHz_ > 0);
    const bool gateActive = (noiseGateDb_ < 0);
    const bool muteSettled = (!muted_ && muteGain_ >= 1.0 - 1e-5);

    // Zero-cost bypass when HPF=0, NoiseGate=0, and unmuted
    if (!hpfActive && !gateActive && muteSettled) {
        return;
    }

    const double muteTarget = muted_ ? 0.0 : 1.0;
    const double openThreshSq = openThresh_ * openThresh_;
    const double closeThreshSq = closeThresh_ * closeThresh_;

    for (size_t i = 0; i < frameCount; ++i) {
        double l = static_cast<double>(interleavedStereo[i * 2]);
        double r = static_cast<double>(interleavedStereo[i * 2 + 1]);

        if (hpfActive) {
            const double outL = b0_ * l + z1_[0];
            z1_[0] = b1_ * l - a1_ * outL + z2_[0];
            z2_[0] = b2_ * l - a2_ * outL;
            if (std::abs(z1_[0]) < 1e-18) z1_[0] = 0.0;
            if (std::abs(z2_[0]) < 1e-18) z2_[0] = 0.0;

            const double outR = b0_ * r + z1_[1];
            z1_[1] = b1_ * r - a1_ * outR + z2_[1];
            z2_[1] = b2_ * r - a2_ * outR;
            if (std::abs(z1_[1]) < 1e-18) z1_[1] = 0.0;
            if (std::abs(z2_[1]) < 1e-18) z2_[1] = 0.0;

            l = outL;
            r = outR;
        }

        if (gateActive) {
            const double energy = 0.5 * (l * l + r * r);
            rmsEnvSq_ += rmsAlpha_ * (energy - rmsEnvSq_);
            if (rmsEnvSq_ < 1e-24) rmsEnvSq_ = 0.0;

            // Compare squared RMS against squared thresholds (eliminates 48,000 sqrt() calls/sec!)
            if (rmsEnvSq_ >= openThreshSq) {
                gateOpen_ = true;
                holdRemaining_ = holdSamples_;
            } else if (gateOpen_) {
                if (rmsEnvSq_ >= closeThreshSq) {
                    holdRemaining_ = holdSamples_;
                } else if (holdRemaining_ > 0) {
                    --holdRemaining_;
                } else {
                    gateOpen_ = false;
                }
            }

            const double target = gateOpen_ ? 1.0 : 0.0;
            const double coeff = (target > gateGain_) ? attackCoeff_ : releaseCoeff_;
            gateGain_ += coeff * (target - gateGain_);
            if (gateGain_ < 1e-6 && !gateOpen_) gateGain_ = 0.0;
            l *= gateGain_;
            r *= gateGain_;
        }

        // Smooth click-free mute ramp
        if (!muteSettled || muted_) {
            muteGain_ += muteCoeff_ * (muteTarget - muteGain_);
            if (muted_ && muteGain_ < 1e-5) muteGain_ = 0.0;
            if (!muted_ && muteGain_ > 1.0 - 1e-5) muteGain_ = 1.0;
            l *= muteGain_;
            r *= muteGain_;
        }

        interleavedStereo[i * 2] = static_cast<float>(std::clamp(l, -1.0, 1.0));
        interleavedStereo[i * 2 + 1] = static_cast<float>(std::clamp(r, -1.0, 1.0));
    }
}

static std::wstring GetDeviceFriendlyName(IMMDevice* dev) {
    ComPtr<IPropertyStore> props;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props))) return L"未知音频设备";
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::wstring name = L"未知音频设备";
    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        name = pv.pwszVal;
    }
    PropVariantClear(&pv);
    return name;
}

static std::wstring GetDeviceIdString(IMMDevice* dev) {
    if (!dev) return {};
    LPWSTR idStr = nullptr;
    std::wstring id;
    if (SUCCEEDED(dev->GetId(&idStr)) && idStr) {
        id = idStr;
        CoTaskMemFree(idStr);
    }
    return id;
}

std::vector<AudioDeviceInfo> EnumerateAudioDevices(bool isLoopbackRender) {
    std::vector<AudioDeviceInfo> list;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        return list;
    }

    const EDataFlow flow = isLoopbackRender ? eRender : eCapture;

    std::wstring defaultId;
    ComPtr<IMMDevice> defDev;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &defDev))) {
        defaultId = GetDeviceIdString(defDev.Get());
    }

    ComPtr<IMMDeviceCollection> coll;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &coll))) {
        return list;
    }

    UINT count = 0;
    coll->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(coll->Item(i, &dev))) continue;
        std::wstring id = GetDeviceIdString(dev.Get());
        AudioDeviceInfo info;
        info.id = id;
        info.friendlyName = GetDeviceFriendlyName(dev.Get());
        info.isDefault = (!defaultId.empty() && id == defaultId);
        list.push_back(std::move(info));
    }
    return list;
}

AudioTrackCapture::~AudioTrackCapture() {
    Stop();
}

void AudioTrackCapture::Stop() {
    running_.store(false);
    if (stopEvent_) {
        SetEvent(stopEvent_);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (aacMft_) {
        aacMft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        aacMft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        aacMft_.Reset();
    }
    aacInSample_.Reset();
    aacInBuf_.Reset();
    aacOutSample_.Reset();
    aacOutBuf_.Reset();
}

std::wstring AudioTrackCapture::GetActiveDeviceName() const {
    std::lock_guard<std::mutex> lk(metaMu_);
    return activeDeviceName_;
}

static UINT32 SnapAacBytesPerSec(int bitrateKbps) {
    // Microsoft AAC Encoder MFT supports 96, 128, 160, 192 kbps for 48kHz stereo.
    if (bitrateKbps <= 112) return 12000;
    if (bitrateKbps <= 144) return 16000;
    if (bitrateKbps <= 176) return 20000;
    return 24000;
}

bool AudioTrackCapture::InitAacEncoder(int bitrateKbps, std::wstring& errOut) {
    aacMft_.Reset();
    HRESULT hr = CoCreateInstance(CLSID_AACMFTEncoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&aacMft_));
    if (FAILED(hr)) {
        errOut = L"创建 AAC 编码器 (CLSID_AACMFTEncoder) 失败: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IMFMediaType> inType;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    inType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    inType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kTargetSampleRate);
    inType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kTargetChannels);
    inType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kTargetChannels * 2);
    inType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kTargetSampleRate * kTargetChannels * 2);

    hr = aacMft_->SetInputType(0, inType.Get(), 0);
    if (FAILED(hr)) {
        errOut = L"AAC 编码器 SetInputType 失败: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IMFMediaType> outType;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    outType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kTargetSampleRate);
    outType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kTargetChannels);
    outType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, SnapAacBytesPerSec(bitrateKbps));
    outType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0); // Raw AAC frames for MP4 container
    outType->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);

    hr = aacMft_->SetOutputType(0, outType.Get(), 0);
    if (FAILED(hr)) {
        errOut = L"AAC 编码器 SetOutputType 失败: " + FormatHResult(hr);
        return false;
    }

    MFT_OUTPUT_STREAM_INFO osi{};
    if (SUCCEEDED(aacMft_->GetOutputStreamInfo(0, &osi)) && osi.cbSize > 0) {
        aacOutBufSize_ = osi.cbSize;
    } else {
        aacOutBufSize_ = 4096;
    }

    aacMft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    aacMft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    // Pre-allocate reusable input/output COM samples & buffers (0 allocs/sec in steady state)
    const DWORD pcmChunkBytes = static_cast<DWORD>(kAacFrameSamples * kTargetChannels * sizeof(int16_t));
    if (SUCCEEDED(MFCreateSample(&aacInSample_)) && SUCCEEDED(MFCreateMemoryBuffer(pcmChunkBytes, &aacInBuf_))) {
        aacInSample_->AddBuffer(aacInBuf_.Get());
    }
    if (SUCCEEDED(MFCreateSample(&aacOutSample_)) && SUCCEEDED(MFCreateMemoryBuffer(aacOutBufSize_, &aacOutBuf_))) {
        aacOutSample_->AddBuffer(aacOutBuf_.Get());
    }

    {
        std::lock_guard<std::mutex> lk(metaMu_);
        ComPtr<IMFMediaType> curOut;
        if (SUCCEEDED(aacMft_->GetOutputCurrentType(0, &curOut))) {
            aacOutputType_ = curOut;
        } else {
            aacOutputType_ = outType;
        }
    }
    return true;
}

bool AudioTrackCapture::Start(bool isLoopbackRender,
                              const std::wstring& deviceId,
                              int bitrateKbps,
                              int volumePct,
                              PacketCallback onPacket,
                              std::wstring& errOut,
                              int micHpfHz,
                              int micNoiseGateDb,
                              BufferAllocator bufferAlloc) {
    Stop();
    isLoopback_ = isLoopbackRender;
    deviceId_ = deviceId;
    bitrateKbps_ = bitrateKbps;
    volumePct_.store(volumePct);
    micHpfHz_.store(isLoopback_ ? 0 : std::clamp(micHpfHz, 0, 300));
    micNoiseGateDb_.store(isLoopback_ ? 0 : std::clamp(micNoiseGateDb, -80, 0));
    muted_.store(false);
    onPacket_ = std::move(onPacket);
    bufferAlloc_ = std::move(bufferAlloc);

    // Quick device availability check before spawning thread
    {
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            errOut = L"初始化 WASAPI 音频枚举器失败。";
            return false;
        }
        ComPtr<IMMDevice> dev;
        HRESULT hr = E_FAIL;
        if (!deviceId_.empty()) {
            hr = enumerator->GetDevice(deviceId_.c_str(), &dev);
            if (SUCCEEDED(hr) && dev) {
                DWORD state = 0;
                if (FAILED(dev->GetState(&state)) || state != DEVICE_STATE_ACTIVE) {
                    dev.Reset();
                    hr = E_FAIL;
                }
            }
        }
        if (FAILED(hr) || !dev) {
            hr = enumerator->GetDefaultAudioEndpoint(isLoopback_ ? eRender : eCapture, eConsole, &dev);
        }
        if (FAILED(hr) || !dev) {
            errOut = isLoopback_ ? L"未找到可用的系统声音播放设备。" : L"未找到可用的麦克风设备。";
            return false;
        }
        std::lock_guard<std::mutex> lk(metaMu_);
        activeDeviceName_ = GetDeviceFriendlyName(dev.Get());
    }

    if (!InitAacEncoder(bitrateKbps_, errOut)) {
        return false;
    }

    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    running_.store(true);
    thread_ = std::thread(&AudioTrackCapture::CaptureThreadFunc, this);
    return true;
}

ComPtr<IMFMediaType> AudioTrackCapture::GetOutputMediaType() const {
    std::lock_guard<std::mutex> lk(metaMu_);
    if (!aacOutputType_) return nullptr;
    ComPtr<IMFMediaType> clone;
    if (FAILED(MFCreateMediaType(&clone))) return nullptr;
    aacOutputType_->CopyAllItems(clone.Get());
    return clone;
}

static void ConvertFramesToStereoFloat(const BYTE* src,
                                       UINT32 numFrames,
                                       const WAVEFORMATEX* wfex,
                                       bool isSilent,
                                       float gain,
                                       std::vector<float>& outStereo) {
    outStereo.resize(static_cast<size_t>(numFrames) * 2);
    if (isSilent || !src || gain <= 0.0001f) {
        std::fill(outStereo.begin(), outStereo.end(), 0.0f);
        return;
    }

    bool isFloat = (wfex->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
    bool isPcm = (wfex->wFormatTag == WAVE_FORMAT_PCM);
    if (wfex->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfex->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfex);
        isFloat = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
        isPcm = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) != 0;
    }

    const int ch = std::max<int>(1, wfex->nChannels);
    const int bits = wfex->wBitsPerSample;

    // Fast vectorizable path for 99% of Windows WASAPI endpoints: 32-bit IEEE float stereo/mono
    if (isFloat && bits == 32 && ch == 2) {
        const float* fp = reinterpret_cast<const float*>(src);
        float* dst = outStereo.data();
        const size_t total = static_cast<size_t>(numFrames) * 2;
        for (size_t i = 0; i < total; ++i) {
            float v = fp[i] * gain;
            dst[i] = (v > 1.0f) ? 1.0f : ((v < -1.0f) ? -1.0f : v);
        }
        return;
    }
    if (isFloat && bits == 32 && ch == 1) {
        const float* fp = reinterpret_cast<const float*>(src);
        float* dst = outStereo.data();
        for (UINT32 f = 0; f < numFrames; ++f) {
            float v = fp[f] * gain;
            v = (v > 1.0f) ? 1.0f : ((v < -1.0f) ? -1.0f : v);
            dst[f * 2] = v;
            dst[f * 2 + 1] = v;
        }
        return;
    }

    auto readSample = [&](UINT32 f, int c) -> float {
        const size_t idx = static_cast<size_t>(f) * ch + c;
        if (isFloat && bits == 32) {
            return reinterpret_cast<const float*>(src)[idx];
        } else if (isPcm && bits == 16) {
            return reinterpret_cast<const int16_t*>(src)[idx] / 32768.0f;
        } else if (isPcm && bits == 32) {
            return static_cast<float>(reinterpret_cast<const int32_t*>(src)[idx] / 2147483648.0);
        } else if (isPcm && bits == 24) {
            const uint8_t* p = src + idx * 3;
            int32_t v = (p[0]) | (p[1] << 8) | (static_cast<int8_t>(p[2]) << 16);
            return v / 8388608.0f;
        }
        return 0.0f;
    };

    for (UINT32 f = 0; f < numFrames; ++f) {
        float l = 0.0f, r = 0.0f;
        if (ch == 1) {
            l = r = readSample(f, 0);
        } else if (ch == 2) {
            l = readSample(f, 0);
            r = readSample(f, 1);
        } else {
            // Downmix multichannel (e.g. 5.1/7.1) cleanly into stereo
            l = readSample(f, 0);
            r = readSample(f, 1);
            if (ch >= 3) {
                float c = readSample(f, 2) * 0.707f;
                l += c;
                r += c;
            }
            for (int k = 4; k + 1 < ch; k += 2) {
                l += readSample(f, k) * 0.5f;
                r += readSample(f, k + 1) * 0.5f;
            }
        }
        outStereo[f * 2] = std::clamp(l * gain, -1.0f, 1.0f);
        outStereo[f * 2 + 1] = std::clamp(r * gain, -1.0f, 1.0f);
    }
}

void AudioTrackCapture::CaptureThreadFunc() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &taskIdx);

    const EDataFlow flow = isLoopback_ ? eRender : eCapture;
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> audioClient;
    ComPtr<IAudioCaptureClient> captureClient;
    WAVEFORMATEX* mixFmt = nullptr;
    std::wstring currentDeviceId;

    uint32_t srcRate = kTargetSampleRate;
    double rateRatio = 1.0;
    double resamplePos = 0.0;
    float prevL = 0.0f, prevR = 0.0f;

    auto releaseWasapi = [&]() {
        if (audioClient) {
            audioClient->Stop();
        }
        captureClient.Reset();
        audioClient.Reset();
        device.Reset();
        if (mixFmt) {
            CoTaskMemFree(mixFmt);
            mixFmt = nullptr;
        }
        currentDeviceId.clear();
        resamplePos = 0.0;
        prevL = 0.0f;
        prevR = 0.0f;
    };

    auto initWasapi = [&]() -> bool {
        releaseWasapi();
        if (!enumerator) {
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
                return false;
            }
        }

        HRESULT hr = E_FAIL;
        if (!deviceId_.empty()) {
            hr = enumerator->GetDevice(deviceId_.c_str(), &device);
            if (SUCCEEDED(hr) && device) {
                DWORD state = 0;
                if (FAILED(device->GetState(&state)) || state != DEVICE_STATE_ACTIVE) {
                    device.Reset();
                    hr = E_FAIL;
                }
            }
        }
        if (FAILED(hr) || !device) {
            hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, &device);
        }
        if (FAILED(hr) || !device) {
            if (hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                enumerator.Reset();
            }
            return false;
        }

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf()));
        if (FAILED(hr)) {
            if (hr == AUDCLNT_E_SERVICE_NOT_RUNNING) enumerator.Reset();
            releaseWasapi();
            return false;
        }

        hr = audioClient->GetMixFormat(&mixFmt);
        if (FAILED(hr) || !mixFmt) {
            releaseWasapi();
            return false;
        }

        DWORD flags = isLoopback_ ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        const REFERENCE_TIME hnsBufDur = 1'000'000; // 100ms WASAPI buffer
        hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, hnsBufDur, 0, mixFmt, nullptr);
        if (FAILED(hr)) {
            releaseWasapi();
            return false;
        }

        hr = audioClient->GetService(IID_PPV_ARGS(&captureClient));
        if (FAILED(hr)) {
            releaseWasapi();
            return false;
        }

        hr = audioClient->Start();
        if (FAILED(hr)) {
            releaseWasapi();
            return false;
        }

        srcRate = std::max<uint32_t>(8000, mixFmt->nSamplesPerSec);
        rateRatio = static_cast<double>(srcRate) / static_cast<double>(kTargetSampleRate);
        currentDeviceId = GetDeviceIdString(device.Get());
        {
            std::lock_guard<std::mutex> lk(metaMu_);
            activeDeviceName_ = GetDeviceFriendlyName(device.Get());
        }
        return true;
    };

    std::vector<float> tmpStereo;
    std::vector<float> stereo48k;
    std::vector<int16_t> pcmAccum;
    pcmAccum.reserve(kAacFrameSamples * kTargetChannels * 8);
    size_t pcmReadIdx = 0;

    auto compactPcmIfNeeded = [&]() {
        if (pcmReadIdx == 0) return;
        if (pcmReadIdx >= pcmAccum.size()) {
            pcmAccum.clear();
            pcmReadIdx = 0;
        } else if (pcmReadIdx >= static_cast<size_t>(kAacFrameSamples * kTargetChannels * 4)) {
            const size_t rem = pcmAccum.size() - pcmReadIdx;
            memmove(pcmAccum.data(), pcmAccum.data() + pcmReadIdx, rem * sizeof(int16_t));
            pcmAccum.resize(rem);
            pcmReadIdx = 0;
        }
    };

    MicDspProcessor micDsp(kTargetSampleRate);
    if (!isLoopback_) {
        micDsp.Configure(micHpfHz_.load(), micNoiseGateDb_.load());
        micDsp.SetMuted(muted_.load());
    }

    // Anchor audio timeline to the exact same monotonic QPC clock as DXGI video.
    // Preserved seamlessly across endpoint invalidation / headset hot-plug reconnects!
    int64_t nextOutPts = Now100ns();
    int64_t nextReconnectDue = 0;
    int64_t lastDefaultCheck = Now100ns();
    int reconnectAttempt = 0;
    bool connected = initWasapi();
    if (!connected) {
        nextReconnectDue = Now100ns() + static_cast<int64_t>(ComputeAudioReconnectBackoffMs(reconnectAttempt++)) * 10'000LL;
    }

    while (running_.load()) {
        // Low-power 18ms wait (aligned with 21.33ms AAC frame size; halves kernel wakeups vs 10ms).
        if (stopEvent_) {
            if (WaitForSingleObject(stopEvent_, 18) == WAIT_OBJECT_0) {
                break;
            }
        } else {
            Sleep(18);
        }
        if (!running_.load()) break;

        const int64_t loopNow = Now100ns();

        // Auto-reconnect if device was invalidated / unplugged / audio service restarted.
        if (!connected) {
            if (loopNow >= nextReconnectDue) {
                if (initWasapi()) {
                    connected = true;
                    reconnectAttempt = 0;
                    LogDebug(std::wstring(isLoopback_ ? L"System audio" : L"Microphone") +
                             L" WASAPI reconnected cleanly: " + GetActiveDeviceName());
                } else {
                    const int waitMs = ComputeAudioReconnectBackoffMs(reconnectAttempt++);
                    nextReconnectDue = loopNow + static_cast<int64_t>(waitMs) * 10'000LL;
                }
            }
        } else if (deviceId_.empty() && enumerator && (loopNow - lastDefaultCheck >= 15'000'000LL)) {
            // When tracking Windows' default endpoint, follow user default device switches every 1.5s.
            lastDefaultCheck = loopNow;
            ComPtr<IMMDevice> defDev;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &defDev)) && defDev) {
                const std::wstring defId = GetDeviceIdString(defDev.Get());
                if (!defId.empty() && defId != currentDeviceId) {
                    LogDebug(std::wstring(isLoopback_ ? L"System audio" : L"Microphone") +
                             L" default endpoint switched; reconnecting...");
                    releaseWasapi();
                    connected = false;
                    reconnectAttempt = 0;
                    nextReconnectDue = loopNow;
                }
            }
        }

        if (connected && captureClient && mixFmt) {
            const float gain = std::clamp(volumePct_.load(), 0, 200) / 100.0f;
            if (!isLoopback_) {
                micDsp.Configure(micHpfHz_.load(), micNoiseGateDb_.load());
                micDsp.SetMuted(muted_.load());
            }

            bool deviceLost = false;
            for (;;) {
                UINT32 packetFrames = 0;
                HRESULT hr = captureClient->GetNextPacketSize(&packetFrames);
                if (FAILED(hr)) {
                    LogDebug(std::wstring(isLoopback_ ? L"System audio" : L"Microphone") +
                             L" GetNextPacketSize failed (" + FormatHResult(hr) + L"); triggering reconnect.");
                    if (hr == AUDCLNT_E_SERVICE_NOT_RUNNING) enumerator.Reset();
                    deviceLost = true;
                    break;
                }
                if (packetFrames == 0) {
                    break;
                }

                BYTE* data = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;
                hr = captureClient->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
                if (FAILED(hr)) {
                    LogDebug(std::wstring(isLoopback_ ? L"System audio" : L"Microphone") +
                             L" GetBuffer failed (" + FormatHResult(hr) + L"); triggering reconnect.");
                    if (hr == AUDCLNT_E_SERVICE_NOT_RUNNING) enumerator.Reset();
                    deviceLost = true;
                    break;
                }

                const bool isSilent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                ConvertFramesToStereoFloat(data, numFrames, mixFmt, isSilent, gain, tmpStereo);
                HRESULT hrRel = captureClient->ReleaseBuffer(numFrames);
                if (FAILED(hrRel)) {
                    if (hrRel == AUDCLNT_E_SERVICE_NOT_RUNNING) enumerator.Reset();
                    deviceLost = true;
                    break;
                }

                float* activeBuf = nullptr;
                size_t activeSampleCount = 0;
                if (srcRate == kTargetSampleRate) {
                    // Zero-copy 48kHz fast path
                    activeBuf = tmpStereo.data();
                    activeSampleCount = tmpStereo.size();
                } else {
                    // Linear interpolation resampler to 48kHz stereo
                    stereo48k.clear();
                    stereo48k.reserve(static_cast<size_t>(numFrames / rateRatio + 4) * 2);
                    while (resamplePos < static_cast<double>(numFrames)) {
                        int idx = static_cast<int>(std::floor(resamplePos));
                        double frac = resamplePos - idx;
                        float l0 = (idx < 0) ? prevL : tmpStereo[static_cast<size_t>(idx) * 2];
                        float r0 = (idx < 0) ? prevR : tmpStereo[static_cast<size_t>(idx) * 2 + 1];
                        int idx1 = std::min<int>(idx + 1, static_cast<int>(numFrames) - 1);
                        float l1 = tmpStereo[static_cast<size_t>(idx1) * 2];
                        float r1 = tmpStereo[static_cast<size_t>(idx1) * 2 + 1];
                        stereo48k.push_back(static_cast<float>(l0 + (l1 - l0) * frac));
                        stereo48k.push_back(static_cast<float>(r0 + (r1 - r0) * frac));
                        resamplePos += rateRatio;
                    }
                    resamplePos -= static_cast<double>(numFrames);
                    if (numFrames > 0) {
                        prevL = tmpStereo[static_cast<size_t>(numFrames - 1) * 2];
                        prevR = tmpStereo[static_cast<size_t>(numFrames - 1) * 2 + 1];
                    }
                    activeBuf = stereo48k.data();
                    activeSampleCount = stereo48k.size();
                }

                if (!isLoopback_ && activeSampleCount >= 2) {
                    micDsp.ProcessStereoInPlace(activeBuf, activeSampleCount / 2);
                }

                const size_t oldSz = pcmAccum.size();
                pcmAccum.resize(oldSz + activeSampleCount);
                int16_t* dstPcm = pcmAccum.data() + oldSz;
                for (size_t i = 0; i < activeSampleCount; ++i) {
                    float s = activeBuf[i];
                    if (s > 1.0f) s = 1.0f;
                    else if (s < -1.0f) s = -1.0f;
                    const float scaled = s * 32767.0f;
                    dstPcm[i] = static_cast<int16_t>(scaled + (scaled >= 0.0f ? 0.5f : -0.5f));
                }
            }

            if (deviceLost) {
                releaseWasapi();
                connected = false;
                reconnectAttempt = 0;
                nextReconnectDue = Now100ns() + static_cast<int64_t>(ComputeAudioReconnectBackoffMs(reconnectAttempt++)) * 10'000LL;
            }
        }

        // Clock sync: handles WASAPI Loopback silence (0 packets when desktop is silent),
        // continuous silence fill during endpoint hot-plug/reconnect, and hardware clock drift.
        const int64_t now = Now100ns();
        const size_t queuedFrames = (pcmAccum.size() - pcmReadIdx) / kTargetChannels;
        const int64_t bufferedEndPts = nextOutPts + (static_cast<int64_t>(queuedFrames) * 10'000'000LL) / kTargetSampleRate;
        const int64_t behind100ns = now - bufferedEndPts;

        if (behind100ns > 350'000LL) { // > 35ms behind real time -> insert silence
            const size_t padFrames = static_cast<size_t>((behind100ns * kTargetSampleRate) / 10'000'000LL);
            const size_t cappedPad = std::min<size_t>(padFrames, kTargetSampleRate / 2);
            pcmAccum.insert(pcmAccum.end(), cappedPad * kTargetChannels, 0);
            if (padFrames > cappedPad) {
                const size_t newQueued = (pcmAccum.size() - pcmReadIdx) / kTargetChannels;
                nextOutPts = now - (static_cast<int64_t>(newQueued) * 10'000'000LL) / kTargetSampleRate;
            }
        } else if (behind100ns < -800'000LL) { // > 80ms ahead -> trim excess oldest samples
            const size_t dropFrames = static_cast<size_t>(((-behind100ns - 200'000LL) * kTargetSampleRate) / 10'000'000LL);
            const size_t actualDrop = std::min(dropFrames, queuedFrames);
            pcmReadIdx += actualDrop * kTargetChannels;
            nextOutPts += (static_cast<int64_t>(actualDrop) * 10'000'000LL) / kTargetSampleRate;
        }

        // Feed 1024-sample chunks into AAC MFT (O(1) read pointer advance, zero per-frame memmove!)
        const size_t chunkSamples = static_cast<size_t>(kAacFrameSamples * kTargetChannels);
        while (pcmAccum.size() - pcmReadIdx >= chunkSamples) {
            FeedPcmToAac(pcmAccum.data() + pcmReadIdx, kAacFrameSamples, nextOutPts);
            pcmReadIdx += chunkSamples;
            nextOutPts += kAacFrameDuration100ns;
        }
        compactPcmIfNeeded();
    }

    releaseWasapi();
    if (mmcss) {
        AvRevertMmThreadCharacteristics(mmcss);
    }
    CoUninitialize();
}

void AudioTrackCapture::FeedPcmToAac(const int16_t* stereoSamples, size_t frameCount, int64_t pts100ns) {
    if (!aacMft_) return;

    const DWORD byteLen = static_cast<DWORD>(frameCount * kTargetChannels * sizeof(int16_t));
    ComPtr<IMFMediaBuffer> inBuf = aacInBuf_;
    ComPtr<IMFSample> inSample = aacInSample_;
    if (!inBuf || !inSample) {
        if (FAILED(MFCreateMemoryBuffer(byteLen, &inBuf)) || FAILED(MFCreateSample(&inSample))) return;
        inSample->AddBuffer(inBuf.Get());
    }

    BYTE* dst = nullptr;
    if (FAILED(inBuf->Lock(&dst, nullptr, nullptr))) return;
    memcpy(dst, stereoSamples, byteLen);
    inBuf->Unlock();
    inBuf->SetCurrentLength(byteLen);

    inSample->SetSampleTime(pts100ns);
    inSample->SetSampleDuration((static_cast<int64_t>(frameCount) * 10'000'000LL) / kTargetSampleRate);

    if (FAILED(aacMft_->ProcessInput(0, inSample.Get(), 0))) return;

    for (;;) {
        ComPtr<IMFSample> outSample = aacOutSample_;
        ComPtr<IMFMediaBuffer> outBuf = aacOutBuf_;
        if (outSample && outBuf) {
            outBuf->SetCurrentLength(0);
            outSample->DeleteAllItems();
        } else {
            if (FAILED(MFCreateSample(&outSample)) || FAILED(MFCreateMemoryBuffer(aacOutBufSize_, &outBuf))) {
                break;
            }
            outSample->AddBuffer(outBuf.Get());
        }

        MFT_OUTPUT_DATA_BUFFER odb{};
        odb.pSample = outSample.Get();
        DWORD status = 0;
        HRESULT hr = aacMft_->ProcessOutput(0, 1, &odb, &status);
        if (odb.pEvents) odb.pEvents->Release();

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            break;
        }
        if (FAILED(hr)) {
            break;
        }

        BYTE* ptr = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(outBuf->Lock(&ptr, nullptr, &len)) && len > 0) {
            EncodedPacket pkt;
            if (bufferAlloc_) {
                pkt.data = bufferAlloc_(ptr, len);
            } else {
                pkt.data.assign(ptr, ptr + len);
            }
            outBuf->Unlock();

            LONGLONG outPts = pts100ns;
            LONGLONG outDur = kAacFrameDuration100ns;
            outSample->GetSampleTime(&outPts);
            outSample->GetSampleDuration(&outDur);
            pkt.pts100ns = outPts;
            pkt.duration100ns = (outDur > 0) ? outDur : kAacFrameDuration100ns;
            pkt.isKeyframe = true;

            if (onPacket_) {
                onPacket_(std::move(pkt));
            }
        } else if (ptr) {
            outBuf->Unlock();
        }
    }
}

} // namespace ir

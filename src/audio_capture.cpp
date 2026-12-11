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
        LPWSTR idStr = nullptr;
        if (SUCCEEDED(defDev->GetId(&idStr)) && idStr) {
            defaultId = idStr;
            CoTaskMemFree(idStr);
        }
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
        LPWSTR idStr = nullptr;
        std::wstring id;
        if (SUCCEEDED(dev->GetId(&idStr)) && idStr) {
            id = idStr;
            CoTaskMemFree(idStr);
        }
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
    if (thread_.joinable()) {
        thread_.join();
    }
    if (aacMft_) {
        aacMft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        aacMft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        aacMft_.Reset();
    }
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
                              std::wstring& errOut) {
    Stop();
    isLoopback_ = isLoopbackRender;
    deviceId_ = deviceId;
    bitrateKbps_ = bitrateKbps;
    volumePct_.store(volumePct);
    onPacket_ = std::move(onPacket);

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
        }
        if (FAILED(hr) || !dev) {
            hr = enumerator->GetDefaultAudioEndpoint(isLoopback_ ? eRender : eCapture, eConsole, &dev);
        }
        if (FAILED(hr) || !dev) {
            errOut = isLoopback_ ? L"未找到可用的系统声音播放设备。" : L"未找到可用的麦克风设备。";
            return false;
        }
        activeDeviceName_ = GetDeviceFriendlyName(dev.Get());
    }

    if (!InitAacEncoder(bitrateKbps_, errOut)) {
        return false;
    }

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

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> audioClient;
    ComPtr<IAudioCaptureClient> captureClient;
    WAVEFORMATEX* mixFmt = nullptr;

    auto initWasapi = [&]() -> bool {
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            return false;
        }
        HRESULT hr = E_FAIL;
        if (!deviceId_.empty()) {
            hr = enumerator->GetDevice(deviceId_.c_str(), &device);
        }
        if (FAILED(hr) || !device) {
            hr = enumerator->GetDefaultAudioEndpoint(isLoopback_ ? eRender : eCapture, eConsole, &device);
        }
        if (FAILED(hr) || !device) return false;

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(audioClient.GetAddressOf()));
        if (FAILED(hr)) return false;

        hr = audioClient->GetMixFormat(&mixFmt);
        if (FAILED(hr) || !mixFmt) return false;

        DWORD flags = isLoopback_ ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        const REFERENCE_TIME hnsBufDur = 1'000'000; // 100ms WASAPI buffer
        hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, hnsBufDur, 0, mixFmt, nullptr);
        if (FAILED(hr)) return false;

        hr = audioClient->GetService(IID_PPV_ARGS(&captureClient));
        if (FAILED(hr)) return false;

        hr = audioClient->Start();
        return SUCCEEDED(hr);
    };

    if (initWasapi()) {
        const uint32_t srcRate = mixFmt->nSamplesPerSec;
        const double rateRatio = static_cast<double>(srcRate) / static_cast<double>(kTargetSampleRate);

        std::vector<float> tmpStereo;
        std::vector<int16_t> pcmAccum;
        pcmAccum.reserve(kAacFrameSamples * kTargetChannels * 4);

        // Anchor audio timeline to the exact same monotonic QPC clock as DXGI video
        int64_t nextOutPts = Now100ns();
        double resamplePos = 0.0;
        float prevL = 0.0f, prevR = 0.0f;

        while (running_.load()) {
            Sleep(10); // Low-power 10ms polling keeps CPU < 0.2%

            const float gain = std::clamp(volumePct_.load(), 0, 200) / 100.0f;
            UINT32 packetFrames = 0;
            while (SUCCEEDED(captureClient->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
                BYTE* data = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;
                if (FAILED(captureClient->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr))) {
                    break;
                }

                const bool isSilent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                ConvertFramesToStereoFloat(data, numFrames, mixFmt, isSilent, gain, tmpStereo);
                captureClient->ReleaseBuffer(numFrames);

                if (srcRate == kTargetSampleRate) {
                    for (size_t i = 0; i < tmpStereo.size(); ++i) {
                        int v = static_cast<int>(std::lround(tmpStereo[i] * 32767.0f));
                        pcmAccum.push_back(static_cast<int16_t>(std::clamp(v, -32768, 32767)));
                    }
                } else {
                    // Linear interpolation resampler to 48kHz stereo
                    while (resamplePos < static_cast<double>(numFrames)) {
                        int idx = static_cast<int>(std::floor(resamplePos));
                        double frac = resamplePos - idx;
                        float l0 = (idx < 0) ? prevL : tmpStereo[idx * 2];
                        float r0 = (idx < 0) ? prevR : tmpStereo[idx * 2 + 1];
                        int idx1 = std::min<int>(idx + 1, static_cast<int>(numFrames) - 1);
                        float l1 = tmpStereo[idx1 * 2];
                        float r1 = tmpStereo[idx1 * 2 + 1];
                        float l = static_cast<float>(l0 + (l1 - l0) * frac);
                        float r = static_cast<float>(r0 + (r1 - r0) * frac);
                        pcmAccum.push_back(static_cast<int16_t>(std::clamp<int>(static_cast<int>(std::lround(l * 32767.0f)), -32768, 32767)));
                        pcmAccum.push_back(static_cast<int16_t>(std::clamp<int>(static_cast<int>(std::lround(r * 32767.0f)), -32768, 32767)));
                        resamplePos += rateRatio;
                    }
                    resamplePos -= static_cast<double>(numFrames);
                    if (numFrames > 0) {
                        prevL = tmpStereo[(numFrames - 1) * 2];
                        prevR = tmpStereo[(numFrames - 1) * 2 + 1];
                    }
                }
            }

            // Clock sync: handle WASAPI Loopback silence (returns 0 packets when desktop is silent)
            // and guard against subtle hardware clock drift.
            const int64_t now = Now100ns();
            const size_t queuedFrames = pcmAccum.size() / kTargetChannels;
            const int64_t bufferedEndPts = nextOutPts + (static_cast<int64_t>(queuedFrames) * 10'000'000LL) / kTargetSampleRate;
            const int64_t behind100ns = now - bufferedEndPts;

            if (behind100ns > 350'000LL) { // > 35ms behind real time -> insert silence
                const size_t padFrames = static_cast<size_t>((behind100ns * kTargetSampleRate) / 10'000'000LL);
                const size_t cappedPad = std::min<size_t>(padFrames, kTargetSampleRate / 2);
                pcmAccum.insert(pcmAccum.end(), cappedPad * kTargetChannels, 0);
                if (padFrames > cappedPad) {
                    nextOutPts = now - (static_cast<int64_t>(pcmAccum.size() / kTargetChannels) * 10'000'000LL) / kTargetSampleRate;
                }
            } else if (behind100ns < -800'000LL) { // > 80ms ahead -> trim excess oldest samples
                const size_t dropFrames = static_cast<size_t>(((-behind100ns - 200'000LL) * kTargetSampleRate) / 10'000'000LL);
                const size_t actualDrop = std::min(dropFrames, queuedFrames);
                pcmAccum.erase(pcmAccum.begin(), pcmAccum.begin() + actualDrop * kTargetChannels);
                nextOutPts += (static_cast<int64_t>(actualDrop) * 10'000'000LL) / kTargetSampleRate;
            }

            // Feed 1024-sample chunks into AAC MFT
            while (pcmAccum.size() >= static_cast<size_t>(kAacFrameSamples * kTargetChannels)) {
                FeedPcmToAac(pcmAccum.data(), kAacFrameSamples, nextOutPts);
                pcmAccum.erase(pcmAccum.begin(), pcmAccum.begin() + kAacFrameSamples * kTargetChannels);
                nextOutPts += kAacFrameDuration100ns;
            }
        }

        audioClient->Stop();
    }

    if (mixFmt) {
        CoTaskMemFree(mixFmt);
    }
    if (mmcss) {
        AvRevertMmThreadCharacteristics(mmcss);
    }
    CoUninitialize();
}

void AudioTrackCapture::FeedPcmToAac(const int16_t* stereoSamples, size_t frameCount, int64_t pts100ns) {
    if (!aacMft_) return;

    const DWORD byteLen = static_cast<DWORD>(frameCount * kTargetChannels * sizeof(int16_t));
    ComPtr<IMFMediaBuffer> inBuf;
    if (FAILED(MFCreateMemoryBuffer(byteLen, &inBuf))) return;

    BYTE* dst = nullptr;
    if (FAILED(inBuf->Lock(&dst, nullptr, nullptr))) return;
    memcpy(dst, stereoSamples, byteLen);
    inBuf->Unlock();
    inBuf->SetCurrentLength(byteLen);

    ComPtr<IMFSample> inSample;
    if (FAILED(MFCreateSample(&inSample))) return;
    inSample->AddBuffer(inBuf.Get());
    inSample->SetSampleTime(pts100ns);
    inSample->SetSampleDuration((static_cast<int64_t>(frameCount) * 10'000'000LL) / kTargetSampleRate);

    if (FAILED(aacMft_->ProcessInput(0, inSample.Get(), 0))) return;

    for (;;) {
        ComPtr<IMFSample> outSample;
        ComPtr<IMFMediaBuffer> outBuf;
        if (FAILED(MFCreateSample(&outSample)) || FAILED(MFCreateMemoryBuffer(aacOutBufSize_, &outBuf))) {
            break;
        }
        outSample->AddBuffer(outBuf.Get());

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

        ComPtr<IMFMediaBuffer> contig;
        if (SUCCEEDED(outSample->ConvertToContiguousBuffer(&contig))) {
            BYTE* ptr = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(contig->Lock(&ptr, nullptr, &len)) && len > 0) {
                EncodedPacket pkt;
                pkt.data.assign(ptr, ptr + len);
                contig->Unlock();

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
                contig->Unlock();
            }
        }
    }
}

} // namespace ir

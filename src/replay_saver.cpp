#include "replay_saver.hpp"

#include <mfapi.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace ir {

namespace {

constexpr int kMixSampleRate = 48000;
constexpr int kMixChannels = 2;
constexpr int kMixAacSamples = 1024;
constexpr int64_t kMixAacDur100ns = (10'000'000LL * kMixAacSamples) / kMixSampleRate;

UINT32 SnapAacBytesPerSecSaver(int bitrateKbps) {
    if (bitrateKbps <= 112) return 12000;
    if (bitrateKbps <= 144) return 16000;
    if (bitrateKbps <= 176) return 20000;
    return 24000;
}

// Decodes an AAC packet list into a stereo float timeline anchored at basePts100ns (additive mix).
bool DecodeAacAdditive(IMFMediaType* aacType,
                       const std::vector<EncodedPacket>& pkts,
                       int64_t basePts100ns,
                       std::vector<float>& accumStereo,
                       size_t totalFrames) {
    if (!aacType || pkts.empty() || totalFrames == 0) return false;

    ComPtr<IMFTransform> dec;
    if (FAILED(CoCreateInstance(CLSID_CMSAACDecMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dec)))) {
        return false;
    }

    if (FAILED(dec->SetInputType(0, aacType, 0))) {
        return false;
    }

    // Select stereo float32 (preferred) or stereo int16 PCM output
    bool outIsFloat = false;
    int outChannels = kMixChannels;
    ComPtr<IMFMediaType> chosenOut;
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> mt;
        if (FAILED(dec->GetOutputAvailableType(0, i, &mt))) break;
        GUID sub{};
        UINT32 ch = 0, rate = 0;
        mt->GetGUID(MF_MT_SUBTYPE, &sub);
        mt->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
        mt->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
        if (rate == kMixSampleRate && ch == kMixChannels && sub == MFAudioFormat_Float) {
            chosenOut = mt;
            outIsFloat = true;
            outChannels = static_cast<int>(ch);
            break;
        }
        if (!chosenOut && rate == kMixSampleRate && ch == kMixChannels && sub == MFAudioFormat_PCM) {
            chosenOut = mt;
            outIsFloat = false;
            outChannels = static_cast<int>(ch);
        }
    }
    if (!chosenOut || FAILED(dec->SetOutputType(0, chosenOut.Get(), 0))) {
        return false;
    }

    MFT_OUTPUT_STREAM_INFO osi{};
    dec->GetOutputStreamInfo(0, &osi);
    const bool mftProvides = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    const DWORD bufBytes = std::max<DWORD>(osi.cbSize, 32768);

    dec->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    dec->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    bool anyDecoded = false;

    auto drainDecoder = [&]() {
        for (;;) {
            MFT_OUTPUT_DATA_BUFFER odb{};
            ComPtr<IMFSample> allocSample;
            if (!mftProvides) {
                ComPtr<IMFMediaBuffer> mb;
                if (FAILED(MFCreateSample(&allocSample)) || FAILED(MFCreateMemoryBuffer(bufBytes, &mb))) break;
                allocSample->AddBuffer(mb.Get());
                odb.pSample = allocSample.Get();
            }
            DWORD status = 0;
            HRESULT hr = dec->ProcessOutput(0, 1, &odb, &status);
            if (odb.pEvents) odb.pEvents->Release();
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                ComPtr<IMFMediaType> newMt;
                if (SUCCEEDED(dec->GetOutputAvailableType(0, 0, &newMt))) {
                    dec->SetOutputType(0, newMt.Get(), 0);
                    GUID sub{};
                    newMt->GetGUID(MF_MT_SUBTYPE, &sub);
                    outIsFloat = (sub == MFAudioFormat_Float);
                }
                continue;
            }
            if (FAILED(hr) || !odb.pSample) break;

            ComPtr<IMFMediaBuffer> contig;
            if (SUCCEEDED(odb.pSample->ConvertToContiguousBuffer(&contig))) {
                BYTE* ptr = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(contig->Lock(&ptr, nullptr, &len)) && len > 0) {
                    LONGLONG samplePts = 0;
                    odb.pSample->GetSampleTime(&samplePts);
                    const int64_t startFrame = ((samplePts - basePts100ns) * kMixSampleRate) / 10'000'000LL;
                    const size_t bytesPerFrame = static_cast<size_t>(outChannels) * (outIsFloat ? sizeof(float) : sizeof(int16_t));
                    const size_t nFrames = len / bytesPerFrame;

                    for (size_t f = 0; f < nFrames; ++f) {
                        int64_t dstIdx = startFrame + static_cast<int64_t>(f);
                        if (dstIdx < 0 || static_cast<size_t>(dstIdx) >= totalFrames) continue;
                        float l = 0.0f, r = 0.0f;
                        if (outIsFloat) {
                            const float* fp = reinterpret_cast<const float*>(ptr) + f * outChannels;
                            l = fp[0];
                            r = (outChannels > 1) ? fp[1] : fp[0];
                        } else {
                            const int16_t* ip = reinterpret_cast<const int16_t*>(ptr) + f * outChannels;
                            l = ip[0] / 32768.0f;
                            r = ((outChannels > 1) ? ip[1] : ip[0]) / 32768.0f;
                        }
                        accumStereo[static_cast<size_t>(dstIdx) * 2] += l;
                        accumStereo[static_cast<size_t>(dstIdx) * 2 + 1] += r;
                        anyDecoded = true;
                    }
                    contig->Unlock();
                } else if (ptr) {
                    contig->Unlock();
                }
            }
            if (mftProvides) {
                odb.pSample->Release();
            }
        }
    };

    for (const auto& pkt : pkts) {
        if (pkt.data.empty()) continue;
        ComPtr<IMFMediaBuffer> inBuf;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(pkt.data.size()), &inBuf))) continue;
        BYTE* dst = nullptr;
        if (SUCCEEDED(inBuf->Lock(&dst, nullptr, nullptr))) {
            memcpy(dst, pkt.data.data(), pkt.data.size());
            inBuf->Unlock();
            inBuf->SetCurrentLength(static_cast<DWORD>(pkt.data.size()));
        }
        ComPtr<IMFSample> inSample;
        if (FAILED(MFCreateSample(&inSample))) continue;
        inSample->AddBuffer(inBuf.Get());
        inSample->SetSampleTime(pkt.pts100ns);
        inSample->SetSampleDuration(std::max<int64_t>(1, pkt.duration100ns));

        HRESULT hr = dec->ProcessInput(0, inSample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            drainDecoder();
            dec->ProcessInput(0, inSample.Get(), 0);
        }
        drainDecoder();
    }

    dec->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    dec->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    drainDecoder();
    return anyDecoded;
}

// Mixes System Audio + Mic Audio on the save thread into a fresh AAC track aligned to basePts100ns.
// Zero extra CPU/RAM overhead during live replay buffering!
bool BuildMixedAacTrack(const ReplaySaveRequest& req,
                        int64_t endPts100ns,
                        ComPtr<IMFMediaType>& outMixType,
                        std::vector<EncodedPacket>& outMixPackets) {
    const int64_t span100ns = std::max<int64_t>(kMixAacDur100ns, endPts100ns - req.basePts100ns + 500'000LL);
    const size_t totalFrames = static_cast<size_t>((span100ns * kMixSampleRate) / 10'000'000LL);
    if (totalFrames == 0 || totalFrames > static_cast<size_t>(kMixSampleRate) * 700) {
        return false;
    }

    std::vector<float> mixStereo(totalFrames * kMixChannels, 0.0f);
    bool gotSys = DecodeAacAdditive(req.systemAudioMediaType.Get(), req.systemAudioPackets,
                                    req.basePts100ns, mixStereo, totalFrames);
    bool gotMic = DecodeAacAdditive(req.micAudioMediaType.Get(), req.micAudioPackets,
                                    req.basePts100ns, mixStereo, totalFrames);
    if (!gotSys && !gotMic) return false;

    // Encode mixed stereo float timeline to AAC via Microsoft AAC MFT
    ComPtr<IMFTransform> enc;
    if (FAILED(CoCreateInstance(CLSID_AACMFTEncoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enc)))) {
        return false;
    }

    ComPtr<IMFMediaType> inType;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    inType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    inType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kMixSampleRate);
    inType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kMixChannels);
    inType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kMixChannels * 2);
    inType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kMixSampleRate * kMixChannels * 2);
    if (FAILED(enc->SetInputType(0, inType.Get(), 0))) return false;

    ComPtr<IMFMediaType> outType;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    outType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kMixSampleRate);
    outType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kMixChannels);
    outType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, SnapAacBytesPerSecSaver(req.audioBitrateKbps));
    outType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    outType->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
    if (FAILED(enc->SetOutputType(0, outType.Get(), 0))) return false;

    MFT_OUTPUT_STREAM_INFO osi{};
    enc->GetOutputStreamInfo(0, &osi);
    const DWORD outBufSize = std::max<DWORD>(osi.cbSize, 4096);

    enc->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    enc->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    if (FAILED(enc->GetOutputCurrentType(0, &outMixType))) {
        outMixType = outType;
    }

    auto drainEnc = [&](int64_t fallbackPts) {
        for (;;) {
            ComPtr<IMFSample> s;
            ComPtr<IMFMediaBuffer> b;
            if (FAILED(MFCreateSample(&s)) || FAILED(MFCreateMemoryBuffer(outBufSize, &b))) break;
            s->AddBuffer(b.Get());
            MFT_OUTPUT_DATA_BUFFER odb{};
            odb.pSample = s.Get();
            DWORD status = 0;
            HRESULT hr = enc->ProcessOutput(0, 1, &odb, &status);
            if (odb.pEvents) odb.pEvents->Release();
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr)) break;

            ComPtr<IMFMediaBuffer> contig;
            if (SUCCEEDED(s->ConvertToContiguousBuffer(&contig))) {
                BYTE* ptr = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(contig->Lock(&ptr, nullptr, &len)) && len > 0) {
                    EncodedPacket pkt;
                    pkt.data.assign(ptr, ptr + len);
                    contig->Unlock();
                    LONGLONG pts = fallbackPts, dur = kMixAacDur100ns;
                    s->GetSampleTime(&pts);
                    s->GetSampleDuration(&dur);
                    pkt.pts100ns = pts;
                    pkt.duration100ns = (dur > 0) ? dur : kMixAacDur100ns;
                    pkt.isKeyframe = true;
                    outMixPackets.push_back(std::move(pkt));
                } else if (ptr) {
                    contig->Unlock();
                }
            }
        }
    };

    // Soft-clipping limiter keeps simultaneous loud game + loud mic clean without harsh clipping
    auto softClipToI16 = [](float x) -> int16_t {
        if (x > 0.9f || x < -0.9f) {
            x = std::tanh(x);
        }
        int v = static_cast<int>(std::lround(std::clamp(x, -1.0f, 1.0f) * 32767.0f));
        return static_cast<int16_t>(std::clamp(v, -32768, 32767));
    };

    std::vector<int16_t> chunk(kMixAacSamples * kMixChannels);
    for (size_t offset = 0; offset < totalFrames; offset += kMixAacSamples) {
        const size_t n = std::min<size_t>(kMixAacSamples, totalFrames - offset);
        for (size_t i = 0; i < n; ++i) {
            chunk[i * 2] = softClipToI16(mixStereo[(offset + i) * 2]);
            chunk[i * 2 + 1] = softClipToI16(mixStereo[(offset + i) * 2 + 1]);
        }
        if (n < kMixAacSamples) {
            std::fill(chunk.begin() + n * 2, chunk.end(), static_cast<int16_t>(0));
        }

        const int64_t pts = req.basePts100ns + (static_cast<int64_t>(offset) * 10'000'000LL) / kMixSampleRate;
        const DWORD bytes = static_cast<DWORD>(chunk.size() * sizeof(int16_t));
        ComPtr<IMFMediaBuffer> inBuf;
        if (FAILED(MFCreateMemoryBuffer(bytes, &inBuf))) continue;
        BYTE* dst = nullptr;
        if (SUCCEEDED(inBuf->Lock(&dst, nullptr, nullptr))) {
            memcpy(dst, chunk.data(), bytes);
            inBuf->Unlock();
            inBuf->SetCurrentLength(bytes);
        }
        ComPtr<IMFSample> inSample;
        if (FAILED(MFCreateSample(&inSample))) continue;
        inSample->AddBuffer(inBuf.Get());
        inSample->SetSampleTime(pts);
        inSample->SetSampleDuration(kMixAacDur100ns);

        if (SUCCEEDED(enc->ProcessInput(0, inSample.Get(), 0))) {
            drainEnc(pts);
        }
    }

    enc->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    enc->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    drainEnc(endPts100ns);
    return !outMixPackets.empty();
}

HRESULT WritePacket(IMFSinkWriter* writer,
                    DWORD streamIndex,
                    const EncodedPacket& pkt,
                    int64_t basePts,
                    bool isVideo) {
    if (pkt.data.empty()) return S_OK;

    ComPtr<IMFMediaBuffer> buf;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(pkt.data.size()), &buf);
    if (FAILED(hr)) return hr;

    BYTE* dst = nullptr;
    hr = buf->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr)) return hr;
    memcpy(dst, pkt.data.data(), pkt.data.size());
    buf->Unlock();
    buf->SetCurrentLength(static_cast<DWORD>(pkt.data.size()));

    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) return hr;

    sample->AddBuffer(buf.Get());
    int64_t relPts = std::max<int64_t>(0, pkt.pts100ns - basePts);
    sample->SetSampleTime(relPts);
    sample->SetSampleDuration(std::max<int64_t>(1, pkt.duration100ns));
    if (isVideo) {
        sample->SetUINT32(MFSampleExtension_CleanPoint, pkt.isKeyframe ? 1 : 0);
    }

    return writer->WriteSample(streamIndex, sample.Get());
}

} // namespace

ReplaySaveResult SaveReplayToMp4(const ReplaySaveRequest& req) {
    ReplaySaveResult res;
    res.outputPath = req.outputPath;
    res.gameName = req.gameName;
    res.requestedDurationSec = req.requestedDurationSec;
    const int64_t tStart = Now100ns();

    if (!req.videoMediaType || req.videoPackets.empty()) {
        res.errorMessage = L"重放缓冲区尚无完整的视频关键帧数据，请稍等 1-2 秒后重试。";
        return res;
    }

    const int64_t endPts = req.videoPackets.back().pts100ns;
    const bool hasSys = req.hasSystemAudio && req.systemAudioMediaType && !req.systemAudioPackets.empty();
    const bool hasMic = req.hasMicAudio && req.micAudioMediaType && !req.micAudioPackets.empty();

    // Build mixed track (System + Mic) on save thread if both tracks are active and mode requests mixing.
    ComPtr<IMFMediaType> mixMediaType;
    std::vector<EncodedPacket> mixPackets;
    bool hasMix = false;
    if (hasSys && hasMic &&
        (req.audioTrackMode == AudioTrackMode::MixPlusDual || req.audioTrackMode == AudioTrackMode::MixOnly)) {
        hasMix = BuildMixedAacTrack(req, endPts, mixMediaType, mixPackets);
    }

    // Build ordered list of audio tracks to mux into MP4.
    // Standard players always play the FIRST audio stream added, so Mix goes first when enabled!
    struct AudioTrackSource {
        ComPtr<IMFMediaType> mediaType;
        const std::vector<EncodedPacket>* packets = nullptr;
        DWORD streamIndex = MAXDWORD;
    };
    std::vector<AudioTrackSource> audioTracks;

    if (hasMix) {
        audioTracks.push_back({ mixMediaType, &mixPackets, MAXDWORD });
    }
    if (req.audioTrackMode != AudioTrackMode::MixOnly || !hasMix) {
        if (hasSys) {
            audioTracks.push_back({ req.systemAudioMediaType, &req.systemAudioPackets, MAXDWORD });
        }
        if (hasMic) {
            audioTracks.push_back({ req.micAudioMediaType, &req.micAudioPackets, MAXDWORD });
        }
    }

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 4);
    attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, FALSE); // Pure pass-through muxing
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);

    ComPtr<IMFSinkWriter> writer;
    HRESULT hr = MFCreateSinkWriterFromURL(req.outputPath.c_str(), nullptr, attrs.Get(), &writer);
    if (FAILED(hr)) {
        res.errorMessage = L"创建 MP4 写入器失败: " + FormatHResult(hr);
        return res;
    }

    DWORD videoStream = 0;
    hr = writer->AddStream(req.videoMediaType.Get(), &videoStream);
    if (FAILED(hr)) {
        res.errorMessage = L"添加 MP4 视频轨失败: " + FormatHResult(hr);
        return res;
    }
    hr = writer->SetInputMediaType(videoStream, req.videoMediaType.Get(), nullptr);
    if (FAILED(hr)) {
        res.errorMessage = L"设置 MP4 视频直通输入失败: " + FormatHResult(hr);
        return res;
    }

    for (auto& tr : audioTracks) {
        DWORD idx = MAXDWORD;
        if (SUCCEEDED(writer->AddStream(tr.mediaType.Get(), &idx))) {
            if (SUCCEEDED(writer->SetInputMediaType(idx, tr.mediaType.Get(), nullptr))) {
                tr.streamIndex = idx;
                res.audioTrackCount++;
            }
        }
    }

    hr = writer->BeginWriting();
    if (FAILED(hr)) {
        res.errorMessage = L"MP4 BeginWriting 失败: " + FormatHResult(hr);
        return res;
    }

    // Interleave video + all audio tracks in ascending timestamp order.
    struct RefItem {
        int64_t pts;
        int trackSlot; // 0 = video, 1..N = audioTracks[trackSlot - 1]
        size_t index;
    };
    std::vector<RefItem> timeline;
    size_t est = req.videoPackets.size();
    for (const auto& tr : audioTracks) {
        if (tr.streamIndex != MAXDWORD && tr.packets) est += tr.packets->size();
    }
    timeline.reserve(est);

    for (size_t i = 0; i < req.videoPackets.size(); ++i) {
        timeline.push_back({ req.videoPackets[i].pts100ns, 0, i });
    }
    for (size_t t = 0; t < audioTracks.size(); ++t) {
        if (audioTracks[t].streamIndex == MAXDWORD || !audioTracks[t].packets) continue;
        const auto& pkts = *audioTracks[t].packets;
        for (size_t i = 0; i < pkts.size(); ++i) {
            if (pkts[i].pts100ns >= req.basePts100ns) {
                timeline.push_back({ pkts[i].pts100ns, static_cast<int>(t + 1), i });
            }
        }
    }

    std::stable_sort(timeline.begin(), timeline.end(), [](const RefItem& a, const RefItem& b) {
        if (a.pts != b.pts) return a.pts < b.pts;
        return a.trackSlot < b.trackSlot;
    });

    std::vector<int64_t> lastPts(audioTracks.size() + 1, -1);
    for (const auto& item : timeline) {
        const EncodedPacket* pkt = nullptr;
        DWORD streamIdx = videoStream;
        const bool isVideo = (item.trackSlot == 0);
        if (isVideo) {
            pkt = &req.videoPackets[item.index];
            streamIdx = videoStream;
        } else {
            const auto& tr = audioTracks[item.trackSlot - 1];
            pkt = &((*tr.packets)[item.index]);
            streamIdx = tr.streamIndex;
        }

        EncodedPacket adjusted = *pkt;
        int64_t rel = std::max<int64_t>(0, adjusted.pts100ns - req.basePts100ns);
        if (lastPts[item.trackSlot] >= 0 && rel <= lastPts[item.trackSlot]) {
            rel = lastPts[item.trackSlot] + 1;
        }
        lastPts[item.trackSlot] = rel;
        adjusted.pts100ns = req.basePts100ns + rel;

        hr = WritePacket(writer.Get(), streamIdx, adjusted, req.basePts100ns, isVideo);
        if (FAILED(hr)) {
            res.errorMessage = L"写入 MP4 数据帧失败: " + FormatHResult(hr);
            return res;
        }
    }

    hr = writer->Finalize();
    if (FAILED(hr)) {
        res.errorMessage = L"MP4 Finalize 失败: " + FormatHResult(hr);
        return res;
    }

    std::error_code ec;
    res.fileSizeBytes = std::filesystem::file_size(req.outputPath, ec);
    if (req.videoPackets.size() >= 2) {
        int64_t span = req.videoPackets.back().pts100ns - req.videoPackets.front().pts100ns;
        res.videoDurationSec = static_cast<double>(span) / 10'000'000.0;
    }
    res.saveElapsedMs = static_cast<double>(Now100ns() - tStart) / 10'000.0;
    res.success = true;
    return res;
}

} // namespace ir

#include "video_encoder.hpp"

#include <strmif.h>
#include <codecapi.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <mferror.h>

#include <algorithm>
#include <cstring>

namespace ir {

static GUID CodecToSubtype(VideoCodec c) {
    switch (c) {
        case VideoCodec::H264: return MFVideoFormat_H264;
        case VideoCodec::HEVC: return MFVideoFormat_HEVC;
        case VideoCodec::AV1:  return MFVideoFormat_AV1;
    }
    return MFVideoFormat_H264;
}

static std::wstring VendorIdToString(UINT vendorId) {
    if (vendorId == 0) return {};
    wchar_t buf[32];
    swprintf_s(buf, L"VEN_%04X", vendorId);
    return buf;
}

static bool ParseHexVendor(const std::wstring& vendorStr, UINT& outVendor) {
    if (vendorStr.size() >= 8 && _wcsnicmp(vendorStr.c_str(), L"VEN_", 4) == 0) {
        outVendor = static_cast<UINT>(wcstoul(vendorStr.c_str() + 4, nullptr, 16));
        return true;
    }
    return false;
}

static ComPtr<ID3D11Device> CreateD3DDeviceForVendor(UINT vendorId, ComPtr<ID3D11DeviceContext>& outCtx) {
    ComPtr<IDXGIFactory1> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return nullptr;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> ad;
        if (fac->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        ad->GetDesc1(&desc);
        if (desc.VendorId == vendorId) {
            ComPtr<ID3D11Device> dev;
            D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
            D3D_FEATURE_LEVEL chosen{};
            UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
            if (SUCCEEDED(D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                                            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                            &dev, &chosen, &outCtx))) {
                ComPtr<ID3D10Multithread> mt;
                if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
                return dev;
            }
        }
    }
    return nullptr;
}

std::vector<EncoderInfo> EnumerateVideoEncoders(VideoCodec codec) {
    std::vector<EncoderInfo> results;
    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, CodecToSubtype(codec) };
    UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;

    IMFActivate** ppAct = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &outInfo, &ppAct, &count))) {
        return results;
    }

    for (UINT32 i = 0; i < count; ++i) {
        EncoderInfo info;
        WCHAR* name = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(ppAct[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len)) && name) {
            info.friendlyName = name;
            CoTaskMemFree(name);
        }
        WCHAR* vend = nullptr;
        if (SUCCEEDED(ppAct[i]->GetAllocatedString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, &vend, &len)) && vend) {
            info.vendorId = vend;
            CoTaskMemFree(vend);
        }
        UINT32 mftFlags = 0;
        ppAct[i]->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &mftFlags);
        info.isHardware = (mftFlags & MFT_ENUM_FLAG_HARDWARE) != 0;
        info.isAsync = (mftFlags & (MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE)) != 0;

        // Deduplicate identical friendlyName + vendorId pairs (Intel sometimes registers two identical entries)
        bool dup = false;
        for (const auto& existing : results) {
            if (existing.friendlyName == info.friendlyName && existing.vendorId == info.vendorId) {
                dup = true;
                break;
            }
        }
        if (!dup && !info.friendlyName.empty()) {
            results.push_back(std::move(info));
        }
        ppAct[i]->Release();
    }
    CoTaskMemFree(ppAct);
    return results;
}

VideoEncoder::~VideoEncoder() {
    Shutdown();
}

void VideoEncoder::Shutdown() {
    running_.store(false);
    if (stopEvent_) {
        SetEvent(stopEvent_);
    }
    inputCv_.notify_all();
    if (mft_) {
        ComPtr<IMFShutdown> mfShutdown;
        if (SUCCEEDED(mft_.As(&mfShutdown))) {
            mfShutdown->Shutdown();
        }
    }
    if (eventThread_.joinable()) {
        eventThread_.join();
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    {
        std::lock_guard<std::mutex> lk(inputMu_);
        pendingInputs_.clear();
    }
    eventGen_.Reset();
    reusableOutSample_.Reset();
    reusableOutBuf_.Reset();
    mft_.Reset();
    dxgiManager_.Reset();
    for (int i = 0; i < 3; ++i) auxNv12Pool_[i].Reset();
    auxNv12Staging_.Reset();
    auxContext_.Reset();
    auxDevice_.Reset();
    useZeroCopyGpu_ = false;
    useAuxGpu_ = false;
    isAsync_ = false;
    mftSetsCleanPoint_ = false;
    hasSequenceHeader_.store(false, std::memory_order_relaxed);
}

bool VideoEncoder::Initialize(const VideoEncoderConfig& cfg,
                              ID3D11Device* captureD3DDevice,
                              PacketCallback onPacket,
                              std::wstring& errOut,
                              BufferAllocator bufferAlloc) {
    Shutdown();
    cfg_ = cfg;
    onPacket_ = std::move(onPacket);
    bufferAlloc_ = std::move(bufferAlloc);

    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, CodecToSubtype(cfg.codec) };
    UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;

    IMFActivate** ppAct = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &outInfo, &ppAct, &count);
    if (FAILED(hr) || count == 0) {
        errOut = std::wstring(L"系统未找到可用的 ") + CodecToString(cfg.codec) + L" 编码器。";
        return false;
    }

    struct Candidate {
        IMFActivate* act;
        EncoderInfo info;
        int priority;
    };
    std::vector<Candidate> candidates;
    const std::wstring captureVend = VendorIdToString(cfg.captureAdapterVendorId);

    for (UINT32 i = 0; i < count; ++i) {
        EncoderInfo info;
        WCHAR* name = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(ppAct[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len)) && name) {
            info.friendlyName = name;
            CoTaskMemFree(name);
        }
        WCHAR* vend = nullptr;
        if (SUCCEEDED(ppAct[i]->GetAllocatedString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, &vend, &len)) && vend) {
            info.vendorId = vend;
            CoTaskMemFree(vend);
        }
        UINT32 mftFlags = 0;
        ppAct[i]->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &mftFlags);
        info.isHardware = (mftFlags & MFT_ENUM_FLAG_HARDWARE) != 0;
        info.isAsync = (mftFlags & (MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE)) != 0;

        // Skip Microsoft Basic DX12 pseudo-adapter unless nothing else works
        bool isWarp = (_wcsicmp(info.vendorId.c_str(), L"VEN_1414") == 0);
        int prio = 0;

        if (!cfg.preferredName.empty() && info.friendlyName == cfg.preferredName) {
            prio = 1000;
        } else if (cfg.preference == EncoderPreference::Software) {
            prio = info.isHardware ? 10 : 500;
        } else if (cfg.preference == EncoderPreference::AutoHardware) {
            if (info.isHardware && !isWarp && !captureVend.empty() &&
                _wcsicmp(info.vendorId.c_str(), captureVend.c_str()) == 0) {
                prio = 800; // Same GPU as capture -> Zero-copy!
            } else if (info.isHardware && !isWarp) {
                prio = 600; // Other hardware GPU (e.g. NVENC on Optimus)
            } else if (!info.isHardware) {
                prio = 300; // Software fallback
            } else {
                prio = 100;
            }
        } else { // AnyHardware
            if (info.isHardware && !isWarp && _wcsicmp(info.vendorId.c_str(), L"VEN_10DE") == 0) {
                prio = 850; // Prefer discrete NVIDIA if user picked AnyHardware
            } else if (info.isHardware && !isWarp) {
                prio = 750;
            } else if (!info.isHardware) {
                prio = 300;
            } else {
                prio = 100;
            }
        }

        candidates.push_back({ ppAct[i], std::move(info), prio });
    }

    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate& a, const Candidate& b) { return a.priority > b.priority; });

    bool ok = false;
    std::wstring lastErr;
    for (const auto& c : candidates) {
        if (TryActivateAndConfigure(c.act, c.info, captureD3DDevice, lastErr)) {
            ok = true;
            break;
        }
        Shutdown();
    }

    for (UINT32 i = 0; i < count; ++i) {
        ppAct[i]->Release();
    }
    CoTaskMemFree(ppAct);

    if (!ok) {
        errOut = std::wstring(L"当前系统未能启用 ") + CodecToString(cfg.codec) +
                 L" 编码器，建议切换为 H.264 或 H.265 (HEVC)。";
        if (!lastErr.empty()) {
            errOut += L"\n详细信息: " + lastErr;
        }
        return false;
    }

    if (isAsync_) {
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        running_.store(true);
        eventThread_ = std::thread(&VideoEncoder::AsyncEventLoop, this);
    }
    return true;
}

bool VideoEncoder::TryActivateAndConfigure(IMFActivate* activate,
                                           const EncoderInfo& info,
                                           ID3D11Device* captureD3DDevice,
                                           std::wstring& errOut) {
    ComPtr<IMFTransform> mft;
    HRESULT hr = activate->ActivateObject(IID_PPV_ARGS(&mft));
    if (FAILED(hr)) {
        errOut = L"ActivateObject(" + info.friendlyName + L") 失败: " + FormatHResult(hr);
        return false;
    }

    // Check and unlock Async MFT if required.
    bool isAsync = false;
    ComPtr<IMFAttributes> mftAttrs;
    if (SUCCEEDED(mft->GetAttributes(&mftAttrs))) {
        UINT32 asyncVal = 0;
        if (SUCCEEDED(mftAttrs->GetUINT32(MF_TRANSFORM_ASYNC, &asyncVal)) && asyncVal != 0) {
            isAsync = true;
            mftAttrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        }
        // Enable low-latency attribute if supported.
        mftAttrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    }

    // Determine whether we can bind a D3D11 Device Manager for hardware zero-copy or aux-GPU input.
    bool zeroCopy = false;
    bool auxGpu = false;
    UINT d3dAware = 0;
    if (mftAttrs) {
        mftAttrs->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
    }

    if (info.isHardware && d3dAware != 0) {
        UINT encVendor = 0;
        bool hasVend = ParseHexVendor(info.vendorId, encVendor);
        if (captureD3DDevice && (!hasVend || encVendor == cfg_.captureAdapterVendorId)) {
            ComPtr<IMFDXGIDeviceManager> mgr;
            UINT token = 0;
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&token, &mgr)) &&
                SUCCEEDED(mgr->ResetDevice(captureD3DDevice, token)) &&
                SUCCEEDED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(mgr.Get())))) {
                dxgiManager_ = mgr;
                dxgiResetToken_ = token;
                zeroCopy = true;
            }
        } else if (hasVend && encVendor != 0x1414) {
            // Cross-adapter hardware encoder (e.g., NVIDIA NVENC on an Intel-display laptop):
            // create D3D11 device on the encoder's own GPU and upload NV12 frames to it!
            ComPtr<ID3D11DeviceContext> auxCtx;
            ComPtr<ID3D11Device> auxDev = CreateD3DDeviceForVendor(encVendor, auxCtx);
            if (auxDev) {
                ComPtr<IMFDXGIDeviceManager> mgr;
                UINT token = 0;
                if (SUCCEEDED(MFCreateDXGIDeviceManager(&token, &mgr)) &&
                    SUCCEEDED(mgr->ResetDevice(auxDev.Get(), token)) &&
                    SUCCEEDED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(mgr.Get())))) {
                    dxgiManager_ = mgr;
                    dxgiResetToken_ = token;
                    auxDevice_ = auxDev;
                    auxContext_ = auxCtx;
                    auxGpu = true;
                }
            }
        }
    }

    // Configure ICodecAPI properties (CBR/VBR, bitrate, GOP size, low latency, zero B-frames).
    ComPtr<ICodecAPI> codecApi;
    if (SUCCEEDED(mft.As(&codecApi))) {
        auto setUint32 = [&](const GUID& prop, UINT32 val) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = val;
            codecApi->SetValue(&prop, &v);
        };
        auto setBool = [&](const GUID& prop, bool val) {
            VARIANT v{};
            v.vt = VT_BOOL;
            v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
            codecApi->SetValue(&prop, &v);
        };

        setUint32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
        setUint32(CODECAPI_AVEncCommonMeanBitRate, static_cast<UINT32>(cfg_.bitrateMbps) * 1'000'000U);
        setUint32(CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(std::max(1, cfg_.fps * cfg_.keyframeIntervalSec)));
        setUint32(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
        // Favor fast low-overhead real-time encoding (0=fastest .. 100=slowest/best quality)
        setUint32(CODECAPI_AVEncCommonQualityVsSpeed, 30);
        setBool(CODECAPI_AVLowLatencyMode, true);
    }

    // Configure Output Media Type (encoded bitstream).
    ComPtr<IMFMediaType> outType;
    hr = MFCreateMediaType(&outType);
    if (FAILED(hr)) return false;

    const GUID subtype = CodecToSubtype(cfg_.codec);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, subtype);
    outType->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(cfg_.bitrateMbps) * 1'000'000U);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, cfg_.width, cfg_.height);
    MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, cfg_.fps, 1);
    MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    if (cfg_.codec == VideoCodec::H264) {
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    } else if (cfg_.codec == VideoCodec::HEVC) {
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
    }

    hr = mft->SetOutputType(0, outType.Get(), 0);
    if (FAILED(hr) && cfg_.codec == VideoCodec::H264) {
        // Retry with Main profile if High profile is rejected
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
        hr = mft->SetOutputType(0, outType.Get(), 0);
    }
    if (FAILED(hr)) {
        outType->DeleteItem(MF_MT_MPEG2_PROFILE);
        hr = mft->SetOutputType(0, outType.Get(), 0);
    }
    if (FAILED(hr)) {
        errOut = L"SetOutputType(" + info.friendlyName + L") 失败: " + FormatHResult(hr);
        return false;
    }

    // Configure Input Media Type (NV12).
    ComPtr<IMFMediaType> inType;
    hr = MFCreateMediaType(&inType);
    if (FAILED(hr)) return false;
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, cfg_.width, cfg_.height);
    MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, cfg_.fps, 1);
    MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    hr = mft->SetInputType(0, inType.Get(), 0);
    if (FAILED(hr)) {
        errOut = L"SetInputType(NV12, " + info.friendlyName + L") 失败: " + FormatHResult(hr);
        return false;
    }

    // Re-apply key CodecAPI settings after types are negotiated (some MFTs reset them on SetOutputType).
    if (codecApi) {
        auto setUint32 = [&](const GUID& prop, UINT32 val) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = val;
            codecApi->SetValue(&prop, &v);
        };
        setUint32(CODECAPI_AVEncCommonMeanBitRate, static_cast<UINT32>(cfg_.bitrateMbps) * 1'000'000U);
        setUint32(CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(std::max(1, cfg_.fps * cfg_.keyframeIntervalSec)));
        setUint32(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
        setUint32(CODECAPI_AVEncCommonQualityVsSpeed, 30);
    }

    MFT_OUTPUT_STREAM_INFO outStreamInfo{};
    if (SUCCEEDED(mft->GetOutputStreamInfo(0, &outStreamInfo))) {
        mftProvidesSamples_ = (outStreamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        outputBufferSize_ = outStreamInfo.cbSize > 0 ? outStreamInfo.cbSize : (2 * 1024 * 1024);
    } else {
        mftProvidesSamples_ = false;
        outputBufferSize_ = 2 * 1024 * 1024;
    }

    if (isAsync) {
        hr = mft.As(&eventGen_);
        if (FAILED(hr)) {
            errOut = L"Async MFT 未实现 IMFMediaEventGenerator: " + FormatHResult(hr);
            return false;
        }
    }

    // Allocate aux GPU upload pool if using cross-adapter hardware encoder.
    if (auxGpu && auxDevice_) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(cfg_.width);
        td.Height = static_cast<UINT>(cfg_.height);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        for (int i = 0; i < 3; ++i) {
            if (FAILED(auxDevice_->CreateTexture2D(&td, nullptr, &auxNv12Pool_[i]))) {
                auxGpu = false;
                break;
            }
        }
    }

    if (!mftProvidesSamples_) {
        if (SUCCEEDED(MFCreateSample(&reusableOutSample_)) &&
            SUCCEEDED(MFCreateMemoryBuffer(outputBufferSize_, &reusableOutBuf_))) {
            reusableOutSample_->AddBuffer(reusableOutBuf_.Get());
        } else {
            reusableOutSample_.Reset();
            reusableOutBuf_.Reset();
        }
    }

    hr = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        errOut = L"MFT_MESSAGE_NOTIFY_BEGIN_STREAMING 失败: " + FormatHResult(hr);
        return false;
    }
    hr = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) {
        errOut = L"MFT_MESSAGE_NOTIFY_START_OF_STREAM 失败: " + FormatHResult(hr);
        return false;
    }

    mft_ = mft;
    isAsync_ = isAsync;
    useZeroCopyGpu_ = zeroCopy;
    useAuxGpu_ = auxGpu;
    activeIsHardware_ = info.isHardware;
    activeEncoderName_ = info.friendlyName;

    {
        std::lock_guard<std::mutex> lk(metaMu_);
        ComPtr<IMFMediaType> curOut;
        if (SUCCEEDED(mft_->GetOutputCurrentType(0, &curOut))) {
            outputType_ = curOut;
        } else {
            outputType_ = outType;
        }
        sequenceHeader_.clear();
    }

    LogDebug(L"Active Video Encoder: " + activeEncoderName_ +
             (useZeroCopyGpu_ ? L" [ZeroCopy GPU]" : (useAuxGpu_ ? L" [Cross-GPU HW]" : L" [CPU Buffer]")));
    return true;
}

bool VideoEncoder::SubmitGpuFrame(ID3D11Texture2D* nv12Tex, int64_t pts100ns, int64_t duration100ns) {
    if (!mft_ || !nv12Tex) return false;

    ComPtr<IMFMediaBuffer> buf;
    HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12Tex, 0, FALSE, &buf);
    if (FAILED(hr)) return false;

    ComPtr<IMF2DBuffer> buf2d;
    if (SUCCEEDED(buf.As(&buf2d))) {
        DWORD len = 0;
        if (SUCCEEDED(buf2d->GetContiguousLength(&len))) {
            buf->SetCurrentLength(len);
        }
    }

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample))) return false;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts100ns);
    sample->SetSampleDuration(duration100ns);

    if (isAsync_) {
        std::lock_guard<std::mutex> lk(inputMu_);
        if (pendingInputs_.size() >= 2) {
            pendingInputs_.pop_front(); // Drop oldest frame rather than growing latency/RAM
        }
        pendingInputs_.push_back(sample);
        inputCv_.notify_one();
        return true;
    } else {
        hr = mft_->ProcessInput(0, sample.Get(), 0);
        if (FAILED(hr)) return false;
        DrainSyncOutput();
        return true;
    }
}

bool VideoEncoder::SubmitCpuFrame(const uint8_t* nv12Data, size_t sizeBytes, int64_t pts100ns, int64_t duration100ns) {
    if (!mft_ || !nv12Data || sizeBytes == 0) return false;

    ComPtr<IMFMediaBuffer> buf;
    if (useAuxGpu_ && auxDevice_ && auxContext_) {
        int idx = auxPoolIdx_;
        auxPoolIdx_ = (auxPoolIdx_ + 1) % 3;
        auxContext_->UpdateSubresource(auxNv12Pool_[idx].Get(), 0, nullptr, nv12Data,
                                       static_cast<UINT>(cfg_.width), 0);
        if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), auxNv12Pool_[idx].Get(), 0, FALSE, &buf))) {
            return false;
        }
        ComPtr<IMF2DBuffer> buf2d;
        if (SUCCEEDED(buf.As(&buf2d))) {
            DWORD len = 0;
            if (SUCCEEDED(buf2d->GetContiguousLength(&len))) buf->SetCurrentLength(len);
        }
    } else {
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(sizeBytes), &buf))) return false;
        BYTE* dst = nullptr;
        if (FAILED(buf->Lock(&dst, nullptr, nullptr))) return false;
        memcpy(dst, nv12Data, sizeBytes);
        buf->Unlock();
        buf->SetCurrentLength(static_cast<DWORD>(sizeBytes));
    }

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample))) return false;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts100ns);
    sample->SetSampleDuration(duration100ns);

    if (isAsync_) {
        std::lock_guard<std::mutex> lk(inputMu_);
        if (pendingInputs_.size() >= 2) {
            pendingInputs_.pop_front();
        }
        pendingInputs_.push_back(sample);
        inputCv_.notify_one();
        return true;
    } else {
        HRESULT hr = mft_->ProcessInput(0, sample.Get(), 0);
        if (FAILED(hr)) return false;
        DrainSyncOutput();
        return true;
    }
}

namespace {

class MftEventCallback final : public IMFAsyncCallback {
public:
    explicit MftEventCallback(HANDLE readyEvt) : readyEvt_(readyEvt) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IMFAsyncCallback) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refCount_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&refCount_);
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult* pResult) override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            lastResult_ = pResult;
        }
        SetEvent(readyEvt_);
        return S_OK;
    }

    ComPtr<IMFAsyncResult> TakeResult() {
        std::lock_guard<std::mutex> lk(mu_);
        ComPtr<IMFAsyncResult> r = lastResult_;
        lastResult_.Reset();
        return r;
    }

private:
    LONG refCount_ = 1;
    HANDLE readyEvt_ = nullptr;
    std::mutex mu_;
    ComPtr<IMFAsyncResult> lastResult_;
};

} // namespace

void VideoEncoder::AsyncEventLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    HANDLE readyEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ComPtr<MftEventCallback> cb;
    cb.Attach(new MftEventCallback(readyEvt));

    while (running_.load()) {
        HRESULT hr = eventGen_->BeginGetEvent(cb.Get(), nullptr);
        if (FAILED(hr)) {
            break;
        }

        HANDLE waits[2] = { stopEvent_, readyEvt };
        DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (w == WAIT_OBJECT_0 || !running_.load()) {
            break;
        }

        ComPtr<IMFAsyncResult> res = cb->TakeResult();
        if (!res) continue;

        ComPtr<IMFMediaEvent> ev;
        hr = eventGen_->EndGetEvent(res.Get(), &ev);
        if (FAILED(hr) || !ev) {
            if (!running_.load()) break;
            continue;
        }

        MediaEventType met = MEUnknown;
        ev->GetType(&met);

        if (met == METransformNeedInput) {
            while (running_.load()) {
                ComPtr<IMFSample> sample;
                {
                    std::unique_lock<std::mutex> lk(inputMu_);
                    inputCv_.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                        return !pendingInputs_.empty() || !running_.load();
                    });
                    if (!running_.load()) break;
                    if (!pendingInputs_.empty()) {
                        sample = pendingInputs_.front();
                        pendingInputs_.pop_front();
                    }
                }
                if (sample) {
                    mft_->ProcessInput(0, sample.Get(), 0);
                    break;
                }
            }
        } else if (met == METransformHaveOutput) {
            MFT_OUTPUT_DATA_BUFFER outBuf{};
            ComPtr<IMFSample> allocSample;
            if (!mftProvidesSamples_) {
                if (reusableOutSample_ && reusableOutBuf_) {
                    reusableOutBuf_->SetCurrentLength(0);
                    reusableOutSample_->DeleteAllItems();
                    outBuf.pSample = reusableOutSample_.Get();
                } else {
                    ComPtr<IMFMediaBuffer> memBuf;
                    if (SUCCEEDED(MFCreateSample(&allocSample)) &&
                        SUCCEEDED(MFCreateMemoryBuffer(outputBufferSize_, &memBuf))) {
                        allocSample->AddBuffer(memBuf.Get());
                        outBuf.pSample = allocSample.Get();
                    }
                }
            }
            DWORD status = 0;
            hr = mft_->ProcessOutput(0, 1, &outBuf, &status);
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                ComPtr<IMFMediaType> newOut;
                if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &newOut))) {
                    mft_->SetOutputType(0, newOut.Get(), 0);
                    std::lock_guard<std::mutex> lk(metaMu_);
                    outputType_ = newOut;
                }
            } else if (SUCCEEDED(hr) && outBuf.pSample) {
                ExtractAndEmitSample(outBuf.pSample);
                if (mftProvidesSamples_) {
                    outBuf.pSample->Release();
                }
            }
            if (outBuf.pEvents) {
                outBuf.pEvents->Release();
            }
        }
    }

    CloseHandle(readyEvt);
    CoUninitialize();
}

void VideoEncoder::DrainSyncOutput() {
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER outBuf{};
        ComPtr<IMFSample> allocSample;
        if (!mftProvidesSamples_) {
            if (reusableOutSample_ && reusableOutBuf_) {
                reusableOutBuf_->SetCurrentLength(0);
                reusableOutSample_->DeleteAllItems();
                outBuf.pSample = reusableOutSample_.Get();
            } else {
                ComPtr<IMFMediaBuffer> memBuf;
                if (FAILED(MFCreateSample(&allocSample)) ||
                    FAILED(MFCreateMemoryBuffer(outputBufferSize_, &memBuf))) {
                    break;
                }
                allocSample->AddBuffer(memBuf.Get());
                outBuf.pSample = allocSample.Get();
            }
        }
        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &outBuf, &status);
        if (outBuf.pEvents) outBuf.pEvents->Release();

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            break;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> newOut;
            if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &newOut))) {
                mft_->SetOutputType(0, newOut.Get(), 0);
                std::lock_guard<std::mutex> lk(metaMu_);
                outputType_ = newOut;
            }
            continue;
        }
        if (SUCCEEDED(hr) && outBuf.pSample) {
            ExtractAndEmitSample(outBuf.pSample);
            if (mftProvidesSamples_) {
                outBuf.pSample->Release();
            }
        } else {
            break;
        }
    }
}

static bool DetectAnnexBKeyframe(VideoCodec codec, const uint8_t* data, size_t len) {
    if (codec == VideoCodec::AV1 || !data || len < 5) {
        return false; // Rely on MFSampleExtension_CleanPoint for AV1
    }
    // Parameter sets (VPS/SPS/PPS) and IDR slice NAL headers always appear at the
    // start of an Annex-B access unit; cap scan to 1024 bytes instead of scanning 100KB P-frames!
    const size_t scanLimit = std::min<size_t>(len, 1024);
    for (size_t i = 0; i + 4 < scanLimit; ++i) {
        if (data[i] != 0 || data[i + 1] != 0) continue;
        size_t scLen = 0;
        if (data[i + 2] == 1) {
            scLen = 3;
        } else if (data[i + 2] == 0 && data[i + 3] == 1) {
            scLen = 4;
        }
        if (scLen > 0) {
            uint8_t b = data[i + scLen];
            if (codec == VideoCodec::H264) {
                uint8_t nalType = b & 0x1F;
                if (nalType == 5) return true; // IDR slice
            } else if (codec == VideoCodec::HEVC) {
                uint8_t nalType = (b >> 1) & 0x3F;
                if (nalType >= 16 && nalType <= 21) return true; // BLA/IDR/CRA
            }
            i += scLen;
        }
    }
    return false;
}

void VideoEncoder::MaybeExtractCodecHeader(const uint8_t* bytes, size_t n, bool isKey) {
    if (!isKey || cfg_.codec == VideoCodec::AV1 || hasSequenceHeader_.load(std::memory_order_relaxed)) return;

    std::lock_guard<std::mutex> lk(metaMu_);
    if (!sequenceHeader_.empty()) {
        hasSequenceHeader_.store(true, std::memory_order_relaxed);
        return;
    }

    // Refresh outputType_ from MFT in case it populated MF_MT_MPEG_SEQUENCE_HEADER after first frame.
    ComPtr<IMFMediaType> curOut;
    if (mft_ && SUCCEEDED(mft_->GetOutputCurrentType(0, &curOut))) {
        UINT32 blobLen = 0;
        if (SUCCEEDED(curOut->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blobLen)) && blobLen > 0) {
            sequenceHeader_.resize(blobLen);
            curOut->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, sequenceHeader_.data(), blobLen, nullptr);
            outputType_ = curOut;
            hasSequenceHeader_.store(true, std::memory_order_relaxed);
            return;
        }
    }

    // Parse Annex-B NAL units for SPS/PPS (H.264: 7,8) or VPS/SPS/PPS (HEVC: 32,33,34).
    std::vector<size_t> starts;
    const size_t scanN = std::min<size_t>(n, 4096);
    for (size_t i = 0; i + 3 < scanN; ++i) {
        if (bytes[i] == 0 && bytes[i + 1] == 0) {
            if (bytes[i + 2] == 1) {
                starts.push_back(i);
                i += 2;
            } else if (i + 4 < scanN && bytes[i + 2] == 0 && bytes[i + 3] == 1) {
                starts.push_back(i);
                i += 3;
            }
        }
    }

    std::vector<uint8_t> hdr;
    for (size_t s = 0; s < starts.size(); ++s) {
        size_t pos = starts[s];
        size_t nextPos = (s + 1 < starts.size()) ? starts[s + 1] : scanN;
        size_t scLen = (bytes[pos + 2] == 1) ? 3 : 4;
        if (pos + scLen >= nextPos) continue;
        uint8_t b = bytes[pos + scLen];
        bool isParam = false;
        if (cfg_.codec == VideoCodec::H264) {
            uint8_t nal = b & 0x1F;
            isParam = (nal == 7 || nal == 8);
        } else if (cfg_.codec == VideoCodec::HEVC) {
            uint8_t nal = (b >> 1) & 0x3F;
            isParam = (nal == 32 || nal == 33 || nal == 34);
        }
        if (isParam) {
            hdr.insert(hdr.end(), bytes + pos, bytes + nextPos);
        }
    }

    if (!hdr.empty()) {
        sequenceHeader_ = std::move(hdr);
        if (outputType_) {
            outputType_->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, sequenceHeader_.data(),
                                 static_cast<UINT32>(sequenceHeader_.size()));
        }
        hasSequenceHeader_.store(true, std::memory_order_relaxed);
    }
}

bool VideoEncoder::ExtractAndEmitSample(IMFSample* sample) {
    ComPtr<IMFMediaBuffer> contiguous;
    if (FAILED(sample->ConvertToContiguousBuffer(&contiguous))) return false;

    BYTE* data = nullptr;
    DWORD curLen = 0;
    if (FAILED(contiguous->Lock(&data, nullptr, &curLen))) return false;

    EncodedPacket pkt;
    if (bufferAlloc_) {
        pkt.data = bufferAlloc_(data, curLen);
    } else {
        pkt.data.assign(data, data + curLen);
    }
    contiguous->Unlock();

    LONGLONG pts = 0;
    LONGLONG dur = 0;
    sample->GetSampleTime(&pts);
    sample->GetSampleDuration(&dur);
    if (dur <= 0) {
        dur = 10'000'000LL / std::max(1, cfg_.fps);
    }
    pkt.pts100ns = pts;
    pkt.duration100ns = dur;

    UINT32 cleanPoint = 0;
    sample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint);
    if (cleanPoint != 0) {
        mftSetsCleanPoint_ = true;
        pkt.isKeyframe = true;
    } else {
        pkt.isKeyframe = mftSetsCleanPoint_ ? false : DetectAnnexBKeyframe(cfg_.codec, pkt.data.data(), pkt.data.size());
    }

    if (pkt.isKeyframe && !hasSequenceHeader_.load(std::memory_order_relaxed)) {
        MaybeExtractCodecHeader(pkt.data.data(), pkt.data.size(), true);
    }

    if (onPacket_) {
        onPacket_(std::move(pkt));
    }
    return true;
}

ComPtr<IMFMediaType> VideoEncoder::GetOutputMediaType() const {
    std::lock_guard<std::mutex> lk(metaMu_);
    if (!outputType_) return nullptr;
    ComPtr<IMFMediaType> clone;
    if (FAILED(MFCreateMediaType(&clone))) return nullptr;
    outputType_->CopyAllItems(clone.Get());
    if (!sequenceHeader_.empty()) {
        UINT32 existing = 0;
        if (FAILED(clone->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &existing)) || existing == 0) {
            clone->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, sequenceHeader_.data(),
                           static_cast<UINT32>(sequenceHeader_.size()));
        }
    }
    return clone;
}

} // namespace ir

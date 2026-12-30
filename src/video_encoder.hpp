#pragma once

#include "common.hpp"
#include "config.hpp"
#include "ring_buffer.hpp"

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

#include <condition_variable>
#include <deque>
#include <thread>

namespace ir {

struct EncoderInfo {
    std::wstring friendlyName;
    std::wstring vendorId; // e.g., L"VEN_8086", L"VEN_10DE", L"VEN_1002", or empty for software
    bool isHardware = false;
    bool isAsync = false;
};

struct VideoEncoderConfig {
    VideoCodec codec = VideoCodec::H264;
    EncoderPreference preference = EncoderPreference::AutoHardware;
    std::wstring preferredName;
    int width = 1920;
    int height = 1080;
    int fps = 60;
    int bitrateMbps = 15;
    int keyframeIntervalSec = 2;
    UINT captureAdapterVendorId = 0;
};

// Lists all Media Foundation video encoders available on this Windows system for a given codec.
std::vector<EncoderInfo> EnumerateVideoEncoders(VideoCodec codec);

class VideoEncoder {
public:
    using PacketCallback = std::function<void(EncodedPacket&&)>;
    using BufferAllocator = std::function<PacketBytes(const uint8_t*, size_t)>;

    VideoEncoder() = default;
    ~VideoEncoder();

    bool Initialize(const VideoEncoderConfig& cfg,
                    ID3D11Device* captureD3DDevice,
                    PacketCallback onPacket,
                    std::wstring& errOut,
                    BufferAllocator bufferAlloc = nullptr);
    void Shutdown();

    // Returns true if encoder consumes D3D11 NV12 textures on the capture GPU with zero CPU readback.
    bool UsesZeroCopyGpu() const { return useZeroCopyGpu_; }

    // Submit a GPU NV12 texture (when UsesZeroCopyGpu() == true).
    bool SubmitGpuFrame(ID3D11Texture2D* nv12Tex, int64_t pts100ns, int64_t duration100ns);

    // Submit a tightly-packed CPU NV12 buffer (when UsesZeroCopyGpu() == false).
    bool SubmitCpuFrame(const uint8_t* nv12Data, size_t sizeBytes, int64_t pts100ns, int64_t duration100ns);

    std::wstring GetActiveEncoderName() const { return activeEncoderName_; }
    bool IsHardwareActive() const { return activeIsHardware_; }

    // Returns a cloned output IMFMediaType (with MF_MT_MPEG_SEQUENCE_HEADER populated if available)
    // for configuring IMFSinkWriter pass-through muxing.
    ComPtr<IMFMediaType> GetOutputMediaType() const;

private:
    bool TryActivateAndConfigure(IMFActivate* activate,
                                 const EncoderInfo& info,
                                 ID3D11Device* captureD3DDevice,
                                 std::wstring& errOut);
    void AsyncEventLoop();
    void DrainSyncOutput();
    bool ExtractAndEmitSample(IMFSample* sample);
    void MaybeExtractCodecHeader(const uint8_t* data, size_t len, bool isKey);

    VideoEncoderConfig cfg_{};
    PacketCallback onPacket_;
    BufferAllocator bufferAlloc_;

    ComPtr<IMFTransform> mft_;
    ComPtr<IMFMediaEventGenerator> eventGen_;
    ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    UINT dxgiResetToken_ = 0;

    // Reusable MFT output sample/buffer (avoids 2MB heap alloc/free every frame when !mftProvidesSamples_)
    ComPtr<IMFSample> reusableOutSample_;
    ComPtr<IMFMediaBuffer> reusableOutBuf_;

    // Cross-adapter GPU device if hardware encoder is on a different GPU than capture
    ComPtr<ID3D11Device> auxDevice_;
    ComPtr<ID3D11DeviceContext> auxContext_;
    ComPtr<ID3D11Texture2D> auxNv12Staging_;
    ComPtr<ID3D11Texture2D> auxNv12Pool_[3];
    int auxPoolIdx_ = 0;
    bool useAuxGpu_ = false;

    bool useZeroCopyGpu_ = false;
    bool isAsync_ = false;
    bool activeIsHardware_ = false;
    bool mftProvidesSamples_ = false;
    bool mftSetsCleanPoint_ = false;
    DWORD outputBufferSize_ = 0;
    std::wstring activeEncoderName_;

    std::atomic<bool> hasSequenceHeader_{ false };
    mutable std::mutex metaMu_;
    ComPtr<IMFMediaType> outputType_;
    std::vector<uint8_t> sequenceHeader_;

    // Async input queue (bounded to keep memory tiny and latency low)
    std::atomic<bool> running_{ false };
    HANDLE stopEvent_ = nullptr;
    std::thread eventThread_;
    std::mutex inputMu_;
    std::condition_variable inputCv_;
    std::deque<ComPtr<IMFSample>> pendingInputs_;
};

} // namespace ir

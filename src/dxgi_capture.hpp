#pragma once

#include "common.hpp"
#include "config.hpp"

#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <dxgi1_6.h>

namespace ir {

struct CaptureSurfaceSpec {
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

    bool operator==(const CaptureSurfaceSpec&) const = default;
    bool operator!=(const CaptureSurfaceSpec&) const = default;
};

// Returns true when incoming desktop surface dimensions or DXGI format changed
// (e.g., 1440p <-> 1080p exclusive fullscreen or SDR <-> HDR transition).
inline bool NeedsCaptureSurfaceRebuild(const CaptureSurfaceSpec& current,
                                       const CaptureSurfaceSpec& incoming) {
    return incoming.width > 0 && incoming.height > 0 &&
           incoming.format != DXGI_FORMAT_UNKNOWN &&
           (current.width != incoming.width ||
            current.height != incoming.height ||
            current.format != incoming.format);
}

// Infers DXGI input color space for D3D11 VideoProcessor1 based on surface format and output HDR state.
inline DXGI_COLOR_SPACE_TYPE InferInputColorSpace(DXGI_FORMAT fmt, bool outputIsHdr = false) {
    switch (fmt) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return outputIsHdr
                ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        default:
            return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
}

struct MonitorInfo {
    UINT adapterIndex = 0;
    UINT outputIndex = 0;
    UINT vendorId = 0;
    LUID adapterLuid{};
    HMONITOR hMonitor = nullptr;
    std::wstring adapterName;
    std::wstring deviceName;
    int width = 0;
    int height = 0;
};

// Enumerates all desktop-attached display outputs.
std::vector<MonitorInfo> EnumerateMonitors();

class DxgiCapture {
public:
    DxgiCapture();
    ~DxgiCapture();

    bool Initialize(int monitorIndex, OutputResolution targetRes, std::wstring& errOut, bool forceWgc = false);
    void Shutdown();

    // Captures a frame (or reuses the last frame if desktop is static within timeoutMs),
    // converts BGRA -> NV12 (and optionally scales) on GPU, and returns an NV12 GPU texture.
    // Returns false only on unrecoverable error (transient DXGI_ERROR_ACCESS_LOST is auto-recovered).
    bool AcquireNv12Frame(UINT timeoutMs, ComPtr<ID3D11Texture2D>& outNv12Tex, bool& outNewDesktopFrame);

    // Copies an NV12 GPU texture to a tightly packed CPU NV12 byte buffer (for CPU/cross-GPU encoder fallback).
    bool CopyNv12ToCpu(ID3D11Texture2D* nv12Tex, std::vector<uint8_t>& outNv12Bytes);

    ID3D11Device* GetDevice() const { return device_.Get(); }
    ID3D11DeviceContext* GetContext() const { return context_.Get(); }
    int GetCaptureWidth() const { return captureWidth_; }
    int GetCaptureHeight() const { return captureHeight_; }
    int GetOutputWidth() const { return outputWidth_; }
    int GetOutputHeight() const { return outputHeight_; }
    const MonitorInfo& GetMonitorInfo() const { return monitor_; }
    UINT GetDeviceVendorId() const { return deviceVendorId_; }
    bool IsUsingWgc() const { return useWgc_; }

private:
    struct WgcState;
    bool InitDuplication(std::wstring& errOut, HRESULT& outHr, bool updateInitialSize);
    bool InitWgc(std::wstring& errOut);
    void ShutdownWgc();
    bool AcquireWgcFrame(bool& outNewDesktopFrame);
    bool QueryOutputHdrState();
    bool EnsureNv12Pool(std::wstring& errOut);
    bool RebuildInputPipeline(const CaptureSurfaceSpec& spec, std::wstring& errOut, bool forceShaderFallback = false);
    bool InitShaderFallback(std::wstring& errOut);
    bool RunShaderConvertPass();
    bool InitVideoProcessor(std::wstring& errOut);
    void ReleaseDuplication();

    MonitorInfo monitor_{};
    UINT deviceVendorId_ = 0;
    bool useWgc_ = false;
    bool outputIsHdr_ = false;
    std::unique_ptr<WgcState> wgc_;
    OutputResolution targetRes_ = OutputResolution::Native;
    int captureWidth_ = 0;
    int captureHeight_ = 0;
    int outputWidth_ = 0;
    int outputHeight_ = 0;
    CaptureSurfaceSpec lastDesktopSpec_{};

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<IDXGIOutput1> output1_;
    ComPtr<IDXGIOutputDuplication> duplication_;

    // GPU color conversion & scaling (BGRA/RGBA/HDR -> NV12)
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoContext1> videoContext1_;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
    ComPtr<ID3D11VideoProcessor> videoProcessor_;

    ComPtr<ID3D11Texture2D> lastDesktopTex_;
    ComPtr<ID3D11VideoProcessorInputView> bgraInputView_;
    bool hasDesktopFrame_ = false;

    // Optional GPU shader fallback when VideoProcessor rejects an HDR/exotic DXGI format directly
    bool useShaderConvert_ = false;
    ComPtr<ID3D11ShaderResourceView> desktopSrv_;
    ComPtr<ID3D11Texture2D> sdrConvertTex_;
    ComPtr<ID3D11RenderTargetView> sdrConvertRtv_;
    ComPtr<ID3D11VertexShader> convVs_;
    ComPtr<ID3D11PixelShader> convPs_;
    ComPtr<ID3D11Buffer> convCb_;
    ComPtr<ID3D11SamplerState> convSampler_;

    static constexpr int kNv12PoolSize = 3;
    ComPtr<ID3D11Texture2D> nv12Pool_[kNv12PoolSize];
    ComPtr<ID3D11VideoProcessorOutputView> nv12OutViews_[kNv12PoolSize];
    int nv12PoolIdx_ = 0;
    int lastValidNv12Idx_ = 0;
    bool hasValidNv12_ = false;

    // Optional staging texture for CPU/cross-adapter fallback
    ComPtr<ID3D11Texture2D> nv12Staging_;
};

} // namespace ir

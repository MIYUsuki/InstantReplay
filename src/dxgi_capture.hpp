#pragma once

#include "common.hpp"
#include "config.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>

namespace ir {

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
    bool InitDuplication(std::wstring& errOut, HRESULT& outHr);
    bool InitWgc(std::wstring& errOut);
    void ShutdownWgc();
    bool AcquireWgcFrame(bool& outNewDesktopFrame);
    bool InitVideoProcessor(std::wstring& errOut);
    void ReleaseDuplication();

    MonitorInfo monitor_{};
    UINT deviceVendorId_ = 0;
    bool useWgc_ = false;
    std::unique_ptr<WgcState> wgc_;
    OutputResolution targetRes_ = OutputResolution::Native;
    int captureWidth_ = 0;
    int captureHeight_ = 0;
    int outputWidth_ = 0;
    int outputHeight_ = 0;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<IDXGIOutput1> output1_;
    ComPtr<IDXGIOutputDuplication> duplication_;

    // GPU color conversion & scaling (BGRA -> NV12)
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
    ComPtr<ID3D11VideoProcessor> videoProcessor_;

    ComPtr<ID3D11Texture2D> lastDesktopBgra_;
    ComPtr<ID3D11VideoProcessorInputView> bgraInputView_;
    bool hasDesktopFrame_ = false;

    static constexpr int kNv12PoolSize = 4;
    ComPtr<ID3D11Texture2D> nv12Pool_[kNv12PoolSize];
    ComPtr<ID3D11VideoProcessorOutputView> nv12OutViews_[kNv12PoolSize];
    int nv12PoolIdx_ = 0;

    // Optional staging texture for CPU/cross-adapter fallback
    ComPtr<ID3D11Texture2D> nv12Staging_;
};

} // namespace ir

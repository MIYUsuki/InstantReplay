#include "dxgi_capture.hpp"

#include <d3d10.h>
#include <dxgi1_5.h>
#include <inspectable.h>
#include <roapi.h>
#include <windows.foundation.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>

namespace ir {

struct DxgiCapture::WgcState {
    ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice> device;
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem> item;
    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool> framePool;
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession> session;
};

std::vector<MonitorInfo> EnumerateMonitors() {
    std::vector<MonitorInfo> list;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return list;
    }

    for (UINT ai = 0;; ++ai) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);

        for (UINT oi = 0;; ++oi) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od{};
            output->GetDesc(&od);
            if (!od.AttachedToDesktop) continue;

            MonitorInfo info;
            info.adapterIndex = ai;
            info.outputIndex = oi;
            info.vendorId = ad.VendorId;
            info.adapterLuid = ad.AdapterLuid;
            info.hMonitor = od.Monitor;
            info.adapterName = ad.Description;
            info.deviceName = od.DeviceName;
            info.width = od.DesktopCoordinates.right - od.DesktopCoordinates.left;
            info.height = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;
            list.push_back(std::move(info));
        }
    }
    return list;
}

DxgiCapture::DxgiCapture() = default;

DxgiCapture::~DxgiCapture() {
    Shutdown();
}

void DxgiCapture::Shutdown() {
    ShutdownWgc();
    ReleaseDuplication();
    nv12Staging_.Reset();
    for (int i = 0; i < kNv12PoolSize; ++i) {
        nv12OutViews_[i].Reset();
        nv12Pool_[i].Reset();
    }
    bgraInputView_.Reset();
    lastDesktopBgra_.Reset();
    videoProcessor_.Reset();
    vpEnum_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();
    output1_.Reset();
    adapter_.Reset();
    context_.Reset();
    device_.Reset();
    hasDesktopFrame_ = false;
    useWgc_ = false;
    deviceVendorId_ = 0;
}

void DxgiCapture::ShutdownWgc() {
    if (wgc_) {
        if (wgc_->session) {
            ComPtr<ABI::Windows::Foundation::IClosable> c;
            if (SUCCEEDED(wgc_->session.As(&c))) c->Close();
        }
        if (wgc_->framePool) {
            ComPtr<ABI::Windows::Foundation::IClosable> c;
            if (SUCCEEDED(wgc_->framePool.As(&c))) c->Close();
        }
        wgc_.reset();
    }
    useWgc_ = false;
}

void DxgiCapture::ReleaseDuplication() {
    duplication_.Reset();
}

bool DxgiCapture::Initialize(int monitorIndex, OutputResolution targetRes, std::wstring& errOut, bool forceWgc) {
    Shutdown();
    targetRes_ = targetRes;

    auto monitors = EnumerateMonitors();
    if (monitors.empty()) {
        errOut = L"未找到可用的桌面显示器 (DXGI Output)。";
        return false;
    }
    if (monitorIndex < 0 || monitorIndex >= static_cast<int>(monitors.size())) {
        monitorIndex = 0;
    }
    monitor_ = monitors[monitorIndex];

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        errOut = L"CreateDXGIFactory1 失败: " + FormatHResult(hr);
        return false;
    }

    hr = factory->EnumAdapters1(monitor_.adapterIndex, &adapter_);
    if (FAILED(hr)) {
        errOut = L"EnumAdapters1 失败: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IDXGIOutput> output;
    hr = adapter_->EnumOutputs(monitor_.outputIndex, &output);
    if (FAILED(hr)) {
        errOut = L"EnumOutputs 失败: " + FormatHResult(hr);
        return false;
    }
    hr = output.As(&output1_);
    if (FAILED(hr)) {
        errOut = L"QueryInterface(IDXGIOutput1) 失败: " + FormatHResult(hr);
        return false;
    }

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL chosen{};
    hr = D3D11CreateDevice(
        adapter_.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        flags,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &device_,
        &chosen,
        &context_);
    if (FAILED(hr)) {
        // Retry without VIDEO_SUPPORT? Video processor needs it, but try 11_0.
        errOut = L"D3D11CreateDevice 失败: " + FormatHResult(hr);
        return false;
    }

    // Enable D3D11 multithread protection (required when sharing device with Media Foundation MFT).
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }
    deviceVendorId_ = monitor_.vendorId;

    captureWidth_ = monitor_.width;
    captureHeight_ = monitor_.height;

    // Try DXGI Desktop Duplication first; on cross-GPU / Optimus / GpuPreference mismatch (0x887A0004)
    // or access errors, automatically fall back to Windows.Graphics.Capture (WGC) on GPU!
    std::wstring duplErr;
    HRESULT duplHr = S_OK;
    if (forceWgc || !InitDuplication(duplErr, duplHr)) {
        if (forceWgc) {
            duplHr = DXGI_ERROR_UNSUPPORTED;
            duplErr = L"forced WGC";
        }
        LogDebug(L"DXGI DuplicateOutput failed (" + FormatHResult(duplHr) + L"), falling back to Windows.Graphics.Capture (WGC)");

        // On DXGI_ERROR_UNSUPPORTED (0x887A0004, typically Windows Graphics Preference forcing a different GPU),
        // create the D3D11 device on the process's preferred hardware adapter so WGC + VideoProcessor + QSV/NVENC
        // run zero-copy on the exact GPU the user assigned!
        if (duplHr == DXGI_ERROR_UNSUPPORTED) {
            ComPtr<ID3D11Device> prefDev;
            ComPtr<ID3D11DeviceContext> prefCtx;
            D3D_FEATURE_LEVEL prefLvl{};
            if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                            &prefDev, &prefLvl, &prefCtx))) {
                ComPtr<ID3D10Multithread> pmt;
                if (SUCCEEDED(prefDev.As(&pmt))) pmt->SetMultithreadProtected(TRUE);
                device_ = prefDev;
                context_ = prefCtx;
                ComPtr<IDXGIDevice> dxgiDev;
                ComPtr<IDXGIAdapter> prefAd;
                if (SUCCEEDED(device_.As(&dxgiDev)) && SUCCEEDED(dxgiDev->GetAdapter(&prefAd))) {
                    DXGI_ADAPTER_DESC adDesc{};
                    if (SUCCEEDED(prefAd->GetDesc(&adDesc))) {
                        deviceVendorId_ = adDesc.VendorId;
                    }
                }
            }
        }

        std::wstring wgcErr;
        if (!InitWgc(wgcErr)) {
            errOut = duplErr + L"\nWGC 自动回退也失败: " + wgcErr;
            if (duplHr == DXGI_ERROR_UNSUPPORTED) {
                errOut += L"\n提示: 检测到跨显卡冲突，请在 Windows 设置 → 系统 → 屏幕 → 显示卡 中将 InstantReplay 设为「让 Windows 决定」。";
            }
            return false;
        }
    }

    // Compute output resolution (always even dimensions for NV12 / H.264 / HEVC / AV1).
    int outW = captureWidth_;
    int outH = captureHeight_;
    if (targetRes_ == OutputResolution::P1080 && (captureWidth_ > 1920 || captureHeight_ > 1080)) {
        double scale = std::min(1920.0 / captureWidth_, 1080.0 / captureHeight_);
        outW = static_cast<int>(captureWidth_ * scale + 0.5);
        outH = static_cast<int>(captureHeight_ * scale + 0.5);
    } else if (targetRes_ == OutputResolution::P720 && (captureWidth_ > 1280 || captureHeight_ > 720)) {
        double scale = std::min(1280.0 / captureWidth_, 720.0 / captureHeight_);
        outW = static_cast<int>(captureWidth_ * scale + 0.5);
        outH = static_cast<int>(captureHeight_ * scale + 0.5);
    }
    outputWidth_ = std::max(64, outW & ~1);
    outputHeight_ = std::max(64, outH & ~1);

    if (!InitVideoProcessor(errOut)) {
        return false;
    }
    return true;
}

bool DxgiCapture::InitDuplication(std::wstring& errOut, HRESULT& outHr) {
    ReleaseDuplication();
    SetThreadPerMonitorV2Dpi();

    // Try DuplicateOutput1 (DXGI 1.5) first for Windows 10/11 HDR/WDDM compatibility, fallback to DuplicateOutput.
    HRESULT hr = E_FAIL;
    ComPtr<IDXGIOutput5> output5;
    if (SUCCEEDED(output1_.As(&output5))) {
        const DXGI_FORMAT supportedFormats[] = {
            DXGI_FORMAT_B8G8R8A8_UNORM,
            DXGI_FORMAT_R8G8B8A8_UNORM,
            DXGI_FORMAT_R10G10B10A2_UNORM,
            DXGI_FORMAT_R16G16B16A16_FLOAT,
        };
        hr = output5->DuplicateOutput1(device_.Get(), 0, ARRAYSIZE(supportedFormats), supportedFormats, &duplication_);
    }
    if (FAILED(hr)) {
        hr = output1_->DuplicateOutput(device_.Get(), &duplication_);
    }
    if (hr == E_ACCESSDENIED) {
        // Attempt binding to current input desktop (works on worker threads without HWNDs).
        HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_READ);
        if (desk) {
            if (SetThreadDesktop(desk)) {
                if (output5) {
                    const DXGI_FORMAT supportedFormats[] = {
                        DXGI_FORMAT_B8G8R8A8_UNORM,
                        DXGI_FORMAT_R8G8B8A8_UNORM,
                        DXGI_FORMAT_R10G10B10A2_UNORM,
                        DXGI_FORMAT_R16G16B16A16_FLOAT,
                    };
                    hr = output5->DuplicateOutput1(device_.Get(), 0, ARRAYSIZE(supportedFormats), supportedFormats, &duplication_);
                }
                if (FAILED(hr)) {
                    hr = output1_->DuplicateOutput(device_.Get(), &duplication_);
                }
            }
            CloseDesktop(desk);
        }
    }
    outHr = hr;
    if (FAILED(hr)) {
        errOut = L"DXGI DuplicateOutput 失败 (请确认未在远程桌面/锁屏环境): " + FormatHResult(hr);
        return false;
    }

    DXGI_OUTDUPL_DESC duplDesc{};
    duplication_->GetDesc(&duplDesc);
    if (duplDesc.ModeDesc.Width > 0 && duplDesc.ModeDesc.Height > 0) {
        captureWidth_ = static_cast<int>(duplDesc.ModeDesc.Width);
        captureHeight_ = static_cast<int>(duplDesc.ModeDesc.Height);
    }
    return true;
}

bool DxgiCapture::InitWgc(std::wstring& errOut) {
    ShutdownWgc();
    if (!monitor_.hMonitor || !device_) {
        errOut = L"显示器句柄无效。";
        return false;
    }

    // Ensure WinRT runtime is initialized on either MTA or STA (UI) threads.
    HRESULT hrRo = RoInitialize(RO_INIT_MULTITHREADED);
    if (hrRo == RPC_E_CHANGED_MODE) {
        hrRo = RoInitialize(RO_INIT_SINGLETHREADED);
    }

    ComPtr<IDXGIDevice> dxgiDev;
    HRESULT hr = device_.As(&dxgiDev);
    if (FAILED(hr)) {
        errOut = L"QueryInterface(IDXGIDevice) 失败: " + FormatHResult(hr);
        return false;
    }

    ComPtr<IInspectable> inspDev;
    hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), &inspDev);
    if (FAILED(hr)) {
        errOut = L"CreateDirect3D11DeviceFromDXGIDevice 失败: " + FormatHResult(hr);
        return false;
    }

    auto state = std::make_unique<WgcState>();
    hr = inspDev.As(&state->device);
    if (FAILED(hr)) {
        errOut = L"转换 WinRT IDirect3DDevice 失败: " + FormatHResult(hr);
        return false;
    }

    using Microsoft::WRL::Wrappers::HStringReference;
    ComPtr<IGraphicsCaptureItemInterop> itemInterop;
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem).Get(),
        IID_PPV_ARGS(&itemInterop));
    if (FAILED(hr)) {
        errOut = L"获取 GraphicsCaptureItem 工厂失败 (需要 Windows 10 1903+): " + FormatHResult(hr);
        return false;
    }

    hr = itemInterop->CreateForMonitor(monitor_.hMonitor, IID_PPV_ARGS(&state->item));
    if (FAILED(hr)) {
        errOut = L"CreateForMonitor 失败: " + FormatHResult(hr);
        return false;
    }

    ABI::Windows::Graphics::SizeInt32 itemSize{ captureWidth_, captureHeight_ };
    if (SUCCEEDED(state->item->get_Size(&itemSize)) && itemSize.Width > 0 && itemSize.Height > 0) {
        captureWidth_ = itemSize.Width;
        captureHeight_ = itemSize.Height;
    }

    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePoolStatics2> poolStatics2;
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool).Get(),
        IID_PPV_ARGS(&poolStatics2));
    if (FAILED(hr)) {
        errOut = L"获取 Direct3D11CaptureFramePoolStatics2 失败 (需要 Windows 10 2004+): " + FormatHResult(hr);
        return false;
    }

    hr = poolStatics2->CreateFreeThreaded(
        state->device.Get(),
        ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
        2,
        itemSize,
        &state->framePool);
    if (FAILED(hr)) {
        errOut = L"CreateFreeThreaded FramePool 失败: " + FormatHResult(hr);
        return false;
    }

    hr = state->framePool->CreateCaptureSession(state->item.Get(), &state->session);
    if (FAILED(hr)) {
        errOut = L"CreateCaptureSession 失败: " + FormatHResult(hr);
        return false;
    }

    // Best-effort: enable cursor capture and hide Windows 11 yellow capture border.
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession2> sess2;
    if (SUCCEEDED(state->session.As(&sess2))) {
        sess2->put_IsCursorCaptureEnabled(TRUE);
    }
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession3> sess3;
    if (SUCCEEDED(state->session.As(&sess3))) {
        sess3->put_IsBorderRequired(FALSE);
    }

    hr = state->session->StartCapture();
    if (FAILED(hr)) {
        errOut = L"WGC StartCapture 失败: " + FormatHResult(hr);
        return false;
    }

    wgc_ = std::move(state);
    useWgc_ = true;
    LogDebug(L"Windows.Graphics.Capture (WGC) fallback activated cleanly.");
    return true;
}

bool DxgiCapture::AcquireWgcFrame(bool& outNewDesktopFrame) {
    outNewDesktopFrame = false;
    if (!wgc_ || !wgc_->framePool) return false;

    // Drain queued frames and keep the newest frame for lowest capture latency.
    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame> latest;
    for (;;) {
        ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame> next;
        HRESULT hr = wgc_->framePool->TryGetNextFrame(&next);
        if (FAILED(hr) || !next) break;
        if (latest) {
            ComPtr<ABI::Windows::Foundation::IClosable> c;
            if (SUCCEEDED(latest.As(&c))) c->Close();
        }
        latest = next;
    }

    if (latest) {
        ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface> surf;
        if (SUCCEEDED(latest->get_Surface(&surf)) && surf) {
            ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
            ComPtr<ID3D11Texture2D> frameTex;
            if (SUCCEEDED(surf.As(&access)) && SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&frameTex))) && frameTex) {
                D3D11_TEXTURE2D_DESC td{};
                frameTex->GetDesc(&td);
                if (static_cast<int>(td.Width) == captureWidth_ && static_cast<int>(td.Height) == captureHeight_) {
                    context_->CopyResource(lastDesktopBgra_.Get(), frameTex.Get());
                } else {
                    D3D11_BOX box{ 0, 0, 0,
                                   std::min<UINT>(td.Width, static_cast<UINT>(captureWidth_)),
                                   std::min<UINT>(td.Height, static_cast<UINT>(captureHeight_)),
                                   1 };
                    context_->CopySubresourceRegion(lastDesktopBgra_.Get(), 0, 0, 0, 0, frameTex.Get(), 0, &box);
                }
                hasDesktopFrame_ = true;
                outNewDesktopFrame = true;
            }
        }
        ComPtr<ABI::Windows::Foundation::IClosable> c;
        if (SUCCEEDED(latest.As(&c))) c->Close();
    }

    return hasDesktopFrame_;
}

bool DxgiCapture::InitVideoProcessor(std::wstring& errOut) {
    HRESULT hr = device_.As(&videoDevice_);
    if (FAILED(hr)) {
        errOut = L"QueryInterface(ID3D11VideoDevice) 失败: " + FormatHResult(hr);
        return false;
    }
    hr = context_.As(&videoContext_);
    if (FAILED(hr)) {
        errOut = L"QueryInterface(ID3D11VideoContext) 失败: " + FormatHResult(hr);
        return false;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc{};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputWidth = static_cast<UINT>(captureWidth_);
    contentDesc.InputHeight = static_cast<UINT>(captureHeight_);
    contentDesc.OutputWidth = static_cast<UINT>(outputWidth_);
    contentDesc.OutputHeight = static_cast<UINT>(outputHeight_);
    contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    hr = videoDevice_->CreateVideoProcessorEnumerator(&contentDesc, &vpEnum_);
    if (FAILED(hr)) {
        errOut = L"CreateVideoProcessorEnumerator 失败: " + FormatHResult(hr);
        return false;
    }
    hr = videoDevice_->CreateVideoProcessor(vpEnum_.Get(), 0, &videoProcessor_);
    if (FAILED(hr)) {
        errOut = L"CreateVideoProcessor 失败: " + FormatHResult(hr);
        return false;
    }

    // Configure color space: full-range sRGB input -> BT.709 studio/video range NV12 output.
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCS{};
    inCS.RGB_Range = 0;      // Full range [0..255]
    inCS.YCbCr_Matrix = 1;   // BT.709
    inCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    videoContext_->VideoProcessorSetStreamColorSpace(videoProcessor_.Get(), 0, &inCS);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCS{};
    outCS.Usage = 0;
    outCS.RGB_Range = 0;
    outCS.YCbCr_Matrix = 1;  // BT.709
    outCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoContext_->VideoProcessorSetOutputColorSpace(videoProcessor_.Get(), &outCS);

    // Disable automatic post-processing features to keep GPU power/usage minimal.
    videoContext_->VideoProcessorSetStreamAutoProcessingMode(videoProcessor_.Get(), 0, FALSE);

    // Persistent BGRA desktop copy texture (lets us release DXGI frame immediately and repeat on idle).
    D3D11_TEXTURE2D_DESC bgraDesc{};
    bgraDesc.Width = static_cast<UINT>(captureWidth_);
    bgraDesc.Height = static_cast<UINT>(captureHeight_);
    bgraDesc.MipLevels = 1;
    bgraDesc.ArraySize = 1;
    bgraDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bgraDesc.SampleDesc.Count = 1;
    bgraDesc.Usage = D3D11_USAGE_DEFAULT;
    bgraDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    hr = device_->CreateTexture2D(&bgraDesc, nullptr, &lastDesktopBgra_);
    if (FAILED(hr)) {
        errOut = L"创建桌面 BGRA 缓冲纹理失败: " + FormatHResult(hr);
        return false;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inViewDesc{};
    inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inViewDesc.Texture2D.MipSlice = 0;
    hr = videoDevice_->CreateVideoProcessorInputView(lastDesktopBgra_.Get(), vpEnum_.Get(), &inViewDesc, &bgraInputView_);
    if (FAILED(hr)) {
        errOut = L"CreateVideoProcessorInputView 失败: " + FormatHResult(hr);
        return false;
    }

    // Pool of NV12 GPU output textures (eliminates GPU stalls while encoder reads previous frame).
    D3D11_TEXTURE2D_DESC nv12Desc{};
    nv12Desc.Width = static_cast<UINT>(outputWidth_);
    nv12Desc.Height = static_cast<UINT>(outputHeight_);
    nv12Desc.MipLevels = 1;
    nv12Desc.ArraySize = 1;
    nv12Desc.Format = DXGI_FORMAT_NV12;
    nv12Desc.SampleDesc.Count = 1;
    nv12Desc.Usage = D3D11_USAGE_DEFAULT;
    nv12Desc.BindFlags = D3D11_BIND_RENDER_TARGET;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc{};
    outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outViewDesc.Texture2D.MipSlice = 0;

    for (int i = 0; i < kNv12PoolSize; ++i) {
        hr = device_->CreateTexture2D(&nv12Desc, nullptr, &nv12Pool_[i]);
        if (FAILED(hr)) {
            errOut = L"创建 NV12 GPU 纹理池失败: " + FormatHResult(hr);
            return false;
        }
        hr = videoDevice_->CreateVideoProcessorOutputView(nv12Pool_[i].Get(), vpEnum_.Get(), &outViewDesc, &nv12OutViews_[i]);
        if (FAILED(hr)) {
            errOut = L"CreateVideoProcessorOutputView 失败: " + FormatHResult(hr);
            return false;
        }
    }

    return true;
}

bool DxgiCapture::AcquireNv12Frame(UINT timeoutMs, ComPtr<ID3D11Texture2D>& outNv12Tex, bool& outNewDesktopFrame) {
    outNewDesktopFrame = false;

    if (useWgc_) {
        if (!AcquireWgcFrame(outNewDesktopFrame)) {
            return false;
        }
    } else {
        if (!duplication_) {
            std::wstring err;
            HRESULT hrInit = S_OK;
            if (!InitDuplication(err, hrInit)) {
                Sleep(50);
                return hasDesktopFrame_; // Keep repeating last frame if we already have one
            }
        }

        DXGI_OUTDUPL_FRAME_INFO frameInfo{};
        ComPtr<IDXGIResource> desktopRes;
        HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &frameInfo, &desktopRes);

        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            if (!hasDesktopFrame_) {
                return false; // Wait until we have at least one valid desktop image
            }
        } else if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            ReleaseDuplication();
            std::wstring err;
            HRESULT hrInit = S_OK;
            InitDuplication(err, hrInit);
            if (!hasDesktopFrame_) return false;
        } else if (SUCCEEDED(hr)) {
            ComPtr<ID3D11Texture2D> desktopTex;
            if (SUCCEEDED(desktopRes.As(&desktopTex))) {
                D3D11_TEXTURE2D_DESC td{};
                desktopTex->GetDesc(&td);
                if (static_cast<int>(td.Width) == captureWidth_ && static_cast<int>(td.Height) == captureHeight_) {
                    context_->CopyResource(lastDesktopBgra_.Get(), desktopTex.Get());
                    hasDesktopFrame_ = true;
                    outNewDesktopFrame = true;
                }
            }
            duplication_->ReleaseFrame();
        } else {
            return false;
        }

        if (!hasDesktopFrame_) {
            return false;
        }
    }

    // Run GPU-only BGRA -> NV12 conversion & scaling into the next texture in the pool.
    int idx = nv12PoolIdx_;
    nv12PoolIdx_ = (nv12PoolIdx_ + 1) % kNv12PoolSize;

    RECT srcRect{ 0, 0, captureWidth_, captureHeight_ };
    RECT dstRect{ 0, 0, outputWidth_, outputHeight_ };
    videoContext_->VideoProcessorSetStreamSourceRect(videoProcessor_.Get(), 0, TRUE, &srcRect);
    videoContext_->VideoProcessorSetStreamDestRect(videoProcessor_.Get(), 0, TRUE, &dstRect);
    videoContext_->VideoProcessorSetOutputTargetRect(videoProcessor_.Get(), TRUE, &dstRect);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = bgraInputView_.Get();

    HRESULT hr = videoContext_->VideoProcessorBlt(videoProcessor_.Get(), nv12OutViews_[idx].Get(), 0, 1, &stream);
    if (FAILED(hr)) {
        return false;
    }

    outNv12Tex = nv12Pool_[idx];
    return true;
}

bool DxgiCapture::CopyNv12ToCpu(ID3D11Texture2D* nv12Tex, std::vector<uint8_t>& outNv12Bytes) {
    if (!nv12Tex) return false;
    if (!nv12Staging_) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(outputWidth_);
        desc.Height = static_cast<UINT>(outputHeight_);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &nv12Staging_))) {
            return false;
        }
    }

    context_->CopyResource(nv12Staging_.Get(), nv12Tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(nv12Staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }

    const size_t ySize = static_cast<size_t>(outputWidth_) * outputHeight_;
    const size_t uvSize = ySize / 2;
    outNv12Bytes.resize(ySize + uvSize);

    const uint8_t* srcY = static_cast<const uint8_t*>(mapped.pData);
    uint8_t* dstY = outNv12Bytes.data();
    for (int r = 0; r < outputHeight_; ++r) {
        memcpy(dstY + static_cast<size_t>(r) * outputWidth_,
               srcY + static_cast<size_t>(r) * mapped.RowPitch,
               outputWidth_);
    }

    const uint8_t* srcUV = srcY + static_cast<size_t>(outputHeight_) * mapped.RowPitch;
    uint8_t* dstUV = dstY + ySize;
    const int uvRows = outputHeight_ / 2;
    for (int r = 0; r < uvRows; ++r) {
        memcpy(dstUV + static_cast<size_t>(r) * outputWidth_,
               srcUV + static_cast<size_t>(r) * mapped.RowPitch,
               outputWidth_);
    }

    context_->Unmap(nv12Staging_.Get(), 0);
    return true;
}

} // namespace ir

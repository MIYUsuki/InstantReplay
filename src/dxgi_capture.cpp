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
    convSampler_.Reset();
    convCb_.Reset();
    convPs_.Reset();
    convVs_.Reset();
    sdrConvertRtv_.Reset();
    sdrConvertTex_.Reset();
    desktopSrv_.Reset();
    bgraInputView_.Reset();
    lastDesktopTex_.Reset();
    videoProcessor_.Reset();
    vpEnum_.Reset();
    videoContext1_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();
    output1_.Reset();
    adapter_.Reset();
    context_.Reset();
    device_.Reset();
    lastDesktopSpec_ = {};
    hasDesktopFrame_ = false;
    hasValidNv12_ = false;
    lastValidNv12Idx_ = 0;
    useShaderConvert_ = false;
    outputIsHdr_ = false;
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
    if (forceWgc || !InitDuplication(duplErr, duplHr, true)) {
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

bool DxgiCapture::InitDuplication(std::wstring& errOut, HRESULT& outHr, bool updateInitialSize) {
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

    if (updateInitialSize) {
        DXGI_OUTDUPL_DESC duplDesc{};
        duplication_->GetDesc(&duplDesc);
        if (duplDesc.ModeDesc.Width > 0 && duplDesc.ModeDesc.Height > 0) {
            captureWidth_ = static_cast<int>(duplDesc.ModeDesc.Width);
            captureHeight_ = static_cast<int>(duplDesc.ModeDesc.Height);
        }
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
        ABI::Windows::Graphics::SizeInt32 contentSize{};
        bool hasContentSize = SUCCEEDED(latest->get_ContentSize(&contentSize)) &&
                              contentSize.Width > 0 && contentSize.Height > 0;

        ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface> surf;
        if (SUCCEEDED(latest->get_Surface(&surf)) && surf) {
            ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
            ComPtr<ID3D11Texture2D> frameTex;
            if (SUCCEEDED(surf.As(&access)) && SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&frameTex))) && frameTex) {
                D3D11_TEXTURE2D_DESC td{};
                frameTex->GetDesc(&td);
                const CaptureSurfaceSpec incoming{ td.Width, td.Height, td.Format };
                if (NeedsCaptureSurfaceRebuild(lastDesktopSpec_, incoming)) {
                    std::wstring rebuildErr;
                    if (!RebuildInputPipeline(incoming, rebuildErr)) {
                        LogDebug(L"WGC RebuildInputPipeline failed: " + rebuildErr);
                    }
                }
                if (lastDesktopTex_ && lastDesktopSpec_ == incoming) {
                    context_->CopyResource(lastDesktopTex_.Get(), frameTex.Get());
                    hasDesktopFrame_ = true;
                    outNewDesktopFrame = true;
                }

                // If monitor resolution changed in WGC, resize FramePool for upcoming frames.
                if (hasContentSize &&
                    (contentSize.Width != static_cast<INT32>(td.Width) ||
                     contentSize.Height != static_cast<INT32>(td.Height))) {
                    wgc_->framePool->Recreate(
                        wgc_->device.Get(),
                        ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
                        2,
                        contentSize);
                }
            }
        }
        ComPtr<ABI::Windows::Foundation::IClosable> c;
        if (SUCCEEDED(latest.As(&c))) c->Close();
    }

    return hasDesktopFrame_;
}

bool DxgiCapture::QueryOutputHdrState() {
    if (!output1_) return false;
    ComPtr<IDXGIOutput6> output6;
    if (SUCCEEDED(output1_.As(&output6))) {
        DXGI_OUTPUT_DESC1 desc1{};
        if (SUCCEEDED(output6->GetDesc1(&desc1))) {
            return desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        }
    }
    return false;
}

bool DxgiCapture::EnsureNv12Pool(std::wstring& errOut) {
    if (nv12Pool_[0]) return true;

    D3D11_TEXTURE2D_DESC nv12Desc{};
    nv12Desc.Width = static_cast<UINT>(outputWidth_);
    nv12Desc.Height = static_cast<UINT>(outputHeight_);
    nv12Desc.MipLevels = 1;
    nv12Desc.ArraySize = 1;
    nv12Desc.Format = DXGI_FORMAT_NV12;
    nv12Desc.SampleDesc.Count = 1;
    nv12Desc.Usage = D3D11_USAGE_DEFAULT;
    nv12Desc.BindFlags = D3D11_BIND_RENDER_TARGET;

    for (int i = 0; i < kNv12PoolSize; ++i) {
        HRESULT hr = device_->CreateTexture2D(&nv12Desc, nullptr, &nv12Pool_[i]);
        if (FAILED(hr)) {
            errOut = L"创建 NV12 GPU 纹理池失败: " + FormatHResult(hr);
            return false;
        }
    }
    return true;
}

bool DxgiCapture::InitShaderFallback(std::wstring& errOut) {
    if (convVs_ && convPs_ && convCb_ && convSampler_) {
        return true;
    }

    using PfnD3DCompile = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
        LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

    static HMODULE s_d3dComp = LoadLibraryW(L"d3dcompiler_47.dll");
    auto pD3DCompile = s_d3dComp
        ? reinterpret_cast<PfnD3DCompile>(GetProcAddress(s_d3dComp, "D3DCompile"))
        : nullptr;
    if (!pD3DCompile) {
        errOut = L"无法加载 d3dcompiler_47.dll 进行 HDR 着色器回退转换。";
        return false;
    }

    static const char kVsSrc[] =
        "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "VSOut main(uint id : SV_VertexID) {\n"
        "    VSOut o;\n"
        "    o.uv = float2((id << 1) & 2, id & 2);\n"
        "    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
        "    return o;\n"
        "}\n";

    static const char kPsSrc[] =
        "Texture2D srcTex : register(t0);\n"
        "SamplerState srcSamp : register(s0);\n"
        "cbuffer ConvParams : register(b0) { uint mode; uint p0; uint p1; uint p2; };\n"
        "float3 LinearToSrgb(float3 c) {\n"
        "    c = saturate(c);\n"
        "    return (c <= 0.0031308) ? (c * 12.92) : (1.055 * pow(c, 1.0 / 2.4) - 0.055);\n"
        "}\n"
        "float3 PqToLinear(float3 pq) {\n"
        "    const float m1 = 0.1593017578125;\n"
        "    const float m2 = 78.84375;\n"
        "    const float c1 = 0.8359375;\n"
        "    const float c2 = 18.8515625;\n"
        "    const float c3 = 18.6875;\n"
        "    float3 p = pow(max(pq, 0.0), 1.0 / m2);\n"
        "    float3 num = max(p - c1, 0.0);\n"
        "    float3 den = max(c2 - c3 * p, 1e-6);\n"
        "    return pow(num / den, 1.0 / m1) * 125.0;\n"
        "}\n"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
        "    float4 c = srcTex.Sample(srcSamp, uv);\n"
        "    if (mode == 1) {\n"
        "        float3 lin = max(c.rgb, 0.0);\n"
        "        float3 mapped = lin / (1.0 + max(lin - 0.75, 0.0) * 0.5);\n"
        "        return float4(LinearToSrgb(mapped), 1.0);\n"
        "    } else if (mode == 2) {\n"
        "        float3 lin = PqToLinear(saturate(c.rgb)) * 0.4;\n"
        "        float3 mapped = lin / (1.0 + lin);\n"
        "        return float4(LinearToSrgb(mapped), 1.0);\n"
        "    }\n"
        "    return float4(saturate(c.rgb), 1.0);\n"
        "}\n";

    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    HRESULT hr = pD3DCompile(kVsSrc, sizeof(kVsSrc) - 1, "ir_conv_vs", nullptr, nullptr,
                             "main", "vs_5_0", 0, 0, &vsBlob, &errBlob);
    if (FAILED(hr) || !vsBlob) {
        errOut = L"编译 HDR 转换顶点着色器失败: " + FormatHResult(hr);
        return false;
    }
    hr = pD3DCompile(kPsSrc, sizeof(kPsSrc) - 1, "ir_conv_ps", nullptr, nullptr,
                     "main", "ps_5_0", 0, 0, &psBlob, &errBlob);
    if (FAILED(hr) || !psBlob) {
        errOut = L"编译 HDR 转换像素着色器失败: " + FormatHResult(hr);
        return false;
    }

    hr = device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &convVs_);
    if (FAILED(hr)) {
        errOut = L"CreateVertexShader 失败: " + FormatHResult(hr);
        return false;
    }
    hr = device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &convPs_);
    if (FAILED(hr)) {
        errOut = L"CreatePixelShader 失败: " + FormatHResult(hr);
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 16;
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = device_->CreateBuffer(&cbd, nullptr, &convCb_);
    if (FAILED(hr)) {
        errOut = L"CreateBuffer(ConvParams) 失败: " + FormatHResult(hr);
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    hr = device_->CreateSamplerState(&sd, &convSampler_);
    if (FAILED(hr)) {
        errOut = L"CreateSamplerState 失败: " + FormatHResult(hr);
        return false;
    }
    return true;
}

bool DxgiCapture::RunShaderConvertPass() {
    if (!convVs_ || !convPs_ || !convCb_ || !desktopSrv_ || !sdrConvertRtv_) return false;

    UINT params[4] = { 0, 0, 0, 0 };
    if (lastDesktopSpec_.format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        params[0] = 1; // scRGB linear FP16
    } else if (lastDesktopSpec_.format == DXGI_FORMAT_R10G10B10A2_UNORM && outputIsHdr_) {
        params[0] = 2; // HDR10 PQ
    }
    context_->UpdateSubresource(convCb_.Get(), 0, nullptr, params, 0, 0);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<FLOAT>(lastDesktopSpec_.width);
    vp.Height = static_cast<FLOAT>(lastDesktopSpec_.height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    ID3D11RenderTargetView* rtv = sdrConvertRtv_.Get();
    ID3D11ShaderResourceView* srv = desktopSrv_.Get();
    ID3D11Buffer* cb = convCb_.Get();
    ID3D11SamplerState* samp = convSampler_.Get();

    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->RSSetViewports(1, &vp);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->VSSetShader(convVs_.Get(), nullptr, 0);
    context_->PSSetShader(convPs_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &cb);
    context_->PSSetShaderResources(0, 1, &srv);
    context_->PSSetSamplers(0, 1, &samp);
    context_->Draw(3, 0);

    // Unbind SRV & RTV cleanly to avoid resource hazards with VideoProcessor.
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}

bool DxgiCapture::RebuildInputPipeline(const CaptureSurfaceSpec& spec, std::wstring& errOut, bool forceShaderFallback) {
    if (spec.width == 0 || spec.height == 0 || spec.format == DXGI_FORMAT_UNKNOWN) {
        errOut = L"无效的捕获表面参数。";
        return false;
    }

    outputIsHdr_ = QueryOutputHdrState();

    // Release old input-dependent views/textures and VideoProcessor bound to old dimensions.
    bgraInputView_.Reset();
    desktopSrv_.Reset();
    sdrConvertRtv_.Reset();
    sdrConvertTex_.Reset();
    lastDesktopTex_.Reset();
    for (int i = 0; i < kNv12PoolSize; ++i) {
        nv12OutViews_[i].Reset();
    }
    videoProcessor_.Reset();
    vpEnum_.Reset();
    useShaderConvert_ = false;

    captureWidth_ = static_cast<int>(spec.width);
    captureHeight_ = static_cast<int>(spec.height);

    // Create persistent desktop copy texture matching exact incoming dimensions & DXGI format.
    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = spec.width;
    texDesc.Height = spec.height;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = spec.format;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = device_->CreateTexture2D(&texDesc, nullptr, &lastDesktopTex_);
    if (FAILED(hr)) {
        texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        hr = device_->CreateTexture2D(&texDesc, nullptr, &lastDesktopTex_);
        if (FAILED(hr)) {
            errOut = L"创建桌面缓存纹理失败: " + FormatHResult(hr);
            return false;
        }
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc{};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputWidth = spec.width;
    contentDesc.InputHeight = spec.height;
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

    if (!EnsureNv12Pool(errOut)) {
        return false;
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc{};
    outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outViewDesc.Texture2D.MipSlice = 0;
    for (int i = 0; i < kNv12PoolSize; ++i) {
        hr = videoDevice_->CreateVideoProcessorOutputView(nv12Pool_[i].Get(), vpEnum_.Get(), &outViewDesc, &nv12OutViews_[i]);
        if (FAILED(hr)) {
            errOut = L"CreateVideoProcessorOutputView 失败: " + FormatHResult(hr);
            return false;
        }
    }

    const DXGI_COLOR_SPACE_TYPE inColorSpace = InferInputColorSpace(spec.format, outputIsHdr_);
    const DXGI_COLOR_SPACE_TYPE outColorSpace = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;

    // Check whether hardware VideoProcessor supports direct input conversion from spec.format.
    bool directVpOk = !forceShaderFallback;
    if (directVpOk) {
        UINT fmtSupport = 0;
        if (FAILED(vpEnum_->CheckVideoProcessorFormat(spec.format, &fmtSupport)) ||
            (fmtSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) == 0) {
            directVpOk = false;
        }
    }
    if (directVpOk && videoContext1_) {
        ComPtr<ID3D11VideoProcessorEnumerator1> vpEnum1;
        if (SUCCEEDED(vpEnum_.As(&vpEnum1))) {
            BOOL convSupported = FALSE;
            if (SUCCEEDED(vpEnum1->CheckVideoProcessorFormatConversion(
                    spec.format, inColorSpace, DXGI_FORMAT_NV12, outColorSpace, &convSupported)) &&
                !convSupported) {
                directVpOk = false;
            }
        }
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inViewDesc{};
    inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inViewDesc.Texture2D.MipSlice = 0;

    if (directVpOk) {
        hr = videoDevice_->CreateVideoProcessorInputView(lastDesktopTex_.Get(), vpEnum_.Get(), &inViewDesc, &bgraInputView_);
        if (FAILED(hr)) {
            directVpOk = false;
        }
    }

    DXGI_COLOR_SPACE_TYPE effectiveStreamCs = inColorSpace;
    if (!directVpOk) {
        // Fallback: GPU shader converts HDR/exotic format -> B8G8R8A8_UNORM SDR intermediate, then VP -> NV12.
        if (!InitShaderFallback(errOut)) {
            return false;
        }
        hr = device_->CreateShaderResourceView(lastDesktopTex_.Get(), nullptr, &desktopSrv_);
        if (FAILED(hr)) {
            errOut = L"CreateShaderResourceView(desktop) 失败: " + FormatHResult(hr);
            return false;
        }

        D3D11_TEXTURE2D_DESC sdrDesc{};
        sdrDesc.Width = spec.width;
        sdrDesc.Height = spec.height;
        sdrDesc.MipLevels = 1;
        sdrDesc.ArraySize = 1;
        sdrDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sdrDesc.SampleDesc.Count = 1;
        sdrDesc.Usage = D3D11_USAGE_DEFAULT;
        sdrDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        hr = device_->CreateTexture2D(&sdrDesc, nullptr, &sdrConvertTex_);
        if (FAILED(hr)) {
            errOut = L"创建 SDR 中间转换纹理失败: " + FormatHResult(hr);
            return false;
        }
        hr = device_->CreateRenderTargetView(sdrConvertTex_.Get(), nullptr, &sdrConvertRtv_);
        if (FAILED(hr)) {
            errOut = L"CreateRenderTargetView(SDR) 失败: " + FormatHResult(hr);
            return false;
        }
        hr = videoDevice_->CreateVideoProcessorInputView(sdrConvertTex_.Get(), vpEnum_.Get(), &inViewDesc, &bgraInputView_);
        if (FAILED(hr)) {
            errOut = L"CreateVideoProcessorInputView(SDR fallback) 失败: " + FormatHResult(hr);
            return false;
        }
        useShaderConvert_ = true;
        effectiveStreamCs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }

    // Configure color-space metadata: prefer ID3D11VideoContext1 (HDR-aware), always set legacy fallback too.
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

    if (videoContext1_) {
        videoContext1_->VideoProcessorSetStreamColorSpace1(videoProcessor_.Get(), 0, effectiveStreamCs);
        videoContext1_->VideoProcessorSetOutputColorSpace1(videoProcessor_.Get(), outColorSpace);
    }

    // Disable automatic post-processing features to keep GPU power/usage minimal.
    videoContext_->VideoProcessorSetStreamAutoProcessingMode(videoProcessor_.Get(), 0, FALSE);

    // Pre-configure source/dest rects once per resolution change instead of every frame.
    RECT srcRect{ 0, 0, captureWidth_, captureHeight_ };
    RECT dstRect{ 0, 0, outputWidth_, outputHeight_ };
    videoContext_->VideoProcessorSetStreamSourceRect(videoProcessor_.Get(), 0, TRUE, &srcRect);
    videoContext_->VideoProcessorSetStreamDestRect(videoProcessor_.Get(), 0, TRUE, &dstRect);
    videoContext_->VideoProcessorSetOutputTargetRect(videoProcessor_.Get(), TRUE, &dstRect);

    lastDesktopSpec_ = spec;
    hasValidNv12_ = false;
    wchar_t dbg[160];
    swprintf_s(dbg, L"Capture input pipeline ready: %ux%u fmt=%u -> %dx%d NV12 (HDR=%d, shaderFallback=%d)",
               spec.width, spec.height, static_cast<unsigned>(spec.format),
               outputWidth_, outputHeight_, outputIsHdr_ ? 1 : 0, useShaderConvert_ ? 1 : 0);
    LogDebug(dbg);
    return true;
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
    videoContext_.As(&videoContext1_);

    const CaptureSurfaceSpec initialSpec{
        static_cast<UINT>(captureWidth_),
        static_cast<UINT>(captureHeight_),
        DXGI_FORMAT_B8G8R8A8_UNORM
    };
    return RebuildInputPipeline(initialSpec, errOut);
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
            if (!InitDuplication(err, hrInit, false)) {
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
            InitDuplication(err, hrInit, false);
            if (!hasDesktopFrame_) return false;
        } else if (SUCCEEDED(hr)) {
            // Skip full-screen GPU texture copy on cursor-only metadata updates (LastPresentTime == 0)
            // once we already have a valid desktop image.
            const bool hasPixelUpdate = (frameInfo.LastPresentTime.QuadPart != 0) || !hasDesktopFrame_;
            if (hasPixelUpdate) {
                ComPtr<ID3D11Texture2D> desktopTex;
                if (SUCCEEDED(desktopRes.As(&desktopTex)) && desktopTex) {
                    D3D11_TEXTURE2D_DESC td{};
                    desktopTex->GetDesc(&td);
                    const CaptureSurfaceSpec incoming{ td.Width, td.Height, td.Format };
                    if (NeedsCaptureSurfaceRebuild(lastDesktopSpec_, incoming)) {
                        std::wstring rebuildErr;
                        if (!RebuildInputPipeline(incoming, rebuildErr)) {
                            LogDebug(L"DXGI RebuildInputPipeline failed: " + rebuildErr);
                        }
                    }
                    if (lastDesktopTex_ && lastDesktopSpec_ == incoming) {
                        context_->CopyResource(lastDesktopTex_.Get(), desktopTex.Get());
                        hasDesktopFrame_ = true;
                        outNewDesktopFrame = true;
                    }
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

    // Fast path for static frames: reuse the already-converted GPU NV12 surface
    // without running redundant Shader/VideoProcessorBlt passes!
    if (!outNewDesktopFrame && hasValidNv12_ && nv12Pool_[lastValidNv12Idx_]) {
        outNv12Tex = nv12Pool_[lastValidNv12Idx_];
        return true;
    }

    if (useShaderConvert_ && outNewDesktopFrame) {
        RunShaderConvertPass();
    }

    if (!videoProcessor_ || !bgraInputView_) {
        return false;
    }

    // Run GPU-only color conversion & scaling into the next texture in the NV12 pool.
    int idx = nv12PoolIdx_;
    nv12PoolIdx_ = (nv12PoolIdx_ + 1) % kNv12PoolSize;
    if (!nv12OutViews_[idx]) {
        return false;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = bgraInputView_.Get();

    HRESULT hr = videoContext_->VideoProcessorBlt(videoProcessor_.Get(), nv12OutViews_[idx].Get(), 0, 1, &stream);
    if (FAILED(hr) && !useShaderConvert_ && lastDesktopSpec_.format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        // Driver rejected direct HDR VideoProcessorBlt; preserve current frame and switch to GPU shader fallback.
        ComPtr<ID3D11Texture2D> savedTex = lastDesktopTex_;
        const CaptureSurfaceSpec curSpec = lastDesktopSpec_;
        std::wstring fbErr;
        if (RebuildInputPipeline(curSpec, fbErr, true) && savedTex && lastDesktopTex_) {
            context_->CopyResource(lastDesktopTex_.Get(), savedTex.Get());
            RunShaderConvertPass();
            stream.pInputSurface = bgraInputView_.Get();
            hr = videoContext_->VideoProcessorBlt(videoProcessor_.Get(), nv12OutViews_[idx].Get(), 0, 1, &stream);
        }
    }
    if (FAILED(hr)) {
        return false;
    }

    lastValidNv12Idx_ = idx;
    hasValidNv12_ = true;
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

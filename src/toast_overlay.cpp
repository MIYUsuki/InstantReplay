#include "toast_overlay.hpp"

#include <algorithm>
#include <cmath>

namespace ir {

namespace {

constexpr wchar_t kToastWndClass[] = L"InstantReplayToastPillClass";
constexpr UINT_PTR kToastTimerId = 4101;
constexpr int kFadeInMs = 140;
constexpr int kFadeOutMs = 360;

// Signed distance from point (px, py) to a centered rounded box of half-extents (bx, by) and corner radius r.
float RoundedBoxSdf(float px, float py, float bx, float by, float r) {
    const float qx = std::fabs(px) - bx + r;
    const float qy = std::fabs(py) - by + r;
    const float outX = std::max(qx, 0.0f);
    const float outY = std::max(qy, 0.0f);
    const float outside = std::sqrt(outX * outX + outY * outY);
    const float inside = std::min(std::max(qx, qy), 0.0f);
    return outside + inside - r;
}

int QueryMonitorDpi(HMONITOR hMon) {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (HMODULE shcore = GetModuleHandleW(L"shcore.dll")) {
        if (auto fn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"))) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(fn(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx > 0) {
                return static_cast<int>(dx);
            }
        }
    }
    HDC dc = GetDC(nullptr);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return dpi;
}

} // namespace

ToastOverlay::~ToastOverlay() {
    Destroy();
}

bool ToastOverlay::Create(HINSTANCE hInst) {
    if (hwnd_) return true;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &ToastOverlay::WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kToastWndClass;
    RegisterClassExW(&wc);

    constexpr DWORD kExStyle =
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_LAYERED;

    hwnd_ = CreateWindowExW(
        kExStyle,
        kToastWndClass,
        L"",
        WS_POPUP,
        0, 0, 1, 1,
        nullptr,
        nullptr,
        hInst,
        this);

    return hwnd_ != nullptr;
}

void ToastOverlay::Destroy() {
    Hide();
    ReleaseSurface();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void ToastOverlay::ReleaseSurface() {
    if (memDc_) {
        if (oldBmp_) {
            SelectObject(memDc_, oldBmp_);
            oldBmp_ = nullptr;
        }
        DeleteDC(memDc_);
        memDc_ = nullptr;
    }
    if (dib_) {
        DeleteObject(dib_);
        dib_ = nullptr;
    }
    width_ = 0;
    height_ = 0;
}

void ToastOverlay::RenderSurface(const std::wstring& message, ToastTone tone, int dpi) {
    ReleaseSurface();

    auto sc = [&](int px) { return MulDiv(px, dpi, 96); };

    HDC screenDc = GetDC(nullptr);
    memDc_ = CreateCompatibleDC(screenDc);
    if (screenDc) ReleaseDC(nullptr, screenDc);
    if (!memDc_) return;

    HFONT font = CreateFontW(
        -sc(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HFONT oldFont = font ? static_cast<HFONT>(SelectObject(memDc_, font)) : nullptr;

    RECT calcRc{ 0, 0, sc(520), 0 };
    DrawTextW(memDc_, message.c_str(), -1, &calcRc, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    const int textW = std::min(static_cast<int>(calcRc.right - calcRc.left), sc(520));
    const int textH = std::max(static_cast<int>(calcRc.bottom - calcRc.top), sc(18));

    const int padLeft = sc(16);
    const int dotSize = sc(9);
    const int dotGap = sc(10);
    const int padRight = sc(18);
    const int padV = sc(11);

    width_ = std::max(sc(160), padLeft + dotSize + dotGap + textW + padRight);
    height_ = std::max(sc(38), textH + padV * 2);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width_;
    bmi.bmiHeader.biHeight = -height_; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    dib_ = CreateDIBSection(memDc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib_ || !bits) {
        if (oldFont) SelectObject(memDc_, oldFont);
        if (font) DeleteObject(font);
        ReleaseSurface();
        return;
    }
    oldBmp_ = static_cast<HBITMAP>(SelectObject(memDc_, dib_));

    // Opaque base pill background color (GDI draws crisp anti-aliased text onto this).
    constexpr uint8_t bgR = 18;
    constexpr uint8_t bgG = 22;
    constexpr uint8_t bgB = 30;
    auto* px = static_cast<uint32_t*>(bits);
    const uint32_t bgPixel = (0xFFu << 24) | (static_cast<uint32_t>(bgR) << 16) |
                             (static_cast<uint32_t>(bgG) << 8) | static_cast<uint32_t>(bgB);
    std::fill(px, px + static_cast<size_t>(width_) * height_, bgPixel);

    // Draw crisp text on top of the opaque dark fill.
    SetBkMode(memDc_, TRANSPARENT);
    SetTextColor(memDc_, RGB(244, 247, 252));
    RECT textRc{
        padLeft + dotSize + dotGap,
        0,
        width_ - padRight,
        height_
    };
    DrawTextW(memDc_, message.c_str(), -1, &textRc,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    GdiFlush();

    if (oldFont) SelectObject(memDc_, oldFont);
    if (font) DeleteObject(font);

    // Status accent dot color
    float dotR = 34.0f, dotG = 197.0f, dotB = 94.0f; // Emerald green (Success)
    if (tone == ToastTone::Info) {
        dotR = 245.0f; dotG = 158.0f; dotB = 11.0f;   // Amber (Info / Mute)
    } else if (tone == ToastTone::Error) {
        dotR = 239.0f; dotG = 68.0f; dotB = 68.0f;    // Coral red (Error)
    }

    const float cx = (width_ - 1) * 0.5f;
    const float cy = (height_ - 1) * 0.5f;
    const float halfW = width_ * 0.5f - 1.0f;
    const float halfH = height_ * 0.5f - 1.0f;
    const float radius = halfH;

    const float dotCx = static_cast<float>(padLeft) + dotSize * 0.5f;
    const float dotCy = height_ * 0.5f;
    const float dotRad = dotSize * 0.5f;

    // Composite rounded pill SDF, subtle 1px border, anti-aliased status dot, and premultiplied alpha.
    for (int y = 0; y < height_; ++y) {
        for (int x = 0; x < width_; ++x) {
            const float sdf = RoundedBoxSdf(x - cx, y - cy, halfW, halfH, radius);
            const float pillCov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
            if (pillCov <= 0.001f) {
                px[static_cast<size_t>(y) * width_ + x] = 0;
                continue;
            }

            uint32_t cur = px[static_cast<size_t>(y) * width_ + x];
            float r = static_cast<float>((cur >> 16) & 0xFF);
            float g = static_cast<float>((cur >> 8) & 0xFF);
            float b = static_cast<float>(cur & 0xFF);

            // Subtle 1px light glass border along outer pill edge
            const float borderMask = std::clamp(1.0f - std::fabs(sdf + 0.7f), 0.0f, 1.0f) * 0.22f;
            r = r * (1.0f - borderMask) + 255.0f * borderMask;
            g = g * (1.0f - borderMask) + 255.0f * borderMask;
            b = b * (1.0f - borderMask) + 255.0f * borderMask;

            // Smooth anti-aliased status accent dot
            const float dx = static_cast<float>(x) - dotCx;
            const float dy = static_cast<float>(y) - dotCy;
            const float dotDist = std::sqrt(dx * dx + dy * dy) - dotRad;
            const float dotCov = std::clamp(0.5f - dotDist, 0.0f, 1.0f);
            if (dotCov > 0.0f) {
                r = r * (1.0f - dotCov) + dotR * dotCov;
                g = g * (1.0f - dotCov) + dotG * dotCov;
                b = b * (1.0f - dotCov) + dotB * dotCov;
            }

            const float alphaF = pillCov * 0.92f;
            const uint8_t a8 = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(alphaF * 255.0f)), 0, 255));
            const uint8_t pr = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(r * alphaF)), 0, 255));
            const uint8_t pg = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(g * alphaF)), 0, 255));
            const uint8_t pb = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(b * alphaF)), 0, 255));
            px[static_cast<size_t>(y) * width_ + x] =
                (static_cast<uint32_t>(a8) << 24) |
                (static_cast<uint32_t>(pr) << 16) |
                (static_cast<uint32_t>(pg) << 8) |
                static_cast<uint32_t>(pb);
        }
    }
}

void ToastOverlay::UpdateAlpha(BYTE alpha) {
    if (!hwnd_ || !memDc_ || width_ <= 0 || height_ <= 0) return;

    POINT ptSrc{ 0, 0 };
    SIZE sz{ width_, height_ };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = alpha;
    bf.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(hwnd_, nullptr, &dstPos_, &sz, memDc_, &ptSrc, 0, &bf, ULW_ALPHA);
}

void ToastOverlay::Show(const std::wstring& message, ToastTone tone, int durationMs) {
    if (!hwnd_ || message.empty()) return;

    // Position on the active foreground monitor's top-right corner without stealing focus.
    HWND fg = GetForegroundWindow();
    HMONITOR hMon = fg
        ? MonitorFromWindow(fg, MONITOR_DEFAULTTOPRIMARY)
        : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        mi.rcMonitor = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    }

    const int dpi = QueryMonitorDpi(hMon);
    RenderSurface(message, tone, dpi);
    if (!memDc_ || width_ <= 0 || height_ <= 0) return;

    const int margin = MulDiv(24, dpi, 96);
    dstPos_.x = mi.rcMonitor.right - width_ - margin;
    dstPos_.y = mi.rcMonitor.top + margin;

    durationMs_ = std::max(800, durationMs);
    startTick_ = GetTickCount64();
    visible_ = true;

    UpdateAlpha(0);
    SetWindowPos(hwnd_, HWND_TOPMOST, dstPos_.x, dstPos_.y, width_, height_,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetTimer(hwnd_, kToastTimerId, 16, nullptr);
}

void ToastOverlay::Hide() {
    if (hwnd_) {
        KillTimer(hwnd_, kToastTimerId);
        if (visible_) {
            ShowWindow(hwnd_, SW_HIDE);
            visible_ = false;
        }
    }
}

void ToastOverlay::OnAnimTick() {
    if (!visible_) {
        KillTimer(hwnd_, kToastTimerId);
        return;
    }

    const ULONGLONG elapsed = GetTickCount64() - startTick_;
    if (elapsed >= static_cast<ULONGLONG>(durationMs_)) {
        Hide();
        return;
    }

    float t = 1.0f;
    if (elapsed < static_cast<ULONGLONG>(kFadeInMs)) {
        t = static_cast<float>(elapsed) / static_cast<float>(kFadeInMs);
    } else if (elapsed > static_cast<ULONGLONG>(durationMs_ - kFadeOutMs)) {
        const ULONGLONG rem = static_cast<ULONGLONG>(durationMs_) - elapsed;
        t = static_cast<float>(rem) / static_cast<float>(kFadeOutMs);
    }
    const BYTE alpha = static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(t * 255.0f)), 0, 255));
    UpdateAlpha(alpha);
}

LRESULT CALLBACK ToastOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ToastOverlay* self = reinterpret_cast<ToastOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<ToastOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_TIMER:
            if (self && wp == kToastTimerId) {
                self->OnAnimTick();
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kToastTimerId);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace ir

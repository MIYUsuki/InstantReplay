#pragma once

#include "common.hpp"

namespace ir {

enum class ToastTone {
    Success,
    Info,
    Error,
};

// Lightweight borderless/fullscreen-safe click-through layered Win32 toast pill.
// Uses WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_LAYERED
// with zero game hooking and zero focus stealing. Must be used on the UI thread.
class ToastOverlay {
public:
    ToastOverlay() = default;
    ~ToastOverlay();

    bool Create(HINSTANCE hInst);
    void Destroy();

    void Show(const std::wstring& message, ToastTone tone = ToastTone::Success, int durationMs = 2500);
    void Hide();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void RenderSurface(const std::wstring& message, ToastTone tone, int dpi);
    void ReleaseSurface();
    void UpdateAlpha(BYTE alpha);
    void OnAnimTick();

    HWND hwnd_ = nullptr;
    HDC memDc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HBITMAP oldBmp_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    POINT dstPos_{ 0, 0 };

    ULONGLONG startTick_ = 0;
    int durationMs_ = 2500;
    bool visible_ = false;
};

} // namespace ir

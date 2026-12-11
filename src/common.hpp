#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace ir {

// Returns monotonic QPC timestamp in 100-nanosecond units (Media Foundation timebase).
inline int64_t Now100ns() {
    static const int64_t freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    // Avoid 64-bit overflow: split seconds and remainder ticks.
    const int64_t secs = now.QuadPart / freq;
    const int64_t rem = now.QuadPart % freq;
    return secs * 10'000'000LL + (rem * 10'000'000LL) / freq;
}

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), len);
    return out;
}

inline std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), len, nullptr, nullptr);
    return out;
}

inline std::wstring FormatHResult(HRESULT hr) {
    wchar_t buf[64];
    swprintf_s(buf, L"0x%08X", static_cast<unsigned>(hr));
    return buf;
}

inline std::wstring GetExeDir() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring p(path);
    auto pos = p.find_last_of(L"\\/");
    return (pos != std::wstring::npos) ? p.substr(0, pos) : L".";
}

inline void EnablePerMonitorV2Dpi() {
    using SetDpiCtxFn = BOOL(WINAPI*)(HANDLE);
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        if (auto fn = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(u32, "SetProcessDpiAwarenessContext"))) {
            fn(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4))); // DPI_AWARENESS_CONTEXT_PER_MONITOR_V2
        }
    }
}

inline void SetThreadPerMonitorV2Dpi() {
    using SetThreadDpiCtxFn = HANDLE(WINAPI*)(HANDLE);
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        if (auto fn = reinterpret_cast<SetThreadDpiCtxFn>(GetProcAddress(u32, "SetThreadDpiAwarenessContext"))) {
            fn(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));
        }
    }
}

inline void LogDebug(const std::wstring& msg) {
    std::wstring line = L"[InstantReplay] " + msg + L"\n";
    OutputDebugStringW(line.c_str());
}

} // namespace ir

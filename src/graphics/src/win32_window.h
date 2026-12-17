// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cwchar>
#include <future>
#include <stop_token>
#include <thread>

#include "biwa/core/error.h"
#ifndef _WINDOWS_
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace biwa::graphics {

struct Win32Window {
    HWND window = nullptr;
    std::thread pump;
    std::atomic<bool> closed{false};
    std::stop_source close;
    bool fastmem = false;
    std::atomic<unsigned> presented{0};
    std::atomic<bool> xinput{false};
    ULONGLONG last_tick = 0;
    std::array<std::atomic<bool>, 256> keys{};
    std::atomic<bool> outdated{false};

    Status Start(HINSTANCE module, bool visible = true);
    ~Win32Window() {
        if (pump.joinable()) {
            if (window) PostMessageW(window, WM_APP, 0, 0);
            pump.join();
        }
    }
};

inline LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* display = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!display) return DefWindowProcW(window, message, wparam, lparam);
    if (message == WM_SIZE) display->outdated = true;
    if (message == WM_KILLFOCUS) {
        for (auto& key : display->keys) key = false;
    }
    if (wparam < display->keys.size()) {
        // Ignore auto-repeat so a held key cannot reactivate after Alt+Tab.
        if ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN) && !(lparam & (1L << 30))) {
            display->keys[wparam] = true;
        }
        if (message == WM_KEYUP || message == WM_SYSKEYUP) display->keys[wparam] = false;
    }
    if (message == WM_TIMER && wparam == 1) {
        const auto now = GetTickCount64();
        const double elapsed = static_cast<double>(now - display->last_tick);
        if (elapsed > 0) {
            const auto frames = display->presented.exchange(0);
            display->last_tick = now;
            wchar_t title[128]{};
            std::swprintf(title, std::size(title), L"Biwa | %.1f FPS | %.2f ms | %ls | %ls",
                          1000.0 * frames / elapsed, frames ? elapsed / frames : 0.,
                          display->xinput.load() ? L"XInput" : L"KBM", display->fastmem ? L"Fastmem" : L"Checked");
            SetWindowTextW(window, title);
        }
        return 0;
    }
    if (message == WM_CLOSE) {
        display->closed.store(true);
        display->closed.notify_all();
        display->close.request_stop();
        return 0;  // Keep the HWND alive until its Vulkan surface has been released.
    }
    if (message == WM_APP) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

inline Result<HWND> OpenWindow(HINSTANCE module, Win32Window& display, bool visible) {
    constexpr auto* kClass = L"BiwaFirstFrame";
    WNDCLASSW type{};
    type.lpfnWndProc = WindowProc;
    type.hInstance = module;
    type.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    type.lpszClassName = kClass;
    if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return Failf(Errc::kIo, "RegisterClassW failed (Win32 error {})", GetLastError());
    }

    constexpr DWORD style = WS_OVERLAPPEDWINDOW;
    RECT bounds{0, 0, 1280, 720};
    if (!AdjustWindowRect(&bounds, style, FALSE)) {
        return Failf(Errc::kIo, "AdjustWindowRect failed (Win32 error {})", GetLastError());
    }
    const HWND window = CreateWindowExW(0, kClass, L"Biwa", style, CW_USEDEFAULT, CW_USEDEFAULT,
                                        bounds.right - bounds.left, bounds.bottom - bounds.top,
                                        nullptr, nullptr, module, &display);
    if (!window) {
        return Failf(Errc::kIo, "CreateWindowExW failed (Win32 error {})", GetLastError());
    }
    display.last_tick = GetTickCount64();
    SetTimer(window, 1, 1000, nullptr);
    if (visible) ShowWindow(window, SW_SHOWNORMAL);
    return window;
}

inline Status Win32Window::Start(HINSTANCE module, bool visible) {
    // The presenting guest thread can change or exit. Keep HWND ownership
    // and message dispatch independent of guest scheduling and GPU waits.
    std::promise<Result<HWND>> ready;
    auto result = ready.get_future();
    pump = std::thread([this, module, visible, ready = std::move(ready)]() mutable {
        auto opened = OpenWindow(module, *this, visible);
        const HWND handle = opened.value_or(nullptr);
        ready.set_value(std::move(opened));
        if (!handle) return;
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        DestroyWindow(handle);
    });
    auto opened = result.get();
    if (!opened) {
        return std::unexpected(std::move(opened).error());
    }
    window = *opened;
    return {};
}

}  // namespace biwa::graphics

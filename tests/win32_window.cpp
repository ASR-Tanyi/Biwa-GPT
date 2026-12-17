// SPDX-License-Identifier: GPL-3.0-or-later

#include <iostream>
#include <string_view>
#include "../src/graphics/src/win32_window.h"

int main() {
    using namespace biwa::graphics;
    // A real HWND and independent message thread, without a GPU or an
    // interactive desktop. Never present or advance a guest frame.
    Win32Window display;
    display.fastmem = true;
    if (auto result = display.Start(GetModuleHandleW(nullptr), false); !result) {
        std::cerr << result.error() << '\n';
        return 1;
    }
    const auto window = display.window;
    SendMessageW(window, WM_KEYDOWN, 'W', 0);
    if (!display.keys['W']) return 2;
    SendMessageW(window, WM_KILLFOCUS, 0, 0);
    SendMessageW(window, WM_KEYDOWN, 'W', 1L << 30);
    if (display.keys['W']) return 3;
    display.outdated = false;
    SendMessageW(window, WM_SIZE, SIZE_MINIMIZED, 0);
    if (!display.outdated) return 4;

    display.xinput = true;
    display.presented = 60;
    wchar_t title[128]{};
    for (int attempt = 0; attempt < 50; ++attempt) {
        Sleep(50);
        SendMessageW(window, WM_GETTEXT, std::size(title), reinterpret_cast<LPARAM>(title));
        if (std::wstring_view(title).find(L"XInput") != std::wstring_view::npos) break;
    }
    const std::wstring_view text(title);
    if (!text.contains(L"FPS") || !text.contains(L"ms") || !text.contains(L"XInput") || !text.contains(L"Fastmem")) {
        std::wcerr << title << L'\n';
        return 5;
    }
    SendMessageW(window, WM_CLOSE, 0, 0);
    // Destruction has to wait for the calling thread to release the Vulkan surface.
    return display.closed && display.close.stop_requested() && IsWindow(window) ? 0 : 6;
}

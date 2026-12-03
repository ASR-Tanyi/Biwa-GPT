// SPDX-License-Identifier: GPL-3.0-or-later

#include <switch.h>

size_t __nx_heap_size = 0x1000000;
u32 __nx_applet_type = AppletType_Application;
u32 __nx_fs_num_sessions = 1;

#define DEBUG(message) svcOutputDebugString(message "\n", sizeof(message))

int main(void) {
    DEBUG("Biwa libnx window main");
    NWindow* window = nwindowGetDefault();
    if (!nwindowIsValid(window) || !appletMainLoop()) {
        DEBUG("Biwa libnx default window unavailable");
        return 1;
    }
#ifdef BIWA_WINDOW_STARTUP_CHECK
    DEBUG("Biwa libnx window-startup probe passed");
    return 0;
#else
    enum { kWidth = 1280, kHeight = 720 };
    Framebuffer framebuffer = {0};
    // Check the application NV service before libnx attempts transfer-memory setup.
    Service driver = {0};
    if (R_FAILED(smGetService(&driver, "nvdrv"))) {
        DEBUG("Biwa libnx framebuffer needs nvdrv");
        return 1;
    }
    serviceClose(&driver);
    if (R_FAILED(framebufferCreate(&framebuffer, window, kWidth, kHeight, PIXEL_FORMAT_RGBA_8888, 2))) {
        DEBUG("Biwa libnx framebuffer creation failed");
        return 1;
    }
    if (R_FAILED(framebufferMakeLinear(&framebuffer))) {
        DEBUG("Biwa libnx linear framebuffer setup failed");
        framebufferClose(&framebuffer);
        return 1;
    }

    unsigned frame = 0;
    for (; frame < 120 && appletMainLoop(); ++frame) {
        u32 stride = 0;
        u8* pixels = framebufferBegin(&framebuffer, &stride);
        if (!pixels) {
            DEBUG("Biwa libnx framebuffer acquisition failed");
            framebufferClose(&framebuffer);
            return 1;
        }
        for (unsigned y = 0; y < kHeight; ++y) {
            u32* row = (u32*)(pixels + y * stride);
            for (unsigned x = 0; x < kWidth; ++x) {
                row[x] = (((x + 4 * frame) / 64) ^ (y / 64)) & 1
                             ? RGBA8_MAXALPHA(27, 108, 202) : RGBA8_MAXALPHA(241, 160, 43);
            }
        }
        framebufferEnd(&framebuffer);
        if (frame == 0) {
            DEBUG("Biwa libnx presented a frame");
        }
    }
    framebufferClose(&framebuffer);
    return frame == 0;
#endif
}

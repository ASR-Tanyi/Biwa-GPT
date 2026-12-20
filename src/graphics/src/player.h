// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>

#include "biwa/runtime/display.h"
#include "biwa/runtime/module.h"

namespace biwa::graphics {

struct DisplayRect {
    int x, y, width, height;
    bool operator==(const DisplayRect&) const = default;
};

constexpr DisplayRect FitDisplay(int width, int height) {
    if (width <= 0 || height <= 0) return {};
    const auto w = std::min<std::int64_t>(width, std::int64_t{height} * 16 / 9);
    const auto h = std::max<std::int64_t>(1, std::min<std::int64_t>(height, std::int64_t{width} * 9 / 16));
    return {int((width - w) / 2), int((height - h) / 2), int(w), int(h)};
}

// Keep the phase across small scheduling delays. After a stall, resume from
// the current time instead of presenting a burst of missed frames.
struct FramePacer {
    using Time = std::chrono::steady_clock::time_point;
    Time next{};
    unsigned interval = 1;
    Time Schedule(Time now, unsigned requested = 1) {
        const auto period = runtime::kVsyncPeriod * requested;
        if (!requested || interval != requested || next == Time{} || now >= next + period) next = now;
        interval = requested;
        const auto target = std::max(next, now);
        next += period;
        return target;
    }
};

struct PlayerInput {
    std::uint16_t buttons = 0;  // XInput button mask
    std::uint8_t left_trigger = 0, right_trigger = 0;
    std::array<int, 4> sticks{};
};

inline void AddStickButtons(BiwaPadState& pad) {
    for (unsigned i = 0; i < 4; ++i) {
        const auto value = pad.sticks[i];
        const unsigned base = i < 2 ? 16 : 20;
        if (value < -16383) pad.buttons |= 1u << (base + (i % 2 ? 3 : 0));
        if (value > 16383) pad.buttons |= 1u << (base + (i % 2 ? 1 : 2));
    }
}

inline BiwaPadState MapPlayerInput(bool focused, const PlayerInput& input, auto down) {
    BiwaPadState pad{};
    if (!focused) return pad;
    // Npad order: A B X Y LS RS L R ZL ZR + - Left Up Right Down.
    // Preserve face-button positions. Virtual keys 13/8 are Enter/Backspace,
    // and 37 through 40 are the cursor keys.
    constexpr std::array<int, 16> keys{'K','J','I','U','F','H','Q','E','Z','C',13,8,37,38,39,40};
    constexpr std::array<unsigned, 16> masks{
        0x2000, 0x1000, 0x8000, 0x4000, 0x40, 0x80, 0x100, 0x200, 0, 0, 0x10, 0x20, 4, 1, 8, 2};
    for (unsigned i = 0; i < keys.size(); ++i) {
        if ((input.buttons & masks[i]) || down(keys[i])) pad.buttons |= 1u << i;
    }
    if (input.left_trigger > 30) pad.buttons |= 1u << 8;
    if (input.right_trigger > 30) pad.buttons |= 1u << 9;
    // WASD and numeric keypad 4/2/6/8.
    constexpr std::array<int, 4> negative{'A', 'S', 100, 98}, positive{'D', 'W', 102, 104};
    for (unsigned i = 0; i < 4; ++i) {
        const int raw = std::clamp(input.sticks[i], -32767, 32767);
        const int dead = i < 2 ? 7849 : 8689;
        const int analog = (std::max(0, raw - dead) - std::max(0, -raw - dead)) * 32767 / (32767 - dead);
        const bool low = down(negative[i]), high = down(positive[i]);
        const int value = (low || high) ? (int(high) - int(low)) * 32767 : analog;
        pad.sticks[i] = value;
    }
    AddStickButtons(pad);
    return pad;
}

}  // namespace biwa::graphics

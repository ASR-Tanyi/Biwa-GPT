// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <vector>

#include "biwa/graphics/frame.h"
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

// Nearest rank, including stalls. The first present has no previous frame.
inline double FrameP99(std::span<const float> times) {
    if (times.empty()) return 0;
    std::vector<float> samples(times.begin(), times.end());
    const auto rank = samples.end() - 1 - static_cast<std::ptrdiff_t>(samples.size() / 100);
    std::nth_element(samples.begin(), rank, samples.end());
    return *rank;
}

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

inline BiwaPadState MapPlayerInput(bool focused, const PlayerInput& input, auto down, const InputConfig& config = {}) {
    BiwaPadState pad{};
    if (!focused) return pad;
    // Npad order: A B X Y LS RS L R ZL ZR + - Left Up Right Down.
    const auto held = [&](unsigned slot) { return config.keys[slot] && down(config.keys[slot]); };
    constexpr std::array<unsigned, 16> masks{
        0x2000, 0x1000, 0x8000, 0x4000, 0x40, 0x80, 0x100, 0x200, 0, 0, 0x10, 0x20, 4, 1, 8, 2};
    for (unsigned i = 0; i < masks.size(); ++i) {
        if ((input.buttons & masks[i]) || held(i)) pad.buttons |= 1u << i;
    }
    if (input.left_trigger > 30) pad.buttons |= 1u << 8;
    if (input.right_trigger > 30) pad.buttons |= 1u << 9;
    for (unsigned i = 0; i < 4; ++i) {
        const int raw = std::clamp(input.sticks[i], -32767, 32767);
        const int dead = std::clamp(config.deadzones[i / 2], 0, 32766);
        const int analog = (std::max(0, raw - dead) - std::max(0, -raw - dead)) * 32767 / (32767 - dead);
        const bool low = held(16 + i), high = held(20 + i);
        const int value = (low || high) ? (int(high) - int(low)) * 32767 : analog;
        pad.sticks[i] = value;
    }
    AddStickButtons(pad);
    return pad;
}

}  // namespace biwa::graphics

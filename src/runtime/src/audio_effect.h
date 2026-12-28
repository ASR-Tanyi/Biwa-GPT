// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace biwa::runtime {

using MixChannel = std::array<float, 240>;

// One persistent DSP slot. All delays are measured on the 48 kHz output clock.
class AudioEffect {
   public:
    bool Configure(std::span<const std::byte> data, unsigned channels, std::size_t& remaining);
    void Process(std::span<MixChannel> buffers);
    unsigned order() const { return order_; }

   private:
    struct Line {
        std::size_t begin = 0, length = 0, cursor = 0;
        float decay = 0, high_decay = 0;
        std::array<float, 6> low{};
    };
    float Tap(const Line& line, unsigned channel, unsigned delay) const;
    void Push(Line& line, unsigned channel, float sample);
    void Delay(std::span<float> samples);
    void Reverb(std::span<float> samples);

    unsigned type_ = 0, mix_ = 0, order_ = 0, count_ = 0;
    std::array<unsigned, 6> inputs_{}, outputs_{};
    float dry_ = 0, wet_ = 0, input_gain_ = 0, feedback_ = 0, spread_ = 0, filter_ = 0;
    float early_ = 0, late_ = 0, coloration_ = 0;
    unsigned predelay_ = 0, reflection_ = 0;
    Line delay_;
    std::array<Line, 4> reflections_{};
    std::vector<float> history_;
};

}  // namespace biwa::runtime

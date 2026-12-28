// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_effect.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace biwa::runtime {
namespace {
constexpr unsigned kDelay = 3, kReverb = 4;
constexpr unsigned kSamplesPerMs = 48;
}  // namespace

bool AudioEffect::Configure(std::span<const std::byte> data, unsigned channels, std::size_t& remaining) {
    const auto bypass = [&] {
        *this = {};
        return false;
    };
    if (data.size() != 0xc0 || data[2] == std::byte{}) return bypass();
    const auto word = [&](unsigned offset) {
        std::uint32_t value;
        std::memcpy(&value, data.data() + offset, sizeof(value));
        return value;
    };
    const auto q14 = [&](unsigned offset, float maximum = 1.f) {
        std::int32_t value;
        std::memcpy(&value, data.data() + offset, sizeof(value));
        return std::clamp(value / 16384.f, 0.f, maximum);
    };
    const auto type = std::to_integer<unsigned>(data[0]);
    const auto count = word(0x2c) >> 16;
    if ((type != kDelay && type != kReverb) || (count != 1 && count != 2 && count != 4 && count != 6) ||
        count > (word(0x2c) & 0xffff)) return bypass();

    const auto mix = word(4);
    bool reset = data[1] != std::byte{} || type != type_ || mix != mix_ || count != count_;
    type_ = type;
    count_ = count;
    mix_ = mix;
    order_ = word(0x18);
    for (unsigned c = 0; c < count; ++c) {
        inputs_[c] = std::to_integer<unsigned>(data[0x20 + c]);
        outputs_[c] = std::to_integer<unsigned>(data[0x26 + c]);
        if (inputs_[c] >= channels || outputs_[c] >= channels) return bypass();
    }

    std::size_t required = 0;
    const auto reserve = [&](Line& line, unsigned frames) {
        reset |= line.length != frames;
        line.begin = required;
        line.length = frames;
        required += frames * count;
    };
    if (type == kDelay) {
        const unsigned ms = word(0x34);
        if (ms > word(0x30) || ms > 5000) return bypass();
        reserve(delay_, std::max(1u, ms * kSamplesPerMs));
        input_gain_ = q14(0x3c);
        feedback_ = q14(0x40);
        wet_ = q14(0x44);
        dry_ = q14(0x48);
        spread_ = q14(0x4c);
        filter_ = q14(0x50) * 0.95f;
    } else {
        // Approximate the room modes with early taps and four diffuse feedback
        // paths. RT60 sets the gain per trip, independently for the high band.
        predelay_ = static_cast<unsigned>(q14(0x3c, 500) * kSamplesPerMs);
        reflection_ = (4 + 2 * std::min(word(0x34), 5u)) * kSamplesPerMs;
        reserve(delay_, predelay_ + 3 * reflection_ + 1);
        early_ = q14(0x38);
        late_ = q14(0x44);
        const auto decay = std::max(0.05f, q14(0x48, 20));
        const auto ratio = std::max(0.05f, q14(0x4c, 2));
        coloration_ = q14(0x50);
        input_gain_ = q14(0x54);
        wet_ = q14(0x58);
        dry_ = q14(0x5c);
        const unsigned scale = 32 + std::min(word(0x40), 5u) * 4;
        constexpr unsigned lengths[]{29, 37, 43, 53};
        for (unsigned i = 0; i < reflections_.size(); ++i) {
            auto& line = reflections_[i];
            const unsigned frames = lengths[i] * scale + 1;
            reserve(line, frames);
            line.decay = std::pow(0.001f, frames / (48000.f * decay));
            line.high_decay = std::pow(0.001f, frames / (48000.f * decay * ratio));
        }
    }
    if (required > remaining) return bypass();
    remaining -= required;
    if (reset) {
        history_ = std::vector<float>(required);
        delay_.cursor = 0;
        delay_.low = {};
        for (auto& line : reflections_) {
            line.cursor = 0;
            line.low = {};
        }
    }
    return true;
}

float AudioEffect::Tap(const Line& line, unsigned c, unsigned delay) const {
    const auto pos = line.cursor < delay ? line.cursor + line.length - delay : line.cursor - delay;
    return history_[line.begin + pos * count_ + c];
}

void AudioEffect::Push(Line& line, unsigned c, float value) {
    history_[line.begin + line.cursor * count_ + c] = std::abs(value) < 1.e-20f ? 0.f : value;
}

void AudioEffect::Delay(std::span<float> samples) {
    std::array<float, 6> echoes{};
    for (unsigned c = 0; c < count_; ++c) echoes[c] = Tap(delay_, c, 0);
    for (unsigned c = 0; c < count_; ++c) {
        const auto paired = count_ > 1 && c < 4 ? c ^ 1u : c;
        const float input = input_gain_ * samples[c] + feedback_ * std::lerp(echoes[c], echoes[paired], spread_);
        auto& low = delay_.low[c];
        low = std::lerp(input, low, filter_);
        Push(delay_, c, low);
        samples[c] = dry_ * samples[c] + wet_ * echoes[c];
    }
}

void AudioEffect::Reverb(std::span<float> samples) {
    for (unsigned c = 0; c < count_; ++c) {
        Push(delay_, c, samples[c] * input_gain_);
        const auto input = Tap(delay_, c, predelay_);
        const float early = 0.6f * input + 0.3f * Tap(delay_, c, predelay_ + reflection_) +
                            0.1f * Tap(delay_, c, predelay_ + 3 * reflection_);
        float sum = 0;
        std::array<float, 4> taps{};
        for (unsigned i = 0; i < taps.size(); ++i) {
            auto& line = reflections_[i];
            const float tap = Tap(line, c, 0);
            auto& low = line.low[c];
            low += (0.7f - 0.6f * coloration_) * (tap - low);
            taps[i] = low * line.decay + (tap - low) * line.high_decay;
            sum += taps[i];
        }
        // A Householder reflection distributes energy without amplifying it.
        for (unsigned i = 0; i < taps.size(); ++i)
            Push(reflections_[i], c, 0.5f * (input + sum) - taps[i]);
        samples[c] = dry_ * samples[c] + wet_ * (early_ * early + late_ * 0.5f * sum);
    }
}

void AudioEffect::Process(std::span<MixChannel> buffers) {
    if (!type_) return;
    for (unsigned frame = 0; frame < MixChannel{}.size(); ++frame) {
        std::array<float, 6> samples{};
        // Snapshot all inputs before overwriting any aliased output.
        for (unsigned c = 0; c < count_; ++c) samples[c] = buffers[inputs_[c]][frame];
        if (type_ == kDelay) {
            Delay(samples);
        } else {
            Reverb(samples);
            for (auto& line : reflections_)
                if (++line.cursor == line.length) line.cursor = 0;
        }
        if (++delay_.cursor == delay_.length) delay_.cursor = 0;
        for (unsigned c = 0; c < count_; ++c) buffers[outputs_[c]][frame] = samples[c];
    }
}

}  // namespace biwa::runtime

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <vector>

namespace biwa::runtime {
using AudioClock = std::chrono::steady_clock;
inline constexpr auto kAudioPeriod = std::chrono::milliseconds(5);
using AudioBlock = std::array<float, 240 * 2>;
using PcmBlock = std::array<std::int16_t, 240 * 2>;
class HeadlessAudioRenderer;
class AudioDevice;
struct AudioOutputStats;

// Count one drain per refill, excluding startup and repeated empty callbacks.
class EndpointMonitor {
   public:
    void Callback(AudioOutputStats& stats, AudioClock::time_point now, unsigned padding);
    void Filled() { armed_ = true; }
   private:
    AudioClock::time_point last_{};
    bool armed_ = false;
};

void Downmix(float* stereo, std::span<const float> channels, float gain);
PcmBlock Quantize(const AudioBlock& block, float volume);

// audout owns submitted samples until the final frame of a tag is mixed.
struct AudioOut {
    struct Buffer {
        std::uint64_t tag;
        std::vector<std::int16_t> samples;
        std::size_t offset = 0;
    };
    unsigned channels = 2;
    float volume = 1;
    bool running = false;
    bool signalled = false;
    std::uint64_t played = 0;
    std::deque<Buffer> pending;
    std::deque<std::uint64_t> released;
    void Mix(AudioBlock& block);
    void Release();
    AudioClock::time_point Deadline(AudioClock::time_point next) const;
};

// Driven under the IPC lock. All streams contribute to one block before
// quantization, including when a delayed guest catches up on several ticks.
class AudioMixer {
   public:
    AudioMixer();
    ~AudioMixer();
    bool Open(const std::filesystem::path& path, bool playback);
    bool Finish(AudioOutputStats* stats = nullptr);
    void Advance(AudioClock::time_point now);
    AudioClock::time_point Next() const { return next_; }
    std::vector<std::weak_ptr<HeadlessAudioRenderer>> renderers;
    std::vector<std::weak_ptr<AudioOut>> outputs;
    float volume = 1;

   private:
    void Header();
    AudioClock::time_point next_{};
    std::ofstream wav_;
    std::uint32_t bytes_ = 0;
    std::uint64_t out_frames_ = 0;
    std::unique_ptr<AudioDevice> device_;
};
}  // namespace biwa::runtime

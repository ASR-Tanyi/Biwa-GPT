// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "audio_effect.h"
#include "audio_mixer.h"
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace biwa::runtime {

class GuestMemory;

struct AudioRendererConfig {
    std::uint32_t sample_rate;
    std::uint32_t sample_count;
    std::uint32_t mix_buffers;
    std::uint32_t submixes;
    std::uint32_t voices;
    std::uint32_t sinks;
    std::uint32_t effects;
    std::uint32_t performance_frames;
    std::uint32_t splitters;
    std::uint32_t splitter_destinations;
    std::uint32_t revision;

    std::uint32_t RevisionNumber() const { return (revision >> 24) - '0'; }
    std::uint32_t PoolCount() const { return effects + 4 * voices; }
    std::uint32_t VoiceInputSize() const { return RevisionNumber() >= 15 ? 0x188 : 0x170; }
    std::uint32_t EffectOutputSize() const { return RevisionNumber() >= 9 ? 0x90 : 0x10; }
    std::uint64_t WorkSize() const;
    static std::expected<AudioRendererConfig, std::uint32_t> Parse(std::span<const std::uint32_t> words);
};

// Guest protocol and frame timing are independent of any host audio device.
// Callers serialize all access using the IPC lock.
class HeadlessAudioRenderer {
   public:
    using Clock = std::chrono::steady_clock;

    explicit HeadlessAudioRenderer(AudioRendererConfig config);
    void Start(Clock::time_point now);
    void Stop(Clock::time_point now);
    [[nodiscard]] Clock::time_point EventDeadline() const { return event_deadline_; }
    bool ClearEvent(Clock::time_point now);
    bool Running() const { return running_; }
    const AudioRendererConfig config;
    std::uint32_t time_limit = 100;
    float voice_drop = 1.0f;

    std::expected<std::vector<std::byte>, std::uint32_t> Update(const GuestMemory& memory,
                                                                std::span<const std::byte> input,
                                                                std::uint64_t output_size, Clock::time_point now);

   private:
    friend class AudioMixer;
    struct Mix {
        std::vector<MixChannel> buffers;
        std::vector<unsigned> effects;
        unsigned destination = 0;
        float gain = 1;
        std::array<float, 24 * 24> matrix{};
    };
    struct Pool {
        std::uint64_t address = 0;
        std::uint64_t size = 0;
        std::uint32_t state = 0;
    };
    struct Wave {
        std::uint64_t remaining = 0;
        std::uint32_t loop_samples = 0;
        std::int32_t repeats = 0;
        bool end_of_stream = false;
        unsigned end = 0, loop_end = 0;
        bool looping = false;
        std::vector<std::int16_t> pcm;
    };
    struct Voice {
        std::array<Wave, 4> waves{};
        std::uint64_t played_samples = 0;
        std::uint32_t consumed = 0;
        std::uint32_t sample_rate = 0;
        std::uint32_t pitch = 0;
        std::uint64_t fraction = 0;
        unsigned head = 0;
        bool used = false;
        bool playing = false;
        bool reset_at_loop = false;
        unsigned channels = 0;
        unsigned destination = 0;
        std::array<std::array<float, 24>, 6> gains{};
        std::array<std::int16_t, 2> history{};
    };

    void Advance(Clock::time_point now, AudioBlock* block = nullptr);
    void AdvanceVoice(Voice& voice, std::uint64_t samples);
    void Render(Voice& voice);
    void MixBlock(AudioBlock& block);
    void Routes(Voice& voice, std::span<const std::byte> data, std::span<const std::byte> channels);
    void UpdateMixes(std::span<const std::byte> mixes, std::span<const std::byte> sinks);
    void Decode(const GuestMemory& memory, Voice& voice, Wave& wave, std::span<const std::byte> data,
                std::span<const std::byte> descriptor, unsigned begin, unsigned end);
    std::uint32_t UpdatePool(const GuestMemory& memory, Pool& pool, std::span<const std::byte> bytes);
    void UpdateVoice(const GuestMemory& memory, Voice& voice, std::span<const std::byte> bytes);

    std::vector<Mix> mixes_;
    std::vector<unsigned> mix_order_;
    std::vector<AudioEffect> effects_;
    std::array<unsigned, 6> sink_{0, 1, 2, 3, 4, 5};
    unsigned sink_channels_ = 2;
    bool logged_effect_ = false;
    std::vector<Pool> pools_;
    std::vector<Voice> voices_;
    bool running_ = false;
    std::uint64_t elapsed_ = 0;
    Clock::time_point next_frame_{};
    Clock::time_point event_deadline_ = Clock::time_point::max();
};

}  // namespace biwa::runtime

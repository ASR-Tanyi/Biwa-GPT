// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_renderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "biwa/runtime/memory.h"
#include "horizon_result.h"

namespace biwa::runtime {
namespace {

// The event remains signalled until ResetSignal/ClearEvent. Frame accounting is
// based on elapsed time so missed host wakeups do not drop guest audio frames.
constexpr auto kFramePeriod = std::chrono::milliseconds(5);
constexpr auto kInvalidRevision = HorizonResult(153, 1537);
constexpr auto kInvalidUpdate = HorizonResult(153, 41);
constexpr auto kInvalidParameter = KernelResult(14);
constexpr std::uint32_t kFractionScale = 1u << 16;
enum Section { kBehavior = 1, kPool, kVoice, kChannel, kEffect, kMix, kSink, kPerformance, kSplitter, kRenderer };
using UpdateHeader = std::array<std::uint32_t, 16>;

constexpr std::uint64_t Align(std::uint64_t n, std::uint64_t alignment) {
    return (n + alignment - 1) & ~(alignment - 1);
}

template <class T>
T Read(std::span<const std::byte> data, std::size_t offset) {
    T value;
    std::memcpy(&value, data.data() + offset, sizeof(T));
    return value;
}

template <class T>
void Write(std::span<std::byte> data, std::size_t offset, T value) {
    std::memcpy(data.data() + offset, &value, sizeof(T));
}

}  // namespace

std::expected<AudioRendererConfig, std::uint32_t> AudioRendererConfig::Parse(std::span<const std::uint32_t> words) {
    if (words.size() != 13) {
        return std::unexpected(kInvalidParameter);
    }
    const auto revision = words[12];
    if ((revision & 0xffffff) != 0x564552 || revision >> 24 < '1' || revision >> 24 > '0' + 15) {
        return std::unexpected(kInvalidRevision);
    }
    // 0x22 and 0x23 specify automatic execution on the DSP.
    if ((words[8] & 0xffffff00) != 0 || words[11] != 0 ||
        (words[0] != 32000 && words[0] != 48000) || words[1] != words[0] / 200 ||
        words[2] == 0 || words[2] > 256 || words[3] >= 256 || words[4] == 0 || words[4] > 1024 ||
        words[5] == 0 || words[5] > 256 || words[6] > 256 || words[7] > 256 || words[9] > 256 || words[10] > 256) {
        return std::unexpected(kInvalidParameter);
    }
    return AudioRendererConfig{words[0], words[1], words[2], words[3], words[4], words[5], words[6],
                               words[7], words[9], words[10], revision};
}

std::uint64_t AudioRendererConfig::WorkSize() const {
    // Horizon's page-rounded DSP work-buffer ABI. The headless implementation
    // stores its own state, but reports the same reservation to the client.
    const auto rev = RevisionNumber();
    const auto mixes = submixes + 1;
    const auto upsamplers = sinks + submixes;
    const auto sample_buffers = Align((upsamplers * 960 + sample_count * 4) * (mix_buffers + 6), 64);
    const auto voice_states = Align(voices * (rev >= 15 ? 0x238 : 0x220), 16);
    auto bytes = sample_buffers + Align(mix_buffers * 4, 64) + submixes * 0x400 + mixes * 0x940 +
                 voices * 0x1d0 + voice_states + Align(voices * 8, 16) + Align(mixes * 8, 16);
    if (rev >= 2) {
        const auto node_states = 4 * mixes * mixes + 12 * mixes + 2 * (Align(mixes, 64) / 8);
        const auto edge_matrix = Align(mixes * mixes, 64) / 8;
        bytes += Align(node_states + edge_matrix, 16) + splitters * 0x20;
        bytes += rev >= 15 ? Align(splitter_destinations * 0x130, 16)
                           : rev >= 12 ? Align(splitter_destinations * 8, 16) : splitter_destinations * 0xe0;
        if (rev < 5) {
            bytes += Align(splitter_destinations * 4, 16);
        }
        if (rev >= 12 && splitters && splitter_destinations) {
            bytes += Align(splitter_destinations * (rev >= 14 ? 0xe0 : 0x80), 64);
        }
    }
    bytes = Align(bytes + PoolCount() * 0x30 + 0x50 + (rev >= 9 ? effects * 0x80 : 0), 64);
    bytes += upsamplers * 0x280 + effects * (0x4c0 + (rev >= 9 ? 0x80 : 0)) +
             voices * 0x100 + sinks * 0x170 + 0x40;
    if (performance_frames) {
        const auto targets = voices + mixes + effects + sinks;
        const auto frame = rev >= 5 ? 0x990 + targets * 0x18 : 0x658 + targets * 0x10;
        bytes += Align(frame * (performance_frames + 1), 64) + 0xc0;
    }
    const auto commands = rev < 5 ? 0x18000 : 0x3f8 + submixes * 0x5a38 + effects * 0x840 + sinks * 0x148 +
        splitter_destinations * 0x540 + voices * ((rev >= 8 ? 0x308 : 0x2e0) + splitters * 0x68) +
        (voices + submixes + effects + sinks + 0x65) * 64;
    return Align(bytes + commands + 0x7e, 4096);
}

HeadlessAudioRenderer::HeadlessAudioRenderer(AudioRendererConfig parameters)
    : config(parameters), pools_(config.PoolCount()), voices_(config.voices) {}

void HeadlessAudioRenderer::Start(Clock::time_point now) {
    if (!running_) {
        running_ = true;
        next_frame_ = event_deadline_ = now + kFramePeriod;
    }
}

void HeadlessAudioRenderer::Stop(Clock::time_point now) {
    Advance(now);
    running_ = false;
    event_deadline_ = Clock::time_point::max();
}

bool HeadlessAudioRenderer::ClearEvent(Clock::time_point now) {
    if (event_deadline_ > now) {
        return false;
    }
    Advance(now);
    event_deadline_ = next_frame_;
    return true;
}

void HeadlessAudioRenderer::Advance(Clock::time_point now) {
    if (!running_ || now < next_frame_) {
        return;
    }
    const auto frames = (now - next_frame_) / kFramePeriod + 1;
    next_frame_ += frames * kFramePeriod;
    elapsed_ += frames;
    for (auto& voice : voices_) {
        if (voice.playing) {
            AdvanceVoice(voice, frames);
        }
    }
}

void HeadlessAudioRenderer::AdvanceVoice(Voice& voice, std::uint64_t frames) {
    const auto rate = std::uint64_t{voice.sample_rate} * voice.pitch;
    constexpr auto denominator = std::uint64_t{200} * kFractionScale;
    const auto scaled = (frames % denominator) * (rate % denominator) + voice.fraction;
    auto samples = frames * (rate / denominator) + (frames / denominator) * (rate % denominator) + scaled / denominator;
    voice.fraction = scaled % denominator;
    while (samples && voice.waves[voice.head].remaining) {
        auto& wave = voice.waves[voice.head];
        const auto played = std::min(samples, wave.remaining);
        wave.remaining -= played;
        samples -= played;
        voice.played_samples += played;
        if (wave.remaining) {
            break;
        }
        if (wave.repeats && wave.loop_samples) {
            if (voice.reset_at_loop) {
                voice.played_samples = 0;
            }
            // Account for whole loops arithmetically when a host wakeup is late.
            const auto available = samples / wave.loop_samples;
            const auto loops = wave.repeats < 0 ? available :
                std::min(available, static_cast<std::uint64_t>(wave.repeats - 1));
            samples -= loops * wave.loop_samples;
            if (!voice.reset_at_loop) {
                voice.played_samples += loops * wave.loop_samples;
            }
            if (wave.repeats > 0) {
                wave.repeats -= static_cast<std::int32_t>(loops + 1);
            }
            wave.remaining = wave.loop_samples;
            continue;
        }
        if (wave.end_of_stream) {
            voice.played_samples = 0;
        }
        ++voice.consumed;
        voice.head = (voice.head + 1) % voice.waves.size();
    }
}

std::uint32_t HeadlessAudioRenderer::UpdatePool(const GuestMemory& memory, Pool& pool,
                                                std::span<const std::byte> bytes) {
    constexpr std::uint32_t request_detach = 2, detached = 3, request_attach = 4, attached = 5;
    const auto requested = Read<std::uint32_t>(bytes, 0x10);
    if (requested == request_attach) {
        const auto address = Read<std::uint64_t>(bytes, 0);
        const auto size = Read<std::uint64_t>(bytes, 8);
        if (address && size && memory.CanAccess(address, size, GuestAccess::kRead)) {
            pool = {address, size, attached};
        }
    } else if (requested == request_detach) {
        pool = {.state = detached};
    } else if (requested == 0 || requested == 1 || requested == 6) {
        pool = {};
    }
    return pool.state;
}

void HeadlessAudioRenderer::UpdateVoice(Voice& voice, std::span<const std::byte> data) {
    if (!Read<std::uint8_t>(data, 9)) {
        voice = {};
        return;
    }
    const auto layout_delta = config.RevisionNumber() >= 15 ? 0x18 : 0;
    const auto state = Read<std::uint8_t>(data, 0xa);
    const auto count = std::min(Read<std::uint32_t>(data, 0x3c + layout_delta), 4u);
    const auto head = Read<std::uint16_t>(data, 0x40 + layout_delta) % 4;
    if (!voice.used || Read<std::uint8_t>(data, 8)) {
        voice = {};
        voice.head = head;
    }
    voice.used = true;
    voice.sample_rate = std::min(Read<std::uint32_t>(data, 0xc), 192000u);
    const auto pitch = Read<float>(data, 0x1c);
    voice.pitch = std::isfinite(pitch) && pitch > 0 ? std::clamp(pitch, 0.0f, 16.0f) * kFractionScale : 0;
    voice.playing = state == 0;
    voice.reset_at_loop = config.RevisionNumber() >= 5 && (Read<std::uint8_t>(data, 0x15c + layout_delta) & 1);
    const auto flush = config.RevisionNumber() >= 5 ? std::min<unsigned>(Read<std::uint8_t>(data, 0x159 + layout_delta), 4) : 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto index = (head + i) % 4;
        const auto wave = data.subspan(0x60 + layout_delta + index * 0x38, 0x38);
        if (Read<std::uint8_t>(wave, 0x1a) || voice.waves[index].remaining) {
            continue;  // Already submitted or still queued.
        }
        const auto begin = Read<std::int32_t>(wave, 0x10);
        const auto end = Read<std::int32_t>(wave, 0x14);
        if (begin < 0 || end <= begin || !Read<std::uint64_t>(wave, 0) || !Read<std::uint64_t>(wave, 8)) {
            continue;
        }
        const auto loop_begin = Read<std::int32_t>(wave, 0x30);
        const auto loop_end = Read<std::int32_t>(wave, 0x34);
        const bool bounded_loop = config.RevisionNumber() >= 8 && loop_begin >= begin && loop_end <= end &&
                                  loop_end > loop_begin;
        const auto repeats = Read<std::uint8_t>(wave, 0x18) ?
            (config.RevisionNumber() >= 8 ? Read<std::int32_t>(wave, 0x1c) : -1) : 0;
        voice.waves[index] = {static_cast<std::uint32_t>(end - begin),
                              static_cast<std::uint32_t>(bounded_loop ? loop_end - loop_begin : end - begin),
                              repeats, Read<std::uint8_t>(wave, 0x19) != 0};
    }
    if (state == 1) {
        for (auto& wave : voice.waves) {
            voice.consumed += wave.remaining != 0;
            wave = {};
        }
        voice.head = head;
        voice.played_samples = voice.fraction = 0;
    } else {
        for (unsigned i = 0; i < flush && voice.waves[voice.head].remaining; ++i) {
            voice.waves[voice.head] = {};
            voice.head = (voice.head + 1) % voice.waves.size();
            ++voice.consumed;
        }
    }
}

std::expected<std::vector<std::byte>, std::uint32_t> HeadlessAudioRenderer::Update(
    const GuestMemory& memory, std::span<const std::byte> input, std::uint64_t output_size, Clock::time_point now) {
    if (input.size() < sizeof(UpdateHeader)) {
        return std::unexpected(kInvalidUpdate);
    }
    const auto sizes = Read<UpdateHeader>(input, 0);
    if (sizes.front() != config.revision || sizes[kBehavior] != 0x10 || sizes[kPool] != pools_.size() * 0x20 ||
        sizes[kChannel] != voices_.size() * 0x70 || sizes[kVoice] != voices_.size() * config.VoiceInputSize() ||
        sizes[kEffect] != config.effects * 0xc0 || sizes[kSink] != config.sinks * 0x140 ||
        sizes[kPerformance] != 0x10 || sizes[kRenderer] != 0) {
        return std::unexpected(kInvalidUpdate);
    }
    constexpr std::array input_order{kBehavior, kPool, kChannel, kVoice, kEffect, kSplitter, kMix, kSink, kPerformance};
    std::array<std::span<const std::byte>, kRenderer + 1> sections;
    std::size_t consumed = sizeof(UpdateHeader);
    for (auto section : input_order) {
        if (sizes[section] > input.size() - consumed) {
            return std::unexpected(kInvalidUpdate);
        }
        sections[section] = input.subspan(consumed, sizes[section]);
        consumed += sizes[section];
    }
    if (consumed != sizes.back() || Read<std::uint32_t>(sections[kBehavior], 0) != config.revision) {
        return std::unexpected(kInvalidUpdate);
    }

    UpdateHeader reply{};
    reply[0] = config.revision;
    reply[kPool] = pools_.size() * 0x10;
    reply[kVoice] = voices_.size() * 0x10;
    reply[kEffect] = config.effects * config.EffectOutputSize();
    reply[kSink] = config.sinks * 0x20;
    reply[kPerformance] = 0x10;
    reply[kBehavior] = 0xb0;
    reply[kRenderer] = config.RevisionNumber() >= 5 ? 0x10 : 0;
    constexpr std::array output_order{kPool, kVoice, kEffect, kSink, kPerformance, kBehavior, kRenderer};
    reply.back() = sizeof(UpdateHeader);
    for (const auto section : output_order) {
        reply.back() += reply[section];
    }
    if (reply.back() > output_size) {
        return std::unexpected(kInvalidUpdate);
    }
    std::vector<std::byte> output(reply.back());
    Write(std::span(output), 0, reply);
    std::array<std::span<std::byte>, kRenderer + 1> out;
    std::size_t offset = sizeof(UpdateHeader);
    for (auto section : output_order) {
        out[section] = std::span(output).subspan(offset, reply[section]);
        offset += reply[section];
    }
    Advance(now);
    for (std::size_t i = 0; i < pools_.size(); ++i) {
        const auto status = UpdatePool(memory, pools_[i], sections[kPool].subspan(i * 0x20, 0x20));
        Write(out[kPool], i * 0x10, status);
    }
    for (std::size_t i = 0; i < voices_.size(); ++i) {
        auto& voice = voices_[i];
        const auto size = config.VoiceInputSize();
        UpdateVoice(voice, sections[kVoice].subspan(i * size, size));
        Write(out[kVoice], i * 0x10, voice.played_samples);
        Write(out[kVoice], i * 0x10 + 8, voice.consumed);
    }
    // Disabled effects report their bypass state. Effects with a supplied
    // configuration acknowledge the update without processing a sample.
    for (std::size_t i = 0; i < config.effects; ++i) {
        const auto effect = sections[kEffect].subspan(i * 0xc0, 0xc0);
        const auto used = Read<std::uint8_t>(effect, 0) != 0 && Read<std::uint8_t>(effect, 2) != 0;
        Write(out[kEffect], i * config.EffectOutputSize(), static_cast<std::uint8_t>(used ? 3 : 4));
    }
    if (reply[kRenderer]) {
        Write(out[kRenderer], 0, elapsed_);
    }
    if (running_) {
        // A successful RequestUpdate clears the same readable event as ResetSignal.
        event_deadline_ = next_frame_;
    }
    return output;
}

}  // namespace biwa::runtime

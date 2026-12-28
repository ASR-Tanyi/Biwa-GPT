// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_renderer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "biwa/runtime/memory.h"
#include "horizon_result.h"

namespace biwa::runtime {
namespace {

// The event remains signalled until ResetSignal/ClearEvent. Frame accounting is
// based on elapsed time so missed host wakeups do not drop guest audio frames.
constexpr auto kInvalidRevision = HorizonResult(153, 1537);
constexpr auto kInvalidUpdate = HorizonResult(153, 41);
constexpr auto kInvalidParameter = KernelResult(14);
constexpr std::uint32_t kFractionScale = 1u << 16;
enum Section { kBehavior = 1, kPool, kVoice, kChannel, kEffect, kMix, kSink, kPerformance, kSplitter, kRenderer };
using UpdateHeader = std::array<std::uint32_t, 16>;

constexpr std::uint64_t Align(std::uint64_t n, std::uint64_t alignment) {
    return (n + alignment - 1) & ~(alignment - 1);
}

template <class T> T Read(std::span<const std::byte> data, std::size_t offset) {
    T value;
    std::memcpy(&value, data.data() + offset, sizeof(T));
    return value;
}

template <class T> void Write(std::span<std::byte> data, std::size_t offset, T value) {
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
    if ((words[8] & 0xffffff00) != 0 || words[11] != 0 || (words[0] != 32000 && words[0] != 48000) ||
        words[1] != words[0] / 200 || words[2] == 0 || words[2] > 256 || words[3] >= 256 || words[4] == 0 ||
        words[4] > 1024 || words[5] == 0 || words[5] > 256 || words[6] > 256 || words[7] > 256 || words[9] > 256 ||
        words[10] > 256) {
        return std::unexpected(kInvalidParameter);
    }
    return AudioRendererConfig{words[0], words[1], words[2], words[3],  words[4], words[5],
                               words[6], words[7], words[9], words[10], revision};
}

std::uint64_t AudioRendererConfig::WorkSize() const {
    // Horizon's page-rounded DSP work-buffer ABI. The headless implementation
    // stores its own state, but reports the same reservation to the client.
    const auto rev = RevisionNumber();
    const auto mixes = submixes + 1;
    const auto upsamplers = sinks + submixes;
    const auto sample_buffers = Align((upsamplers * 960 + sample_count * 4) * (mix_buffers + 6), 64);
    const auto voice_states = Align(voices * (rev >= 15 ? 0x238 : 0x220), 16);
    auto bytes = sample_buffers + Align(mix_buffers * 4, 64) + submixes * 0x400 + mixes * 0x940 + voices * 0x1d0 +
                 voice_states + Align(voices * 8, 16) + Align(mixes * 8, 16);
    if (rev >= 2) {
        const auto node_states = 4 * mixes * mixes + 12 * mixes + 2 * (Align(mixes, 64) / 8);
        const auto edge_matrix = Align(mixes * mixes, 64) / 8;
        bytes += Align(node_states + edge_matrix, 16) + splitters * 0x20;
        bytes += rev >= 15   ? Align(splitter_destinations * 0x130, 16)
                 : rev >= 12 ? Align(splitter_destinations * 8, 16)
                             : splitter_destinations * 0xe0;
        if (rev < 5) {
            bytes += Align(splitter_destinations * 4, 16);
        }
        if (rev >= 12 && splitters && splitter_destinations) {
            bytes += Align(splitter_destinations * (rev >= 14 ? 0xe0 : 0x80), 64);
        }
    }
    bytes = Align(bytes + PoolCount() * 0x30 + 0x50 + (rev >= 9 ? effects * 0x80 : 0), 64);
    bytes += upsamplers * 0x280 + effects * (0x4c0 + (rev >= 9 ? 0x80 : 0)) + voices * 0x100 + sinks * 0x170 + 0x40;
    if (performance_frames) {
        const auto targets = voices + mixes + effects + sinks;
        const auto frame = rev >= 5 ? 0x990 + targets * 0x18 : 0x658 + targets * 0x10;
        bytes += Align(frame * (performance_frames + 1), 64) + 0xc0;
    }
    const auto commands = rev < 5 ? 0x18000
                                  : 0x3f8 + submixes * 0x5a38 + effects * 0x840 + sinks * 0x148 +
                                        splitter_destinations * 0x540 +
                                        voices * ((rev >= 8 ? 0x308 : 0x2e0) + splitters * 0x68) +
                                        (voices + submixes + effects + sinks + 0x65) * 64;
    return Align(bytes + commands + 0x7e, 4096);
}

HeadlessAudioRenderer::HeadlessAudioRenderer(AudioRendererConfig parameters)
    : config(parameters), mixes_(config.submixes + 1), effects_(config.effects), pools_(config.PoolCount()),
      voices_(config.voices) {
    mixes_[0].buffers.resize(2);
}

void HeadlessAudioRenderer::Start(Clock::time_point now) {
    if (!running_) {
        running_ = true;
        next_frame_ = event_deadline_ = now + kAudioPeriod;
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

void HeadlessAudioRenderer::Advance(Clock::time_point now, AudioBlock* block) {
    while (running_ && next_frame_ <= now) {
        next_frame_ += kAudioPeriod;
        ++elapsed_;
        for (auto& mix : mixes_)
            for (auto& buffer : mix.buffers) buffer.fill(0);
        for (auto& voice : voices_) {
            if (voice.playing && voice.waves[voice.head].remaining) Render(voice);
        }
        // Delay and reverb tails outlive the wave buffers that fed them.
        AudioBlock discarded{};
        MixBlock(block ? *block : discarded);
    }
}

void HeadlessAudioRenderer::Render(Voice& voice) {
    constexpr auto denominator = std::uint64_t{48000} * kFractionScale;
    const auto step = std::uint64_t{voice.sample_rate} * voice.pitch;
    if (!step) return;
    for (unsigned frame = 0; frame < 240; ++frame) {
        const auto& wave = voice.waves[voice.head];
        if (!wave.remaining) break;
        const auto index = (wave.looping ? wave.loop_end : wave.end) - wave.remaining;
        const float weight = float(voice.fraction) / denominator;
        const auto& next = voice.waves[(voice.head + 1) % 4];
        for (unsigned c = 0; c < voice.channels && !wave.pcm.empty(); ++c) {
            const auto offset = index * voice.channels + c;
            if (offset >= wave.pcm.size()) break;
            const float a = wave.pcm[offset];
            float b = a;
            if (wave.remaining > 1 && offset + voice.channels < wave.pcm.size())
                b = wave.pcm[offset + voice.channels];
            else if (wave.repeats && wave.loop_samples)
                b = wave.pcm[(wave.loop_end - wave.loop_samples) * voice.channels + c];
            else if (next.remaining && next.pcm.size() > c)
                b = next.pcm[c];
            const float sample = std::lerp(a, b, weight) / 32768.f;
            if (voice.destination >= mixes_.size()) continue;
            auto& buffers = mixes_[voice.destination].buffers;
            for (unsigned i = 0; i < buffers.size(); ++i)
                if (voice.gains[c][i] != 0) buffers[i][frame] += sample * voice.gains[c][i];
        }
        voice.fraction += step;
        AdvanceVoice(voice, voice.fraction / denominator);
        voice.fraction %= denominator;
    }
}

void HeadlessAudioRenderer::Decode(const GuestMemory& memory, Voice& voice, Wave& wave, std::span<const std::byte> data,
                                   std::span<const std::byte> descriptor, unsigned begin, unsigned end) {
    const auto format = Read<std::uint8_t>(data, 11);
    const auto address = Read<std::uint64_t>(descriptor, 0);
    const auto size = Read<std::uint64_t>(descriptor, 8);
    const auto samples = std::uint64_t{end - begin} * voice.channels;
    if (!samples || samples > 8 * 1024 * 1024 || address > UINT64_MAX - size) return;
    // Bound the aggregate decoded queue even when guest buffers alias each other.
    std::uint64_t queued = samples;
    for (const auto& v : voices_)
        for (const auto& w : v.waves)
            queued += w.pcm.size();
    if (queued > 64 * 1024 * 1024) return;
    if (format == 2) {
        const auto stride = voice.channels * 2;
        if (end > size / stride) return;
        wave.pcm.resize(samples);
        if (!memory.Read(address + std::uint64_t{begin} * stride, std::as_writable_bytes(std::span(wave.pcm))))
            wave.pcm.clear();
        return;
    }
    if (format != 6 || voice.channels != 1) return;
    // DSP ADPCM stores a predictor and scale followed by 14 high-nibble-first codes.
    const auto offset = config.RevisionNumber() >= 15 ? 0x18 : 0;
    std::array<std::int16_t, 16> coefficients{};
    if (Read<std::uint64_t>(data, 0x50 + offset) < sizeof(coefficients) ||
        !memory.Read(Read<std::uint64_t>(data, 0x48 + offset), std::as_writable_bytes(std::span(coefficients))))
        return;
    std::array<std::int16_t, 3> context{};
    if (Read<std::uint64_t>(descriptor, 0x28) >= sizeof(context) &&
        memory.Read(Read<std::uint64_t>(descriptor, 0x20), std::as_writable_bytes(std::span(context))))
        voice.history = {context[1], context[2]};
    const auto first = begin / 14;
    const auto bytes = std::uint64_t{(end - 1) / 14} * 8 + 2 + ((end - 1) % 14) / 2;
    if (bytes > size) return;
    std::vector<std::uint8_t> encoded(bytes - first * 8);
    if (!memory.Read(address + first * 8, std::as_writable_bytes(std::span(encoded)))) return;
    wave.pcm.resize(samples);
    for (unsigned i = begin; i < end; ++i) {
        const auto frame = (i / 14 - first) * 8;
        const auto header = encoded[frame];
        const auto predictor = (header >> 4) & 7;
        const auto packed = encoded[frame + 1 + i % 14 / 2];
        const int code = (i & 1) ? packed & 15 : packed >> 4;
        const int residual = (code >= 8 ? code - 16 : code) * (1 << (header & 15));
        const auto prediction = std::int64_t{coefficients[predictor * 2]} * voice.history[0] +
                                std::int64_t{coefficients[predictor * 2 + 1]} * voice.history[1];
        const auto sample = std::clamp<std::int64_t>(residual + ((prediction + 1024) >> 11), -32768, 32767);
        wave.pcm[i - begin] = static_cast<std::int16_t>(sample);
        voice.history = {wave.pcm[i - begin], voice.history[0]};
    }
}

static float Gain(std::span<const std::byte> bytes, unsigned offset) {
    const auto gain = Read<float>(bytes, offset);
    return std::isfinite(gain) ? std::clamp(gain, -128.f, 128.f) : 0;
}

void HeadlessAudioRenderer::UpdateMixes(std::span<const std::byte> mixes, std::span<const std::byte> sinks) {
    // Dirty-only updates have a 32-byte prefix. Keep unchanged mix matrices.
    if (mixes.size() >= 32 && Read<unsigned>(mixes, 0) == 0xcafebabe) mixes = mixes.subspan(32);
    for (; mixes.size() >= 0x930; mixes = mixes.subspan(0x930)) {
        auto id = Read<unsigned>(mixes, 0x10);
        if (id >= mixes_.size()) continue;
        auto& mix = mixes_[id];
        mix.gain = Gain(mixes, 0);
        mix.buffers.resize(std::min(24u, Read<unsigned>(mixes, 8)));
        mix.destination = Read<unsigned>(mixes, 0x924);
        for (unsigned i = 0; i < mix.matrix.size(); ++i)
            mix.matrix[i] = Gain(mixes, 0x24 + i * 4);
    }
    // Process each submix once after all of its sources. Invalid links and
    // cycles are disconnected from the final mix.
    std::array<unsigned, 256> incoming{};
    mix_order_.clear();
    for (unsigned id = 1; id < mixes_.size(); ++id) {
        const auto dest = mixes_[id].destination;
        if (dest < mixes_.size()) ++incoming[dest];
    }
    for (unsigned id = 1; id < mixes_.size(); ++id)
        if (!incoming[id]) mix_order_.push_back(id);
    for (unsigned i = 0; i < mix_order_.size(); ++i) {
        const auto dest = mixes_[mix_order_[i]].destination;
        if (dest && dest < mixes_.size() && !--incoming[dest]) mix_order_.push_back(dest);
    }
    mix_order_.push_back(0);
    for (; sinks.size() >= 0x140; sinks = sinks.subspan(0x140)) {
        if (Read<unsigned char>(sinks, 0) != 1 || !Read<unsigned char>(sinks, 1)) continue;
        const auto count = Read<unsigned>(sinks, 0x120);
        if (count != 1 && count != 2 && count != 6) continue;
        sink_channels_ = count;
        // Convert the device sink's FL, FR, BL, BR, FC, LFE order.
        constexpr unsigned order[]{0, 1, 4, 5, 2, 3};
        for (unsigned i = 0; i < count; ++i)
            sink_[i] = Read<unsigned char>(sinks, 0x124 + order[i]);
        break;
    }
}

void HeadlessAudioRenderer::Routes(Voice& voice, std::span<const std::byte> data, std::span<const std::byte> channels) {
    const unsigned offset = config.RevisionNumber() >= 15 ? 0x18 : 0;
    voice.gains = {};
    voice.destination = Read<unsigned>(data, 0x58 + offset);
    const auto volume = Gain(data, 0x20);
    for (unsigned c = 0; c < voice.channels; ++c) {
        const auto resource = Read<unsigned>(data, 0x140 + offset + 4 * c);
        if (resource >= config.voices) continue;
        for (unsigned i = 0; i < 24; ++i)
            voice.gains[c][i] = volume * Gain(channels, resource * 0x70 + 4 + i * 4);
    }
}

void HeadlessAudioRenderer::MixBlock(AudioBlock& block) {
    for (const auto id : mix_order_) {
        auto& mix = mixes_[id];
        for (const auto slot : mix.effects) effects_[slot].Process(mix.buffers);
        if (!id || mix.destination >= mixes_.size()) continue;
        auto& destination = mixes_[mix.destination].buffers;
        for (unsigned i = 0; i < mix.buffers.size(); ++i) {
            for (unsigned j = 0; j < destination.size(); ++j) {
                const float gain = mix.gain * mix.matrix[i * 24 + j];
                if (!gain) continue;
                for (unsigned f = 0; f < destination[j].size(); ++f)
                    destination[j][f] += mix.buffers[i][f] * gain;
            }
        }
    }
    const auto& final = mixes_[0];
    for (unsigned f = 0; f < block.size() / 2; ++f) {
        std::array<float, 6> device{};
        for (unsigned i = 0; i < sink_channels_; ++i)
            if (sink_[i] < final.buffers.size()) device[i] = final.buffers[sink_[i]][f];
        Downmix(&block[2 * f], std::span(device).first(sink_channels_), final.gain);
    }
}

void HeadlessAudioRenderer::AdvanceVoice(Voice& voice, std::uint64_t samples) {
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
            const auto loops =
                wave.repeats < 0 ? available : std::min(available, static_cast<std::uint64_t>(wave.repeats - 1));
            samples -= loops * wave.loop_samples;
            if (!voice.reset_at_loop) {
                voice.played_samples += loops * wave.loop_samples;
            }
            if (wave.repeats > 0) {
                wave.repeats -= static_cast<std::int32_t>(loops + 1);
            }
            wave.remaining = wave.loop_samples;
            wave.looping = true;
            continue;
        }
        if (wave.end_of_stream) {
            voice.played_samples = 0;
        }
        wave = {};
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

void HeadlessAudioRenderer::UpdateVoice(const GuestMemory& memory, Voice& voice, std::span<const std::byte> data) {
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
    const auto channels = Read<unsigned>(data, 0x18);
    if (channels != voice.channels) {
        voice.waves = {};
        voice.channels = channels <= 6 ? channels : 0;
    }
    voice.used = true;
    voice.sample_rate = std::min(Read<std::uint32_t>(data, 0xc), 192000u);
    const auto pitch = Read<float>(data, 0x1c);
    voice.pitch = std::isfinite(pitch) && pitch > 0 ? std::clamp(pitch, 0.0f, 16.0f) * kFractionScale : 0;
    voice.playing = state == 0;
    voice.reset_at_loop = config.RevisionNumber() >= 5 && (Read<std::uint8_t>(data, 0x15c + layout_delta) & 1);
    const auto flush =
        config.RevisionNumber() >= 5 ? std::min<unsigned>(Read<std::uint8_t>(data, 0x159 + layout_delta), 4) : 0;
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
        const bool bounded_loop =
            config.RevisionNumber() >= 8 && loop_begin >= begin && loop_end <= end && loop_end > loop_begin;
        const auto repeats =
            Read<std::uint8_t>(wave, 0x18) ? (config.RevisionNumber() >= 8 ? Read<std::int32_t>(wave, 0x1c) : -1) : 0;
        voice.waves[index] = {static_cast<std::uint32_t>(end - begin),
                              static_cast<std::uint32_t>(bounded_loop ? loop_end - loop_begin : end - begin),
                              repeats,
                              Read<std::uint8_t>(wave, 0x19) != 0,
                              unsigned(end - begin),
                              unsigned(bounded_loop ? loop_end - begin : end - begin)};
        Decode(memory, voice, voice.waves[index], data, wave, begin, end);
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

std::expected<std::vector<std::byte>, std::uint32_t> HeadlessAudioRenderer::Update(const GuestMemory& memory,
                                                                                   std::span<const std::byte> input,
                                                                                   std::uint64_t output_size,
                                                                                   Clock::time_point now) {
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
    UpdateMixes(sections[kMix], sections[kSink]);
    for (std::size_t i = 0; i < voices_.size(); ++i) {
        auto& voice = voices_[i];
        const auto size = config.VoiceInputSize();
        const auto data = sections[kVoice].subspan(i * size, size);
        UpdateVoice(memory, voice, data);
        if (voice.used) Routes(voice, data, sections[kChannel]);
        Write(out[kVoice], i * 0x10, voice.played_samples);
        Write(out[kVoice], i * 0x10 + 8, voice.consumed);
    }
    // Bound all host delay lines together, independently of guest work sizes.
    std::size_t remaining = 32 * 1024 * 1024 / sizeof(float);
    for (auto& mix : mixes_) mix.effects.clear();
    for (unsigned i = 0; i < config.effects; ++i) {
        const auto effect = sections[kEffect].subspan(i * 0xc0, 0xc0);
        const auto used = Read<std::uint8_t>(effect, 0) != 0 && Read<std::uint8_t>(effect, 2) != 0;
        const auto id = Read<unsigned>(effect, 4);
        const unsigned channels = id < mixes_.size() ? static_cast<unsigned>(mixes_[id].buffers.size()) : 0;
        if (effects_[i].Configure(effect, channels, remaining)) {
            mixes_[id].effects.push_back(i);
        } else if (used && !logged_effect_) {
            std::fputs("Audio: unsupported DSP effect configuration, using dry mix\n", stderr);
            logged_effect_ = true;
        }
        Write(out[kEffect], i * config.EffectOutputSize(), static_cast<std::uint8_t>(used ? 3 : 4));
    }
    for (auto& mix : mixes_) {
        std::ranges::stable_sort(mix.effects, {}, [&](unsigned i) { return effects_[i].order(); });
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

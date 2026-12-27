// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <span>
#include <vector>

#include "audio_renderer.h"
#include "biwa/runtime/boot.h"
#include "biwa/runtime/memory.h"

namespace {

using biwa::runtime::AudioRendererConfig;
using biwa::runtime::HeadlessAudioRenderer;
using namespace std::chrono_literals;

constexpr std::uint32_t kRev15 = 0x3f564552;
constexpr std::uint64_t kSamples = 0x40000;
constexpr std::size_t kHeader = 0x40;
constexpr std::size_t kPoolInput = 0x50;
constexpr std::size_t kVoiceInput = kPoolInput + 5 * 0x20 + 0x70;
constexpr std::size_t kVoiceOutput = kHeader + 5 * 0x10;
constexpr std::size_t kEffectOutput = kVoiceOutput + 0x10;
constexpr std::size_t kRendererOutput = kEffectOutput + 0x90 + 0x20 + 0x10 + 0xb0;

template <typename T>
void Store(std::span<std::byte> bytes, std::size_t offset, T value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

template <typename T>
T Load(std::span<const std::byte> bytes, std::size_t offset) {
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

bool CheckWorkSizes() {
    // Golden sizes from the pinned SDK's computing routine.
    constexpr std::array<std::uint32_t, 13> retail{48000, 240, 30, 1, 96, 1, 14, 0, 1, 0, 0, 0, kRev15};
    constexpr std::array<std::uint32_t, 13> splitter{48000, 240, 12, 1, 2, 1, 1, 2, 1, 1, 2, 0, kRev15};
    constexpr std::array<std::uint32_t, 13> rev4{32000, 160, 4, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0x34564552};
    const auto a = AudioRendererConfig::Parse(retail);
    const auto b = AudioRendererConfig::Parse(splitter);
    const auto c = AudioRendererConfig::Parse(rev4);
    auto invalid = retail;
    invalid.back() = 0x40564552;
    return a && a->WorkSize() == 0x67000 && a->VoiceInputSize() == 0x188 && a->EffectOutputSize() == 0x90 &&
           b && b->WorkSize() == 0x1c000 && c && c->WorkSize() == 0x21000 &&
           c->VoiceInputSize() == 0x170 && c->EffectOutputSize() == 0x10 && !AudioRendererConfig::Parse(invalid);
}

std::vector<std::byte> Packet() {
    std::array<std::uint32_t, 16> header{kRev15, 0x10, 5 * 0x20, 0x188, 0x70, 0xc0, 0, 0x140, 0x10};
    header.back() = kHeader;
    for (std::size_t i = 1; i <= 10; ++i) {
        header.back() += header[i];
    }
    std::vector<std::byte> bytes(header.back());
    Store(bytes, 0, header);
    Store(bytes, kHeader, kRev15);
    Store(bytes, kPoolInput, kSamples);
    Store(bytes, kPoolInput + 8, std::uint64_t{0x1000});
    Store(bytes, kPoolInput + 0x10, std::uint32_t{4});  // RequestAttach
    Store(bytes, kVoiceInput + 8, std::uint8_t{1});    // is_new
    Store(bytes, kVoiceInput + 9, std::uint8_t{1});    // in_use
    Store(bytes, kVoiceInput + 0xc, std::uint32_t{48000});
    Store(bytes, kVoiceInput + 0x1c, 1.0f);
    Store(bytes, kVoiceInput + 0x54, std::uint32_t{1});
    Store(bytes, kVoiceInput + 0x78, kSamples);
    Store(bytes, kVoiceInput + 0x80, std::uint64_t{1440});
    Store(bytes, kVoiceInput + 0x8c, std::uint32_t{720});
    Store(bytes, kVoiceInput + 0x188, std::uint8_t{1});  // configured effect
    Store(bytes, kVoiceInput + 0x188 + 2, std::uint8_t{1});
    return bytes;
}

bool CheckUpdates() {
    using biwa::runtime::GuestAccess;
    biwa::runtime::GuestMemory memory;
    if (!memory.Map(kSamples, 0x1000, GuestAccess::kRead)) {
        return false;
    }
    constexpr std::array<std::uint32_t, 13> words{48000, 240, 4, 0, 1, 1, 1, 0, 0, 0, 0, 0, kRev15};
    const auto config = AudioRendererConfig::Parse(words);
    if (!config) {
        return false;
    }
    HeadlessAudioRenderer renderer(*config);
    const auto start = HeadlessAudioRenderer::Clock::time_point{} + 1s;
    auto input = Packet();
    constexpr auto output_size = kRendererOutput + 0x10;
    const auto update = [&](auto offset) { return renderer.Update(memory, input, output_size, start + offset); };
    const auto initial = update(0ms);
    const std::array<std::uint32_t, 16> header{kRev15, 0xb0, 5 * 0x10, 0x10, 0, 0x90, 0, 0x20, 0x10, 0,
                                               0x10, 0, 0, 0, 0, output_size};
    if (!initial || Load<std::array<std::uint32_t, 16>>(*initial, 0) != header ||
        Load<std::uint32_t>(*initial, kHeader) != 5 || Load<std::uint8_t>(*initial, kEffectOutput) != 3 ||
        renderer.EventDeadline() != HeadlessAudioRenderer::Clock::time_point::max()) {
        return false;
    }
    Store(input, kPoolInput + 0x10, std::uint32_t{5});
    Store(input, kVoiceInput + 8, std::uint8_t{0});
    Store(input, kVoiceInput + 0x92, std::uint8_t{1});  // submitted by guest
    renderer.Start(start);
    if (renderer.EventDeadline() != start + 5ms || renderer.ClearEvent(start + 4ms)) {
        return false;
    }
    if (!renderer.ClearEvent(start + 5ms) || renderer.EventDeadline() != start + 10ms) {
        return false;
    }
    const auto after_first = update(5ms);
    if (!after_first || Load<std::uint64_t>(*after_first, kRendererOutput) != 1 ||
        Load<std::uint64_t>(*after_first, kVoiceOutput) != 240) {
        return false;
    }
    if (renderer.Update(memory, input, output_size - 1, start + 16ms)) {
        return false;
    }
    const auto after_third = update(16ms);
    if (!after_third || Load<std::uint64_t>(*after_third, kRendererOutput) != 3 ||
        Load<std::uint64_t>(*after_third, kVoiceOutput) != 720 ||
        Load<std::uint32_t>(*after_third, kVoiceOutput + 8) != 1 ||
        renderer.ClearEvent(start + 16ms) || renderer.EventDeadline() != start + 20ms) {
        return false;
    }
    Store(input, kPoolInput + 0x10, std::uint32_t{2});  // RequestDetach
    Store(input, kVoiceInput + 0xa, std::uint8_t{2}); // paused
    renderer.Stop(start + 16ms);
    const auto detached = update(32ms);
    return detached && Load<std::uint32_t>(*detached, kHeader) == 3 &&
           Load<std::uint64_t>(*detached, kRendererOutput) == 3 &&
           Load<std::uint32_t>(*detached, kVoiceOutput + 8) == 1 && !renderer.ClearEvent(start + 32ms);
}

// The PCM voice runs at half rate with half gain. A second renderer decodes
// predictor 1 (y[n-1] + signed nibble * 16), mixed with an audout impulse.
bool CheckMixer() {
    using namespace biwa::runtime;
    GuestMemory memory;
    if (!memory.Map(kSamples, 0x1000, GuestAccess::kRead | GuestAccess::kWrite)) return false;
    std::array<std::byte, 0x1000> data{};
    Store(data, 0, std::array<std::int16_t, 3>{1000, 3000, -1000});
    Store(data, 0x100, std::array<unsigned char, 8>{0x14, 0x1f, 0x87});
    Store(data, 0x204, std::int16_t{2048});
    Store(data, 0x302, std::int16_t{100});
    if (!memory.Write(kSamples, data)) return false;
    constexpr std::array<std::uint32_t, 13> words{48000, 240, 4, 0, 1, 1, 1, 0, 1, 0, 0, 0, kRev15};
    const auto start = AudioClock::time_point{} + 1s;
    AudioOutputStats stats;
    EndpointMonitor endpoint;
    endpoint.Callback(stats, start, 0);
    endpoint.Filled();
    endpoint.Callback(stats, start + 10ms, 240);
    endpoint.Callback(stats, start + 42ms, 0);
    endpoint.Callback(stats, start + 52ms, 0);
    if (stats.callbacks != 4 || stats.underruns != 1 || stats.max_gap_ms != 32) return false;
    endpoint.Filled();
    endpoint.Callback(stats, start + 62ms, 0);
    if (stats.underruns != 2) return false;
    AudioMixer mixer;
    auto pcm = std::make_shared<HeadlessAudioRenderer>(*AudioRendererConfig::Parse(words));
    auto adpcm = std::make_shared<HeadlessAudioRenderer>(pcm->config);
    auto input = Packet();
    Store(input, kVoiceInput + 11, std::uint8_t{2});
    Store(input, kVoiceInput + 12, 24000u);
    Store(input, kVoiceInput + 0x18, 1u);
    Store(input, kVoiceInput + 0x20, 0.5f);
    Store(input, kVoiceInput + 0x80, std::uint64_t{6});
    Store(input, kVoiceInput + 0x8c, 3u);
    Store(input, kVoiceInput - 0x70 + 4, 1.f);
    if (!pcm->Update(memory, input, 4096, start)) return false;
    Store(input, kVoiceInput + 11, std::uint8_t{6});
    Store(input, kVoiceInput + 12, 48000u);
    Store(input, kVoiceInput + 0x20, 1.f);
    Store(input, kVoiceInput + 0x60, kSamples + 0x200);
    Store(input, kVoiceInput + 0x68, std::uint64_t{32});
    Store(input, kVoiceInput + 0x78, kSamples + 0x100);
    Store(input, kVoiceInput + 0x80, std::uint64_t{8});
    Store(input, kVoiceInput + 0x8c, 4u);
    Store(input, kVoiceInput + 0x98, kSamples + 0x300);
    Store(input, kVoiceInput + 0xa0, std::uint64_t{6});
    Store(input, kVoiceInput - 0x70 + 8, 1.f);
    if (!adpcm->Update(memory, input, 4096, start)) return false;
    pcm->Start(start);
    adpcm->Start(start);
    mixer.renderers = {pcm, adpcm};
    auto out = std::make_shared<AudioOut>();
    out->running = true;
    out->pending.push_back({41, {400, -400}});
    out->pending.push_back({42, std::vector<std::int16_t>(480)});
    mixer.outputs.push_back(out);
    const auto path =
        std::filesystem::path("audio-mix-" + std::to_string(AudioClock::now().time_since_epoch().count()) + ".wav");
    if (!mixer.Open(path, false)) return false;
    mixer.Advance(start);
    mixer.Advance(start + 4ms);
    if (out->played || out->Deadline(mixer.Next()) != start + 5ms) return false;
    mixer.Advance(start + 5ms);
    if (out->played != 240 || !out->signalled || out->released.size() != 1 || out->released.front() != 41) return false;
    out->signalled = false;
    if (out->Deadline(mixer.Next()) != start + 10ms) return false;
    mixer.Advance(start + 11ms);
    if (!mixer.Finish() || out->played != 241 || out->released.back() != 42 || !out->pending.empty()) return false;
    std::ifstream file(path, std::ios::binary);
    std::array<std::byte, 44 + 2 * sizeof(PcmBlock)> bytes{};
    file.read(reinterpret_cast<char *>(bytes.data()), bytes.size());
    file.close();
    std::filesystem::remove(path);
    const auto first = Load<PcmBlock>(bytes, 44);
    constexpr std::array<std::int16_t, 12> expected{1016, -284, 1100, 100, 1472, -28, 584, 84, -500, 0, -500, 0};
    AudioBlock loud{};
    loud[0] = 2;
    loud[1] = -3;
    const auto limited = Quantize(loud, 1);
    std::array<float, 2> stereo{};
    Downmix(stereo.data(), std::array<float, 6>{0, 1, 1, 0, 1, 0}, 1);
    return file && Load<unsigned>(bytes, 4) == bytes.size() - 8 && Load<unsigned>(bytes, 24) == 48000 &&
           Load<unsigned>(bytes, 40) == bytes.size() - 44 &&
           std::ranges::equal(expected, std::span(first).first(expected.size())) &&
           Load<PcmBlock>(bytes, 44 + sizeof(PcmBlock)) == PcmBlock{} && limited[0] > 30000 && limited[0] < 32767 &&
           limited[1] < -30000 && limited[1] > -32768 && stereo[0] > 1.41f && stereo[0] < 1.42f && stereo[1] > 1.70f &&
           stereo[1] < 1.71f;
}

}  // namespace

int main() {
    if (!CheckWorkSizes() || !CheckUpdates() || !CheckMixer()) {
        std::cerr << "Audio renderer sizing, update layout, frame event, or voice progress mismatch\n";
        return 1;
    }
    return 0;
}

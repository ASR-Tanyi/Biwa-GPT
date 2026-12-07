// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <span>
#include <vector>

#include "audio_renderer.h"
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

}  // namespace

int main() {
    if (!CheckWorkSizes() || !CheckUpdates()) {
        std::cerr << "Audio renderer sizing, update layout, frame event, or voice progress mismatch\n";
        return 1;
    }
    return 0;
}

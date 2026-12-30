// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_mixer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include "audio_renderer.h"
#include "biwa/runtime/boot.h"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mutex>
#include <thread>
#endif

namespace biwa::runtime {
void Downmix(float* stereo, std::span<const float> channels, float gain) {
    if (channels.empty()) return;
    float left = channels[0], right = channels.size() == 1 ? left : channels[1];
    // Horizon order is FL, FR, FC, LFE, BL, BR.
    if (channels.size() == 6) {
        const float center = channels[2] * 0.70710678f + channels[3] * 0.5f;
        left += center + channels[4] * 0.70710678f;
        right += center + channels[5] * 0.70710678f;
    }
    stereo[0] += left * gain;
    stereo[1] += right * gain;
}

PcmBlock Quantize(const AudioBlock& block, float volume) {
    PcmBlock pcm;
    for (std::size_t i = 0; i < block.size(); ++i) {
        float value = block[i] * volume;
        if (!std::isfinite(value)) value = 0;
        // Leave normal signals linear, with a soft knee above -2.5 dBFS.
        if (std::abs(value) > 0.75f)
            value = std::copysign(0.75f + 0.24f * std::tanh((std::abs(value) - 0.75f) / 0.24f), value);
        pcm[i] = static_cast<std::int16_t>(std::lround(value * 32768.f));
    }
    return pcm;
}

void AudioOut::Release() {
    released.push_back(pending.front().tag);
    pending.pop_front();
    signalled = true;
}

AudioClock::time_point AudioOut::Deadline(AudioClock::time_point next) const {
    if (signalled) return AudioClock::time_point::min();
    if (!running || pending.empty()) return AudioClock::time_point::max();
    const auto& buffer = pending.front();
    const auto remaining = (buffer.samples.size() - buffer.offset) / channels;
    return next + kAudioPeriod * static_cast<int>((remaining - 1) / 240);
}

void AudioOut::Mix(AudioBlock& block) {
    if (!running) return;
    for (unsigned i = 0; i < 240 && !pending.empty(); ++i) {
        auto& front = pending.front();
        std::array<float, 6> samples{};
        for (unsigned c = 0; c < channels; ++c)
            samples[c] = front.samples[front.offset++] / 32768.f;
        Downmix(&block[2 * i], std::span(samples).first(channels), volume);
        ++played;
        if (front.offset == front.samples.size()) Release();
    }
}

void EndpointMonitor::Callback(AudioOutputStats& stats, AudioClock::time_point now, unsigned padding) {
    if (stats.callbacks++) {
        const auto gap = std::chrono::duration<double, std::milli>(now - last_).count();
        stats.max_gap_ms = std::max(stats.max_gap_ms, gap);
    }
    last_ = now;
    if (armed_ && !padding) {
        ++stats.underruns;
        armed_ = false;
    }
}

// COM interfaces and the audio client stay on a single thread. A slow or
// disconnected endpoint cannot block guest IPC or the independent WAV sink.
class AudioDevice {
    // Only the producer writes dropped_blocks. Snapshot after both threads stop.
    AudioOutputStats stats_;
#ifdef _WIN32
    std::mutex mutex_;
    std::deque<PcmBlock> queue_;
    std::jthread worker_{[this](std::stop_token stop) {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
            std::fputs("Audio: WASAPI COM unavailable, continuing silently\n", stderr);
            std::fflush(stderr);
            return;
        }
        IMMDeviceEnumerator* enumerator = nullptr;
        IMMDevice* endpoint = nullptr;
        IAudioClient* client = nullptr;
        IAudioRenderClient* render = nullptr;
        WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
        UINT32 capacity = 0;
        const auto ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        BYTE* silence = nullptr;
        if (ready && SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) &&
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &endpoint)) &&
            SUCCEEDED(
                endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) &&
            SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                         AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY |
                                             AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                         600000, 0, &format, nullptr)) &&
            SUCCEEDED(client->GetBufferSize(&capacity)) && capacity >= 240 &&
            SUCCEEDED(client->SetEventHandle(ready)) && SUCCEEDED(client->GetService(IID_PPV_ARGS(&render))) &&
            SUCCEEDED(render->GetBuffer(std::min(capacity, 960u), &silence)) &&
            SUCCEEDED(render->ReleaseBuffer(std::min(capacity, 960u), AUDCLNT_BUFFERFLAGS_SILENT)) &&
            SUCCEEDED(client->Start())) {
            stats_.started = true;
            std::fprintf(stderr, "Audio: WASAPI started 48000 Hz stereo buffer_frames=%u\n", capacity);
            std::fflush(stderr);
            EndpointMonitor monitor;
            bool connected = true;
            while (connected && !stop.stop_requested()) {
                const auto event = WaitForSingleObject(ready, 50);
                if (event == WAIT_TIMEOUT) continue;
                UINT32 padding = 0;
                if (event != WAIT_OBJECT_0 || FAILED(client->GetCurrentPadding(&padding))) break;
                monitor.Callback(stats_, AudioClock::now(), padding);
                while (padding + 240 <= capacity) {
                    PcmBlock block;
                    {
                        std::lock_guard lock(mutex_);
                        if (queue_.empty()) break;
                        block = queue_.front();
                        queue_.pop_front();
                    }
                    BYTE* data = nullptr;
                    connected = SUCCEEDED(render->GetBuffer(240, &data));
                    if (!connected) break;
                    std::memcpy(data, block.data(), sizeof(block));
                    connected = SUCCEEDED(render->ReleaseBuffer(240, 0));
                    if (!connected) break;
                    monitor.Filled();
                    ++stats_.blocks;
                    padding += 240;
                }
            }
            client->Stop();
        }
        if (!stop.stop_requested()) {
            std::fputs("Audio: WASAPI unavailable, continuing silently\n", stderr);
            std::fflush(stderr);
        }
        if (render) render->Release();
        if (client) client->Release();
        if (endpoint) endpoint->Release();
        if (enumerator) enumerator->Release();
        if (ready) CloseHandle(ready);
        CoUninitialize();
    }};
#endif
   public:
    AudioOutputStats Stop() {
#ifdef _WIN32
        worker_ = {};
#endif
        return stats_;
    }
    void Push([[maybe_unused]] const PcmBlock& pcm) {
#ifdef _WIN32
        std::lock_guard lock(mutex_);
        if (queue_.size() == 20) {
            queue_.pop_front();
            ++stats_.dropped_blocks;
        }
        queue_.push_back(pcm);
#endif
    }
};

AudioMixer::AudioMixer() = default;
AudioMixer::~AudioMixer() { Finish(); }

void AudioMixer::Header() {
    // Both supported hosts are little endian.
    const auto word = [&](std::uint32_t value) { wav_.write(reinterpret_cast<const char*>(&value), 4); };
    wav_.seekp(0);
    wav_.write("RIFF", 4);
    word(36 + bytes_);
    wav_.write("WAVEfmt ", 8);
    word(16);
    word(1 | (2u << 16));
    word(48000);
    word(192000);
    word(4 | (16u << 16));
    wav_.write("data", 4);
    word(bytes_);
}

bool AudioMixer::Open(const std::filesystem::path& path, bool playback) {
    if (!path.empty()) {
        wav_.open(path, std::ios::binary | std::ios::noreplace);
        if (!wav_) return false;
        Header();
    }
#ifdef _WIN32
    if (playback) device_ = std::make_unique<AudioDevice>();
#else
    (void)playback;
#endif
    return bool(wav_);
}

bool AudioMixer::Finish(AudioOutputStats* stats) {
    if (stats) *stats = device_ ? device_->Stop() : AudioOutputStats{};
    device_.reset();
    if (!wav_.is_open()) return true;
    Header();
    wav_.close();
    std::fprintf(stderr, "Audio dump: %u stereo frames, %llu audout input frames\n", bytes_ / 4,
                 static_cast<unsigned long long>(out_frames_));
    return bool(wav_);
}

void AudioMixer::Advance(AudioClock::time_point now) {
    if (next_ == AudioClock::time_point{}) next_ = now + kAudioPeriod;
    while (next_ <= now) {
        AudioBlock mixed{};
        std::erase_if(renderers, [&](auto& weak) {
            auto stream = weak.lock();
            if (stream) stream->Advance(next_, &mixed);
            return !stream;
        });
        std::erase_if(outputs, [&](auto& weak) {
            auto stream = weak.lock();
            if (stream) {
                const auto before = stream->played;
                stream->Mix(mixed);
                out_frames_ += stream->played - before;
            }
            return !stream;
        });
        next_ += kAudioPeriod;
        if (!device_ && !wav_.is_open()) continue;
        const auto pcm = Quantize(mixed, volume);
        if (device_) device_->Push(pcm);
        if (wav_.is_open() && wav_) {
            if (bytes_ > UINT32_MAX - 36 - sizeof(pcm)) {
                wav_.setstate(std::ios::failbit);
                continue;
            }
            wav_.write(reinterpret_cast<const char*>(pcm.data()), sizeof(pcm));
            bytes_ += sizeof(pcm);
        }
    }
}
}  // namespace biwa::runtime

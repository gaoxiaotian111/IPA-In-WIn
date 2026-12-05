#include "audio_output.h"
#include "guest_memory.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmsystem.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace ipa {
using Microsoft::WRL::ComPtr;

uint32_t AudioOutput::default_rate() {
    const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) return 0;
    uint32_t rate = 0;
    {
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        WAVEFORMATEX* format = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       IID_PPV_ARGS(&enumerator))) &&
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) &&
            SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(client.GetAddressOf()))) &&
            SUCCEEDED(client->GetMixFormat(&format))) rate = format->nSamplesPerSec;
        CoTaskMemFree(format);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return rate;
}

struct AudioOutput::Stream {
    struct Packet {
        WAVEHDR header{};
        std::vector<int16_t> pcm;
        bool queued = false;
    };
    uint32_t rate, channels, capacity;
    bool muted, started = false;
    std::mutex writer;
    std::atomic<bool> closing{false};
    HWAVEOUT device = nullptr;
    HANDLE event = nullptr;
    std::vector<Packet> packets;
    std::vector<float> input;
    std::chrono::steady_clock::time_point sample_start{};
    uint64_t sample_frames = 0;

    Stream(uint32_t hz, uint32_t count, uint32_t frames, bool mute)
        : rate(hz), channels(count), capacity(frames), muted(mute),
          // WinMM can return completed headers in batches. Keep about 80 ms
          // available so returning a header need not delay the next sample.
          packets(std::clamp((hz * 80 + frames * 1000 - 1) / (frames * 1000), 3u, 64u)),
          input(size_t(count) * frames) {}
    ~Stream() {
        if (device) {
            waveOutReset(device);
            for (auto& p : packets)
                if (p.header.dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(device, &p.header, sizeof p.header);
            waveOutClose(device);
        }
        if (event) CloseHandle(event);
    }
    void collect(std::atomic<uint64_t>& played) {
        for (auto& p : packets) {
            if (p.queued && (p.header.dwFlags & WHDR_DONE)) {
                played += p.header.dwBufferLength / (channels * sizeof(int16_t));
                p.queued = false;
            }
        }
    }
};

uint64_t AudioOutput::open(uint64_t rate, uint64_t channels, uint64_t block_frames, bool muted) {
    if (rate < 8000 || rate > 192000 || (channels != 1 && channels != 2) ||
        !block_frames || block_frames > 65536) return 0;
    auto s = std::make_shared<Stream>(uint32_t(rate), uint32_t(channels), uint32_t(block_frames), muted);
    s->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!s->event) return 0;
    WAVEFORMATEX fmt{WAVE_FORMAT_PCM, WORD(channels), DWORD(rate), DWORD(rate * channels * 2),
                     WORD(channels * 2), 16, 0};
    const auto status = waveOutOpen(&s->device, WAVE_MAPPER, &fmt, DWORD_PTR(s->event), 0, CALLBACK_EVENT);
    if (status != MMSYSERR_NOERROR) {
        std::fprintf(stderr, "[audio] waveOutOpen failed (%u) at %llu Hz\n", status, rate);
        return 0;
    }
    for (auto& p : s->packets) {
        p.pcm.resize(s->input.size());
        p.header.lpData = reinterpret_cast<char*>(p.pcm.data());
        p.header.dwBufferLength = DWORD(p.pcm.size() * sizeof(int16_t));
        if (waveOutPrepareHeader(s->device, &p.header, sizeof p.header) != MMSYSERR_NOERROR) return 0;
    }
    std::lock_guard lock(mutex_);
    const auto id = next_id_++;
    std::fprintf(stderr, "[audio] opened Windows output at %llu Hz, %llu channel(s), %llu frames, %zu buffers%s\n",
                 rate, channels, block_frames, s->packets.size(), muted ? " (muted)" : "");
    streams_.emplace(id, std::move(s));
    return id;
}

bool AudioOutput::write(uint64_t id, GuestMemory& memory, uint64_t address, uint64_t frames,
                        const std::atomic<bool>& exiting) {
    std::shared_ptr<Stream> s;
    {
        std::lock_guard lock(mutex_);
        auto it = streams_.find(id);
        if (it == streams_.end()) return false;
        s = it->second;
    }
    std::lock_guard lock(s->writer);
    if (!frames || frames > s->capacity) return false;
    while (!s->closing && !exiting) {
        s->collect(played_frames);
        auto it = std::find_if(s->packets.begin(), s->packets.end(), [](const auto& p) { return !p.queued; });
        if (it == s->packets.end()) {
            if (WaitForSingleObject(s->event, 30) == WAIT_FAILED) return false;
            continue;
        }
        const bool drained = s->started && std::none_of(s->packets.begin(), s->packets.end(),
                                                       [](const auto& packet) { return packet.queued; });
        const auto count = size_t(frames) * s->channels;
        if (!memory.read(address, s->input.data(), count * sizeof(float)))
            throw std::invalid_argument("unreadable output samples");
        uint32_t audible = 0;
        for (size_t f = 0; f < frames; ++f) {
            bool nonzero = false;
            for (size_t ch = 0; ch < s->channels; ++ch) {
                const size_t i = f * s->channels + ch;
                const float v = s->input[i];
                const auto sample = std::isfinite(v) ? int16_t(std::clamp(v * 32768.0f, -32768.0f, 32767.0f)) : 0;
                nonzero |= sample != 0;
                it->pcm[i] = s->muted ? 0 : int16_t(sample);
            }
            audible += nonzero;
        }
        it->header.dwBufferLength = DWORD(count * sizeof(int16_t));
        if (waveOutWrite(s->device, &it->header, sizeof it->header) != MMSYSERR_NOERROR) return false;
        it->queued = true;
        const auto now = std::chrono::steady_clock::now();
        if (!s->started) s->sample_start = now;
        s->sample_frames += frames;
        const double seconds = std::chrono::duration<double>(now - s->sample_start).count();
        if (seconds >= 10) {
            std::fprintf(stderr, "[audio] %.2f s of samples submitted in %.2f s\n",
                         double(s->sample_frames) / s->rate, seconds);
            s->sample_start = now;
            s->sample_frames = 0;
        }
        s->started = true;
        if (drained) ++empty_queue_refills;
        submitted_frames += frames;
        non_silent_frames += audible;
        return true;
    }
    return false;
}

bool AudioOutput::close(uint64_t id) {
    std::shared_ptr<Stream> s;
    {
        std::lock_guard lock(mutex_);
        auto it = streams_.find(id);
        if (it == streams_.end()) return false;
        s = std::move(it->second);
        streams_.erase(it);
    }
    s->closing = true;
    SetEvent(s->event);
    std::lock_guard lock(s->writer);
    s->collect(played_frames);
    return true;
}
}

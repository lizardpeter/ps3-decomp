/* Plays a tone through the RSX's audio ring the way sys_audio does, and checks what a sound device gets.
 *
 *   c++ -std=gnu++20 -O2 -pthread -Isrc tests/audio_test.cpp src/vsh_audio.cpp \
 *       -x c src/guest_image.c -o work/audio-test && work/audio-test
 */
#include "vsh_audio.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

extern "C" uint64_t ppu_timebase_now() { return 79800000; }
std::unique_ptr<AudioOutput> AudioOutput::open(AudioSource &) { return nullptr; } /* the test pulls */

namespace {

constexpr uint32_t page = 0x10000, ring = 0xbe01c000, serial = 0xbe000000;
constexpr double pi = 3.14159265358979323846;
int failures;

void check(const char *what, bool good, double value)
{
    std::printf("%s %s (%g)\n", good ? "ok  " : "FAIL", what, value);
    failures += !good;
}

/* VSH's side: writes a block whenever it is told that one was played. */
struct Guest {
    guest_image image{};
    ExecutionLock execution;
    std::atomic<bool> mixing{};
    VshAudio audio;
    double rate, tone = 1000;
    uint32_t bytes, stream, length = 8, next{};
    uint64_t frames{}, events{};
    bool order = true;

    Guest(double rate_, uint32_t bytes_, uint32_t stream_)
        : audio((guest_map(&image, page, 0x1000, true), &image), execution,
                [this](uint32_t queue, const VshAudio::Event &event) {
                    order &= queue == 0x101 && event.source == 0x8000000000400100 && event.data1 == 0;
                    ++events;
                    write(2);
                }, mixing),
          rate(rate_), bytes(bytes_), stream(stream_)
    {
        const std::lock_guard lock(execution);
        uint64_t args[8] = {page};
        call(650, args);
        args[0] = guest_read(&image, page, 4);
        args[1] = page + 8;
        call(652, args);
        check("shared memory address", guest_read(&image, page + 8, 8) == serial, 0);
        set(0x694, 0x101); /* queues */
        set(0x6a8, 0x102);
        set(0x6bc, 0x103);
        call(654, args);
        set(0x0, 1); /* the serial ring: active, eight entries, an event for every other */
        set(0x10, length);
        set(0x18, 2);
        call(656, args);
        call(657, args);
        audio.set_mode({static_cast<uint32_t>(rate), bytes, stream, true, false});
        write(length - 2);
    }
    void call(uint64_t number, const uint64_t *args)
    {
        if (audio.call(number, args))
            check("audio call", false, static_cast<double>(number));
    }
    void set(uint32_t offset, uint32_t value) { guest_write(&image, ring + offset, 4, value); }
    void write(uint32_t count)
    {
        for (; count; --count, next = (next + 1) % length) {
            const uint32_t entry = 0x30 + next * 0x20;
            if (guest_read(&image, ring + entry, 4))
                return;
            const uint32_t block = static_cast<uint32_t>(guest_read(&image, ring + entry + 0x1c, 4)) - 0x30000000 + serial;
            const uint32_t each = 128 / bytes;
            for (uint32_t i = 0; i < each * 4; ++i, ++frames) {
                const double value = 0.5 * std::sin(2 * pi * tone * static_cast<double>(frames) / rate);
                const uint32_t at = block + i / each * 1024 + stream * 256 + i % each * bytes;
                const int64_t sample = std::llround(value * (bytes == 4 ? 2147483647.0 : 32767.0));
                guest_write(&image, at, bytes, static_cast<uint64_t>(sample));
                guest_write(&image, at + 128, bytes, static_cast<uint64_t>(-sample));
            }
            set(entry, 1);
        }
    }
};

/* Error against the best fitting sine, in dB. */
double distortion(const std::vector<float> &wave, size_t channel, double tone, double rate)
{
    double s = 0, c = 0, n = 0;
    const size_t count = wave.size() / 2;
    for (size_t i = 0; i < count; ++i) {
        const double angle = 2 * pi * tone * static_cast<double>(i) / rate;
        s += wave[i * 2 + channel] * std::sin(angle);
        c += wave[i * 2 + channel] * std::cos(angle);
    }
    s *= 2.0 / static_cast<double>(count);
    c *= 2.0 / static_cast<double>(count);
    double power = 0;
    for (size_t i = 0; i < count; ++i) {
        const double angle = 2 * pi * tone * static_cast<double>(i) / rate;
        const double error = wave[i * 2 + channel] - s * std::sin(angle) - c * std::cos(angle);
        n += error * error;
        power += (s * s + c * c) / 2;
    }
    return 10 * std::log10(n / power + 1e-30);
}

void play(double guest_rate, uint32_t bytes, uint32_t stream, uint32_t device_rate, size_t period, double tone, double limit)
{
    std::printf("%g Hz, %u bytes, stream %u, on a device with %u Hz and %zu frames\n", guest_rate, bytes, stream, device_rate, period);
    Guest guest(guest_rate, bytes, stream);
    {
        const std::lock_guard lock(guest.execution);
        guest.tone = tone;
    }
    std::vector<float> all, part(period * 2);
    size_t late = 0;
    /* A second, after half a second to settle, in real time. */
    const size_t settle = device_rate / 2;
    for (size_t done = 0; done < settle + device_rate; done += period) {
        guest.audio.pull(part.data(), period, device_rate);
        const bool quiet = std::all_of(part.begin(), part.end(), [](float x) { return x == 0; });
        late += quiet && done > settle;
        if (done > settle)
            all.insert(all.end(), part.begin(), part.end());
        std::this_thread::sleep_for(std::chrono::duration<double>(static_cast<double>(period) / device_rate ));
    }
    check("no gaps", !late, static_cast<double>(late));
    check("left is a clean tone, dB", distortion(all, 0, tone, device_rate) < limit, distortion(all, 0, tone, device_rate));
    check("right is a clean tone, dB", distortion(all, 1, tone, device_rate) < limit, distortion(all, 1, tone, device_rate));
    const double expected = 1.5 * guest_rate / (1024.0 / bytes);
    check("an event for every other block", guest.order && std::abs(static_cast<double>(guest.events) - expected) < expected * 0.1,
          static_cast<double>(guest.events));
}

}

int main()
{
    play(48000, 4, 1, 48000, 480, 1000, -100);
    play(48000, 2, 0, 48000, 128, 1000, -85);
    play(48000, 4, 1, 44100, 441, 1000, -90);
    play(48000, 4, 1, 96000, 256, 15000, -80);
    play(44100, 4, 0, 48000, 144, 10000, -80);
    std::puts(failures ? "some audio checks failed" : "all audio checks passed");
    return failures != 0;
}

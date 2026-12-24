#include "vsh_audio.h"
#include "host_thread.h"
#include "processor_use.h"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>

extern "C" uint64_t ppu_timebase_now();

namespace {

constexpr uint32_t cell_einval = 0x80010002, cell_enomem = 0x80010004, cell_esrch = 0x80010005, cell_efault = 0x8001000d;

constexpr uint32_t handle = 0x60000000;
/* Shared memory: the DMA buffers of the three ports, a silent block, and the control page. */
constexpr uint32_t shared_base = 0xbe000000, shared_size = 0x20000;
constexpr uint32_t dma_base = 0x30000000, dma_id = 1; /* how the RSX addresses it */
constexpr uint32_t silence = 0x18000, control = 0x1c000;
constexpr uint32_t buffers[] = {0x0, 0x10000, 0x14000};
constexpr uint32_t block_size[] = {0x1000, 0x400, 0x400};
constexpr uint32_t entry_count = 16;

/* One ring per port, 0x230 bytes each, with 0x20 bytes per entry from 0x30. */
constexpr uint32_t ring_size = 0x230;
enum Ring : uint32_t {
    ring_active = 0x0, ring_unknown = 0x4, ring_read = 0x8, ring_write = 0xc, ring_length = 0x10, ring_notify = 0x14,
    ring_notify_step = 0x18, ring_silence = 0x20, ring_next_block = 0x28, ring_entries = 0x30,
};
enum Entry : uint32_t { entry_valid = 0x0, entry_block = 0x8, entry_time = 0x10, entry_dma = 0x1c };
constexpr uint32_t queue_ids[] = {control + 0x694, control + 0x6a8, control + 0x6bc};
constexpr uint32_t underflows = control + 0x7d0;

constexpr uint32_t ring(size_t port) { return control + static_cast<uint32_t>(port) * ring_size; }

/* The serial port carries four stereo streams. Each has 128 bytes of left samples, then 128 of right. */
constexpr uint32_t stream_count = 4, channel_bytes = 128, pieces = 4;

/* Sleeps for less than a millisecond too. Windows needs a special timer for that. */
class PreciseTimer {
public:
#ifdef _WIN32
    PreciseTimer() : timer_(CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* high resolution */, TIMER_ALL_ACCESS)) {}
    ~PreciseTimer()
    {
        if (timer_)
            CloseHandle(timer_);
    }
    PreciseTimer(const PreciseTimer &) = delete;
    PreciseTimer &operator=(const PreciseTimer &) = delete;
#endif
    void sleep_until(std::chrono::steady_clock::time_point time)
    {
#ifdef _WIN32
        LARGE_INTEGER due;
        due.QuadPart = -std::chrono::duration_cast<std::chrono::nanoseconds>(time - std::chrono::steady_clock::now()).count() / 100;
        if (due.QuadPart >= 0)
            return;
        if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer_, INFINITE);
            return;
        }
#endif
        std::this_thread::sleep_until(time);
    }

private:
#ifdef _WIN32
    HANDLE timer_;
#endif
};

uint32_t pack(const AudioMode &mode)
{
    return mode.rate | mode.sample_bytes << 20 | mode.stream << 24 | static_cast<uint32_t>(mode.active) << 28
        | static_cast<uint32_t>(mode.muted) << 29;
}

AudioMode unpack(uint32_t word)
{
    return {word & 0xfffff, word >> 20 & 0xf, word >> 24 & 0xf, (word >> 28 & 1) != 0, (word >> 29 & 1) != 0};
}

/* A windowed sinc, tabulated between samples, for devices with another rate. */
constexpr size_t taps = 32, phases = 256;

std::vector<float> make_filter(double ratio)
{
    /* Kaiser window. Passes what both rates can hold. */
    const double cutoff = std::min(1.0, 1.0 / ratio) * 0.94, beta = 8.0;
    const auto bessel = [](double x) {
        double sum = 1, term = 1;
        for (int k = 1; k < 30; ++k)
            sum += term *= (x / (2 * k)) * (x / (2 * k));
        return sum;
    };
    std::vector<float> table((phases + 1) * taps);
    for (size_t phase = 0; phase <= phases; ++phase) {
        double sum = 0;
        std::array<double, taps> row{};
        for (size_t tap = 0; tap < taps; ++tap) {
            const double x = static_cast<double>(tap) - (taps / 2 - 1) - static_cast<double>(phase) / phases;
            const double at = x / (taps / 2);
            const double window = std::abs(at) < 1 ? bessel(beta * std::sqrt(1 - at * at)) / bessel(beta) : 0;
            const double angle = 3.14159265358979323846 * x * cutoff;
            row[tap] = (std::abs(x) < 1e-9 ? 1 : std::sin(angle) / angle) * window;
            sum += row[tap];
        }
        for (size_t tap = 0; tap < taps; ++tap)
            table[phase * taps + tap] = static_cast<float>(row[tap] / sum);
    }
    return table;
}

}

VshAudio::VshAudio(guest_image *memory, ExecutionLock &execution, Deliver deliver, const std::atomic<bool> &mixing)
    : memory_(memory), execution_(execution), deliver_(std::move(deliver)), mixing_(mixing), mode_(pack({})), fifo_(fifo_frames * 2)
{
    if (const char *path = std::getenv("PS3_VSH_AUDIO_CAPTURE")) {
        capture_ = std::fopen(path, "wb");
        if (!capture_)
            std::fprintf(stderr, "[AUDIO] Cannot write %s\n", path);
    }
}

VshAudio::~VshAudio()
{
    quit_ = true;
    ++wake_;
    wake_.notify_one();
    output_.reset();
    settled();
    {
        const std::lock_guard lock(dma_);
        ++taken_;
        finished_ = taken_.load();
    }
    taken_.notify_all();
    finished_.notify_all();
    for (std::thread *thread : {&thread_, &interrupt_thread_})
        if (thread->joinable())
            thread->join();
    if (capture_)
        std::fclose(capture_);
}

void VshAudio::set_mode(const AudioMode &mode)
{
    const uint32_t word = pack(mode);
    if (mode_.exchange(word) == word)
        return;
    std::printf("[AUDIO] %u Hz, %u-byte samples, stream %u%s%s\n", mode.rate, mode.sample_bytes, mode.stream,
                mode.active ? "" : ", inactive", mode.muted ? ", muted" : "");
    ++wake_;
    wake_.notify_one();
}

/* The control page is shared with the guest, and mapped for good once it is there. */
uint32_t VshAudio::field(uint32_t offset) const
{
    const uint8_t *data = guest_span_shared(memory_, shared_base + offset, 4, false);
    uint32_t value;
    std::memcpy(&value, data, 4);
    return __builtin_bswap32(value);
}

void VshAudio::set_field(uint32_t offset, uint32_t value)
{
    value = __builtin_bswap32(value);
    std::memcpy(guest_span_shared(memory_, shared_base + offset, 4, true), &value, 4);
}

void VshAudio::restart(bool playing)
{
    const std::lock_guard lock(dma_);
    started_ = playing;
    finished_ = taken_.load(); /* counts on, as the interrupt thread waits for a change */
    finished_.notify_one();
    next_ = 0;
}

uint32_t VshAudio::call(uint64_t number, const uint64_t *args)
{
    const auto clear_rings = [&] {
        restart(false);
        for (size_t port = 0; port < port_count; ++port) {
            if (!field(ring(port) + ring_active))
                continue;
            set_field(ring(port) + ring_unknown, 100);
            for (const uint32_t offset : {ring_read, ring_write, ring_notify, ring_next_block})
                set_field(ring(port) + offset, 0);
            set_field(ring(port) + ring_next_block + 4, 0);
            for (uint32_t i = 0; i < entry_count; ++i)
                for (const uint32_t offset : {entry_valid + 0u, entry_block + 0u, entry_block + 4u, entry_time + 0u, entry_time + 4u})
                    set_field(ring(port) + ring_entries + i * 0x20 + offset, 0);
        }
    };

    if (number == 650) { /* sys_rsxaudio_initialize */
        if (initialized_)
            return cell_einval;
        if (!guest_span(memory_, args[0], 4, true))
            return cell_efault;
        if (!mapped_ && !guest_map(memory_, shared_base, shared_size, true))
            return cell_enomem;
        mapped_ = true;
        std::memset(guest_span(memory_, shared_base + control, 0x4000, true), 0, 0x4000);
        set_field(control + 0x6cc, 0x8000);
        set_field(control + 0x6d0, 0xdeadbeef);
        initialized_ = true;
        guest_write(memory_, args[0], 4, handle);
        return 0;
    }
    if (!initialized_ || static_cast<uint32_t>(args[0]) != handle)
        return cell_esrch;
    switch (number) {
    case 651: /* finalize */
        restart(false);
        connected_ = prepared_ = initialized_ = false;
        return 0;
    case 652: /* import_shared_memory */
        if (!guest_span(memory_, args[1], 8, true))
            return cell_efault;
        guest_write(memory_, args[1], 8, shared_base);
        return 0;
    case 653: /* unimport_shared_memory */
        return 0;
    case 654: /* create_connection */
        for (size_t port = 0; port < port_count; ++port) {
            queues_[port] = field(queue_ids[port]);
            if (!queues_[port])
                return cell_esrch;
        }
        for (size_t port = 0; port < port_count; ++port) {
            set_field(ring(port) + ring_silence, dma_base + silence);
            set_field(ring(port) + ring_unknown, 100);
            for (uint32_t i = 0; i < entry_count; ++i)
                set_field(ring(port) + ring_entries + i * 0x20 + entry_dma, dma_base + buffers[port] + block_size[port] * i);
        }
        connected_ = true;
        return 0;
    case 655: /* close_connection */
        restart(false);
        connected_ = prepared_ = false;
        queues_ = {};
        return 0;
    case 656: /* prepare_process */
        if (prepared_)
            return UINT32_MAX;
        prepared_ = true;
        return 0;
    case 657: /* start_process */
        clear_rings();
        for (size_t port = 0; port < port_count; ++port)
            for (uint32_t offset = 0; offset < 12; offset += 4)
                set_field(underflows + static_cast<uint32_t>(port) * 0x100 + offset, 0);
        restart(prepared_);
        if (connected_)
            for (size_t port = 0; port < port_count; ++port)
                if (field(ring(port) + ring_active))
                    deliver_(queues_[port], {0x8000000000400100 + port * 0x100, port, 0, 0});
        if (!thread_.joinable()) {
            thread_ = std::thread([this] { run(); });
            interrupt_thread_ = std::thread([this] { interrupt(); });
            output_ = AudioOutput::open(*this);
        }
        ++wake_;
        wake_.notify_one();
        return 0;
    case 658: /* stop_process */
        clear_rings();
        return 0;
    case 659: /* get_dma_param */
        if (!guest_span(memory_, args[2], 8, true))
            return cell_efault;
        if (static_cast<uint32_t>(args[1]) <= 1)
            guest_write(memory_, args[2], 8, static_cast<uint32_t>(args[1]) ? dma_id : dma_base);
        return 0;
    default: return cell_einval;
    }
}

size_t VshAudio::queued() const
{
    return static_cast<size_t>(written_.load(std::memory_order_acquire) - read_.load(std::memory_order_acquire));
}

double VshAudio::delay() const { return static_cast<double>(queued()) * 1000 / unpack(mode_).rate; }

/* The RSX's DMA. Keeps as much queued as the sound device needs, and no more. The device takes a whole period at
 * once, but VSH mixes in step with the interrupts and skips a turn when two come together. So the blocks are read
 * at an even pace, a little faster than they play. */
void VshAudio::run()
{
    using Clock = std::chrono::steady_clock;
    processor_use::name("sound");
    set_host_priority(0);
    PreciseTimer timer;
    Clock::time_point next = Clock::now();
    while (!quit_) {
        const uint32_t seen = wake_;
        const AudioMode mode = unpack(mode_);
        const size_t wanted = wanted_.load(std::memory_order_relaxed), ready = queued();
        if (!started_ || !mode.active || ready >= wanted) {
            wake_.wait(seen);
            continue;
        }
        if (const auto now = Clock::now(); now < next) {
            timer.sleep_until(next);
            continue;
        }
        if (const uint32_t finished = finished_; finished != taken_) {
            finished_.wait(finished); /* VSH is still busy with the last block */
            continue;
        }
        if (!play_block()) {
            timer.sleep_until(Clock::now() + std::chrono::microseconds(500)); /* nothing to play yet */
            continue;
        }
        const std::chrono::duration<double> block(pieces * channel_bytes / static_cast<double>(mode.sample_bytes) / mode.rate);
        const double pace = ready < wanted / 2 ? 0.7 : 0.97; /* faster after a delay */
        next = std::max(next, Clock::now() - std::chrono::duration_cast<Clock::duration>(block))
            + std::chrono::duration_cast<Clock::duration>(block * pace);
    }
}

/* Takes the next block of the serial port, and tells VSH. Returns false when there is none yet. */
bool VshAudio::play_block()
{
    const std::lock_guard lock(dma_);
    if (!started_)
        return true;
    const uint32_t serial = ring(0);
    const uint32_t length = std::clamp<uint32_t>(field(serial + ring_length), 1, entry_count);
    const uint32_t at = serial + ring_entries + next_ % length * 0x20;
    if (!field(serial + ring_active) || taken_ != finished_ || !(field(at + entry_valid) & 1))
        return false;
    std::atomic_thread_fence(std::memory_order_acquire);

    const AudioMode mode = unpack(mode_);
    const uint32_t address = field(at + entry_dma) - dma_base;
    const size_t frames = pieces * channel_bytes / mode.sample_bytes;
    std::array<float, pieces * channel_bytes> samples{};
    if (address <= shared_size - block_size[0]) {
        const uint8_t *block = guest_span_shared(memory_, shared_base + address, block_size[0], false);
        const size_t per_piece = channel_bytes / mode.sample_bytes;
        const float goal = mode.muted ? 0.0f : 1.0f, step = (goal - gain_) / static_cast<float>(frames);
        for (size_t i = 0; i < frames; ++i) {
            const uint8_t *left = block + i / per_piece * stream_count * channel_bytes * 2 + mode.stream * channel_bytes * 2
                + i % per_piece * mode.sample_bytes;
            gain_ += step;
            for (size_t channel = 0; channel < 2; ++channel) {
                const uint8_t *data = left + channel * channel_bytes;
                int32_t value = static_cast<int32_t>(static_cast<uint32_t>(data[0]) << 24 | static_cast<uint32_t>(data[1]) << 16);
                if (mode.sample_bytes == 4)
                    value |= data[2] << 8 | data[3];
                samples[i * 2 + channel] = static_cast<float>(value) * (1.0f / 2147483648.0f) * gain_;
            }
        }
        gain_ = goal;
    }

    const uint64_t written = written_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < frames; ++i)
        std::memcpy(&fifo_[(written + i) % fifo_frames * 2], &samples[i * 2], 2 * sizeof(float));
    written_.store(written + frames, std::memory_order_release);
    if (capture_)
        capture(samples.data(), frames);
    static const bool log = std::getenv("PS3_VSH_FPS") != nullptr;
    if (log && written / (mode.rate * 2) != (written + frames) / (mode.rate * 2)) {
        std::printf("[AUDIO] %.1f ms queued, %u dropouts\n", delay(), dropouts());
        std::fflush(stdout);
    }

    next_ = (next_ + 1) % length;
    time_ = ppu_timebase_now();
    ++taken_;
    taken_.notify_one();
    return true;
}

/* Tells VSH about each block, and waits until it has dealt with it. */
void VshAudio::interrupt()
{
    using Clock = std::chrono::steady_clock;
    processor_use::name("sound interrupt");
    set_host_priority(0);
    while (!quit_) {
        const uint32_t taken = taken_;
        if (taken == finished_) {
            taken_.wait(taken);
            continue;
        }
        bool told = false;
        {
            const std::lock_guard lock(execution_);
            if (connected_)
                for (size_t port = 0; port < port_count; ++port)
                    told |= finish_block(port, time_);
        }
        /* A thread that never settles must not stop the sound: pull() wakes this one too. */
        for (const auto limit = Clock::now() + std::chrono::milliseconds(20); told && !quit_ && Clock::now() < limit;) {
            const uint32_t seen = settled_;
            if (!mixing_)
                break;
            settled_.wait(seen);
        }
        const std::lock_guard lock(dma_);
        if (taken_ == taken) {
            finished_ = taken;
            finished_.notify_one();
        }
    }
}

/* The interrupt after a block, as LV1 and LV2 handle it. Returns whether VSH got an event. */
bool VshAudio::finish_block(size_t port, uint64_t time)
{
    const uint32_t base = ring(port), length = std::clamp<uint32_t>(field(base + ring_length), 1, entry_count);
    const uint32_t read = std::min(field(base + ring_read), length - 1), entry = base + ring_entries + read * 0x20;
    if (!field(base + ring_active) || !(field(entry + entry_valid) & 1))
        return false;
    /* With more than two entries, the event reports the one before. */
    const uint32_t behind = length > 2;
    const uint32_t stamped = base + ring_entries + (read + length * 2 - behind - 1) % length * 0x20;
    set_field(stamped + entry_time, static_cast<uint32_t>(time >> 32));
    set_field(stamped + entry_time + 4, static_cast<uint32_t>(time));

    const uint32_t notify = (field(base + ring_notify) + 1) % std::max(field(base + ring_notify_step), 1u);
    set_field(entry + entry_valid, 0);
    set_field(base + ring_notify, notify);
    set_field(base + ring_read, (read + 1) % length);
    if ((behind ^ notify) != 0)
        return false;
    const uint32_t reported = base + ring_entries + (read + length - behind) % length * 0x20;
    const auto wide = [&](uint32_t offset) { return static_cast<uint64_t>(field(reported + offset)) << 32 | field(reported + offset + 4); };
    deliver_(queues_[port], {0x8000000000400100 + port * 0x100, port, wide(entry_block), wide(entry_time)});
    return true;
}

void VshAudio::pull(float *stereo, size_t frames, uint32_t rate)
{
    const uint32_t guest_rate = unpack(mode_.load(std::memory_order_relaxed)).rate;
    const double ratio = static_cast<double>(guest_rate) / rate;
    const bool same = guest_rate == rate;
    /* Guest frames for this call, and what has to stay queued so that the next call finds as much. */
    const size_t history = same ? 0 : taps;
    const size_t needed = same ? frames : static_cast<size_t>(position_ + static_cast<double>(frames) * ratio) + history;
    const uint32_t goal = static_cast<uint32_t>(std::min<size_t>(needed + 256 + cushion_, fifo_frames - 1024));
    wanted_.store(goal, std::memory_order_relaxed);

    const size_t available = queued();
    if (!playing_ && available >= needed)
        playing_ = true;
    if (playing_ && available < needed) {
        /* Too late. Keep a little more queued from now on. */
        playing_ = false;
        cushion_ = std::min<uint32_t>(cushion_ + 128, 4096);
        calm_seconds_ = std::min<uint32_t>(calm_seconds_ * 2, 60);
        calm_frames_ = 0;
        spare_ = SIZE_MAX;
        ++dropouts_;
    }
    if (playing_) {
        /* Give the delay back when a long stretch never came close to a dropout. */
        spare_ = std::min(spare_, available - needed);
        calm_frames_ += frames;
        if (calm_frames_ > size_t{calm_seconds_} * rate) {
            if (cushion_ && spare_ > 256)
                cushion_ -= 128;
            calm_frames_ = 0;
            spare_ = SIZE_MAX;
        }
    }
    const uint64_t read = read_.load(std::memory_order_relaxed);
    if (!playing_) {
        std::fill_n(stereo, frames * 2, 0.0f);
    } else if (same) {
        for (size_t i = 0; i < frames; ++i)
            std::memcpy(stereo + i * 2, &fifo_[(read + i) % fifo_frames * 2], 2 * sizeof(float));
        read_.store(read + frames, std::memory_order_release);
    } else {
        if (filter_ratio_ != ratio) {
            filter_ = make_filter(ratio);
            filter_ratio_ = ratio;
        }
        for (size_t i = 0; i < frames; ++i) {
            const size_t whole = static_cast<size_t>(position_);
            const double exact = (position_ - static_cast<double>(whole)) * phases;
            const size_t phase = static_cast<size_t>(exact);
            const float blend = static_cast<float>(exact - static_cast<double>(phase));
            const float *row = &filter_[phase * taps];
            float left = 0, right = 0;
            for (size_t tap = 0; tap < taps; ++tap) {
                const float weight = row[tap] + (row[tap + taps] - row[tap]) * blend;
                const float *frame = &fifo_[(read + whole + tap) % fifo_frames * 2];
                left += frame[0] * weight;
                right += frame[1] * weight;
            }
            stereo[i * 2] = left;
            stereo[i * 2 + 1] = right;
            position_ += ratio;
        }
        const size_t whole = static_cast<size_t>(position_);
        position_ -= static_cast<double>(whole);
        read_.store(read + whole, std::memory_order_release);
    }
    ++wake_;
    wake_.notify_one();
    settled();
}

/* A float WAV file. Its header is right after every second, however the program ends. */
void VshAudio::capture(const float *stereo, size_t frames)
{
    const uint32_t rate = unpack(mode_).rate;
    const auto header = [&] {
        const uint32_t bytes = static_cast<uint32_t>(captured_ * 8);
        const uint32_t words[] = {0x46464952, bytes + 36, 0x45564157, 0x20746d66, 16, 3 | 2 << 16, rate, rate * 8, 8 | 32 << 16, 0x61746164, bytes};
        std::fseek(capture_, 0, SEEK_SET);
        std::fwrite(words, 4, std::size(words), capture_);
        std::fseek(capture_, 0, SEEK_END);
        std::fflush(capture_);
    };
    if (!captured_)
        header();
    std::fwrite(stereo, 8, frames, capture_);
    const bool second = captured_ / rate != (captured_ + frames) / rate;
    captured_ += frames;
    if (second)
        header();
}

#ifndef PS3_VSH_AUDIO_H
#define PS3_VSH_AUDIO_H

#include "audio_output.h"
#include "execution_lock.h"
#include "guest_image.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

/* What the AV manager has set up for the sound on HDMI. */
struct AudioMode {
    uint32_t rate{48000};
    uint32_t sample_bytes{2}; /* in the DMA buffer: 2, or 4 for 20 and 24 bits */
    uint32_t stream{};        /* the serial stream that carries front left and right */
    bool active{};
    bool muted{true};
};

/* Sound from the RSX (LV2 650-659). VSH mixes into a ring of blocks in shared memory. The RSX plays them, and
 * interrupts VSH after each. Here the host's sound device sets the pace, so nothing drifts or piles up. */
class VshAudio final : public AudioSource {
public:
    struct Event {
        uint64_t source, data1, data2, data3;
    };
    /* deliver() sends an event to a guest queue, with the execution lock held. */
    using Deliver = std::function<void(uint32_t queue, const Event &event)>;

    /* mixing is true while VSH's sound threads handle an interrupt. Call settled() when it becomes false. */
    VshAudio(guest_image *memory, ExecutionLock &execution, Deliver deliver, const std::atomic<bool> &mixing);
    ~VshAudio();
    VshAudio(const VshAudio &) = delete;
    VshAudio &operator=(const VshAudio &) = delete;
    void settled()
    {
        ++settled_;
        settled_.notify_one();
    }

    static bool handles(uint64_t number) { return number >= 650 && number <= 659; }
    /* Both with the execution lock held. */
    uint32_t call(uint64_t number, const uint64_t *args);
    void set_mode(const AudioMode &mode);

    /* The sound device's thread. */
    void pull(float *stereo, size_t frames, uint32_t rate) override;

    /* How often the device ran dry, and the sound that is queued for it in milliseconds. */
    uint32_t dropouts() const { return dropouts_; }
    double delay() const;

private:
    static constexpr size_t port_count = 3, fifo_frames = 16384;

    void run();
    void interrupt();
    bool play_block();
    void restart(bool playing);
    uint32_t field(uint32_t offset) const;
    void set_field(uint32_t offset, uint32_t value);
    bool finish_block(size_t port, uint64_t time);
    size_t queued() const;
    void capture(const float *stereo, size_t frames);

    guest_image *memory_;
    ExecutionLock &execution_;
    Deliver deliver_;
    const std::atomic<bool> &mixing_;

    /* Guest state, under the execution lock. */
    bool initialized_{}, mapped_{}, connected_{}, prepared_{};
    std::array<uint32_t, port_count> queues_{};

    /* What the DMA thread needs, packed into one word: see pack(). */
    std::atomic<uint32_t> mode_{};
    std::atomic<bool> started_{}, quit_{};
    std::atomic<uint32_t> wake_{}, settled_{};
    /* Blocks that were read since the start, and those that VSH is done with. VSH has the time of two blocks to
     * mix the next ones. On a PS3 its threads run at once, but here they can have to wait for their turn, and the
     * next block waits with them. What is queued for the device covers that. */
    std::atomic<uint32_t> taken_{}, finished_{};
    std::atomic<uint64_t> time_{}; /* when the last block was read */
    uint32_t next_{};  /* the entry to read */
    std::mutex dma_;   /* held while a block is read; taken after the execution lock */
    float gain_{};
    std::FILE *capture_{};
    uint64_t captured_{};

    /* Stereo frames at the guest's rate, from the DMA thread to the sound device. */
    std::vector<float> fifo_;
    std::atomic<uint64_t> written_{}, read_{};
    std::atomic<uint32_t> wanted_{512};

    /* The sound device's thread only. */
    bool playing_{};
    std::atomic<uint32_t> dropouts_{};
    uint32_t cushion_{1024}; /* frames queued beyond the need, against dropouts; starts high, as booting is busy */
    size_t spare_{SIZE_MAX}, calm_frames_{};
    uint32_t calm_seconds_{5};
    double position_{};
    std::vector<float> filter_;
    double filter_ratio_{};

    std::unique_ptr<AudioOutput> output_;
    std::thread thread_, interrupt_thread_;
};

#endif

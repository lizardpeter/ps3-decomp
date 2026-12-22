#ifndef PS3_AUDIO_OUTPUT_H
#define PS3_AUDIO_OUTPUT_H

#include <cstddef>
#include <cstdint>
#include <memory>

/* Where a sound device gets its samples. */
class AudioSource {
public:
    virtual ~AudioSource() = default;
    /* Fills interleaved stereo at the device's rate. Runs on the device's thread, so it must not block. */
    virtual void pull(float *stereo, size_t frames, uint32_t rate) = 0;
};

/* A playing sound device. It stops when destroyed. */
class AudioOutput {
public:
    virtual ~AudioOutput() = default;

    /* The default device of the system: WASAPI on Windows, SDL elsewhere. PS3_VSH_AUDIO picks "shared",
     * "exclusive" (WASAPI: the shortest delay, but no other program can play) or "off". */
    static std::unique_ptr<AudioOutput> open(AudioSource &source);
};

#endif

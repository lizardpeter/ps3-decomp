#ifndef PS3_RSX_TEXTURE_H
#define PS3_RSX_TEXTURE_H

#include "guest_image.h"
#include "rsx_shader.h"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace rsx {

typedef float Texel __attribute__((vector_size(16))); /* R, G, B, A */

/* One bound texture unit, ready to sample. */
struct Texture {
    struct Level {
        const uint8_t *data;
        uint32_t width, height, pitch;
    };
    enum class Kind : uint8_t { none, argb8, half4, float4, decoded };

    Kind kind{};
    uint8_t wrap_s{}, wrap_t{}, min_filter{}, mag_filter{};
    bool unnormalized{};
    float lod_bias{}, min_lod{}, max_lod{};
    Texel border{};
    std::vector<Level> levels;
    /* How each output channel (R, G, B, A) reads the raw A, R, G, B bytes. */
    uint8_t source[4]{};
    const float *table[4]{};
    std::shared_ptr<const void> storage;

    Texel fetch(const Level &level, uint32_t x, uint32_t y) const;
};

class Textures final : public TextureSampler {
public:
    Texture units[16];

    void sample(int unit, const Lanes coord[4], Lod lod, const Lanes &level,
                Lanes out[4]) const override;
};

/* Decodes and keeps swizzled, compressed, and packed textures. Linear 8-bit
 * and float surfaces are sampled in place, so render targets need no copy. */
class TextureCache {
public:
    /* regs is the unit's eight-register block, control3 its pitch register. */
    void bind(guest_image *memory, uint32_t address, const uint32_t regs[8], uint32_t control3,
              Texture &out);
    void begin_frame() { ++frame_; }
    /* A guest range was written by the GPU, so decoded copies must be checked again. */
    void written() { ++epoch_; }

private:
    struct Entry {
        std::shared_ptr<std::vector<uint8_t>> data;
        uint64_t hash{};
        uint32_t frame{}, epoch{};
    };
    std::unordered_map<uint64_t, Entry> entries_;
    uint32_t frame_{}, epoch_{};
};

float half_to_float(uint16_t half);
uint16_t float_to_half(float value);

}

#endif

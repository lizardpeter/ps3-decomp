#ifndef PS3_RSX_TEXTURE_H
#define PS3_RSX_TEXTURE_H

#include "guest_image.h"
#include "rsx_shader.h"

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace rsx {

typedef float Texel __attribute__((vector_size(16))); /* R, G, B, A */

namespace texture_format {
enum Code : uint8_t {
    b8 = 0x81, a1r5g5b5, a4r4g4b4, r5g6b5, a8r8g8b8, dxt1, dxt23, dxt45, g8b8 = 0x8b,
    r6g5b5 = 0x8f, depth24_d8 = 0x90, depth24_d8_float, depth16, depth16_float,
    x16, y16_x16, r5g5b5a1 = 0x97, half4 = 0x9a, float4 = 0x9b, x32_float = 0x9c,
    d1r5g5b5 = 0x9d, d8r8g8b8 = 0x9e, y16_x16_float = 0x9f,
};
}

/* Where a texture's levels lie in guest memory. */
struct TextureLayout {
    struct Level {
        size_t offset;
        uint32_t width, height;
        uint32_t columns, rows, pitch; /* in texels, or 4x4 blocks when compressed */
    };
    uint8_t format{};
    bool linear{};
    std::vector<Level> levels;
    size_t span{}; /* bytes from the first texel to the last; 0 when nothing is bound */
};

/* regs is the unit's eight-register block, control3 its pitch register. */
TextureLayout texture_layout(const uint32_t regs[8], uint32_t control3);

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
    enum class Decode : uint8_t { zero, one, unorm, snorm, gamma, biased } decode[4]{};
    const float *table[4]{};
    /* Tracked bindings only: equal keys and hashes mean equal texels. */
    uint64_t key{}, hash{};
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
    /* tracked also hashes textures that are sampled in place, for callers that keep copies. Without contents, only the
     * description is filled in, for a picture that is somewhere else already. */
    void bind(guest_image *memory, uint32_t address, const uint32_t regs[8], uint32_t control3,
              Texture &out, bool tracked = false, bool contents = true);
    void begin_frame() { ++frame_; }
    /* A guest range was written by the GPU, so decoded copies must be checked again. */
    void written() { ++epoch_; }

private:
    struct Entry {
        std::shared_ptr<std::vector<uint8_t>> data;
        uint64_t hash{};
        uint32_t frame{}, epoch{};
        bool known{};
        /* For large ones: a hash of every sixteenth part, and for how many frames nothing changed. */
        std::array<uint64_t, 16> parts{};
        uint32_t steady{};
        uint64_t watch{}; /* what guest_watch said when the hash was right */
    };
    std::unordered_map<uint64_t, Entry> entries_;
    uint32_t frame_{}, epoch_{};
};

float half_to_float(uint16_t half);
uint16_t float_to_half(float value);

}

#endif

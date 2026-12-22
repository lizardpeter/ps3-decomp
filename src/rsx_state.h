#ifndef PS3_RSX_STATE_H
#define PS3_RSX_STATE_H

#include "guest_image.h"
#include "lv2_boot.h"
#include "rsx_shader.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rsx {

struct ColorFormat {
    enum Layout : uint8_t { none, argb8, abgr8, rgb565, xrgb1555, b8, g8b8, half4, float4, float1 } layout;
    uint8_t bytes;
    bool opaque; /* alpha is not stored and reads as one */
};

ColorFormat color_format(uint32_t code);
/* A packed color mask as bit 0 R, 1 G, 2 B, 3 A. */
uint32_t channel_mask(uint32_t packed);

/* Everything the command stream has set, and the guest memory it refers to.
 * Both renderers draw from this. */
struct State {
    uint32_t reg(uint32_t m) const { return regs_[m / 4]; }
    float regf(uint32_t m) const;
    /* location: 0 local memory, 1 main memory through the I/O map. */
    uint32_t resolve(uint32_t location, uint32_t offset) const;
    void fetch_attribute(int index, uint32_t vertex, float out[4]) const;
    /* The same for count vertices from first, or for the listed ones. */
    void fetch_attributes(int index, uint32_t first, size_t count, const uint32_t *list, float (*out)[4]) const;
    void fetch_inline(uint32_t vertex, float in[16][4]) const;
    /* Bytes in one vertex of inline data. */
    size_t inline_stride() const;

    guest_image *mem_{};
    const lv2_boot *lv2_{};
    uint32_t regs_[0x10000 / 4]{};
    VertexState vertex_;
    float immediate_[16][4]{};
    std::vector<uint32_t> inline_data_;
};

/* Walks one run of vertices without restarts. triangle(a, b, c), line(a, b) and point(a) take
 * positions in the run. Triangles keep the winding of the first; the last vertex provokes. */
template <typename Triangle, typename Line, typename Point>
void each_primitive(uint32_t primitive, size_t count, Triangle &&triangle, Line &&line, Point &&point)
{
    switch (primitive) {
    case 1: for (size_t i = 0; i < count; ++i) point(i); break;
    case 2: for (size_t i = 0; i + 1 < count; i += 2) line(i, i + 1); break;
    case 3: case 4:
        for (size_t i = 0; i + 1 < count; ++i) line(i, i + 1);
        if (primitive == 3 && count > 2) line(count - 1, 0);
        break;
    case 5: for (size_t i = 0; i + 2 < count; i += 3) triangle(i, i + 1, i + 2); break;
    case 6:
        for (size_t i = 0; i + 2 < count; ++i)
            i & 1 ? triangle(i + 1, i, i + 2) : triangle(i, i + 1, i + 2);
        break;
    case 7: case 10: for (size_t i = 1; i + 1 < count; ++i) triangle(0, i, i + 1); break;
    case 8:
        for (size_t i = 0; i + 3 < count; i += 4) {
            triangle(i, i + 1, i + 2);
            triangle(i, i + 2, i + 3);
        }
        break;
    case 9:
        for (size_t i = 0; i + 3 < count; i += 2) {
            triangle(i, i + 1, i + 3);
            triangle(i, i + 3, i + 2);
        }
        break;
    default: break;
    }
}

}

#endif

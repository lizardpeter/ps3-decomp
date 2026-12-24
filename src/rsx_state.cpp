#include "rsx_state.h"
#include "rsx_registers.h"
#include "rsx_texture.h"

#include <algorithm>
#include <bit>

namespace rsx {

using namespace registers;

uint32_t component_size(uint32_t type)
{
    switch (type) {
    case 2: return 4;
    case 1: case 3: case 5: return 2;
    case 6: return 4; /* one packed word holds three components */
    default: return 1;
    }
}

namespace {

void decode_attribute(uint32_t type, uint32_t count, const uint8_t *p, float out[4])
{
    if (type == 6) {
        const uint32_t v = be32(p);
        out[0] = static_cast<float>(static_cast<int32_t>(v << 21) >> 21) / 1023;
        out[1] = static_cast<float>(static_cast<int32_t>(v << 10) >> 21) / 1023;
        out[2] = static_cast<float>(static_cast<int32_t>(v) >> 22) / 511;
        out[3] = 1;
        return;
    }
    for (uint32_t c = 0; c < count && c < 4; ++c) {
        switch (type) {
        case 1: out[c] = std::max(static_cast<float>(static_cast<int16_t>(be16(p + c * 2))) / 32767, -1.0f); break;
        case 2: out[c] = std::bit_cast<float>(be32(p + c * 4)); break;
        case 3: out[c] = half_to_float(be16(p + c * 2)); break;
        case 4: out[c] = static_cast<float>(p[c]) / 255; break;
        case 5: out[c] = static_cast<int16_t>(be16(p + c * 2)); break;
        case 7: out[c] = p[c]; break;
        default: break;
        }
    }
}

}

ColorFormat color_format(uint32_t code)
{
    switch (code & 31) {
    case 1: case 2: return {ColorFormat::xrgb1555, 2, true};
    case 3: return {ColorFormat::rgb565, 2, true};
    case 4: case 5: return {ColorFormat::argb8, 4, true};
    case 8: return {ColorFormat::argb8, 4, false};
    case 9: return {ColorFormat::b8, 1, true};
    case 10: return {ColorFormat::g8b8, 2, true};
    case 11: return {ColorFormat::half4, 8, false};
    case 12: return {ColorFormat::float4, 16, false};
    case 13: return {ColorFormat::float1, 4, true};
    case 14: case 15: return {ColorFormat::abgr8, 4, true};
    case 16: return {ColorFormat::abgr8, 4, false};
    default: return {ColorFormat::none, 0, false};
    }
}

uint32_t channel_mask(uint32_t packed)
{
    return (packed >> 16 & 1) | (packed >> 8 & 1) << 1 | (packed & 1) << 2 | (packed >> 24 & 1) << 3;
}

float State::regf(uint32_t m) const { return std::bit_cast<float>(reg(m)); }

/* location: 0 local memory, 1 main memory through the I/O map. */
uint32_t State::resolve(uint32_t location, uint32_t offset) const
{
    if (!location)
        return UINT32_C(0xc0000000) + offset;
    for (size_t i = 0; i < lv2_->rsx_iomap_count; ++i) {
        const auto &map = lv2_->rsx_iomap[i];
        if (offset >= map.io && offset - map.io < map.size)
            return map.ea + (offset - map.io);
    }
    return 0;
}

void State::fetch_attribute(int index, uint32_t vertex, float out[4]) const
{
    const uint32_t format = reg(array_format + static_cast<uint32_t>(index) * 4);
    const uint32_t count = format >> 4 & 15;
    if (!count) {
        std::copy_n(immediate_[index], 4, out);
        return;
    }
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    const uint32_t type = format & 15, stride = format >> 8 & 255, frequency = format >> 16;
    const uint32_t array = reg(array_offset + static_cast<uint32_t>(index) * 4);
    const uint32_t base = resolve(array >> 31, (array & 0x7fffffff) + reg(base_offset));
    if (frequency > 1)
        vertex /= frequency;
    const size_t size = type == 6 ? 4 : count * component_size(type);
    const uint8_t *p = base ? guest_span_shared(mem_, static_cast<uint64_t>(base) + static_cast<uint64_t>(vertex) * stride,
                                         size, false) : nullptr;
    if (p)
        decode_attribute(type, count, p, out);
}

void State::fetch_attributes(int index, uint32_t first, size_t count, const uint32_t *list, float (*out)[4]) const
{
    const uint32_t format = reg(array_format + static_cast<uint32_t>(index) * 4);
    const uint32_t type = format & 15, size = format >> 4 & 15, stride = format >> 8 & 255;
    if (!list && size && format >> 16 <= 1 && count) {
        /* One lookup covers a plain range. */
        const uint32_t array = reg(array_offset + static_cast<uint32_t>(index) * 4);
        const uint32_t base = resolve(array >> 31, (array & 0x7fffffff) + reg(base_offset));
        const size_t bytes = type == 6 ? 4 : size * component_size(type);
        const uint8_t *p = base ? guest_span_shared(mem_, static_cast<uint64_t>(base) + static_cast<uint64_t>(first) * stride,
                                             (count - 1) * stride + bytes, false) : nullptr;
        if (p && type == 2) {
            /* Most of what is drawn: big-endian floats. */
            const auto decode = [&]<size_t N>(std::integral_constant<size_t, N>) {
                for (size_t i = 0; i < count; ++i, p += stride) {
                    uint32_t raw[4] = {0, 0, 0, 0x3f800000};
                    std::memcpy(raw, p, N * 4);
                    for (size_t c = 0; c < N; ++c)
                        raw[c] = __builtin_bswap32(raw[c]);
                    std::memcpy(out[i], raw, 16);
                }
            };
            switch (size) {
            case 1: decode(std::integral_constant<size_t, 1>()); return;
            case 2: decode(std::integral_constant<size_t, 2>()); return;
            case 3: decode(std::integral_constant<size_t, 3>()); return;
            default: decode(std::integral_constant<size_t, 4>()); return;
            }
        }
        if (p) {
            for (size_t i = 0; i < count; ++i, p += stride) {
                out[i][0] = out[i][1] = out[i][2] = 0;
                out[i][3] = 1;
                decode_attribute(type, size, p, out[i]);
            }
            return;
        }
    }
    for (size_t i = 0; i < count; ++i)
        fetch_attribute(index, list ? list[i] : first + static_cast<uint32_t>(i), out[i]);
}

void State::fetch_inline(uint32_t vertex, float in[16][4]) const
{
    size_t stride = 0, offsets[16];
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t format = reg(array_format + i * 4), count = format >> 4 & 15;
        offsets[i] = stride;
        if (count)
            stride += (((format & 15) == 6 ? 4 : count * component_size(format & 15)) + 3) & ~size_t{3};
    }
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t format = reg(array_format + i * 4), count = format >> 4 & 15;
        if (!count) {
            std::copy_n(immediate_[i], 4, in[i]);
            continue;
        }
        in[i][0] = in[i][1] = in[i][2] = 0;
        in[i][3] = 1;
        uint8_t raw[16]{};
        const size_t at = (vertex * stride + offsets[i]) / 4;
        for (size_t w = 0; w < 4 && at + w < inline_data_.size(); ++w)
            put32(raw + w * 4, inline_data_[at + w]);
        decode_attribute(format & 15, count, raw, in[i]);
    }
}

size_t State::inline_stride() const
{
    size_t stride = 0;
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t format = reg(array_format + i * 4), count = format >> 4 & 15;
        if (count)
            stride += (((format & 15) == 6 ? 4 : count * component_size(format & 15)) + 3) & ~size_t{3};
    }
    return stride;
}

}

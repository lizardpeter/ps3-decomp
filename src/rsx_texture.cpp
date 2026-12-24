#include "rsx_texture.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace rsx {

using namespace texture_format;

namespace {

struct Tables {
    float unorm[256], gamma[256], snorm[256], biased[256], zero[256], one[256];
    Tables()
    {
        for (int i = 0; i < 256; ++i) {
            const float v = static_cast<float>(i) / 255.0f;
            unorm[i] = v;
            gamma[i] = v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
            snorm[i] = std::max(static_cast<float>(static_cast<int8_t>(i)) / 127.0f, -1.0f);
            biased[i] = v * 2 - 1;
            zero[i] = 0;
            one[i] = 1;
        }
    }
};
const Tables tables;

inline uint32_t be32(const uint8_t *p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

inline uint16_t be16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] << 8 | p[1]);
}

/* Interleaves coordinate bits. The longer axis keeps its extra bits on top. */
uint32_t swizzled(uint32_t x, uint32_t y, uint32_t log_w, uint32_t log_h)
{
    uint32_t result = 0, shift = 0;
    const uint32_t shared = std::min(log_w, log_h);
    for (uint32_t i = 0; i < shared; ++i) {
        result |= (x >> i & 1) << shift++;
        result |= (y >> i & 1) << shift++;
    }
    return result | (log_w > shared ? x >> shared : y >> shared) << shift;
}

uint32_t block_size(uint8_t format)
{
    switch (format) {
    case b8: return 1;
    case dxt1: return 8;
    case dxt23: case dxt45: case float4: return 16;
    case half4: return 8;
    case a8r8g8b8: case d8r8g8b8: case depth24_d8: case depth24_d8_float:
    case y16_x16: case x32_float: case y16_x16_float: return 4;
    default: return 2;
    }
}

bool compressed(uint8_t format) { return format >= dxt1 && format <= dxt45; }

uint32_t expand(uint32_t value, unsigned width)
{
    return (value * 255 + ((1u << width) - 1) / 2) / ((1u << width) - 1);
}

uint32_t argb(uint32_t a, uint32_t r, uint32_t g, uint32_t b) { return a << 24 | r << 16 | g << 8 | b; }

uint32_t decode_packed(uint8_t format, const uint8_t *p)
{
    if (format == b8)
        return p[0] * 0x01010101u;
    if (format == depth24_d8 || format == depth24_d8_float)
        return (be32(p) >> 24) * 0x01010101u;
    if (format == d8r8g8b8)
        return be32(p) | 0xff000000u;
    const uint32_t v = be16(p);
    switch (format) {
    case a1r5g5b5: return argb(v >> 15 ? 255 : 0, expand(v >> 10 & 31, 5), expand(v >> 5 & 31, 5), expand(v & 31, 5));
    case d1r5g5b5: return argb(255, expand(v >> 10 & 31, 5), expand(v >> 5 & 31, 5), expand(v & 31, 5));
    case a4r4g4b4: return argb((v >> 12) * 17, (v >> 8 & 15) * 17, (v >> 4 & 15) * 17, (v & 15) * 17);
    case r5g6b5: return argb(255, expand(v >> 11, 5), expand(v >> 5 & 63, 6), expand(v & 31, 5));
    case r6g5b5: return argb(255, expand(v >> 10, 6), expand(v >> 5 & 31, 5), expand(v & 31, 5));
    case r5g5b5a1: return argb(v & 1 ? 255 : 0, expand(v >> 11, 5), expand(v >> 6 & 31, 5), expand(v >> 1 & 31, 5));
    case g8b8: return argb(v >> 8, v & 255, v >> 8, v & 255);
    default: return argb(v >> 8, v >> 8, v >> 8, v >> 8); /* depth16 */
    }
}

void decode_block(uint8_t format, const uint8_t *in, uint32_t out[16])
{
    uint32_t alpha[16];
    std::fill(alpha, alpha + 16, 255);
    const uint8_t *color = in;
    if (format == dxt23) {
        for (int i = 0; i < 16; ++i)
            alpha[i] = (in[i / 2] >> (i & 1) * 4 & 15) * 17u;
        color = in + 8;
    } else if (format == dxt45) {
        const uint32_t a0 = in[0], a1 = in[1];
        uint32_t ramp[8] = {a0, a1, 0, 0, 0, 0, 0, 255};
        const uint32_t steps = a0 > a1 ? 7 : 5;
        for (uint32_t i = 1; i < steps; ++i)
            ramp[i + 1] = ((steps - i) * a0 + i * a1) / steps;
        uint64_t selectors = 0;
        for (int i = 0; i < 6; ++i)
            selectors |= static_cast<uint64_t>(in[2 + i]) << (8 * i);
        for (int i = 0; i < 16; ++i)
            alpha[i] = ramp[selectors >> (3 * i) & 7];
        color = in + 8;
    }
    const uint32_t c0 = color[0] | color[1] << 8, c1 = color[2] | color[3] << 8;
    uint32_t palette[4][3];
    for (int k = 0; k < 2; ++k) {
        const uint32_t c = k ? c1 : c0;
        palette[k][0] = expand(c >> 11, 5);
        palette[k][1] = expand(c >> 5 & 63, 6);
        palette[k][2] = expand(c & 31, 5);
    }
    const bool four = c0 > c1 || format != dxt1;
    for (int k = 0; k < 3; ++k) {
        palette[2][k] = four ? (2 * palette[0][k] + palette[1][k]) / 3 : (palette[0][k] + palette[1][k]) / 2;
        palette[3][k] = four ? (palette[0][k] + 2 * palette[1][k]) / 3 : 0;
    }
    const uint32_t selectors = static_cast<uint32_t>(color[4]) | static_cast<uint32_t>(color[5]) << 8
                             | static_cast<uint32_t>(color[6]) << 16 | static_cast<uint32_t>(color[7]) << 24;
    for (int i = 0; i < 16; ++i) {
        const uint32_t s = selectors >> (2 * i) & 3;
        out[i] = argb(s == 3 && !four ? 0 : alpha[i], palette[s][0], palette[s][1], palette[s][2]);
    }
}

uint64_t hash_bytes(const uint8_t *data, size_t size)
{
    uint64_t h = size * 0x9e3779b97f4a7c15ull;
    size_t i = 0;
    /* Four lanes at once: the CPU can run their multiplications side by side. */
    uint64_t lanes[4] = {h, h + 1, h + 2, h + 3};
    for (; i + 32 <= size; i += 32) {
        uint64_t v[4];
        std::memcpy(v, data + i, 32);
        for (int lane = 0; lane < 4; ++lane) {
            lanes[lane] = (lanes[lane] ^ v[lane]) * 0xff51afd7ed558ccdull;
            lanes[lane] ^= lanes[lane] >> 32;
        }
    }
    for (const uint64_t lane : lanes)
        h = (h ^ lane) * 0xff51afd7ed558ccdull, h ^= h >> 32;
    for (; i + 8 <= size; i += 8) {
        uint64_t v;
        std::memcpy(&v, data + i, 8);
        h = (h ^ v) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    for (; i < size; ++i)
        h = (h ^ data[i]) * 0x100000001b3ull;
    return h;
}

int wrap(int coordinate, int size, uint8_t mode, bool &border)
{
    switch (mode) {
    case 1: {
        const int m = coordinate % size;
        return m < 0 ? m + size : m;
    }
    case 2: {
        int m = coordinate % (2 * size);
        m = m < 0 ? m + 2 * size : m;
        return m < size ? m : 2 * size - 1 - m;
    }
    case 4:
        border |= coordinate < 0 || coordinate >= size;
        [[fallthrough]];
    default:
        return std::clamp(coordinate, 0, size - 1);
    case 6: case 7: case 8: /* mirror once */
        return std::min(coordinate < 0 ? -1 - coordinate : coordinate, size - 1);
    }
}

}

float half_to_float(uint16_t half)
{
    /* Scaling by 2^112 rebiases the exponent, and handles denormals too. */
    const uint32_t raw = (half & 0x7fffu) << 13;
    /* VSH's tone mapping table holds a NaN, so infinities and NaNs have to survive. */
    const float value = (half & 0x7c00) == 0x7c00 ? std::bit_cast<float>(raw | 0x7f800000)
                                                  : std::bit_cast<float>(raw) * 0x1p112f;
    return half & 0x8000 ? -value : value;
}

uint16_t float_to_half(float value)
{
    const uint32_t raw = std::bit_cast<uint32_t>(value);
    const uint32_t sign = raw >> 16 & 0x8000;
    const int exponent = static_cast<int>(raw >> 23 & 0xff) - 112;
    if (exponent <= 0)
        return static_cast<uint16_t>(sign);
    if (exponent >= 31)
        return static_cast<uint16_t>(sign | 0x7bff);
    return static_cast<uint16_t>(sign | static_cast<uint32_t>(exponent) << 10 | (raw >> 13 & 0x3ff));
}

Texel Texture::fetch(const Level &level, uint32_t x, uint32_t y) const
{
    const uint8_t *row = level.data + static_cast<size_t>(y) * level.pitch;
    if (kind == Kind::half4) {
        typedef uint32_t Raw __attribute__((vector_size(16)));
        const uint8_t *p = row + x * 8;
        const Raw raw = {be16(p), be16(p + 2), be16(p + 4), be16(p + 6)};
        const Texel magnitude = (Texel)((raw & 0x7fffu) << 13) * 0x1p112f;
        return (Texel)((Raw)magnitude | (raw & 0x8000u) << 16);
    }
    if (kind == Kind::float4) {
        const uint8_t *p = row + x * 16;
        return Texel{std::bit_cast<float>(be32(p)), std::bit_cast<float>(be32(p + 4)),
                std::bit_cast<float>(be32(p + 8)), std::bit_cast<float>(be32(p + 12))};
    }
    /* Both big-endian ARGB and the decoded copy store the bytes A, R, G, B. */
    const uint8_t *p = row + x * 4;
    return Texel{table[0][p[source[0]]], table[1][p[source[1]]], table[2][p[source[2]]], table[3][p[source[3]]]};
}

void Textures::sample(int unit, const Lanes coord[4], Lod mode, const Lanes &level, Lanes out[4]) const
{
    const Texture &t = units[unit];
    if (t.kind == Texture::Kind::none) {
        out[0] = out[1] = out[2] = Lanes{};
        out[3] = Lanes{} + 1.0f;
        return;
    }
    const float scale_u = t.unnormalized ? 1.0f : static_cast<float>(t.levels[0].width);
    const float scale_v = t.unnormalized ? 1.0f : static_cast<float>(t.levels[0].height);
    const Lanes u = coord[0] * scale_u, v = coord[1] * scale_v;

    const auto filtered = [&](const Texture::Level &l, float fu, float fv, bool linear) -> Texel {
        const int w = static_cast<int>(l.width), h = static_cast<int>(l.height);
        const auto at = [&](int x, int y) {
            bool border = false;
            x = wrap(x, w, t.wrap_s, border);
            y = wrap(y, h, t.wrap_t, border);
            return border ? t.border : t.fetch(l, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
        };
        if (!(std::fabs(fu) < 1e6f) || !(std::fabs(fv) < 1e6f))
            return t.border;
        if (!linear)
            return at(static_cast<int>(std::floor(fu)), static_cast<int>(std::floor(fv)));
        fu -= 0.5f;
        fv -= 0.5f;
        const float bx = std::floor(fu), by = std::floor(fv);
        const float ax = fu - bx, ay = fv - by;
        const int x = static_cast<int>(bx), y = static_cast<int>(by);
        if (x >= 0 && y >= 0 && x + 1 < w && y + 1 < h) {
            const uint32_t left = static_cast<uint32_t>(x), up = static_cast<uint32_t>(y);
            const Texel a = t.fetch(l, left, up), b = t.fetch(l, left + 1, up);
            const Texel c = t.fetch(l, left, up + 1), d = t.fetch(l, left + 1, up + 1);
            const Texel upper = a + (b - a) * ax, lower = c + (d - c) * ax;
            return upper + (lower - upper) * ay;
        }
        const Texel top = ax > 0 ? at(x, y) * (1 - ax) + at(x + 1, y) * ax : at(x, y);
        if (!(ay > 0))
            return top;
        const Texel bottom = ax > 0 ? at(x, y + 1) * (1 - ax) + at(x + 1, y + 1) * ax : at(x, y + 1);
        return top * (1 - ay) + bottom * ay;
    };

    const auto is_linear = [](uint8_t filter) { return filter != 1 && filter != 3 && filter != 5; };
    if (t.levels.size() == 1 && is_linear(t.min_filter) == (t.mag_filter != 1)) {
        for (int i = 0; i < lanes; ++i) {
            const Texel texel = filtered(t.levels[0], u[i], v[i], t.mag_filter != 1);
            for (int c = 0; c < 4; ++c)
                out[c][i] = texel[c];
        }
        return;
    }
    for (int quad = 0; quad < lanes / 2; quad += 2) {
        float lod = 0;
        if (mode != Lod::absolute) {
            const float dux = u[quad + 1] - u[quad], dvx = v[quad + 1] - v[quad];
            const float duy = u[quad + 4] - u[quad], dvy = v[quad + 4] - v[quad];
            const float square = std::max(dux * dux + dvx * dvx, duy * duy + dvy * dvy);
            lod = square > 0 ? 0.5f * std::log2(square) : -16.0f;
        }
        for (const int i : {quad, quad + 1, quad + 4, quad + 5}) {
            /* The limits apply before the choice between magnifying and minifying. */
            const float lambda = std::max(std::min((mode == Lod::derivative ? lod : lod + level[i]) + t.lod_bias,
                                                   t.max_lod), std::min(t.min_lod, t.max_lod));
            const bool minify = lambda > 0;
            const uint8_t filter = minify ? t.min_filter : t.mag_filter;
            const bool linear = filter != 1 && !(minify && (filter == 3 || filter == 5));
            Texel texel;
            if (!minify || filter < 3 || filter > 6 || t.levels.size() == 1) {
                texel = filtered(t.levels[0], u[i], v[i], linear);
            } else {
                const float limit = std::min(t.max_lod, static_cast<float>(t.levels.size() - 1));
                const float l = std::clamp(lambda, std::min(t.min_lod, limit), limit);
                const auto from = [&](size_t n) {
                    const Texture::Level &mip = t.levels[n];
                    return filtered(mip, u[i] * static_cast<float>(mip.width) / static_cast<float>(t.levels[0].width),
                                    v[i] * static_cast<float>(mip.height) / static_cast<float>(t.levels[0].height), linear);
                };
                if (filter < 5) {
                    texel = from(static_cast<size_t>(l + 0.5f));
                } else {
                    const size_t base = static_cast<size_t>(l);
                    const float part = l - static_cast<float>(base);
                    texel = from(base);
                    if (part > 0)
                        texel = texel * (1 - part) + from(base + 1) * part;
                }
            }
            for (int c = 0; c < 4; ++c)
                out[c][i] = texel[c];
        }
    }
}

TextureLayout texture_layout(const uint32_t regs[8], uint32_t control3)
{
    TextureLayout layout;
    const uint32_t width = regs[6] >> 16, height = regs[6] & 0xffff;
    if (!(regs[3] >> 31) || !width || !height || width > 4096 || height > 4096)
        return layout;
    const uint8_t format_byte = static_cast<uint8_t>(regs[1] >> 8);
    layout.format = static_cast<uint8_t>(format_byte & ~0x60);
    layout.linear = format_byte & 0x20;
    const uint32_t pitch = control3 & 0xfffff;
    const uint32_t cell = compressed(layout.format) ? 4 : 1, bytes = block_size(layout.format);
    uint32_t mips = std::max(1u, regs[1] >> 16 & 0xffff);
    mips = std::min<uint32_t>(mips, std::bit_width(std::max(width, height) / cell | 1));
    size_t total = 0;
    for (uint32_t i = 0; i < mips; ++i) {
        const uint32_t w = std::max(1u, width >> i), h = std::max(1u, height >> i);
        const uint32_t columns = (w + cell - 1) / cell, rows = (h + cell - 1) / cell;
        const uint32_t row = layout.linear && pitch ? pitch : columns * bytes;
        layout.levels.push_back({total, w, h, columns, rows, row});
        total += static_cast<size_t>(row) * rows;
    }
    /* The final row of a pitched surface may end at its last texel. */
    const TextureLayout::Level &last = layout.levels.back();
    layout.span = last.offset + static_cast<size_t>(last.rows - 1) * last.pitch + last.columns * bytes;
    return layout;
}

void TextureCache::bind(guest_image *memory, uint32_t address, const uint32_t regs[8], uint32_t control3,
                        Texture &out, bool tracked, bool contents)
{
    out.kind = Texture::Kind::none;
    out.levels.clear();
    out.storage.reset();
    const uint32_t format_reg = regs[1], address_reg = regs[2], control0 = regs[3], remap = regs[4],
                   filter = regs[5], rect = regs[6];
    const TextureLayout layout = texture_layout(regs, control3);
    if (!layout.span || !address)
        return;
    const uint8_t format = layout.format;
    const bool linear = layout.linear;
    const uint32_t pitch = control3 & 0xfffff;
    const uint32_t cell = compressed(format) ? 4 : 1, bytes = block_size(format);

    out.unnormalized = format_reg >> 8 & 0x40;
    out.wrap_s = address_reg & 15;
    out.wrap_t = address_reg >> 8 & 15;
    out.min_filter = filter >> 16 & 7;
    out.mag_filter = filter >> 24 & 7;
    out.lod_bias = static_cast<float>(static_cast<int32_t>(filter << 19) >> 19) / 256.0f;
    out.min_lod = static_cast<float>(control0 >> 19 & 0xfff) / 256.0f;
    out.max_lod = static_cast<float>(control0 >> 7 & 0xfff) / 256.0f;
    for (int c = 0; c < 4; ++c)
        out.border[c] = static_cast<float>(regs[7] >> (c == 3 ? 24 : 16 - c * 8) & 0xff) / 255.0f;

    /* Remap selectors and sign flags are ordered A, R, G, B from the low bits. */
    const uint32_t gamma = address_reg >> 20 & 15, is_signed = filter >> 28 & 15;
    const bool biased = (address_reg >> 12 & 15) == 1;
    for (int c = 0; c < 4; ++c) {
        const int slot = c == 3 ? 0 : c + 1;
        const uint32_t from = remap >> (slot * 2) & 3, control = remap >> (8 + slot * 2) & 3;
        out.source[c] = static_cast<uint8_t>(from);
        using Decode = Texture::Decode;
        out.decode[c] = control == 0 ? Decode::zero : control == 1 ? Decode::one
                      : is_signed >> from & 1 ? Decode::snorm
                      : gamma >> c & 1 ? Decode::gamma
                      : biased ? Decode::biased : Decode::unorm;
        const float *const by_decode[] = {tables.zero, tables.one, tables.unorm, tables.snorm, tables.gamma, tables.biased};
        out.table[c] = by_decode[static_cast<size_t>(out.decode[c])];
    }

    const auto &sources = layout.levels;
    const size_t span = layout.span;
    const uint8_t *data = guest_span_shared(memory, address, span, false);
    if (!data)
        return;

    const uint64_t key = (static_cast<uint64_t>(address) << 32 | rect)
                       ^ (static_cast<uint64_t>(format_reg >> 8 & 0xffffff) << 40) ^ pitch * 0x9e3779b1ull;
    /* Rehashes at most once per frame and GPU write. Tracked callers do not report their draws,
     * so small textures, which VSH may rewrite within a frame, are always checked. */
    const auto refresh = [&](Entry &entry) {
        const uint64_t watch = guest_watch(memory, address, span);
        if (entry.known && entry.watch == watch)
            return true;
        /* Something was written, so look at everything, unless these pages can't be watched. */
        const bool certain = !(watch & 1);
        if (!certain && entry.known && entry.frame == frame_ && entry.epoch == epoch_ && !(tracked && span <= 65536))
            return true;
        /* A large picture that has not changed for half a second is checked one part per frame, and in full when
         * that part differs. Reading 8 MB each frame costs more than all drawing. */
        const size_t part = span / entry.parts.size();
        if (!certain && tracked && span >= 1 << 20 && entry.known) {
            const size_t i = frame_ % entry.parts.size();
            if (entry.frame == frame_ && entry.steady >= 30)
                return true;
            if (entry.steady >= 30 && hash_bytes(data + i * part, i + 1 < entry.parts.size() ? part : span - i * part) == entry.parts[i]) {
                entry.frame = frame_;
                return true;
            }
        }
        uint64_t hash = 0;
        if (tracked && span >= 1 << 20) {
            for (size_t i = 0; i < entry.parts.size(); ++i) {
                entry.parts[i] = hash_bytes(data + i * part, i + 1 < entry.parts.size() ? part : span - i * part);
                hash = (hash ^ entry.parts[i]) * 0x9e3779b97f4a7c15ull;
                hash ^= hash >> 29;
            }
        } else {
            hash = hash_bytes(data, span);
        }
        const bool same = entry.known && entry.hash == hash;
        if (!same)
            entry.steady = 0;
        else if (entry.frame != frame_)
            ++entry.steady;
        entry.known = true;
        entry.watch = watch;
        entry.hash = hash;
        entry.frame = frame_;
        entry.epoch = epoch_;
        return same;
    };
    out.key = key;

    const bool in_place = linear && (format == a8r8g8b8 || format == half4 || format == float4);
    if (in_place) {
        out.kind = format == a8r8g8b8 ? Texture::Kind::argb8
                 : format == half4 ? Texture::Kind::half4 : Texture::Kind::float4;
        for (const auto &s : sources)
            out.levels.push_back({data + s.offset, s.width, s.height, s.pitch});
        if (tracked && contents) {
            Entry &entry = entries_[key];
            refresh(entry);
            out.hash = entry.hash;
        }
        return;
    }

    const bool to_float = format == half4 || format == float4 || format == x32_float
                       || format == y16_x16_float || format == x16 || format == y16_x16;
    const uint32_t cell_out = to_float ? 16 : 4;
    if (!contents) {
        out.kind = to_float ? Texture::Kind::float4 : Texture::Kind::decoded;
        for (const auto &s : sources)
            out.levels.push_back({nullptr, s.width, s.height, s.width * cell_out});
        return;
    }
    Entry &entry = entries_[key];
    const bool fresh = refresh(entry) && entry.data;
    out.hash = entry.hash;
    size_t decoded = 0;
    for (const auto &s : sources)
        decoded += static_cast<size_t>(s.width) * s.height * cell_out;
    if (!fresh) {
        /* A new buffer, because a queued draw may still hold the old one. */
        entry.data = std::make_shared<std::vector<uint8_t>>(decoded);
        uint8_t *to = entry.data->data();
        for (const auto &s : sources) {
            const uint32_t log_w = std::bit_width(s.width - 1), log_h = std::bit_width(s.height - 1);
            for (uint32_t y = 0; y < s.rows; ++y)
                for (uint32_t x = 0; x < s.columns; ++x) {
                    const uint8_t *in = data + s.offset + (linear || cell == 4
                        ? static_cast<size_t>(y) * s.pitch + static_cast<size_t>(x) * bytes
                        : static_cast<size_t>(swizzled(x, y, log_w, log_h)) * bytes);
                    if (cell == 4) {
                        uint32_t block[16];
                        decode_block(format, in, block);
                        for (uint32_t j = 0; j < 4 && y * 4 + j < s.height; ++j)
                            for (uint32_t i = 0; i < 4 && x * 4 + i < s.width; ++i) {
                                const uint32_t v = __builtin_bswap32(block[j * 4 + i]);
                                std::memcpy(to + (static_cast<size_t>(y * 4 + j) * s.width + x * 4 + i) * 4, &v, 4);
                            }
                    } else if (to_float) {
                        float v[4];
                        if (format == half4)
                            for (int c = 0; c < 4; ++c) v[c] = half_to_float(be16(in + c * 2));
                        else if (format == float4)
                            for (int c = 0; c < 4; ++c) v[c] = std::bit_cast<float>(be32(in + c * 4));
                        else if (format == x32_float)
                            v[0] = v[1] = v[2] = v[3] = std::bit_cast<float>(be32(in));
                        else if (format == x16)
                            v[0] = v[2] = static_cast<float>(be16(in)) / 65535.0f, v[1] = v[3] = 1;
                        else if (format == y16_x16_float)
                            v[1] = v[3] = half_to_float(be16(in)), v[0] = v[2] = half_to_float(be16(in + 2));
                        else
                            v[1] = v[3] = static_cast<float>(be16(in)) / 65535.0f,
                            v[0] = v[2] = static_cast<float>(be16(in + 2)) / 65535.0f;
                        uint32_t raw[4];
                        for (int c = 0; c < 4; ++c) raw[c] = __builtin_bswap32(std::bit_cast<uint32_t>(v[c]));
                        std::memcpy(to + (static_cast<size_t>(y) * s.width + x) * 16, raw, 16);
                    } else {
                        const uint32_t v = format == a8r8g8b8
                            ? be32(in) : decode_packed(format, in);
                        const uint32_t stored = __builtin_bswap32(v);
                        std::memcpy(to + (static_cast<size_t>(y) * s.width + x) * 4, &stored, 4);
                    }
                }
            to += static_cast<size_t>(s.width) * s.height * cell_out;
        }
    }
    out.storage = entry.data;
    out.kind = to_float ? Texture::Kind::float4 : Texture::Kind::decoded;
    size_t offset = 0;
    for (const auto &s : sources) {
        out.levels.push_back({entry.data->data() + offset, s.width, s.height, s.width * cell_out});
        offset += static_cast<size_t>(s.width) * s.height * cell_out;
    }
}

}

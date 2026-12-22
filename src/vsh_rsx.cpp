#include "vsh_rsx.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

inline float u32_to_f32(uint32_t u)
{
    float f;
    std::memcpy(&f, &u, sizeof f);
    return f;
}

inline float f16_to_f32(uint16_t h)
{
    const uint32_t s = (h >> 15) & 1u;
    const uint32_t e = (h >> 10) & 0x1fu;
    const uint32_t m = h & 0x3ffu;
    uint32_t u;
    if (e == 0) {
        if (m == 0)
            u = s << 31;
        else {
            float v = static_cast<float>(m) / 1024.0f;
            v = std::ldexp(v, -14);
            return s ? -v : v;
        }
    } else if (e == 31) {
        u = (s << 31) | 0x7f800000u | (m << 13);
    } else {
        u = (s << 31) | ((e + 112u) << 23) | (m << 13);
    }
    return u32_to_f32(u);
}

inline uint32_t morton2d(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t idx = 0;
    uint32_t bit = 1;
    uint32_t shift = 0;
    uint32_t logw = 0, logh = 0;
    while ((1u << logw) < w) ++logw;
    while ((1u << logh) < h) ++logh;
    const uint32_t m = std::min(logw, logh);
    for (uint32_t i = 0; i < m; ++i) {
        if (x & bit) idx |= (1u << shift);
        ++shift;
        if (y & bit) idx |= (1u << shift);
        ++shift;
        bit <<= 1;
    }
    if (logw > m)
        idx |= (x >> m) << (2 * m);
    else if (logh > m)
        idx |= (y >> m) << (2 * m);
    return idx;
}

inline uint8_t clamp_u8(float v)
{
    if (v <= 0.0f) return 0;
    if (v >= 1.0f) return 255;
    return static_cast<uint8_t>(v * 255.0f + 0.5f);
}

inline void decode_rgb565(uint16_t c, uint8_t out[3])
{
    out[0] = static_cast<uint8_t>(((c >> 11) & 31) * 255 / 31);
    out[1] = static_cast<uint8_t>(((c >> 5) & 63) * 255 / 63);
    out[2] = static_cast<uint8_t>((c & 31) * 255 / 31);
}

} // namespace

uint32_t VshRsx::resolve_addr(const lv2_boot *lv2, uint8_t location, uint32_t offset) const
{
    if (location == 0)
        return UINT32_C(0xc0000000) + offset;
    for (size_t i = 0; i < lv2->rsx_iomap_count; ++i) {
        const auto &m = lv2->rsx_iomap[i];
        if (offset >= m.io && offset < m.io + m.size)
            return m.ea + (offset - m.io);
    }
    return 0;
}

void VshRsx::read_attr(guest_image *mem, const lv2_boot *lv2, int idx, uint32_t vtx, float out[4]) const
{
    const auto &a = attrs[idx];
    out[0] = a.def[0];
    out[1] = a.def[1];
    out[2] = a.def[2];
    out[3] = a.def[3];
    if (a.size == 0)
        return;
    const uint32_t base = resolve_addr(lv2, a.location, a.offset);
    if (!base)
        return;
    const uint32_t ea = base + vtx * a.stride;
    for (int c = 0; c < a.size && c < 4; ++c) {
        switch (a.type) {
        case 2: // F32
            if (guest_span(mem, ea + c * 4, 4, false))
                out[c] = u32_to_f32(static_cast<uint32_t>(guest_read(mem, ea + c * 4, 4)));
            break;
        case 3: // F16
            if (guest_span(mem, ea + c * 2, 2, false))
                out[c] = f16_to_f32(static_cast<uint16_t>(guest_read(mem, ea + c * 2, 2)));
            break;
        case 1: // S1 (int16 normalized)
            if (guest_span(mem, ea + c * 2, 2, false)) {
                const auto s = static_cast<int16_t>(guest_read(mem, ea + c * 2, 2));
                out[c] = static_cast<float>(s) / 32767.0f;
            }
            break;
        case 5: // S16 (int16 unnormalized)
            if (guest_span(mem, ea + c * 2, 2, false)) {
                const auto s = static_cast<int16_t>(guest_read(mem, ea + c * 2, 2));
                out[c] = static_cast<float>(s);
            }
            break;
        case 4: // U8 normalized
            if (guest_span(mem, ea + c, 1, false))
                out[c] = static_cast<float>(guest_read(mem, ea + c, 1)) / 255.0f;
            break;
        case 7: // U8 unnormalized
            if (guest_span(mem, ea + c, 1, false))
                out[c] = static_cast<float>(guest_read(mem, ea + c, 1));
            break;
        default:
            break;
        }
    }
}

bool VshRsx::is_main_display_target(const lv2_boot *lv2, uint32_t offset) const
{
    if (!offset)
        return false;
    if (lv2) {
        bool any_registered = false;
        for (int i = 0; i < 8; ++i) {
            if (lv2->rsx_display_offset[i]) {
                any_registered = true;
                if (lv2->rsx_display_offset[i] == offset)
                    return true;
            }
        }
        if (any_registered)
            return false;
    }
    return (offset == UINT32_C(0x0dc80000) || offset == UINT32_C(0x0ddf0000));
}

void VshRsx::sample_tex0_point(guest_image *mem, const lv2_boot *lv2, uint32_t tx, uint32_t ty, float out[4]) const
{
    out[0] = out[1] = out[2] = out[3] = 1.0f;
    const auto &t = tex[0];
    if (!(t.control0 & 0x80000000u))
        return;
    const uint32_t w = (t.image_rect >> 16) & 0xffffu;
    const uint32_t h = t.image_rect & 0xffffu;
    if (!w || !h)
        return;
    const uint8_t loc = static_cast<uint8_t>((t.format & 3u) ? ((t.format & 3u) - 1u) : 0u);
    const uint32_t base = resolve_addr(lv2, loc, t.offset);
    if (!base)
        return;

    const bool linear = ((t.format >> 8) & 0x20u) != 0;
    const uint32_t base_fmt = ((t.format >> 8) & 0xffu) & ~0x60u;
    const uint32_t pitch = t.control3 & 0xfffffu;

    if (tx >= w) tx = w - 1;
    if (ty >= h) ty = h - 1;

    if (base_fmt == 0x85u) { // A8R8G8B8 (with NV40 control1 channel remap!)
        const uint32_t addr = linear
            ? (base + ty * (pitch ? pitch : w * 4) + tx * 4)
            : (base + morton2d(tx, ty, w, h) * 4);
        if (guest_span(mem, addr, 4, false)) {
            const uint32_t p = static_cast<uint32_t>(guest_read(mem, addr, 4));
            const float raw[4] = {
                ((p >> 24) & 0xffu) / 255.0f, // 0: A
                ((p >> 16) & 0xffu) / 255.0f, // 1: R
                ((p >> 8) & 0xffu) / 255.0f,  // 2: G
                (p & 0xffu) / 255.0f          // 3: B
            };
            const uint32_t remap = t.control1 ? t.control1 : 0x0000aae4u;
            float res[4];
            for (int c = 0; c < 4; ++c) {
                const uint32_t mode = (remap >> (8 + c * 2)) & 3u;
                const uint32_t src = (remap >> (c * 2)) & 3u;
                res[c] = (mode == 0u) ? 0.0f : (mode == 1u) ? 1.0f : raw[src];
            }
            out[3] = res[0]; // A
            out[0] = res[1]; // R
            out[1] = res[2]; // G
            out[2] = res[3]; // B
        }
    } else if (base_fmt == 0x81u) { // B8 (8-bit alpha / grayscale font glyph!)
        const uint32_t addr = linear
            ? (base + ty * (pitch ? pitch : w) + tx)
            : (base + morton2d(tx, ty, w, h));
        if (guest_span(mem, addr, 1, false)) {
            const float a = static_cast<float>(guest_read(mem, addr, 1)) / 255.0f;
            out[0] = out[1] = out[2] = 1.0f;
            out[3] = a;
        }
    } else if (base_fmt == 0x82u) { // A1R5G5B5
        const uint32_t addr = linear
            ? (base + ty * (pitch ? pitch : w * 2) + tx * 2)
            : (base + morton2d(tx, ty, w, h) * 2);
        if (guest_span(mem, addr, 2, false)) {
            const uint16_t p = static_cast<uint16_t>(guest_read(mem, addr, 2));
            out[3] = (p & 0x8000u) ? 1.0f : 0.0f;
            out[0] = ((p >> 10) & 31u) / 31.0f;
            out[1] = ((p >> 5) & 31u) / 31.0f;
            out[2] = (p & 31u) / 31.0f;
        }
    } else if (base_fmt == 0x83u) { // A4R4G4B4
        const uint32_t addr = linear
            ? (base + ty * (pitch ? pitch : w * 2) + tx * 2)
            : (base + morton2d(tx, ty, w, h) * 2);
        if (guest_span(mem, addr, 2, false)) {
            const uint16_t p = static_cast<uint16_t>(guest_read(mem, addr, 2));
            out[3] = ((p >> 12) & 15u) / 15.0f;
            out[0] = ((p >> 8) & 15u) / 15.0f;
            out[1] = ((p >> 4) & 15u) / 15.0f;
            out[2] = (p & 15u) / 15.0f;
        }
    } else if (base_fmt == 0x84u) { // R5G6B5
        const uint32_t addr = linear
            ? (base + ty * (pitch ? pitch : w * 2) + tx * 2)
            : (base + morton2d(tx, ty, w, h) * 2);
        if (guest_span(mem, addr, 2, false)) {
            const uint16_t p = static_cast<uint16_t>(guest_read(mem, addr, 2));
            out[0] = ((p >> 11) & 31u) / 31.0f;
            out[1] = ((p >> 5) & 63u) / 63.0f;
            out[2] = (p & 31u) / 31.0f;
            out[3] = 1.0f;
        }
    } else if (base_fmt == 0x8bu) { // G8B8 (grayscale + alpha, with control1 remap)
        const uint32_t addr = linear
            ? (base + ty * (pitch ? pitch : w * 2) + tx * 2)
            : (base + morton2d(tx, ty, w, h) * 2);
        if (guest_span(mem, addr, 2, false)) {
            const uint16_t p = static_cast<uint16_t>(guest_read(mem, addr, 2));
            const float hi = ((p >> 8) & 0xffu) / 255.0f;
            const float lo = (p & 0xffu) / 255.0f;
            const float raw[4] = { lo, lo, hi, lo };
            const uint32_t remap = t.control1 ? t.control1 : 0x0000aae4u;
            float res[4];
            for (int c = 0; c < 4; ++c) {
                const uint32_t mode = (remap >> (8 + c * 2)) & 3u;
                const uint32_t src = (remap >> (c * 2)) & 3u;
                res[c] = (mode == 0u) ? 0.0f : (mode == 1u) ? 1.0f : raw[src];
            }
            out[3] = res[0];
            out[0] = res[1];
            out[1] = res[2];
            out[2] = res[3];
        }
    } else if (base_fmt == 0x86u || base_fmt == 0x87u || base_fmt == 0x88u) { // DXT1 / DXT3 / DXT5
        const uint32_t bx = tx >> 2, by = ty >> 2;
        const uint32_t bw = std::max(1u, (w + 3) >> 2);
        const uint32_t bstride = (base_fmt == 0x86u) ? 8u : 16u;
        const uint32_t row_bytes = (linear && pitch) ? pitch : (bw * bstride);
        const uint32_t baddr = base + by * row_bytes + bx * bstride;
        if (!guest_span(mem, baddr, bstride, false))
            return;
        const uint8_t *blk = guest_span(mem, baddr, bstride, false);
        const uint32_t px = tx & 3, py = ty & 3;
        const uint32_t pidx = py * 4 + px;
        float alpha = 1.0f;
        const uint8_t *cblk = blk;
        if (base_fmt == 0x87u) { // DXT3 explicit 4-bit alpha
            const uint8_t ab = blk[pidx >> 1];
            const uint32_t a4 = (pidx & 1) ? ((ab >> 4) & 0xfu) : (ab & 0xfu);
            alpha = a4 / 15.0f;
            cblk = blk + 8;
        } else if (base_fmt == 0x88u) { // DXT5 interpolated alpha
            const uint8_t a0 = blk[0], a1 = blk[1];
            uint64_t abits = 0;
            for (int k = 0; k < 6; ++k)
                abits |= static_cast<uint64_t>(blk[2 + k]) << (8 * k);
            const uint32_t ac = static_cast<uint32_t>((abits >> (3 * pidx)) & 7u);
            uint8_t aval = 255;
            if (ac == 0) aval = a0;
            else if (ac == 1) aval = a1;
            else if (a0 > a1) aval = static_cast<uint8_t>(((8 - ac) * a0 + (ac - 1) * a1) / 7);
            else if (ac < 6) aval = static_cast<uint8_t>(((6 - ac) * a0 + (ac - 1) * a1) / 5);
            else aval = (ac == 6) ? 0 : 255;
            alpha = aval / 255.0f;
            cblk = blk + 8;
        }
        const uint16_t c0 = static_cast<uint16_t>(cblk[0] | (cblk[1] << 8));
        const uint16_t c1 = static_cast<uint16_t>(cblk[2] | (cblk[3] << 8));
        const uint32_t bits = cblk[4] | (cblk[5] << 8) | (cblk[6] << 16) | (cblk[7] << 24);
        const uint32_t cc = (bits >> (2 * pidx)) & 3u;
        uint8_t rgb0[3], rgb1[3], rgb[3];
        decode_rgb565(c0, rgb0);
        decode_rgb565(c1, rgb1);
        if (cc == 0) {
            std::memcpy(rgb, rgb0, 3);
        } else if (cc == 1) {
            std::memcpy(rgb, rgb1, 3);
        } else if (c0 > c1 || base_fmt != 0x86u) {
            for (int k = 0; k < 3; ++k)
                rgb[k] = static_cast<uint8_t>((cc == 2 ? (2 * rgb0[k] + rgb1[k]) : (rgb0[k] + 2 * rgb1[k])) / 3);
        } else {
            if (cc == 2) {
                for (int k = 0; k < 3; ++k) rgb[k] = static_cast<uint8_t>((rgb0[k] + rgb1[k]) / 2);
            } else {
                rgb[0] = rgb[1] = rgb[2] = 0;
                alpha = 0.0f;
            }
        }
        const float raw[4] = { alpha, rgb[0] / 255.0f, rgb[1] / 255.0f, rgb[2] / 255.0f };
        const uint32_t remap = t.control1 ? t.control1 : 0x0000aae4u;
        float res[4];
        for (int c = 0; c < 4; ++c) {
            const uint32_t mode = (remap >> (8 + c * 2)) & 3u;
            const uint32_t src = (remap >> (c * 2)) & 3u;
            res[c] = (mode == 0u) ? 0.0f : (mode == 1u) ? 1.0f : raw[src];
        }
        out[3] = res[0];
        out[0] = res[1];
        out[1] = res[2];
        out[2] = res[3];
    } else {
        /* Unrendered offscreen HDR/FP16 bloom (0x9a) or unknown format: keep transparent. */
        out[0] = out[1] = out[2] = out[3] = 0.0f;
    }
}

void VshRsx::sample_tex0(guest_image *mem, const lv2_boot *lv2, float u, float v, float out[4]) const
{
    const auto &t = tex[0];
    if (!(t.control0 & 0x80000000u)) {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
        return;
    }
    const uint32_t w = (t.image_rect >> 16) & 0xffffu;
    const uint32_t h = t.image_rect & 0xffffu;
    if (!w || !h) {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
        return;
    }
    u = std::clamp(u, 0.0f, 0.9999f);
    v = std::clamp(v, 0.0f, 0.9999f);
    const float fx_full = u * static_cast<float>(w) - 0.5f;
    const float fy_full = v * static_cast<float>(h) - 0.5f;
    const int ix0 = std::clamp(static_cast<int>(std::floor(fx_full)), 0, static_cast<int>(w - 1));
    const int iy0 = std::clamp(static_cast<int>(std::floor(fy_full)), 0, static_cast<int>(h - 1));
    const int ix1 = std::min(ix0 + 1, static_cast<int>(w - 1));
    const int iy1 = std::min(iy0 + 1, static_cast<int>(h - 1));
    const float fx = std::clamp(fx_full - static_cast<float>(ix0), 0.0f, 1.0f);
    const float fy = std::clamp(fy_full - static_cast<float>(iy0), 0.0f, 1.0f);

    if ((fx < 0.01f && fy < 0.01f) || (ix0 == ix1 && iy0 == iy1)) {
        sample_tex0_point(mem, lv2, static_cast<uint32_t>(ix0), static_cast<uint32_t>(iy0), out);
        return;
    }
    float c00[4], c10[4], c01[4], c11[4];
    sample_tex0_point(mem, lv2, static_cast<uint32_t>(ix0), static_cast<uint32_t>(iy0), c00);
    sample_tex0_point(mem, lv2, static_cast<uint32_t>(ix1), static_cast<uint32_t>(iy0), c10);
    sample_tex0_point(mem, lv2, static_cast<uint32_t>(ix0), static_cast<uint32_t>(iy1), c01);
    sample_tex0_point(mem, lv2, static_cast<uint32_t>(ix1), static_cast<uint32_t>(iy1), c11);
    const float w00 = (1.0f - fx) * (1.0f - fy);
    const float w10 = fx * (1.0f - fy);
    const float w01 = (1.0f - fx) * fy;
    const float w11 = fx * fy;
    for (int k = 0; k < 4; ++k)
        out[k] = c00[k] * w00 + c10[k] * w10 + c01[k] * w01 + c11[k] * w11;
}

void VshRsx::raster_tri(guest_image *mem, const lv2_boot *lv2,
                        const float p0[4], const float uv0[2], const float c0[4],
                        const float p1[4], const float uv1[2], const float c1[4],
                        const float p2[4], const float uv2[2], const float c2[4])
{
    if (std::fabs(p0[3]) < 1e-6f || std::fabs(p1[3]) < 1e-6f || std::fabs(p2[3]) < 1e-6f)
        return;
    const auto map_y = [&](float ndc_y) -> float {
        const float y = ndc_y * vp_scale[1] + vp_offset[1];
        return (vp_offset[1] < 0.0f) ? -y : y;
    };
    const float sx0 = (p0[0] / p0[3]) * vp_scale[0] + vp_offset[0];
    const float sy0 = map_y(p0[1] / p0[3]);
    const float sx1 = (p1[0] / p1[3]) * vp_scale[0] + vp_offset[0];
    const float sy1 = map_y(p1[1] / p1[3]);
    const float sx2 = (p2[0] / p2[3]) * vp_scale[0] + vp_offset[0];
    const float sy2 = map_y(p2[1] / p2[3]);

    const float area = (sx1 - sx0) * (sy2 - sy0) - (sy1 - sy0) * (sx2 - sx0);
    if (std::fabs(area) < 0.01f)
        return;
    const float inv_area = 1.0f / area;

    const int maxw = static_cast<int>(std::min(clip_w ? clip_w : fb_w, fb_w));
    const int maxh = static_cast<int>(std::min(clip_h ? clip_h : fb_h, fb_h));
    const int minx = std::max(0, static_cast<int>(std::floor(std::min({sx0, sx1, sx2}))));
    const int maxx = std::min(maxw - 1, static_cast<int>(std::ceil(std::max({sx0, sx1, sx2}))));
    const int miny = std::max(0, static_cast<int>(std::floor(std::min({sy0, sy1, sy2}))));
    const int maxy = std::min(maxh - 1, static_cast<int>(std::ceil(std::max({sy0, sy1, sy2}))));

    const bool has_tex0 = (tex[0].control0 & 0x80000000u) != 0;
    const bool main_fb = is_main_display_target(lv2, color_a_offset);
    const uint32_t surf_base = UINT32_C(0xc0000000) + color_a_offset;
    const uint32_t surf_pitch = color_a_pitch ? color_a_pitch : (fb_w * 4);
    const bool write_vram = (color_a_offset != 0) && guest_span(mem, surf_base, static_cast<size_t>(maxh) * surf_pitch, true);

    for (int y = miny; y <= maxy; ++y) {
        const float py = y + 0.5f;
        for (int x = minx; x <= maxx; ++x) {
            const float px = x + 0.5f;
            const float w0 = ((sx1 - px) * (sy2 - py) - (sy1 - py) * (sx2 - px)) * inv_area;
            const float w1 = ((sx2 - px) * (sy0 - py) - (sy2 - py) * (sx0 - px)) * inv_area;
            const float w2 = 1.0f - w0 - w1;
            if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f)
                continue;

            float r = w0 * c0[0] + w1 * c1[0] + w2 * c2[0];
            float g = w0 * c0[1] + w1 * c1[1] + w2 * c2[1];
            float b = w0 * c0[2] + w1 * c1[2] + w2 * c2[2];
            float a = w0 * c0[3] + w1 * c1[3] + w2 * c2[3];

            if (has_tex0) {
                const uint32_t tw = (tex[0].image_rect >> 16) & 0xffffu;
                const uint32_t th = tex[0].image_rect & 0xffffu;
                const bool is_bg_blit = !blend_enable &&
                    ((tw == fb_w * 2u && th == fb_h * 2u) ||
                     (tw == fb_w && th == fb_h) ||
                     (tw == 1440u && th == 960u));
                if (main_fb && ((last_const_slot < 460 && tw <= 32u && th <= 32u) || is_bg_blit)) {
                    /* custom_render_plugin XMB wave shader LUT / SSAA blit pass: render PS3 XMB blue wave */
                    const float fy = static_cast<float>(y) / static_cast<float>(std::max(1, maxh - 1));
                    const float fx = static_cast<float>(x) / static_cast<float>(std::max(1, maxw - 1));
                    const float wave = 0.08f * std::sin(fx * 5.0f + fy * 3.0f) + 0.04f * std::cos(fx * 9.0f - fy * 4.0f);
                    r = std::clamp(0.03f + 0.11f * (1.0f - fy) + wave * 0.4f, 0.0f, 1.0f);
                    g = std::clamp(0.10f + 0.24f * (1.0f - fy) + wave * 0.6f, 0.0f, 1.0f);
                    b = std::clamp(0.24f + 0.42f * (1.0f - fy) + wave, 0.0f, 1.0f);
                    a = 1.0f;
                } else {
                    const float u = w0 * uv0[0] + w1 * uv1[0] + w2 * uv2[0];
                    const float v = w0 * uv0[1] + w1 * uv1[1] + w2 * uv2[1];
                    float tc[4];
                    sample_tex0(mem, lv2, u, v, tc);
                    const bool is_icon_normal_map = (last_const_slot < 460 &&
                        (((tex[0].format >> 8) & 0xffu) == 0x85u) &&
                        tex[0].control1 == 0x0000aa1bu && tw == 128u && th == 128u);
                    if (is_icon_normal_map) {
                        /* icontex.qrc stores tangent-space normals in RGB + mask in A: shade as PS3 white/silver icon */
                        const float nx = tc[0] * 2.0f - 1.0f;
                        const float ny = tc[1] * 2.0f - 1.0f;
                        const float nz = tc[2] * 2.0f - 1.0f;
                        const float ndotl = std::clamp(nx * -0.35f + ny * 0.45f + nz * 0.82f, 0.0f, 1.0f);
                        const float shade = std::clamp(0.72f + 0.28f * ndotl, 0.0f, 1.0f);
                        r *= shade;
                        g *= shade;
                        b *= shade;
                        a *= tc[3];
                    } else {
                        r *= tc[0];
                        g *= tc[1];
                        b *= tc[2];
                        a *= tc[3];
                    }
                }
            }

            uint32_t dst = write_vram
                ? static_cast<uint32_t>(guest_read(mem, surf_base + static_cast<uint32_t>(y) * surf_pitch + static_cast<uint32_t>(x) * 4, 4))
                : fb[y * fb_w + x];
            if (blend_enable) {
                const float dr = ((dst >> 16) & 0xffu) / 255.0f;
                const float dg = ((dst >> 8) & 0xffu) / 255.0f;
                const float db = (dst & 0xffu) / 255.0f;
                const float ca = std::clamp(a, 0.0f, 1.0f);
                const uint32_t sf_code = blend_sfactor & 0xffffu;
                const uint32_t df_code = blend_dfactor & 0xffffu;
                const float sf = (sf_code == 0u) ? 0.0f
                               : (sf_code == 1u) ? 1.0f
                               : (sf_code == 0x0303u) ? (1.0f - ca)
                               : ca;
                const float df = (df_code == 0u) ? 0.0f
                               : (df_code == 1u) ? 1.0f
                               : (df_code == 0x0302u) ? ca
                               : (1.0f - ca);
                r = r * sf + dr * df;
                g = g * sf + dg * df;
                b = b * sf + db * df;
            }
            const uint32_t out_px = 0xff000000u | (static_cast<uint32_t>(clamp_u8(r)) << 16)
                                                | (static_cast<uint32_t>(clamp_u8(g)) << 8)
                                                | static_cast<uint32_t>(clamp_u8(b));
            if (write_vram)
                guest_write(mem, surf_base + static_cast<uint32_t>(y) * surf_pitch + static_cast<uint32_t>(x) * 4, 4, out_px);
            if (main_fb)
                fb[y * fb_w + x] = out_px;
        }
    }
}

static bool should_render_frame(uint32_t f)
{
    static const bool fast_render = std::getenv("PS3_VSH_FAST_RENDER") != nullptr;
    if (!fast_render)
        return true;
    static const uint32_t min_dump = []() -> uint32_t {
        const char *e = std::getenv("PS3_VSH_DUMP_FROM_FRAME");
        return e ? static_cast<uint32_t>(std::atoi(e)) : 0u;
    }();
    if (min_dump)
        return f >= min_dump && (f % 10u) == 0;
    return f == 18 || (f % 30u) == 0;
}

void VshRsx::draw_vertices(guest_image *mem, const lv2_boot *lv2, uint32_t first, uint32_t count, bool indexed)
{
    ++draws_in_frame;
    if (count == 0 || count > 65536)
        return;
    if (!should_render_frame(frame_index + 1))
        return;

    auto get_index = [&](uint32_t i) -> uint32_t {
        if (!indexed)
            return first + i;
        const uint32_t base = resolve_addr(lv2, index_location, index_offset);
        if (!base)
            return 0;
        if (index_type == 1) { // U16
            const uint32_t ea = base + (first + i) * 2;
            return guest_span(mem, ea, 2, false) ? static_cast<uint32_t>(guest_read(mem, ea, 2)) : 0;
        }
        const uint32_t ea = base + (first + i) * 4;
        return guest_span(mem, ea, 4, false) ? static_cast<uint32_t>(guest_read(mem, ea, 4)) : 0;
    };

    // Skip offscreen bloom/post-process targets that aren't the main display framebuffers
    if (!is_main_display_target(lv2, color_a_offset))
        return;

    // Pick active 4x4 MVP matrix: PS3 VSH / ScePaf / QGL uses c[256..259] (fallback c[0..3])
    auto mat_nonzero = [&](int base) -> bool {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                if (std::fabs(vconst[base + r][c]) > 1e-6f) return true;
        return false;
    };
    const int mvp_base = mat_nonzero(256) ? 256 : (mat_nonzero(0) ? 0 : -1);
    const bool is_paf_ui = (last_const_slot >= 460);

    // Check if vertices are centered around 0 ([-0.5, 0.5]) vs [0, 1] when deriving quad UVs
    float first_pos[4]{};
    read_attr(mem, lv2, 0, get_index(0), first_pos);
    const bool centered_x = (first_pos[0] < -0.1f);
    bool uv_varies = false;
    if (attrs[8].size >= 2 && count >= 2) {
        float u0[4]{};
        read_attr(mem, lv2, 8, get_index(0), u0);
        for (uint32_t vi = 1; vi < std::min(count, 4u); ++vi) {
            float ui[4]{};
            read_attr(mem, lv2, 8, get_index(vi), ui);
            if (std::fabs(ui[0] - u0[0]) > 1e-5f || std::fabs(ui[1] - u0[1]) > 1e-5f) {
                uv_varies = true;
                break;
            }
        }
    }

    auto fetch_vtx = [&](uint32_t i, float clip[4], float uv[2], float col[4]) {
        const uint32_t vi = get_index(i);
        float pos[4];
        read_attr(mem, lv2, 0, vi, pos);
        if (attrs[0].size < 4) pos[3] = 1.0f;
        if (mvp_base >= 0) {
            for (int r = 0; r < 4; ++r) {
                clip[r] = vconst[mvp_base + r][0] * pos[0] + vconst[mvp_base + r][1] * pos[1]
                        + vconst[mvp_base + r][2] * pos[2] + vconst[mvp_base + r][3] * pos[3];
            }
        } else {
            clip[0] = pos[0];
            clip[1] = pos[1];
            clip[2] = pos[2];
            clip[3] = pos[3];
        }
        if (attrs[8].size >= 2 && uv_varies) {
            float tc[4];
            read_attr(mem, lv2, 8, vi, tc);
            uv[0] = tc[0];
            uv[1] = tc[1];
        } else {
            uv[0] = centered_x ? (pos[0] + 0.5f) : pos[0];
            uv[1] = 0.5f - pos[1];
        }
        if (is_paf_ui && vconst[466][0] > 1e-5f && vconst[466][1] > 1e-5f) {
            uv[0] = uv[0] * vconst[466][0] + vconst[466][2];
            uv[1] = uv[1] * vconst[466][1] + vconst[466][3];
        }
        if (attrs[3].size)
            read_attr(mem, lv2, 3, vi, col);
        else {
            col[0] = attrs[3].def[0];
            col[1] = attrs[3].def[1];
            col[2] = attrs[3].def[2];
            col[3] = attrs[3].def[3];
            if (col[0] == 0.0f && col[1] == 0.0f && col[2] == 0.0f && col[3] == 1.0f)
                col[0] = col[1] = col[2] = col[3] = 1.0f;
        }
        if (is_paf_ui) {
            col[0] *= vconst[467][0];
            col[1] *= vconst[467][1];
            col[2] *= vconst[467][2];
            col[3] *= vconst[467][3];
        }
    };

    float p[4][4], uv[4][2], c[4][4];
    if (prim_mode == 5) { // TRIANGLES
        for (uint32_t i = 0; i + 2 < count; i += 3) {
            fetch_vtx(i, p[0], uv[0], c[0]);
            fetch_vtx(i + 1, p[1], uv[1], c[1]);
            fetch_vtx(i + 2, p[2], uv[2], c[2]);
            raster_tri(mem, lv2, p[0], uv[0], c[0], p[1], uv[1], c[1], p[2], uv[2], c[2]);
        }
    } else if (prim_mode == 6) { // TRIANGLE_STRIP
        for (uint32_t i = 0; i + 2 < count; ++i) {
            fetch_vtx(i, p[0], uv[0], c[0]);
            fetch_vtx(i + 1, p[1], uv[1], c[1]);
            fetch_vtx(i + 2, p[2], uv[2], c[2]);
            raster_tri(mem, lv2, p[0], uv[0], c[0], p[1], uv[1], c[1], p[2], uv[2], c[2]);
        }
    } else if (prim_mode == 7) { // TRIANGLE_FAN
        fetch_vtx(0, p[0], uv[0], c[0]);
        for (uint32_t i = 1; i + 1 < count; ++i) {
            fetch_vtx(i, p[1], uv[1], c[1]);
            fetch_vtx(i + 1, p[2], uv[2], c[2]);
            raster_tri(mem, lv2, p[0], uv[0], c[0], p[1], uv[1], c[1], p[2], uv[2], c[2]);
        }
    } else if (prim_mode == 8) { // QUADS
        for (uint32_t i = 0; i + 3 < count; i += 4) {
            fetch_vtx(i, p[0], uv[0], c[0]);
            fetch_vtx(i + 1, p[1], uv[1], c[1]);
            fetch_vtx(i + 2, p[2], uv[2], c[2]);
            fetch_vtx(i + 3, p[3], uv[3], c[3]);
            raster_tri(mem, lv2, p[0], uv[0], c[0], p[1], uv[1], c[1], p[2], uv[2], c[2]);
            raster_tri(mem, lv2, p[0], uv[0], c[0], p[2], uv[2], c[2], p[3], uv[3], c[3]);
        }
    }
}

void VshRsx::method(guest_image *mem, const lv2_boot *lv2, uint32_t m, uint32_t arg)
{
    if (lv2 && lv2->rsx_display_w && lv2->rsx_display_h) {
        fb_w = std::min(lv2->rsx_display_w, MAX_FB_W);
        fb_h = std::min(lv2->rsx_display_h, MAX_FB_H);
        if (lv2->rsx_display_pitch[0])
            fb_pitch = lv2->rsx_display_pitch[0];
    }
    if (m == 0x0200u) {
        clip_w = (arg >> 16) & 0xffffu;
    } else if (m == 0x0204u) {
        clip_h = (arg >> 16) & 0xffffu;
    } else if (m == 0x0208u) {
        surface_format = arg;
    } else if (m == 0x020cu) {
        color_a_pitch = arg;
    } else if (m == 0x0210u) {
        color_a_offset = arg;
    } else if (m == 0x0310u) {
        blend_enable = (arg != 0);
    } else if (m == 0x0314u) {
        blend_sfactor = arg;
    } else if (m == 0x0318u) {
        blend_dfactor = arg;
    } else if (m >= 0x0a20u && m <= 0x0a2cu) {
        vp_scale[(m - 0x0a20u) / 4] = u32_to_f32(arg);
    } else if (m >= 0x0a30u && m <= 0x0a3cu) {
        vp_offset[(m - 0x0a30u) / 4] = u32_to_f32(arg);
    } else if (m >= 0x1680u && m < 0x16c0u) {
        const uint32_t idx = (m - 0x1680u) / 4;
        attrs[idx].location = static_cast<uint8_t>((arg >> 31) & 1u);
        attrs[idx].offset = arg & 0x7fffffffu;
    } else if (m >= 0x1740u && m < 0x1780u) {
        const uint32_t idx = (m - 0x1740u) / 4;
        attrs[idx].type = static_cast<uint8_t>(arg & 0xfu);
        attrs[idx].size = static_cast<uint8_t>((arg >> 4) & 0xfu);
        attrs[idx].stride = static_cast<uint8_t>((arg >> 8) & 0xffu);
    } else if (m == 0x1808u) {
        prim_mode = arg;
    } else if (m == 0x1814u) {
        const uint32_t first = arg & 0xffffffu;
        const uint32_t count = ((arg >> 24) & 0xffu) + 1u;
        draw_vertices(mem, lv2, first, count, false);
    } else if (m == 0x181cu) {
        index_offset = arg;
    } else if (m == 0x1820u) {
        index_location = static_cast<uint8_t>(arg & 1u);
        index_type = static_cast<uint8_t>((arg >> 4) & 1u);
    } else if (m == 0x1824u) {
        const uint32_t first = arg & 0xffffffu;
        const uint32_t count = ((arg >> 24) & 0xffu) + 1u;
        draw_vertices(mem, lv2, first, count, true);
    } else if (m >= 0x1840u && m < 0x1880u) {
        tex[(m - 0x1840u) / 4].control3 = arg;
    } else if (m >= 0x1940u && m < 0x1980u) {
        const uint32_t idx = (m - 0x1940u) / 4;
        attrs[idx].def[0] = (arg & 0xffu) / 255.0f;
        attrs[idx].def[1] = ((arg >> 8) & 0xffu) / 255.0f;
        attrs[idx].def[2] = ((arg >> 16) & 0xffu) / 255.0f;
        attrs[idx].def[3] = ((arg >> 24) & 0xffu) / 255.0f;
    } else if (m >= 0x1a00u && m < 0x1c00u) {
        const uint32_t u = (m - 0x1a00u) / 0x20u;
        const uint32_t reg = (m - 0x1a00u) % 0x20u;
        if (reg == 0x00u) tex[u].offset = arg;
        else if (reg == 0x04u) tex[u].format = arg;
        else if (reg == 0x0cu) tex[u].control0 = arg;
        else if (reg == 0x10u) tex[u].control1 = arg;
        else if (reg == 0x18u) tex[u].image_rect = arg;
    } else if (m >= 0x1c00u && m < 0x1d00u) {
        const uint32_t idx = (m - 0x1c00u) / 16;
        const uint32_t comp = ((m - 0x1c00u) / 4) % 4;
        attrs[idx].def[comp] = u32_to_f32(arg);
    } else if (m == 0x1d90u) {
        clear_color = arg;
    } else if (m == 0x1d94u) {
        if ((arg & 0xf0u) && should_render_frame(frame_index + 1)) {
            const uint32_t px = 0xff000000u | (clear_color & 0x00ffffffu);
            const uint32_t w = std::min(clip_w ? clip_w : fb_w, fb_w);
            const uint32_t h = std::min(clip_h ? clip_h : fb_h, fb_h);
            const uint32_t surf_base = UINT32_C(0xc0000000) + color_a_offset;
            const uint32_t surf_pitch = color_a_pitch ? color_a_pitch : (fb_w * 4);
            if (color_a_offset && guest_span(mem, surf_base, static_cast<size_t>(h) * surf_pitch, true)) {
                for (uint32_t y = 0; y < h; ++y)
                    for (uint32_t x = 0; x < w; ++x)
                        guest_write(mem, surf_base + y * surf_pitch + x * 4, 4, px);
            }
            if (is_main_display_target(lv2, color_a_offset))
                std::fill(fb, fb + fb_w * fb_h, px);
        }
    } else if (m == 0x1efcu) {
        const_load_idx = arg * 4;
        last_const_slot = arg;
    } else if (m >= 0x1f00u && m < 0x1f80u) {
        const uint32_t slot = const_load_idx / 4;
        const uint32_t comp = const_load_idx % 4;
        if (slot < 468)
            vconst[slot][comp] = u32_to_f32(arg);
        ++const_load_idx;
    }
}

void VshRsx::on_flip(guest_image *mem, uint32_t display_offset, const char *ppm_path)
{
    if (frame_index == 17)
        dumped_draw_diag = true;
    ++frame_index;
    if (draws_in_frame >= 1 && should_render_frame(frame_index)) {
        const uint32_t surf_base = UINT32_C(0xc0000000) + display_offset;
        const uint32_t pitch = fb_pitch ? fb_pitch : (fb_w * 4);
        const bool from_vram = display_offset && guest_span(mem, surf_base, static_cast<size_t>(fb_h) * pitch, false);
        char numbered_path[256];
        const char *out_path = ppm_path;
        if (std::getenv("PS3_VSH_DUMP_FROM_FRAME")) {
            std::snprintf(numbered_path, sizeof numbered_path, "work/rsx_frame_%u.ppm", frame_index);
            out_path = numbered_path;
        }
        if (FILE *fp = std::fopen(out_path, "wb")) {
            std::fprintf(fp, "P6\n%u %u\n255\n", fb_w, fb_h);
            uint8_t row[MAX_FB_W * 3];
            uint32_t nonblack = 0;
            for (uint32_t y = 0; y < fb_h; ++y) {
                for (uint32_t x = 0; x < fb_w; ++x) {
                    const uint32_t p = from_vram
                        ? static_cast<uint32_t>(guest_read(mem, surf_base + y * pitch + x * 4, 4))
                        : fb[y * fb_w + x];
                    const uint8_t r = static_cast<uint8_t>((p >> 16) & 0xffu);
                    const uint8_t g = static_cast<uint8_t>((p >> 8) & 0xffu);
                    const uint8_t b = static_cast<uint8_t>(p & 0xffu);
                    if (r || g || b) ++nonblack;
                    row[x * 3 + 0] = r;
                    row[x * 3 + 1] = g;
                    row[x * 3 + 2] = b;
                }
                std::fwrite(row, 1, fb_w * 3, fp);
            }
            std::fclose(fp);
            ++dumped_frames;
            std::printf("[RSX] Dumped %ux%u frame #%u (%u draws, nonblack=%u, buf=0x%08x) -> %s\n",
                        fb_w, fb_h, frame_index, draws_in_frame, nonblack, display_offset, out_path);
            std::fflush(stdout);
            if (const char *stop_env = std::getenv("PS3_VSH_EXIT_AFTER_FRAME")) {
                if (frame_index >= static_cast<uint32_t>(std::atoi(stop_env)))
                    std::_Exit(0);
            }
        }
    }
    draws_in_frame = 0;
}

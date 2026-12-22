/* Draws through the software RSX with hand-assembled programs and checks the pixels.
 *
 *   c++ -std=c++20 -O2 -Wno-psabi -pthread -Isrc tests/rsx_test.cpp src/vsh_rsx.cpp src/rsx_shader.cpp \
 *       src/rsx_texture.cpp -x c src/guest_image.c -o work/rsx-test && work/rsx-test
 */
#include "rsx_texture.h"
#include "vsh_rsx.h"

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace {
guest_image memory{};
lv2_boot kernel{};
std::unique_ptr<VshRsx> gpu;
int failures;

constexpr uint32_t vram = 0xc0000000, target = 0x100000, code = 0x10000, image = 0x20000;

void send(uint32_t m, uint32_t v) { gpu->method(&memory, &kernel, m, v); }
void sendf(uint32_t m, float v) { send(m, std::bit_cast<uint32_t>(v)); }
uint32_t pixel(int x, int y, int pitch = 256)
{
    return static_cast<uint32_t>(guest_read(&memory, vram + target + static_cast<uint32_t>(y * pitch + x * 4), 4));
}
void expect(const char *what, uint32_t got, uint32_t want)
{
    if (got != want) {
        std::printf("FAIL %s: got %08x, want %08x\n", what, got, want);
        ++failures;
    }
}

uint32_t vp_source(uint32_t kind, uint32_t reg = 0) { return kind | reg << 2 | 0x1b << 8; }

/* MOV o[out], v[in] */
void vp_move(uint32_t slot, uint32_t out, uint32_t in, bool end)
{
    const uint32_t s0 = vp_source(2), other = vp_source(2);
    send(0x1e9c, slot);
    send(0xb80, 1u << 30 | 7u << 10 | 0x3fu << 15 | 0x1b << 2);
    send(0xb84, 1u << 22 | in << 8 | s0 >> 9);
    send(0xb88, (s0 & 0x1ff) << 23 | other << 6 | other >> 11);
    send(0xb8c, (other & 0x7ff) << 21 | 0xfu << 13 | 0x3fu << 7 | out << 2 | end);
}

void fp_word(uint32_t at, uint32_t v)
{
    guest_write(&memory, vram + code + at * 4, 4, v << 16 | v >> 16);
}

/* op H0, f[input]; source 1 repeats it */
void fp_single(uint32_t op, uint32_t input)
{
    const uint32_t src = 1 | 0xe4 << 9;
    fp_word(0, 1 | 1 << 7 | 0xf << 9 | input << 13 | op << 24);
    fp_word(1, src | 7 << 18 | 0xe4u << 21);
    fp_word(2, src);
    fp_word(3, src);
}

void vertex(float x, float y, float z, float w, const float c[4])
{
    for (const float v : {x, y, z, w, c[0], c[1], c[2], c[3]})
        send(0x1818, std::bit_cast<uint32_t>(v));
}

void quad(const float corner[4][4])
{
    static constexpr float xy[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    send(0x1808, 8);
    for (int i = 0; i < 4; ++i)
        vertex(xy[i][0], xy[i][1], 0, 1, corner[i]);
    send(0x1808, 0);
}

void state(uint32_t format, uint32_t w, uint32_t h, uint32_t pitch)
{
    send(0x200, w << 16); send(0x204, h << 16);
    send(0x208, format); send(0x20c, pitch); send(0x210, target); send(0x194, 0xfeed0000); send(0x220, 1);
    sendf(0xa20, static_cast<float>(w) / 2); sendf(0xa24, static_cast<float>(h) / 2); sendf(0xa28, 0.5f);
    sendf(0xa30, static_cast<float>(w) / 2); sendf(0xa34, -static_cast<float>(h) / 2); sendf(0xa38, 0.5f);
    send(0x8e4, code | 1);
    for (uint32_t i = 0; i < 16; ++i)
        send(0x1740 + i * 4, 2);
    send(0x1740, 2 | 4 << 4 | 32 << 8);
    send(0x1740 + 3 * 4, 2 | 4 << 4 | 32 << 8);
    send(0x1ea0, 0);
}
}

int main()
{
    if (!guest_map(&memory, vram, 0x800000, true))
        return 2;
    gpu = std::make_unique<VshRsx>();
    vp_move(0, 0, 0, false);
    vp_move(1, 1, 3, false);
    vp_move(2, 7, 3, true);
    state(0x148, 64, 64, 256);

    fp_single(0x01, 1);
    const float half[4][4] = {{0, 0, 1, 0.5f}, {0, 0, 1, 0.5f}, {0, 0, 1, 0.5f}, {0, 0, 1, 0.5f}};
    send(0x1d90, 0xffff0000);
    send(0x1d94, 0xf0);
    expect("clear", pixel(5, 5), 0xffff0000);
    send(0x310, 1); send(0x314, 0x0302); send(0x318, 0x0303);
    quad(half);
    /* Both triangles share the diagonal: a pixel blended twice would be 0x40 red. */
    for (int i = 0; i < 64; ++i) {
        expect("blend on diagonal", pixel(i, i) & 0xffffff, 0x800080);
        expect("blend off diagonal", pixel(i, 63 - i) & 0xffffff, 0x800080);
    }

    send(0x310, 0);
    const float ramp[4][4] = {{0, 0, 0, 1}, {1, 0, 0, 1}, {1, 1, 0, 1}, {0, 1, 0, 1}};
    quad(ramp);
    expect("interpolation, bottom left", pixel(0, 63), 0xff020200);
    expect("interpolation, top right", pixel(63, 0), 0xfffdfd00);

    send(0x8c0, 16 << 16 | 8); send(0x8c4, 16 << 16 | 8);
    send(0x1d90, 0xff00ff00); send(0x1d94, 0xf0);
    expect("scissor inside", pixel(8, 8), 0xff00ff00);
    expect("scissor outside", pixel(24, 8) & 0xff0000, pixel(24, 9) & 0xff0000);
    send(0x8c0, 4096u << 16); send(0x8c4, 4096u << 16);

    /* A 2x2 linear A8R8G8B8 texture, nearest. The upper row of texels has v = 0. */
    const uint32_t texels[4] = {0xff112233, 0xff445566, 0xff778899, 0x80aabbcc};
    for (uint32_t i = 0; i < 4; ++i)
        guest_write(&memory, vram + image + i / 2 * 64 + i % 2 * 4, 4, texels[i]);
    send(0x1a00, image); send(0x1a04, 1 | 2 << 4 | 0xa5 << 8 | 1 << 16); send(0x1a08, 0x030303);
    send(0x1a0c, 1u << 31); send(0x1a10, 0xaae4); send(0x1a14, 1 << 16 | 1 << 24); send(0x1a18, 2 << 16 | 2);
    send(0x1840, 64);
    fp_single(0x17, 4);
    quad(ramp);
    expect("texel 0,0", pixel(10, 50), texels[0]);
    expect("texel 1,0", pixel(50, 50), texels[1]);
    expect("texel 0,1", pixel(10, 10), texels[2]);
    expect("texel 1,1", pixel(50, 10), texels[3]);
    send(0x1a10, 0xa9e4); /* alpha forced to one */
    quad(ramp);
    expect("remap one", pixel(50, 10), 0xffaabbcc);

    /* 4x multisampling stores a 2x2 block per pixel. */
    fp_single(0x01, 1);
    state(0x4148, 32, 32, 256);
    send(0x1d90, 0xff000000); send(0x1d94, 0xf0);
    const float white[4] = {1, 1, 1, 1};
    send(0x1808, 5);
    vertex(-1, -1, 0, 1, white); vertex(1, -1, 0, 1, white); vertex(-1, 1, 0, 1, white);
    send(0x1808, 0);
    expect("covered samples", pixel(1, 62), 0xffffffff);
    expect("uncovered samples", pixel(62, 1), 0xff000000);
    int lit = 0;
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x)
            lit += pixel(x, y) == 0xffffffff;
    expect("half the samples", lit > 1950 && lit < 2150, 1);

    /* Inline 2D writes, as used to patch fragment constants. */
    send(0x6188, 0xfeed0000); send(0x6300, 0xb); send(0x6304, 256u << 16 | 256); send(0x630c, target);
    send(0xa304, 3 << 16 | 2); send(0xa308, 1 << 16 | 2); send(0xa30c, 1 << 16 | 2);
    send(0xa400, 0x01020304); send(0xa404, 0x05060708);
    expect("inline word 0", pixel(2, 3), 0x01020304);
    expect("inline word 1", pixel(3, 3), 0x05060708);
    /* One pixel out of two sent: the second word is padding and must not land. */
    send(0xa304, 3 << 16 | 2); send(0xa308, 1 << 16 | 1); send(0xa30c, 1 << 16 | 2);
    send(0xa400, 0x11223344); send(0xa404, 0);
    expect("inline word before padding", pixel(2, 3), 0x11223344);
    expect("inline padding", pixel(3, 3), 0x05060708);

    expect("half one", rsx::half_to_float(0x3c00) == 1.0f, 1);
    expect("half denormal", rsx::half_to_float(0x0001) == 0x1p-24f, 1);
    expect("half infinity", std::isinf(rsx::half_to_float(0xfc00)), 1);
    expect("half NaN", std::isnan(rsx::half_to_float(0x7e00)), 1);

    std::printf("%s\n", failures ? "FAILED" : "all RSX checks passed");
    gpu.reset();
    guest_release(&memory);
    return failures != 0;
}

/* Draws through the RSX with hand-assembled programs and checks the pixels.
 *
 *   c++ -std=gnu++20 -O2 -Wno-psabi -pthread -DPS3_VSH_VULKAN -Isrc tests/rsx_test.cpp src/vsh_rsx.cpp \
 *       src/rsx_*.cpp -x c src/guest_image.c -ldl -o work/rsx-test && work/rsx-test && work/rsx-test --vulkan
 *
 * --vulkan checks the Vulkan renderer, and then runs every shader instruction with random operands
 * on both renderers.
 */
#include "rsx_texture.h"
#include "vsh_rsx.h"

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>
#include <string>
#include <vector>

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
    if (gpu->vulkan())
        gpu->vulkan()->before_access(&memory, vram + target, 0x10000);
    return static_cast<uint32_t>(guest_read(&memory, vram + target + static_cast<uint32_t>(y * pitch + x * 4), 4));
}
/* A GPU may round a color either way. */
void expect(const char *what, uint32_t got, uint32_t want)
{
    bool close = gpu->vulkan() != nullptr;
    for (int shift = 0; shift < 32; shift += 8)
        close &= std::abs(static_cast<int>(got >> shift & 255) - static_cast<int>(want >> shift & 255)) <= 1;
    if (got != want && !close) {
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

/* One small machine per renderer, running the same thing. */
struct Pair {
    struct Side {
        guest_image memory{};
        std::unique_ptr<VshRsx> rsx{std::make_unique<VshRsx>()};
    } side[2];
    std::mt19937 random{1234};

    Pair()
    {
        for (Side &s : side)
            guest_map(&s.memory, vram, 0x400000, true);
    }
    ~Pair()
    {
        for (Side &s : side) {
            s.rsx.reset();
            guest_release(&s.memory);
        }
    }
    uint32_t pick(uint32_t limit) { return random() % limit; }
    void send(uint32_t m, uint32_t v)
    {
        for (Side &s : side)
            s.rsx->method(&s.memory, &kernel, m, v);
    }
    void sendf(uint32_t m, float v) { send(m, std::bit_cast<uint32_t>(v)); }
    void poke(uint32_t address, uint32_t v)
    {
        for (Side &s : side)
            guest_write(&s.memory, vram + address, 4, v);
    }
    /* Shaders are the same bytes that a game would store. */
    void fragment(const std::vector<uint32_t> &words)
    {
        for (size_t i = 0; i < words.size(); ++i)
            poke(code + static_cast<uint32_t>(i) * 4, words[i] << 16 | words[i] >> 16);
    }
    void prepare(uint32_t format, uint32_t bytes)
    {
        constexpr uint32_t size = 8;
        send(0x200, size << 16); send(0x204, size << 16);
        send(0x208, format); send(0x20c, size * bytes); send(0x210, target); send(0x194, 0xfeed0000); send(0x220, 1);
        sendf(0xa20, size / 2); sendf(0xa24, size / 2); sendf(0xa28, 0.5f);
        sendf(0xa30, size / 2); sendf(0xa34, -static_cast<float>(size) / 2); sendf(0xa38, 0.5f);
        send(0x8e4, code | 1);
        send(0x1d60, 0x40);
        for (uint32_t i = 0; i < 16; ++i)
            send(0x1740 + i * 4, 2);
        send(0x1740, 2 | 4 << 4 | 32 << 8);
        send(0x1740 + 3 * 4, 2 | 4 << 4 | 32 << 8);
    }
    void quad()
    {
        static constexpr float values[4][8] = {{-1, -1, 0, 1, -1.5f, 0.25f, 0.5f, 2}, {1, -1, 0, 1, 1.25f, -0.75f, 0.5f, 1},
                                               {1, 1, 0, 1, 0.75f, 1.5f, -0.5f, 0.5f}, {-1, 1, 0, 1, 0.25f, -1.25f, 1.75f, 1.5f}};
        send(0x1808, 8);
        for (const auto &v : values)
            for (const float f : v)
                sendf(0x1818, f);
        send(0x1808, 0);
    }
    /* Floats may differ in the last bits: drivers approximate the transcendental functions. */
    bool same(uint32_t pixels, float tolerance, std::string &why)
    {
        side[1].rsx->vulkan()->before_access(&side[1].memory, vram + target, pixels * 16);
        for (uint32_t i = 0; i < pixels * 4; ++i) {
            uint32_t raw[2];
            float v[2];
            for (int k = 0; k < 2; ++k) {
                raw[k] = static_cast<uint32_t>(guest_read(&side[k].memory, vram + target + i * 4, 4));
                v[k] = std::bit_cast<float>(raw[k]);
            }
            if (raw[0] == raw[1] || (std::isnan(v[0]) && std::isnan(v[1])))
                continue;
            if (std::fabs(v[0] - v[1]) <= tolerance * std::max(1.0f, std::fabs(v[0])))
                continue;
            char text[96];
            std::snprintf(text, sizeof text, "pixel %u channel %u: software %g, Vulkan %g", i / 4, i % 4,
                          static_cast<double>(v[0]), static_cast<double>(v[1]));
            why = text;
            return false;
        }
        return true;
    }
};

void vp_passthrough(Pair &p)
{
    const auto move = [&](uint32_t slot, uint32_t out, uint32_t in, bool end) {
        const uint32_t s = vp_source(2);
        p.send(0x1e9c, slot);
        p.send(0xb80, 1u << 30 | 7u << 10 | 0x3fu << 15 | 0x1b << 2);
        p.send(0xb84, 1u << 22 | in << 8 | s >> 9);
        p.send(0xb88, (s & 0x1ff) << 23 | s << 6 | s >> 11);
        p.send(0xb8c, (s & 0x7ff) << 21 | 0xfu << 13 | 0x3fu << 7 | out << 2 | end);
    };
    move(0, 0, 0, false);
    move(1, 7, 3, true);
    p.send(0x1ea0, 0);
}

void report(const char *kind, uint32_t opcode, uint32_t round, const std::string &why)
{
    std::printf("FAIL %s opcode 0x%02x, round %u: %s\n", kind, opcode, round, why.c_str());
    ++failures;
}

void random_fragments(Pair &p)
{
    p.prepare(0x14c, 16);
    vp_passthrough(p);
    constexpr uint32_t always = 7 << 18 | 0xe4u << 21, straight = 0xe4 << 9, plain = straight;
    const auto swizzle = [&] { return p.pick(256) << 9; };
    static constexpr uint8_t opcodes[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
        0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23,
        0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2c, 0x2d, 0x2e, 0x36, 0x38, 0x39, 0x3a, 0x3b, 0x3c};
    for (const uint8_t opcode : opcodes) {
        for (uint32_t round = 0; round < 40; ++round) {
            std::vector<uint32_t> w;
            const auto emit = [&](std::initializer_list<uint32_t> words) { w.insert(w.end(), words); };
            const uint32_t texcoord = 4 << 13;
            /* R1 = input; R2 = input, setting the condition; R0 = 0.25 */
            emit({1 << 1 | 0xf << 9 | texcoord | 0x01 << 24, always | 1 | straight, plain, plain});
            emit({2 << 1 | 1 << 8 | 0xf << 9 | texcoord | 0x01 << 24, always | 1 | 0x1b << 9, plain, plain});
            emit({0xf << 9 | 0x01 << 24, always | 2 | straight, plain, plain});
            for (int i = 0; i < 4; ++i)
                emit({std::bit_cast<uint32_t>(0.25f)});
            const bool half = p.pick(2), constant = p.pick(3) == 0;
            const auto source = [&](int n) {
                const uint32_t kind = n == 1 && constant ? 2 : p.pick(3) == 0 ? 1 : 0;
                return kind | (kind ? 0 : (1 + p.pick(2)) << 2) | swizzle() | p.pick(2) << 17;
            };
            const uint32_t condition = p.pick(2) ? 7 : p.pick(8), mask = 1 + p.pick(15);
            const uint32_t clamp = p.pick(3) == 0 ? p.pick(4) : 0;
            /* Packed results are raw bits, so nothing may touch them. */
            const bool packs = opcode == 0x13 || opcode == 0x24 || opcode == 0x27 || opcode == 0x29 || opcode == 0x2c;
            emit({(half && !packs ? 1u << 7 : 0) | (packs ? 0xf : mask) << 9 | texcoord | (packs ? 0 : clamp) << 22
                      | static_cast<uint32_t>(opcode & 0x3f) << 24 | (packs ? 0 : p.pick(4) == 0) * 1u << 31,
                  source(0) | condition << 18 | p.pick(256) << 21 | p.pick(2) << 29,
                  source(1) | p.pick(2) << 18 | (packs ? 0 : p.pick(3) == 0 ? p.pick(8) : 0) << 28
                      | (p.pick(4) == 0 ? p.pick(6) : 0) << 19,
                  source(2) | p.pick(2) << 18});
            if (constant)
                for (const float v : {0.5f, -1.25f, 2.0f, 0.75f})
                    emit({std::bit_cast<uint32_t>(v)});
            emit({1u | 0xf << 9 | 0x01 << 24, always | straight | (half && !packs ? 1u << 8 : 0), plain, plain});
            p.fragment(w);
            p.quad();
            std::string why;
            /* Trigonometry and powers get more slack. */
            if (!p.same(64, 4e-3f, why))
                report("fragment", opcode, round, why);
        }
    }
    /* Branches: if (condition) { R0 = input; if (condition) R0.x = 1 } else R0 = -input; and a loop. */
    for (uint32_t round = 0; round < 48; ++round) {
        std::vector<uint32_t> w;
        const auto emit = [&](std::initializer_list<uint32_t> words) { w.insert(w.end(), words); };
        const auto condition = [&] { return p.pick(8) << 18 | p.pick(256) << 21; };
        const uint32_t texcoord = 4 << 13;
        emit({2 << 1 | 1 << 8 | 0xf << 9 | texcoord | 0x01 << 24, always | 1 | swizzle(), plain, plain}); /* 0 */
        emit({0x02u << 24, condition(), 1u << 31 | 5 * 4, 6 * 4});                                          /* 1: IF */
        emit({0xf << 9 | texcoord | 0x01 << 24, always | 1 | straight, plain, plain});                      /* 2 */
        emit({0x02u << 24, condition(), 1u << 31 | 5 * 4, 5 * 4});                                          /* 3: IF */
        emit({1 << 9 | 0x20 << 24, always, plain, plain});                                                  /* 4: x = 1 */
        emit({0xf << 9 | texcoord | 0x01 << 24, always | 1 | straight | 1 << 17, plain, plain});            /* 5: ELSE */
        emit({0x04u << 24, condition(), 1u << 31 | p.pick(6) << 2, 8 * 4});                                 /* 6: REP */
        emit({0xf << 9 | texcoord | 0x03 << 24, always | straight, 1 | swizzle(), plain});                  /* 7: += */
        emit({1u | 0xf << 9 | 0x01 << 24, always | straight, plain, plain});                                /* 8 */
        p.fragment(w);
        p.quad();
        std::string why;
        if (!p.same(64, 1e-4f, why))
            report("branch", 0x42, round, why);
    }
}

void random_vertices(Pair &p)
{
    p.prepare(0x14c, 16);
    p.fragment({1u | 0xf << 9 | 4 << 13 | 0x01 << 24, 1 | 0xe4 << 9 | 7 << 18 | 0xe4u << 21, 0xe4 << 9, 0xe4 << 9});
    p.send(0x1efc, 8);
    for (const float v : {0.5f, -1.25f, 2.0f, 0.75f, 1.5f, 0.25f, -0.5f, 3.0f, 4.0f, -2.0f, 0.125f, 1.0f})
        p.send(0x1f00, std::bit_cast<uint32_t>(v));
    const auto put = [&](uint32_t slot, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
        p.send(0x1e9c, slot);
        for (const uint32_t v : {w0, w1, w2, w3})
            p.send(0xb80, v);
    };
    const auto instruction = [&](uint32_t slot, uint32_t w0, uint32_t vec, uint32_t sca, uint32_t in, uint32_t constant,
                                 uint32_t s0, uint32_t s1, uint32_t s2, uint32_t w3) {
        put(slot, w0, sca << 27 | vec << 22 | constant << 12 | in << 8 | s0 >> 9,
            (s0 & 0x1ff) << 23 | s1 << 6 | s2 >> 11, (s2 & 0x7ff) << 21 | w3);
    };
    constexpr uint32_t always = 7u << 10 | 0x1b << 2, to_output = 1u << 30, no_temp = 63u << 15, no_scalar = 63u << 7;
    const uint32_t input = vp_source(2);
    for (uint32_t both = 0; both < 2; ++both)
        for (uint32_t opcode = 1; opcode < 0x17; ++opcode) {
            if (both && (opcode > 0x10 || (opcode >= 0x08 && opcode <= 0x0c)))
                continue; /* not a scalar result */
            for (uint32_t round = 0; round < 20; ++round) {
                /* o[0] = v[0]; r1 = v[3]; r2 = v[3], setting the condition; a0 = floor(v[3]) */
                instruction(0, to_output | always | no_temp, 1, 0, 0, 0, input, input, input, 0xfu << 13 | no_scalar);
                instruction(1, always | 1u << 15, 1, 0, 3, 0, input, input, input, 0xfu << 13 | no_scalar | 31 << 2);
                instruction(2, always | 2u << 15 | 1u << 14, 1, 0, 3, 0, input, input, input, 0xfu << 13 | no_scalar | 31 << 2);
                instruction(3, always, 0x0d, 0, 3, 0, input, input, input, 0xfu << 13 | no_scalar | 31 << 2);
                const auto source = [&] {
                    const uint32_t kind = 1 + p.pick(3);
                    return kind | (kind == 1 ? (1 + p.pick(2)) << 2 : 0) | p.pick(256) << 8 | p.pick(2) << 16;
                };
                const uint32_t condition = p.pick(2) ? 7 : p.pick(8), mask = 1 + p.pick(15), indexed = p.pick(2);
                const uint32_t w0 = condition << 10 | 1u << 13 | p.pick(256) << 2 | p.pick(8) << 21
                                  | (p.pick(4) == 0) * 1u << 26 | p.pick(4);
                /* Constants 8 to 10 are set, and an index moves by at most two. */
                if (both)
                    instruction(4, w0 | no_temp, 0, opcode, 3, 9, source(), source(), source(),
                                mask << 17 | no_scalar | 7 << 2 | indexed << 1 | 1);
                else
                    instruction(4, w0 | to_output | no_temp, opcode, 0, 3, 9, source(), source(), source(),
                                mask << 13 | no_scalar | 7 << 2 | indexed << 1 | 1);
                p.send(0x1ea0, 0);
                p.quad();
                std::string why;
                if (!p.same(64, 1e-2f, why))
                    report(both ? "scalar vertex" : "vertex", opcode, round, why);
            }
        }
    /* A loop and a subroutine: v[3].x picks how often r1 grows or shrinks. */
    static constexpr uint32_t conditions[] = {1, 3, 4, 6};
    for (uint32_t round = 0; round < 4; ++round) {
        const uint32_t condition = conditions[round];
        const auto jump = [&](uint32_t slot, uint32_t sca, uint32_t condition, uint32_t to) {
            put(slot, condition << 10 | 1u << 13 | (to >> 9) << 23, sca << 27, to >> 3 & 63, (to & 7) << 29 | no_scalar | 31 << 2);
        };
        instruction(0, to_output | always | no_temp, 1, 0, 0, 0, input, input, input, 0xfu << 13 | no_scalar);
        instruction(1, always | 1u << 15 | 1u << 14, 1, 0, 3, 0, input, input, input, 0xfu << 13 | no_scalar | 31 << 2);
        jump(2, 0x0a, 7, 6);                                                       /* CAL 6 */
        jump(3, 0x08, condition, 2);                                               /* BRA 2 while the condition holds */
        const uint32_t temp1 = 1 | 1 << 2 | 0x1b << 8, constant = vp_source(3);
        instruction(4, to_output | always | no_temp, 1, 0, 3, 0, temp1, temp1, temp1, 0xfu << 13 | no_scalar | 7 << 2 | 1);
        instruction(6, always | 1u << 15 | 1u << 14, 3, 0, 3, 8, temp1, temp1, constant | (condition >> 2) << 16,
                    0xfu << 13 | no_scalar | 31 << 2);                             /* r1 += or -= c[8] */
        jump(7, 0x0c, 7, 0);                                                       /* RET */
        p.quad();
        std::string why;
        if (!p.same(64, 1e-4f, why))
            report("vertex loop", 0x08, round, why);
    }
}

/* Whole draws: fixed-function state on both renderers. */
void random_states(Pair &p)
{
    vp_passthrough(p);
    p.fragment({1u | 0xf << 9 | 4 << 13 | 0x01 << 24, 1 | 0xe4 << 9 | 7 << 18 | 0xe4u << 21, 0xe4 << 9, 0xe4 << 9});
    static constexpr uint32_t factors[] = {0, 1, 0x300, 0x301, 0x302, 0x303, 0x304, 0x305, 0x306, 0x307, 0x308, 0x8001, 0x8002, 0x8003, 0x8004};
    static constexpr uint32_t equations[] = {0x8006, 0x8007, 0x8008, 0x800a, 0x800b};
    static constexpr uint32_t operations[] = {0x1e00, 0, 0x1e01, 0x1e02, 0x1e03, 0x150a, 0x8507, 0x8508};
    static constexpr struct { uint32_t code, bytes; } formats[] = {{3, 2}, {5, 4}, {8, 4}, {9, 1}, {10, 2}, {11, 8}, {16, 4}, {1, 2}};
    constexpr uint32_t depth = target + 0x10000;
    for (uint32_t round = 0; round < 1500; ++round) {
        const auto &format = formats[p.pick(std::size(formats))];
        const uint32_t depth_format = 1 + p.pick(2);
        p.prepare(0x100 | depth_format << 5 | format.code, format.bytes);
        p.send(0x214, depth); p.send(0x22c, 8 * 4); p.send(0x198, 0xfeed0000);
        p.send(0x8c0, 8 << 16); p.send(0x8c4, 8 << 16);
        p.send(0x324, 0x01010101);
        p.send(0x1d8c, 0x80000000u + (depth_format == 1 ? 0x8000 : 0x12)); p.send(0x1d90, 0x80406020);
        p.send(0x310, 0); p.send(0x304, 0); p.send(0xa74, 0); p.send(0x328, 0);
        p.send(0x1d94, 0xf3);
        p.send(0x1d90, p.random()); p.send(0x1d94, p.pick(16) << 4); /* some channels */
        p.send(0x310, p.pick(2));
        p.send(0x314, factors[p.pick(std::size(factors))] | factors[p.pick(std::size(factors))] << 16);
        p.send(0x318, factors[p.pick(std::size(factors) - 5)] | factors[p.pick(std::size(factors) - 5)] << 16);
        p.send(0x320, equations[p.pick(std::size(equations))] | equations[p.pick(std::size(equations))] << 16);
        p.send(0x31c, p.random());
        p.send(0x324, p.random() & 0x01010101);
        p.send(0x304, p.pick(3) == 0); p.send(0x308, 0x200 + p.pick(8)); p.send(0x30c, format.code == 11 ? 0x3811 : 0x81); /* no color hits it exactly */
        p.send(0xa74, p.pick(2)); p.send(0xa70, p.pick(2)); p.send(0xa6c, 0x200 + p.pick(8));
        p.sendf(0xa28, 0.25f + 0.125f * static_cast<float>(p.pick(5)));
        p.send(0x328, p.pick(2)); p.send(0x32c, p.pick(256)); p.send(0x330, 0x200 + p.pick(8)); p.send(0x334, p.pick(256));
        p.send(0x338, p.pick(256));
        for (uint32_t i = 0; i < 3; ++i)
            p.send(0x33c + i * 4, operations[p.pick(std::size(operations))]);
        p.send(0x183c, p.pick(4) == 0); p.send(0x1830, p.pick(2) ? 0x404 : 0x405); p.send(0x1834, 0x900 + p.pick(2));
        p.send(0x3b8, 8 + p.pick(24)); p.sendf(0x1ee0, 1 + static_cast<float>(p.pick(4)));
        /* Points and lines too. Corners sit on pixel centres, so both cover the same ones. */
        const uint32_t primitives[] = {8, 8, 6, 5, 1, 2}, primitive = primitives[p.pick(6)];
        p.send(0x1808, primitive);
        static constexpr float corners[4][2] = {{-0.875f, -0.875f}, {0.875f, -0.875f}, {0.875f, 0.875f}, {-0.875f, 0.875f}};
        for (int i = 0; i < 4; ++i) {
            const int at = primitive == 6 && i > 1 ? 5 - i : i;
            const float color = static_cast<float>(p.pick(9)) / 8;
            for (const float v : {corners[at][0], corners[at][1], 0.0f, 1.0f, 0.75f, 0.25f, 0.5f, color})
                p.sendf(0x1818, primitive == 2 && v == corners[at][1] ? corners[i / 2 * 2][1] : v);
        }
        p.send(0x1808, 0);
        p.side[1].rsx->vulkan()->before_access(&p.side[1].memory, vram + target, 0x20000);
        uint32_t largest = 0, where = 0;
        for (uint32_t i = 0; i < 64 * format.bytes; ++i) {
            const auto read = [&](int k) { return static_cast<int>(guest_read(&p.side[k].memory, vram + target + i, 1)); };
            uint32_t d = static_cast<uint32_t>(std::abs(read(0) - read(1)));
            if (format.code == 11 || format.bytes == 2) { /* compare 16-bit units */
                const auto wide = [&](int k) { return static_cast<int>(guest_read(&p.side[k].memory, vram + target + (i & ~1u), 2)); };
                d = static_cast<uint32_t>(std::abs(wide(0) - wide(1)));
                if (format.code == 3 || format.code == 1) { /* a step in any field */
                    const int a = wide(0), b = wide(1);
                    d = 0;
                    for (const auto &[shift, mask] : {std::pair(0, 31), std::pair(format.code == 3 ? 5 : 5, format.code == 3 ? 63 : 31),
                                                      std::pair(format.code == 3 ? 11 : 10, 31)})
                        d = std::max(d, static_cast<uint32_t>(std::abs((a >> shift & mask) - (b >> shift & mask))));
                }
                if (format.code == 10)
                    d = static_cast<uint32_t>(std::abs(read(0) - read(1)));
            }
            if (d > largest) {
                largest = d;
                where = i;
            }
        }
        uint32_t stencils = 0;
        for (uint32_t i = 0; i < 64; ++i) {
            const uint32_t a = static_cast<uint32_t>(guest_read(&p.side[0].memory, vram + depth + i * 4, 4));
            const uint32_t b = static_cast<uint32_t>(guest_read(&p.side[1].memory, vram + depth + i * 4, 4));
            stencils += depth_format == 2 && ((a & 255) != (b & 255) || std::abs(static_cast<int>(a >> 8) - static_cast<int>(b >> 8)) > 2);
        }
        if (largest > (format.code == 11 ? 2u : 1u) || stencils) {
            char why[96];
            std::snprintf(why, sizeof why, "primitive %u: color off by %u at byte %u, %u depth or stencil values differ",
                          primitive, largest, where, stencils);
            report("state, format", format.code, round, why);
        }
    }
}
}

int main(int argc, char **argv)
{
    const bool vulkan = argc > 1 && !std::strcmp(argv[1], "--vulkan");
    if (!guest_map(&memory, vram, 0x800000, true))
        return 2;
    gpu = std::make_unique<VshRsx>();
    if (vulkan && !gpu->use_vulkan(nullptr))
        return 2;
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

    if (vulkan) {
        Pair pair;
        if (!pair.side[1].rsx->use_vulkan(nullptr))
            return 2;
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        random_fragments(pair);
        random_vertices(pair);
        random_states(pair);
        const uint32_t errors = gpu->vulkan()->errors() + pair.side[1].rsx->vulkan()->errors();
        if (errors) {
            std::printf("FAIL %u validation errors\n", errors);
            ++failures;
        }
    }
    std::printf("%s\n", failures ? "FAILED" : "all RSX checks passed");
    gpu.reset();
    guest_release(&memory);
    return failures != 0;
}

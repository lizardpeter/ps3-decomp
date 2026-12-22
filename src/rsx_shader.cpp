#include "rsx_shader.h"
#include "rsx_texture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace rsx {
namespace {

inline uint32_t bits(uint32_t word, unsigned shift, unsigned width)
{
    return word >> shift & ((1u << width) - 1);
}

bool passes(uint32_t condition, float value)
{
    return (condition & 1 && value < 0) || (condition & 2 && value == 0) || (condition & 4 && value > 0);
}

/* Shared by LIT in both program types. */
void lit(const float s[4], float d[4])
{
    const float diffuse = std::max(s[0], 0.0f);
    const float power = std::clamp(s[3], -128.0f, 128.0f);
    d[0] = 1;
    d[1] = diffuse;
    d[2] = diffuse > 0 ? std::pow(std::max(s[1], 0.0f), power) : 0;
    d[3] = 1;
}

}

void run_vertex(const VertexState &state, const float in[16][4], float out[16][4])
{
    float temp[64][4]{};
    float cc[2][4]{};
    int32_t address[2][4]{};
    uint32_t stack[8];
    size_t depth = 0;
    for (int i = 0; i < 16; ++i) {
        out[i][0] = out[i][1] = out[i][2] = 0;
        out[i][3] = 1;
    }

    uint32_t pc = state.start;
    for (int budget = 65536; budget && pc < vertex_instruction_count; --budget) {
        const uint32_t *w = state.program + pc * 4;
        const uint32_t next = pc + 1;
        const uint32_t condition = bits(w[0], 10, 3);
        const bool conditional = bits(w[0], 13, 1) && condition != 7;
        const float *cond_reg = cc[bits(w[0], 25, 1)];
        const uint8_t cond_swizzle[4] = {
            static_cast<uint8_t>(bits(w[0], 8, 2)), static_cast<uint8_t>(bits(w[0], 6, 2)),
            static_cast<uint8_t>(bits(w[0], 4, 2)), static_cast<uint8_t>(bits(w[0], 2, 2))};

        float s[3][4];
        const uint32_t encoded[3] = {
            bits(w[1], 0, 8) << 9 | bits(w[2], 23, 9),
            bits(w[2], 6, 17),
            bits(w[2], 0, 6) << 11 | bits(w[3], 21, 11)};
        for (int n = 0; n < 3; ++n) {
            static constexpr float zero[4]{};
            const float *reg = zero;
            switch (encoded[n] & 3) {
            case 1:
                reg = temp[bits(encoded[n], 2, 6)];
                break;
            case 2:
                reg = in[bits(w[1], 8, 4)];
                break;
            case 3: {
                uint32_t index = bits(w[1], 12, 10);
                if (bits(w[3], 1, 1))
                    index = (index + static_cast<uint32_t>(
                        address[bits(w[0], 24, 1)][bits(w[0], 0, 2)])) & 511;
                if (index < vertex_constant_count)
                    reg = state.constants[index];
                break;
            }
            }
            for (int c = 0; c < 4; ++c) {
                float v = reg[bits(encoded[n], 14 - c * 2, 2)];
                if (bits(w[0], 21 + n, 1))
                    v = std::fabs(v);
                s[n][c] = bits(encoded[n], 16, 1) ? -v : v;
            }
        }

        const auto store = [&](const float value[4], uint32_t mask, bool to_output, uint32_t reg) {
            float *targets[2]{};
            if (to_output && bits(w[3], 2, 5) < 16)
                targets[0] = out[bits(w[3], 2, 5)];
            if (reg != 63)
                targets[1] = temp[reg];
            float result[4];
            bool write[4];
            for (int c = 0; c < 4; ++c) {
                write[c] = mask & (8u >> c)
                    && (!conditional || passes(condition, cond_reg[cond_swizzle[c]]));
                result[c] = bits(w[0], 26, 1) ? std::clamp(value[c], 0.0f, 1.0f) : value[c];
            }
            for (float *target : targets)
                for (int c = 0; target && c < 4; ++c)
                    if (write[c])
                        target[c] = result[c];
            if (bits(w[0], 14, 1) || bits(w[0], 29, 1))
                for (int c = 0; c < 4; ++c)
                    if (write[c])
                        cc[bits(w[0], 25, 1)][c] = result[c];
        };

        float vec[4]{};
        const uint32_t vec_op = bits(w[1], 22, 5);
        const uint32_t sca_op = bits(w[1], 27, 5);
        const auto each = [&](auto operation) {
            for (int c = 0; c < 4; ++c)
                vec[c] = operation(s[0][c], s[1][c], s[2][c]);
        };
        bool vec_result = true;
        switch (vec_op) {
        case 0x00: vec_result = false; break;
        case 0x01: each([](float a, float, float) { return a; }); break;
        case 0x02: each([](float a, float b, float) { return a * b; }); break;
        case 0x03: each([](float a, float, float c) { return a + c; }); break;
        case 0x04: each([](float a, float b, float c) { return a * b + c; }); break;
        case 0x05: case 0x06: case 0x07: {
            float dot = s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[0][2] * s[1][2];
            if (vec_op != 0x05)
                dot += vec_op == 0x06 ? s[1][3] : s[0][3] * s[1][3];
            vec[0] = vec[1] = vec[2] = vec[3] = dot;
            break;
        }
        case 0x08:
            vec[0] = 1;
            vec[1] = s[0][1] * s[1][1];
            vec[2] = s[0][2];
            vec[3] = s[1][3];
            break;
        case 0x09: each([](float a, float b, float) { return std::min(a, b); }); break;
        case 0x0a: each([](float a, float b, float) { return std::max(a, b); }); break;
        case 0x0b: each([](float a, float b, float) { return a < b ? 1.0f : 0.0f; }); break;
        case 0x0c: each([](float a, float b, float) { return a >= b ? 1.0f : 0.0f; }); break;
        case 0x0d: {
            const uint32_t mask = bits(w[3], 13, 4);
            const uint32_t reg = bits(w[0], 15, 6);
            for (int c = 0; c < 4; ++c)
                if (mask & (8u >> c))
                    address[reg & 1][c] = static_cast<int32_t>(
                        std::floor(std::clamp(s[0][c], -2048.0f, 2047.0f)));
            vec_result = false;
            break;
        }
        case 0x0e: each([](float a, float, float) { return a - std::floor(a); }); break;
        case 0x0f: each([](float a, float, float) { return std::floor(a); }); break;
        case 0x10: each([](float a, float b, float) { return a == b ? 1.0f : 0.0f; }); break;
        case 0x11: break;
        case 0x12: each([](float a, float b, float) { return a > b ? 1.0f : 0.0f; }); break;
        case 0x13: each([](float a, float b, float) { return a <= b ? 1.0f : 0.0f; }); break;
        case 0x14: each([](float a, float b, float) { return a != b ? 1.0f : 0.0f; }); break;
        case 0x15: each([](float, float, float) { return 1.0f; }); break;
        case 0x16: each([](float a, float, float) { return a > 0 ? 1.0f : a < 0 ? -1.0f : 0.0f; }); break;
        default: vec_result = false; break; /* TXL: the shell binds no vertex textures */
        }

        /* Scalar results replicate. They read their operand before the vector half writes. */
        float sca[4]{};
        bool sca_result = true;
        const float x = s[2][0];
        const auto splat = [&](float value) { sca[0] = sca[1] = sca[2] = sca[3] = value; };
        bool branch = false, call = false, ret = false;
        const auto taken = [&] {
            for (int c = 0; c < 4; ++c)
                if (passes(condition, cond_reg[cond_swizzle[c]]))
                    return true;
            return condition == 7;
        };
        switch (sca_op) {
        case 0x01: std::copy_n(s[2], 4, sca); break;
        case 0x02: splat(1.0f / x); break;
        case 0x03: {
            const float r = 1.0f / x;
            splat(std::copysign(std::clamp(std::fabs(r), 5.42101e-20f, 1.884467e19f), r));
            break;
        }
        case 0x04: splat(1.0f / std::sqrt(std::max(std::fabs(x), 1e-30f))); break;
        case 0x05:
            sca[0] = std::exp2(std::floor(x));
            sca[1] = x - std::floor(x);
            sca[2] = std::exp2(x);
            sca[3] = 1;
            break;
        case 0x06: {
            const float e = std::floor(std::log2(std::max(std::fabs(x), 1e-30f)));
            sca[0] = e;
            sca[1] = std::fabs(x) / std::exp2(e);
            sca[2] = std::log2(std::max(std::fabs(x), 1e-30f));
            sca[3] = 1;
            break;
        }
        case 0x07: lit(s[2], sca); break;
        case 0x0d: splat(std::log2(std::max(x, 1e-30f))); break;
        case 0x0e: splat(std::exp2(x)); break;
        case 0x0f: splat(std::sin(x)); break;
        case 0x10: splat(std::cos(x)); break;
        case 0x08: case 0x09: branch = taken(); sca_result = false; break;
        case 0x0a: case 0x0b: call = taken(); sca_result = false; break;
        case 0x0c: ret = taken(); sca_result = false; break;
        case 0x11: case 0x12: {
            const bool bit = state.branch_bits >> bits(w[3], 23, 5) & 1;
            (sca_op == 0x11 ? branch : call) = bit == static_cast<bool>(bits(w[3], 28, 1));
            sca_result = false;
            break;
        }
        default: sca_result = false; break;
        }

        const bool vec_to_output = bits(w[0], 30, 1);
        if (vec_result)
            store(vec, bits(w[3], 13, 4), vec_to_output, bits(w[0], 15, 6));
        if (sca_result)
            store(sca, bits(w[3], 17, 4), !vec_to_output, bits(w[3], 7, 6));

        if (w[3] & 1 && !branch && !call)
            return;
        pc = next;
        if (branch || call) {
            if (call && depth < 8)
                stack[depth++] = next;
            pc = bits(w[0], 23, 1) << 9 | bits(w[2], 0, 6) << 3 | bits(w[3], 29, 3);
        } else if (ret) {
            if (!depth)
                return;
            pc = stack[--depth];
        }
    }
}

namespace {

enum Opcode : uint8_t {
    op_nop = 0x00, op_mov, op_mul, op_add, op_mad, op_dp3, op_dp4, op_dst, op_min, op_max,
    op_slt, op_sge, op_sle, op_sgt, op_sne, op_seq, op_frc, op_flr, op_kil, op_pk4, op_up4,
    op_ddx, op_ddy, op_tex, op_txp, op_txd, op_rcp, op_rsq, op_ex2, op_lg2, op_lit, op_lrp,
    op_str, op_sfl, op_cos, op_sin, op_pk2, op_up2, op_pow, op_pkb, op_upb, op_pk16, op_up16,
    op_bem, op_pkg, op_upg, op_dp2a, op_txl, op_txb = 0x31, op_refl = 0x36, op_dp2 = 0x38,
    op_nrm, op_div, op_divsq, op_lif, op_fenct, op_fencb,
    op_brk = 0x40, op_cal, op_ife, op_loop, op_rep, op_ret,
};

inline Lanes splat(float value) { return value - Lanes{}; }
inline Lanes select(LaneMask mask, const Lanes &a, const Lanes &b) { return mask ? a : b; }
inline Lanes truth(LaneMask mask) { return select(mask, splat(1), Lanes{}); }
inline Lanes low(const Lanes &a, const Lanes &b) { return select(a < b, a, b); }
inline Lanes high(const Lanes &a, const Lanes &b) { return select(a > b, a, b); }

inline Lanes absolute(const Lanes &a)
{
    LaneMask raw;
    std::memcpy(&raw, &a, sizeof raw);
    raw &= 0x7fffffff;
    Lanes result;
    std::memcpy(&result, &raw, sizeof result);
    return result;
}

inline Lanes floored(const Lanes &a)
{
    /* Beyond 2^23 every float is already an integer. */
    const Lanes whole = __builtin_convertvector(__builtin_convertvector(
        select(absolute(a) < 8388608.0f, a, Lanes{}), LaneMask), Lanes);
    return select(absolute(a) < 8388608.0f, whole - truth(whole > a), a);
}

template <typename Function>
inline Lanes per_lane(const Lanes &a, Function function)
{
    Lanes result;
    for (int i = 0; i < lanes; ++i)
        result[i] = function(a[i]);
    return result;
}

inline bool any(LaneMask mask)
{
    uint64_t words[sizeof mask / 8];
    std::memcpy(words, &mask, sizeof mask);
    uint64_t all = 0;
    for (const uint64_t word : words)
        all |= word;
    return all;
}

inline Lanes clamped(const Lanes &a, uint8_t precision)
{
    switch (precision) {
    case 1: return low(high(a, splat(-65504)), splat(65504));
    case 2: return low(high(a, splat(-2)), splat(2));
    case 3: return low(high(a, splat(-1)), splat(1));
    case 4: return low(high(a, Lanes{}), splat(1)); /* also turns NaN into 0 */
    default: return a;
    }
}

LaneMask test(uint32_t condition, const Lanes &value)
{
    LaneMask result{};
    if (condition & 1) result |= value < 0.0f;
    if (condition & 2) result |= value == 0.0f;
    if (condition & 4) result |= value > 0.0f;
    return result;
}

/* Packed formats view a whole 32-bit register, so they work on raw bits. */
template <typename Function>
Lanes pack(const Lanes s[4], int count, unsigned width, Function encode)
{
    Lanes result;
    for (int i = 0; i < lanes; ++i) {
        uint32_t raw = 0;
        for (int c = 0; c < count; ++c)
            raw |= (encode(s[c][i]) & ((width == 32 ? 0 : 1u << width) - 1)) << (width * c);
        float value;
        std::memcpy(&value, &raw, 4);
        result[i] = value;
    }
    return result;
}

template <typename Function>
void unpack(const Lanes &s, int count, unsigned width, Function decode, Lanes d[4])
{
    for (int i = 0; i < lanes; ++i) {
        uint32_t raw;
        const float value = s[i];
        std::memcpy(&raw, &value, 4);
        for (int c = 0; c < 4; ++c)
            d[c][i] = decode(raw >> (width * (c % count)) & ((1u << width) - 1));
    }
}

uint32_t to_half(float value)
{
    uint32_t raw;
    std::memcpy(&raw, &value, 4);
    const uint32_t sign = raw >> 16 & 0x8000;
    const int exponent = static_cast<int>(raw >> 23 & 0xff) - 112;
    if (exponent <= 0)
        return sign;
    if (exponent >= 31)
        return sign | 0x7c00;
    return sign | static_cast<uint32_t>(exponent) << 10 | (raw >> 13 & 0x3ff);
}

float from_half(uint32_t half)
{
    return half_to_float(static_cast<uint16_t>(half));
}

uint32_t rounded(float value, float low_limit, float scale)
{
    return static_cast<uint32_t>(static_cast<int32_t>(
        std::nearbyint(std::clamp(value, low_limit, 1.0f) * scale)));
}

}

FragmentProgram decode_fragment(const uint8_t *data, size_t size)
{
    FragmentProgram program;
    const auto word = [&](size_t offset) {
        const uint8_t *p = data + offset;
        /* Halfword-swapped big-endian. */
        return static_cast<uint32_t>(p[2]) << 24 | static_cast<uint32_t>(p[3]) << 16
             | static_cast<uint32_t>(p[0]) << 8 | p[1];
    };
    size_t offset = 0;
    std::vector<size_t> addresses;
    while (offset + 16 <= size && program.ops.size() < 1024) {
        const uint32_t d = word(offset), a = word(offset + 4), b = word(offset + 8), c = word(offset + 12);
        FragmentOp op;
        addresses.push_back(offset);
        offset += 16;
        op.opcode = static_cast<uint8_t>(bits(d, 24, 6) | bits(b, 31, 1) << 6);
        op.dst = static_cast<uint8_t>(bits(d, 1, 6));
        op.half = bits(d, 7, 1);
        op.set_condition = bits(d, 8, 1);
        op.mask = static_cast<uint8_t>(bits(d, 9, 4));
        op.texture = static_cast<uint8_t>(bits(d, 17, 4));
        op.expand = bits(d, 21, 1);
        op.clamp = static_cast<uint8_t>(bits(d, 22, 2) ? bits(d, 22, 2) : op.half ? 1 : 0);
        op.no_dst = bits(d, 30, 1);
        op.saturate = bits(d, 31, 1);
        op.condition = static_cast<uint8_t>(bits(a, 18, 3));
        for (int i = 0; i < 4; ++i)
            op.condition_swizzle[i] = static_cast<uint8_t>(bits(a, 21 + i * 2, 2));
        op.condition_update = static_cast<uint8_t>(bits(a, 30, 1));
        op.condition_register = static_cast<uint8_t>(bits(a, 31, 1));
        if (op.opcode >= op_brk) {
            op.else_index = bits(b, 0, 31) << 2;
            op.end_index = c << 2;
            op.repeat = bits(b, 2, 8);
            if (op.opcode == op_cal)
                return program;
        } else {
            static constexpr float scales[8] = {1, 2, 4, 8, 1, 0.5f, 0.25f, 0.125f};
            op.scale = scales[bits(b, 28, 3)];
            const uint32_t encoded[3] = {a, b, c};
            bool constant = false;
            for (int n = 0; n < 3; ++n) {
                FragmentSource &s = op.src[n];
                const uint32_t kind = encoded[n] & 3;
                if (kind == 3)
                    return program;
                s.kind = static_cast<FragmentSource::Kind>(kind);
                s.index = static_cast<uint8_t>(bits(encoded[n], 2, 6));
                s.half = bits(encoded[n], 8, 1);
                for (int i = 0; i < 4; ++i)
                    s.swizzle[i] = static_cast<uint8_t>(bits(encoded[n], 9 + i * 2, 2));
                s.negate = bits(encoded[n], 17, 1);
                s.absolute = n ? bits(encoded[n], 18, 1) : bits(a, 29, 1);
                s.clamp = static_cast<uint8_t>(bits(b, 19 + n * 3, 3));
                if (s.clamp == 5 || (s.clamp == 1 && s.half))
                    s.clamp = 0;
                if (s.kind == FragmentSource::input) {
                    s.index = static_cast<uint8_t>(bits(c, 30, 1) ? bits(c, 19, 11) + 4 : bits(d, 13, 4));
                    if (s.index >= input_count)
                        return program;
                    s.one_over_w = bits(c, 31, 1);
                    if (op.opcode != op_nop)
                        program.inputs |= 1u << s.index;
                } else if (s.kind == FragmentSource::temp && s.index >= 48) {
                    return program;
                }
                constant |= s.kind == FragmentSource::constant;
            }
            if (constant) {
                if (offset + 16 > size)
                    return program;
                for (int i = 0; i < 4; ++i) {
                    const uint32_t raw = word(offset + static_cast<size_t>(i) * 4);
                    std::memcpy(&op.constant[i], &raw, 4);
                }
                offset += 16;
            }
            if (op.dst >= 48 && !op.no_dst)
                return program;
            const auto uses = [&](bool half, uint8_t index) {
                uint8_t &count = half ? program.half_count : program.full_count;
                count = std::max<uint8_t>(count, static_cast<uint8_t>(index + 1));
            };
            for (const FragmentSource &s : op.src)
                if (s.kind == FragmentSource::temp)
                    uses(s.half, s.index);
            if (!op.no_dst)
                uses(op.half, op.dst);
            if (op.opcode == op_tex || op.opcode == op_txp || op.opcode == op_txd
                || op.opcode == op_txl || op.opcode == op_txb)
                program.textures |= 1u << op.texture;
        }
        program.ops.push_back(op);
        if (d & 1) {
            program.valid = true;
            break;
        }
    }
    const auto index = [&](uint32_t address) {
        return static_cast<uint32_t>(std::lower_bound(addresses.begin(), addresses.end(), address) - addresses.begin());
    };
    for (FragmentOp &op : program.ops)
        if (op.opcode >= op_brk) {
            op.else_index = index(op.else_index);
            op.end_index = index(op.end_index);
        }
    return program;
}

void run_fragment(const FragmentProgram &program, const TextureSampler &sampler, FragmentBlock &block)
{
    struct Scope {
        uint32_t middle, end, body, left;
        LaneMask outer, other;
        bool loop;
    };
    Scope scopes[16];
    int depth = 0;
    Lanes cc[2][4]{};
    LaneMask active = LaneMask{} - 1;

    for (size_t pc = 0; pc < program.ops.size(); ++pc) {
        while (depth) {
            Scope &scope = scopes[depth - 1];
            if (!scope.loop && scope.middle == pc && scope.middle != scope.end) {
                active = scope.other;
                scope.middle = scope.end;
                if (!any(active))
                    pc = scope.end;
            }
            if (scope.end != pc)
                break;
            if (scope.loop && --scope.left && any(active)) {
                pc = scope.body;
                continue;
            }
            active = scope.outer;
            --depth;
        }
        if (pc >= program.ops.size())
            break;
        const FragmentOp &op = program.ops[pc];
        {
            Lanes s[3][4];
            const auto load = [&](int n) {
                const FragmentSource &src = op.src[n];
                Lanes raw[4];
                const Lanes *reg = raw;
                if (src.kind == FragmentSource::temp) {
                    reg = src.half ? block.half[src.index] : block.full[src.index];
                } else if (src.kind == FragmentSource::constant) {
                    for (int c = 0; c < 4; ++c)
                        raw[c] = splat(op.constant[c]);
                } else if (src.one_over_w && src.index >= input_texcoord0 && src.index < input_facing) {
                    for (int c = 0; c < 4; ++c)
                        raw[c] = block.in[src.index][c] * block.one_over_w;
                } else {
                    reg = block.in[src.index];
                }
                for (int c = 0; c < 4; ++c) {
                    Lanes v = reg[src.swizzle[c]];
                    if (src.clamp == 4)
                        v = clamped(v, 4);
                    if (src.absolute)
                        v = absolute(v);
                    if (src.clamp && src.clamp != 4)
                        v = clamped(v, src.clamp);
                    s[n][c] = src.negate ? -v : v;
                }
            };
            const auto condition = [&](int c) {
                return op.condition == 7 ? LaneMask{} - 1
                    : test(op.condition, cc[op.condition_register][op.condition_swizzle[c]]);
            };
            const auto any_condition = [&] {
                return condition(0) | condition(1) | condition(2) | condition(3);
            };

            if (op.opcode >= op_brk) {
                const LaneMask taken = active & any_condition();
                if (op.opcode == op_brk) {
                    active &= ~taken;
                } else if (op.opcode == op_ret) {
                    /* Finished lanes stay off in every enclosing scope. */
                    active &= ~taken;
                    for (int i = 0; i < depth; ++i) {
                        scopes[i].outer &= ~taken;
                        scopes[i].other &= ~taken;
                    }
                    if (!depth && !any(active))
                        return;
                } else if (depth < 16) {
                    const bool loop = op.opcode != op_ife;
                    scopes[depth++] = {op.else_index, op.end_index, static_cast<uint32_t>(pc + 1),
                                       op.repeat, active, active & ~taken, loop};
                    active = loop && !op.repeat ? LaneMask{} : taken;
                    /* Most branches test a constant, so whole bodies drop out. */
                    if (!any(active))
                        pc = (loop ? op.end_index : op.else_index) - 1;
                }
                continue;
            }

            Lanes d[4];
            const auto all = [&](const Lanes &v) { d[0] = d[1] = d[2] = d[3] = v; };
#define EACH(expression) for (int c = 0; c < 4; ++c) d[c] = (expression)
            switch (op.opcode) {
            case op_nop: case op_fenct: case op_fencb: continue;
            case op_kil: block.alive &= ~(active & any_condition()); continue;
            case op_mov: load(0); EACH(s[0][c]); break;
            case op_mul: load(0); load(1); EACH(s[0][c] * s[1][c]); break;
            case op_add: load(0); load(1); EACH(s[0][c] + s[1][c]); break;
            case op_mad: load(0); load(1); load(2); EACH(s[0][c] * s[1][c] + s[2][c]); break;
            case op_dp2: load(0); load(1); all(s[0][0] * s[1][0] + s[0][1] * s[1][1]); break;
            case op_dp2a: load(0); load(1); load(2);
                all(s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[2][0]); break;
            case op_dp3: load(0); load(1);
                all(s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[0][2] * s[1][2]); break;
            case op_dp4: load(0); load(1);
                all(s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[0][2] * s[1][2] + s[0][3] * s[1][3]); break;
            case op_dst: load(0); load(1);
                d[0] = splat(1); d[1] = s[0][1] * s[1][1]; d[2] = s[0][2]; d[3] = s[1][3]; break;
            case op_min: load(0); load(1); EACH(low(s[0][c], s[1][c])); break;
            case op_max: load(0); load(1); EACH(high(s[0][c], s[1][c])); break;
            case op_slt: load(0); load(1); EACH(truth(s[0][c] < s[1][c])); break;
            case op_sge: load(0); load(1); EACH(truth(s[0][c] >= s[1][c])); break;
            case op_sle: load(0); load(1); EACH(truth(s[0][c] <= s[1][c])); break;
            case op_sgt: load(0); load(1); EACH(truth(s[0][c] > s[1][c])); break;
            case op_sne: load(0); load(1); EACH(truth(s[0][c] != s[1][c])); break;
            case op_seq: load(0); load(1); EACH(truth(s[0][c] == s[1][c])); break;
            case op_str: all(splat(1)); break;
            case op_sfl: all(Lanes{}); break;
            case op_frc: load(0); EACH(s[0][c] - floored(s[0][c])); break;
            case op_flr: load(0); EACH(floored(s[0][c])); break;
            case op_ddx: load(0);
                for (int c = 0; c < 4; ++c)
                    for (int i = 0; i < lanes; i += 2)
                        d[c][i] = d[c][i + 1] = s[0][c][i + 1] - s[0][c][i];
                break;
            case op_ddy: load(0);
                for (int c = 0; c < 4; ++c)
                    for (int i = 0; i < 4; ++i)
                        d[c][i] = d[c][i + 4] = s[0][c][i + 4] - s[0][c][i];
                break;
            case op_tex: load(0);
                sampler.sample(op.texture, s[0], TextureSampler::Lod::derivative, Lanes{}, d); break;
            case op_txp: load(0);
                for (int c = 0; c < 3; ++c) s[0][c] /= s[0][3];
                sampler.sample(op.texture, s[0], TextureSampler::Lod::derivative, Lanes{}, d); break;
            case op_txd: load(0); /* explicit gradients are approximated by the implicit ones */
                sampler.sample(op.texture, s[0], TextureSampler::Lod::derivative, Lanes{}, d); break;
            case op_txb: load(0);
                sampler.sample(op.texture, s[0], TextureSampler::Lod::bias, s[0][3], d); break;
            case op_txl: load(0); load(1);
                sampler.sample(op.texture, s[0], TextureSampler::Lod::absolute, s[1][0], d); break;
            case op_rcp: load(0); all(1.0f / s[0][0]); break;
            case op_rsq: load(0);
                all(per_lane(s[0][0], [](float v) { return 1.0f / std::sqrt(std::fabs(v)); })); break;
            case op_ex2: load(0); all(per_lane(s[0][0], [](float v) { return std::exp2(v); })); break;
            case op_lg2: load(0); all(per_lane(s[0][0], [](float v) { return std::log2(v); })); break;
            case op_sin: load(0); all(per_lane(s[0][0], [](float v) { return std::sin(v); })); break;
            case op_cos: load(0); all(per_lane(s[0][0], [](float v) { return std::cos(v); })); break;
            case op_pow: load(0); load(1);
                for (int i = 0; i < lanes; ++i) d[0][i] = std::pow(s[0][0][i], s[1][0][i]);
                all(Lanes(d[0])); break;
            case op_lit: case op_lif: load(0);
                for (int i = 0; i < lanes; ++i) {
                    float in[4], out[4];
                    for (int c = 0; c < 4; ++c) in[c] = s[0][c][i];
                    if (op.opcode == op_lit) {
                        lit(in, out);
                    } else {
                        out[0] = out[3] = 1;
                        out[1] = std::max(in[1], 0.0f);
                        out[2] = in[1] > 0 ? std::exp2(in[3]) : 0;
                    }
                    for (int c = 0; c < 4; ++c) d[c][i] = out[c];
                }
                break;
            case op_lrp: load(0); load(1); load(2);
                EACH(s[0][c] * (s[1][c] - s[2][c]) + s[2][c]); break;
            case op_refl: {
                load(0); load(1);
                const Lanes nn = s[0][0] * s[0][0] + s[0][1] * s[0][1] + s[0][2] * s[0][2];
                const Lanes ni = s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[0][2] * s[1][2];
                EACH(2.0f * ni / nn * s[0][c] - s[1][c]);
                break;
            }
            case op_nrm: {
                load(0);
                const Lanes square = s[0][0] * s[0][0] + s[0][1] * s[0][1] + s[0][2] * s[0][2];
                const Lanes inverse = per_lane(square, [](float v) { return v > 0 ? 1.0f / std::sqrt(v) : 1.0f; });
                EACH(s[0][c] * inverse);
                break;
            }
            case op_div: load(0); load(1); EACH(s[0][c] / s[1][0]); break;
            case op_divsq: {
                load(0); load(1);
                const Lanes inverse = per_lane(s[1][0], [](float v) { return 1.0f / std::sqrt(std::fabs(v)); });
                EACH(select(s[0][c] == 0.0f, Lanes{}, s[0][c] * inverse));
                break;
            }
            case op_pk2: load(0); all(pack(s[0], 2, 16, to_half)); break;
            case op_up2: load(0); unpack(s[0][0], 2, 16, from_half, d); break;
            case op_pk16: load(0);
                all(pack(s[0], 2, 16, [](float v) { return rounded(v, 0, 65535); })); break;
            case op_up16: load(0);
                unpack(s[0][0], 2, 16, [](uint32_t v) { return static_cast<float>(v) / 65535; }, d); break;
            case op_pk4: load(0);
                all(pack(s[0], 4, 8, [](float v) { return rounded(v, -1, 127); })); break;
            case op_up4: load(0);
                unpack(s[0][0], 4, 8, [](uint32_t v) {
                    return std::max(static_cast<float>(static_cast<int8_t>(v)) / 127, -1.0f); }, d); break;
            case op_pkb: case op_pkg: load(0);
                all(pack(s[0], 4, 8, [](float v) { return rounded(v, 0, 255); })); break;
            case op_upb: case op_upg: load(0);
                unpack(s[0][0], 4, 8, [](uint32_t v) { return static_cast<float>(v) / 255; }, d); break;
            default: {
                static bool reported[64];
                if (!reported[op.opcode & 63]) {
                    reported[op.opcode & 63] = true;
                    std::fprintf(stderr, "[RSX] fragment opcode 0x%02x is not implemented\n", op.opcode);
                }
                continue;
            }
            }
#undef EACH
            if (op.expand && program.textures)
                for (auto &v : d)
                    v = v * 2.0f - 1.0f;

            Lanes *target = op.half ? block.half[op.dst] : block.full[op.dst];
            const bool everywhere = op.condition == 7 && !depth;
            for (int c = 0; c < 4; ++c) {
                if (!(op.mask >> c & 1))
                    continue;
                Lanes v = d[c];
                if (op.scale != 1.0f)
                    v = v * op.scale;
                if (op.saturate)
                    v = clamped(v, 4);
                else if (op.clamp)
                    v = clamped(v, op.clamp);
                d[c] = v;
            }
            for (int c = 0; c < 4; ++c) {
                if (!(op.mask >> c & 1))
                    continue;
                const LaneMask write = everywhere ? LaneMask{} - 1 : active & condition(c);
                if (!op.no_dst)
                    target[c] = everywhere ? d[c] : select(write, d[c], target[c]);
                s[0][c] = select(write, op.no_dst ? d[c] : target[c], cc[op.condition_update][c]);
            }
            if (op.set_condition)
                for (int c = 0; c < 4; ++c)
                    if (op.mask >> c & 1)
                        cc[op.condition_update][c] = s[0][c];
        }
    }
}

}

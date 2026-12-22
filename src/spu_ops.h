#ifndef PS3_SPU_OPS_H
#define PS3_SPU_OPS_H

#include "spu_core.h"

#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__SSE__)
#include <immintrin.h>
#endif

/* The SPU instruction set. The interpreter (spu_core.cpp) and the code that tools/spu_lift.py
 * generates share it, and the tool reads the two lists below. */

/* X(name, operand form, opcode bits, opcode) */
#define SPU_OPCODES(X) \
    /* 4-bit opcodes, four registers */ \
    X(selb, rrr, 4, 0x8) X(shufb, rrr, 4, 0xb) X(mpya, rrr, 4, 0xc) X(fnms, rrr, 4, 0xd) \
    X(fma, rrr, 4, 0xe) X(fms, rrr, 4, 0xf) \
    /* 7-bit opcodes, 18-bit immediate */ \
    X(ila, i18, 7, 0x21) X(nop, i18, 7, 0x08) X(nop, i18, 7, 0x09) /* hbra, hbrr */ \
    /* 9-bit opcodes, 16-bit immediate */ \
    X(brz, rel, 9, 0x040) X(stqa, abs, 9, 0x041) X(brnz, rel, 9, 0x042) X(brhz, rel, 9, 0x044) \
    X(brhnz, rel, 9, 0x046) X(stqa, rel, 9, 0x047) X(br, abs, 9, 0x060) X(lqa, abs, 9, 0x061) \
    X(brsl, abs, 9, 0x062) X(br, rel, 9, 0x064) X(fsmbi, i16, 9, 0x065) X(brsl, rel, 9, 0x066) \
    X(lqa, rel, 9, 0x067) X(il, i16, 9, 0x081) X(ilhu, i16, 9, 0x082) X(ilh, i16, 9, 0x083) \
    X(iohl, i16, 9, 0x0c1) \
    /* 8-bit opcodes, 10-bit immediate */ \
    X(ori, i10, 8, 0x04) X(orhi, i10, 8, 0x05) X(orbi, i10, 8, 0x06) X(sfi, i10, 8, 0x0c) \
    X(sfhi, i10, 8, 0x0d) X(andi, i10, 8, 0x14) X(andhi, i10, 8, 0x15) X(andbi, i10, 8, 0x16) \
    X(ai, i10, 8, 0x1c) X(ahi, i10, 8, 0x1d) X(stqd, i10, 8, 0x24) X(lqd, i10, 8, 0x34) \
    X(xori, i10, 8, 0x44) X(xorhi, i10, 8, 0x45) X(xorbi, i10, 8, 0x46) X(cgti, i10, 8, 0x4c) \
    X(cgthi, i10, 8, 0x4d) X(cgtbi, i10, 8, 0x4e) X(hgti, i10, 8, 0x4f) X(clgti, i10, 8, 0x5c) \
    X(clgthi, i10, 8, 0x5d) X(clgtbi, i10, 8, 0x5e) X(hlgti, i10, 8, 0x5f) X(mpyi, i10, 8, 0x74) \
    X(mpyui, i10, 8, 0x75) X(ceqi, i10, 8, 0x7c) X(ceqhi, i10, 8, 0x7d) X(ceqbi, i10, 8, 0x7e) \
    X(heqi, i10, 8, 0x7f) \
    /* 10-bit opcodes, 8-bit scale */ \
    X(cflts, i8, 10, 0x1d8) X(cfltu, i8, 10, 0x1d9) X(csflt, i8, 10, 0x1da) X(cuflt, i8, 10, 0x1db) \
    /* 11-bit opcodes, two registers or 7-bit immediate */ \
    X(stop, i7, 11, 0x000) X(nop, i7, 11, 0x001) X(nop, i7, 11, 0x002) X(nop, i7, 11, 0x003) \
    X(mfspr, i7, 11, 0x00c) X(rdch, i7, 11, 0x00d) X(rchcnt, i7, 11, 0x00f) X(sf, i7, 11, 0x040) \
    X(or, i7, 11, 0x041) X(bg, i7, 11, 0x042) X(sfh, i7, 11, 0x048) X(nor, i7, 11, 0x049) \
    X(absdb, i7, 11, 0x053) X(rot, i7, 11, 0x058) X(rotm, i7, 11, 0x059) X(rotma, i7, 11, 0x05a) \
    X(shl, i7, 11, 0x05b) X(roth, i7, 11, 0x05c) X(rothm, i7, 11, 0x05d) X(rotmah, i7, 11, 0x05e) \
    X(shlh, i7, 11, 0x05f) X(roti, i7, 11, 0x078) X(rotmi, i7, 11, 0x079) X(rotmai, i7, 11, 0x07a) \
    X(shli, i7, 11, 0x07b) X(rothi, i7, 11, 0x07c) X(rothmi, i7, 11, 0x07d) X(rotmahi, i7, 11, 0x07e) \
    X(shlhi, i7, 11, 0x07f) X(a, i7, 11, 0x0c0) X(and, i7, 11, 0x0c1) X(cg, i7, 11, 0x0c2) \
    X(ah, i7, 11, 0x0c8) X(nand, i7, 11, 0x0c9) X(avgb, i7, 11, 0x0d3) X(nop, i7, 11, 0x10c) \
    X(wrch, i7, 11, 0x10d) X(biz, i7, 11, 0x128) X(binz, i7, 11, 0x129) X(bihz, i7, 11, 0x12a) \
    X(bihnz, i7, 11, 0x12b) X(stop, i7, 11, 0x140) X(stqx, i7, 11, 0x144) X(bi, i7, 11, 0x1a8) \
    X(bisl, i7, 11, 0x1a9) X(iret, i7, 11, 0x1aa) X(bisled, i7, 11, 0x1ab) X(nop, i7, 11, 0x1ac) \
    X(gb, i7, 11, 0x1b0) X(gbh, i7, 11, 0x1b1) X(gbb, i7, 11, 0x1b2) X(fsm, i7, 11, 0x1b4) \
    X(fsmh, i7, 11, 0x1b5) X(fsmb, i7, 11, 0x1b6) X(frest, i7, 11, 0x1b8) X(frsqest, i7, 11, 0x1b9) \
    X(lqx, i7, 11, 0x1c4) X(rotqbybi, i7, 11, 0x1cc) X(rotqmbybi, i7, 11, 0x1cd) X(shlqbybi, i7, 11, 0x1cf) \
    X(cbx, i7, 11, 0x1d4) X(chx, i7, 11, 0x1d5) X(cwx, i7, 11, 0x1d6) X(cdx, i7, 11, 0x1d7) \
    X(rotqbi, i7, 11, 0x1d8) X(rotqmbi, i7, 11, 0x1d9) X(shlqbi, i7, 11, 0x1db) X(rotqby, i7, 11, 0x1dc) \
    X(rotqmby, i7, 11, 0x1dd) X(shlqby, i7, 11, 0x1df) X(orx, i7, 11, 0x1f0) X(cbd, i7, 11, 0x1f4) \
    X(chd, i7, 11, 0x1f5) X(cwd, i7, 11, 0x1f6) X(cdd, i7, 11, 0x1f7) X(rotqbii, i7, 11, 0x1f8) \
    X(rotqmbii, i7, 11, 0x1f9) X(shlqbii, i7, 11, 0x1fb) X(rotqbyi, i7, 11, 0x1fc) X(rotqmbyi, i7, 11, 0x1fd) \
    X(shlqbyi, i7, 11, 0x1ff) X(nop, i7, 11, 0x201) X(cgt, i7, 11, 0x240) X(xor, i7, 11, 0x241) \
    X(cgth, i7, 11, 0x248) X(eqv, i7, 11, 0x249) X(cgtb, i7, 11, 0x250) X(sumb, i7, 11, 0x253) \
    X(hgt, i7, 11, 0x258) X(clz, i7, 11, 0x2a5) X(xswd, i7, 11, 0x2a6) X(xshw, i7, 11, 0x2ae) \
    X(cntb, i7, 11, 0x2b4) X(xsbh, i7, 11, 0x2b6) X(clgt, i7, 11, 0x2c0) X(andc, i7, 11, 0x2c1) \
    X(fcgt, i7, 11, 0x2c2) X(fa, i7, 11, 0x2c4) X(fs, i7, 11, 0x2c5) X(fm, i7, 11, 0x2c6) \
    X(clgth, i7, 11, 0x2c8) X(orc, i7, 11, 0x2c9) X(fcmgt, i7, 11, 0x2ca) X(dfa, i7, 11, 0x2cc) \
    X(dfs, i7, 11, 0x2cd) X(dfm, i7, 11, 0x2ce) X(clgtb, i7, 11, 0x2d0) X(hlgt, i7, 11, 0x2d8) \
    X(addx, i7, 11, 0x340) X(sfx, i7, 11, 0x341) X(cgx, i7, 11, 0x342) X(bgx, i7, 11, 0x343) \
    X(mpyhha, i7, 11, 0x346) X(mpyhhau, i7, 11, 0x34e) X(dfma, i7, 11, 0x35c) X(dfms, i7, 11, 0x35d) \
    X(dfnms, i7, 11, 0x35e) X(dfnma, i7, 11, 0x35f) X(fscrrd, i7, 11, 0x398) X(fesd, i7, 11, 0x3b8) \
    X(frds, i7, 11, 0x3b9) X(nop, i7, 11, 0x3ba) X(ceq, i7, 11, 0x3c0) X(fceq, i7, 11, 0x3c2) \
    X(mpy, i7, 11, 0x3c4) X(mpyh, i7, 11, 0x3c5) X(mpyhh, i7, 11, 0x3c6) X(mpys, i7, 11, 0x3c7) \
    X(ceqh, i7, 11, 0x3c8) X(fcmeq, i7, 11, 0x3ca) X(mpyu, i7, 11, 0x3cc) X(mpyhhu, i7, 11, 0x3ce) \
    X(ceqb, i7, 11, 0x3d0) X(fi, i7, 11, 0x3d4) X(heq, i7, 11, 0x3d8)

/* Instructions that only compute rt, with what they take in order: registers a, b, c, the old t,
 * and the immediate i. Each has a function op_NAME below. */
#define SPU_PURE(X) \
    X(selb, abc) X(shufb, abc) X(mpya, abc) X(fma, abc) X(fms, abc) X(fnms, abc) X(ila, i) X(il, i) X(ilhu, i) \
    X(ilh, i) X(iohl, ti) X(cbd, ai) X(chd, ai) X(cwd, ai) X(cdd, ai) X(cbx, ab) X(chx, ab) X(cwx, ab) \
    X(cdx, ab) X(a, ab) X(ai, ai) X(sf, ab) X(sfi, ai) X(ah, ab) X(ahi, ai) X(sfh, ab) X(sfhi, ai) X(addx, abt) \
    X(sfx, abt) X(cg, ab) X(bg, ab) X(mpy, ab) X(mpyi, ai) X(mpyu, ab) X(mpyui, ai) X(mpyh, ab) X(mpys, ab) \
    X(mpyhh, ab) X(mpyhhu, ab) X(mpyhha, abt) X(mpyhhau, abt) X(clz, a) X(xsbh, a) X(xshw, a) X(xswd, a) \
    X(and, ab) X(or, ab) X(xor, ab) X(nand, ab) X(nor, ab) X(andc, ab) X(orc, ab) X(eqv, ab) X(andi, ai) \
    X(ori, ai) X(xori, ai) X(andhi, ai) X(orhi, ai) X(xorhi, ai) X(andbi, ai) X(orbi, ai) X(xorbi, ai) \
    X(shl, ab) X(shli, ai) X(rot, ab) X(roti, ai) X(rotm, ab) X(rotmi, ai) X(rotma, ab) X(rotmai, ai) \
    X(shlh, ab) X(shlhi, ai) X(roth, ab) X(rothi, ai) X(rothm, ab) X(rothmi, ai) X(rotmah, ab) X(rotmahi, ai) \
    X(shlqby, ab) X(shlqbyi, ai) X(shlqbybi, ab) X(shlqbi, ab) X(shlqbii, ai) X(rotqby, ab) X(rotqbyi, ai) \
    X(rotqbybi, ab) X(rotqbi, ab) X(rotqbii, ai) X(rotqmby, ab) X(rotqmbyi, ai) X(rotqmbybi, ab) X(rotqmbi, ab) \
    X(rotqmbii, ai) X(fsm, a) X(fsmh, a) X(ceq, ab) X(ceqi, ai) X(ceqh, ab) X(ceqhi, ai) X(ceqb, ab) \
    X(ceqbi, ai) X(cgt, ab) X(cgti, ai) X(cgth, ab) X(cgthi, ai) X(cgtb, ab) X(cgtbi, ai) X(clgt, ab) \
    X(clgti, ai) X(clgth, ab) X(clgthi, ai) X(clgtb, ab) X(clgtbi, ai) X(fa, ab) X(fs, ab) X(fm, ab) X(fceq, ab) \
    X(fcgt, ab) X(fcmeq, ab) X(fcmgt, ab) X(frest, a) X(frsqest, a) X(fi, b) X(fesd, a) X(frds, a) X(dfa, ab) \
    X(dfs, ab) X(dfm, ab) X(fscrrd, none) X(mfspr, none) X(fsmbi, i) X(fsmb, a) X(cgx, abt) X(bgx, abt) \
    X(cntb, a) X(avgb, ab) X(absdb, ab) X(sumb, ab) X(orx, a) X(gb, a) X(gbh, a) X(gbb, a) X(csflt, ai) \
    X(cuflt, ai) X(cflts, ai) X(cfltu, ai) X(dfma, abt) X(dfms, abt) X(dfnms, abt) X(dfnma, abt)

namespace spu {

using Register = SpuCore::Register;
using U8 = Register::U8;
using S8 = Register::S8;
using U16 = Register::U16;
using S16 = Register::S16;
using U32 = Register::U32;
using S32 = Register::S32;
using U64 = Register::U64;
using S64 = Register::S64;
using F32 = Register::F32;
using F64 = Register::F64;

template <typename To, typename From> inline To as(From v) { return reinterpret_cast<To>(v); }

inline U32 splat(uint32_t v) { return U32{} + v; }
inline U16 splat16(uint32_t v) { return U16{} + static_cast<uint16_t>(v); }
inline U8 splat8(uint32_t v) { return U8{} + static_cast<uint8_t>(v); }

/* Shifts of a whole register. Left is towards lane 3. */
#if defined(__SSSE3__)
struct Slide {
    alignas(16) uint8_t shift[80], rotate[32];
};
inline constexpr Slide slide = [] {
    Slide t{};
    for (int i = 0; i < 80; ++i)
        t.shift[i] = static_cast<uint8_t>(i >= 32 && i < 48 ? i - 32 : 0x80);
    for (int i = 0; i < 32; ++i)
        t.rotate[i] = i & 15;
    return t;
}();
inline U32 pick_bytes(U32 v, const uint8_t *control)
{
    return as<U32>(_mm_shuffle_epi8(as<__m128i>(v), _mm_loadu_si128(reinterpret_cast<const __m128i *>(control))));
}
inline U32 bytes_left(U32 v, uint32_t count) { return pick_bytes(v, slide.shift + 32 - count); }   /* count < 32 */
inline U32 bytes_right(U32 v, uint32_t count) { return pick_bytes(v, slide.shift + 32 + count); }  /* count < 32 */
inline U32 bytes_around(U32 v, uint32_t count) { return pick_bytes(v, slide.rotate + 16 - count); } /* count < 16 */
/* By 0 to 7 bits. */
inline U32 bits_left(U32 v, uint32_t count)
{
    const auto x = as<__m128i>(v), low = _mm_slli_si128(x, 8);
    const auto n = static_cast<int>(count);
    return as<U32>(_mm_or_si128(_mm_sll_epi64(x, _mm_cvtsi32_si128(n)), _mm_srl_epi64(low, _mm_cvtsi32_si128(64 - n))));
}
inline U32 bits_right(U32 v, uint32_t count)
{
    const auto x = as<__m128i>(v), high = _mm_srli_si128(x, 8);
    const auto n = static_cast<int>(count);
    return as<U32>(_mm_or_si128(_mm_srl_epi64(x, _mm_cvtsi32_si128(n)), _mm_sll_epi64(high, _mm_cvtsi32_si128(64 - n))));
}
inline U32 bits_around(U32 v, uint32_t count)
{
    const auto x = as<__m128i>(v), other = _mm_shuffle_epi32(x, 0x4e);
    const auto n = static_cast<int>(count);
    return as<U32>(_mm_or_si128(_mm_sll_epi64(x, _mm_cvtsi32_si128(n)), _mm_srl_epi64(other, _mm_cvtsi32_si128(64 - n))));
}
#else
inline unsigned __int128 whole(U32 v) { return static_cast<unsigned __int128>(as<U64>(v)[1]) << 64 | as<U64>(v)[0]; }
inline U32 from_whole(unsigned __int128 v) { return as<U32>(U64{static_cast<uint64_t>(v), static_cast<uint64_t>(v >> 64)}); }
inline U32 bits_left(U32 v, uint32_t bits) { return from_whole(bits < 128 ? whole(v) << bits : 0); }
inline U32 bits_right(U32 v, uint32_t bits) { return from_whole(bits < 128 ? whole(v) >> bits : 0); }
inline U32 bits_around(U32 v, uint32_t bits) { return bits ? bits_left(v, bits) | bits_right(v, 128 - bits) : v; }
inline U32 bytes_left(U32 v, uint32_t count) { return bits_left(v, count * 8); }
inline U32 bytes_right(U32 v, uint32_t count) { return bits_right(v, count * 8); }
inline U32 bytes_around(U32 v, uint32_t count) { return bits_around(v, count * 8); }
#endif

/* The preferred word in every lane. */
inline U32 preferred(U32 v)
{
#if defined(__SSE2__)
    return as<U32>(_mm_shuffle_epi32(as<__m128i>(v), 0xff));
#else
    return splat(v[3]);
#endif
}

/* The shuffle control that inserts an element of 1 << log bytes into a register. */
struct InsertMasks {
    alignas(16) uint8_t mask[4][16][16];
};
inline constexpr InsertMasks insert_masks = [] {
    InsertMasks t{};
    for (uint32_t log = 0; log < 4; ++log)
        for (uint32_t address = 0; address < 16; ++address) {
            const uint32_t size = 1u << log, at = address & ~(size - 1), first = log == 0 ? 3 : log == 1 ? 2 : 0;
            for (uint32_t i = 0; i < 16; ++i)
                t.mask[log][address][15 - i] = static_cast<uint8_t>(i - at < size ? first + i - at : 16 + i);
        }
    return t;
}();
inline U32 insert_mask(uint32_t address, uint32_t log)
{
    U32 mask;
    std::memcpy(&mask, insert_masks.mask[log][address & 15], 16);
    return mask;
}
inline U8 shuffle(U8 a, U8 b, U8 control)
{
#if defined(__SSE4_1__)
    /* A set top bit gives zero, and bit 4 picks the source. */
    const auto c = as<__m128i>(control);
    const __m128i index = _mm_xor_si128(c, _mm_set1_epi8(15));
    const __m128i data = _mm_blendv_epi8(_mm_shuffle_epi8(as<__m128i>(a), index), _mm_shuffle_epi8(as<__m128i>(b), index),
                                         _mm_slli_epi16(c, 3));
    /* Controls from 0xc0 give 0xff, and from 0xe0 0x80. */
    const __m128i ones = _mm_cmpgt_epi8(_mm_set1_epi8(-32), c), top = _mm_cmpgt_epi8(_mm_setzero_si128(), c);
    const __m128i from_c0 = _mm_cmpeq_epi8(_mm_max_epu8(c, _mm_set1_epi8(-64)), c);
    const __m128i constant = _mm_and_si128(from_c0, _mm_or_si128(_mm_set1_epi8(-128), ones));
    return as<U8>(_mm_or_si128(_mm_andnot_si128(top, data), constant));
#else
    U8 out;
    for (int i = 0; i < 16; ++i) {
        const uint8_t c = control[i];
        out[i] = c >= 0xe0 ? 0x80 : c >= 0xc0 ? 0xff : c >= 0x80 ? 0 : c & 16 ? b[15 - (c & 15)] : a[15 - (c & 15)];
    }
    return out;
#endif
}

/* shufb with a control from insert_mask: put the element of a into b. */
inline U32 insert(U32 a, U32 b, U32 control)
{
#if defined(__SSE4_1__)
    const auto c = as<__m128i>(control);
    const __m128i moved = _mm_shuffle_epi8(as<__m128i>(a), _mm_xor_si128(c, _mm_set1_epi8(15)));
    return as<U32>(_mm_blendv_epi8(moved, as<__m128i>(b), _mm_slli_epi16(c, 3)));
#else
    return as<U32>(shuffle(as<U8>(a), as<U8>(b), as<U8>(control)));
#endif
}

/* SPU single precision has no infinities or NaNs: results saturate. */
inline F32 saturate(F32 v)
{
#if defined(__SSE__)
    return as<F32>(_mm_max_ps(_mm_min_ps(as<__m128>(v), _mm_set1_ps(FLT_MAX)), _mm_set1_ps(-FLT_MAX)));
#else
    for (int i = 0; i < 4; ++i)
        v[i] = std::fmax(std::fmin(v[i], FLT_MAX), -FLT_MAX);
    return v;
#endif
}

/* a * b + c with a single rounding. */
inline F32 multiply_add(F32 a, F32 b, F32 c)
{
#if defined(__FMA__)
    return as<F32>(_mm_fmadd_ps(as<__m128>(a), as<__m128>(b), as<__m128>(c)));
#else
    for (int i = 0; i < 4; ++i)
        a[i] = static_cast<float>(static_cast<double>(a[i]) * b[i] + c[i]);
    return a;
#endif
}

template <typename Function> inline U32 each_word(U32 a, Function function)
{
    for (int i = 0; i < 4; ++i)
        a[i] = function(a[i]);
    return a;
}

inline F32 absolute(F32 v) { return as<F32>(as<U32>(v) & 0x7fffffffu); }

inline U32 select_words(S32 mask, U32 a, U32 b) { return (as<U32>(mask) & a) | (~as<U32>(mask) & b); }
inline U16 select_halves(S16 mask, U16 a, U16 b) { return (as<U16>(mask) & a) | (~as<U16>(mask) & b); }

inline U32 shift_words_left(U32 v, U32 count) { return select_words(count < 32u, v << (count & 31u), U32{}); }
inline U32 shift_words_right(U32 v, U32 count) { return select_words(count < 32u, v >> (count & 31u), U32{}); }
inline U32 shift_words_arithmetic(U32 v, U32 count)
{
    return as<U32>(as<S32>(v) >> as<S32>(select_words(count < 32u, count, splat(31))));
}
inline U32 rotate_words(U32 v, U32 count) { count &= 31u; return v << count | v >> ((32u - count) & 31u); }
inline U16 shift_halves_left(U16 v, U16 count)
{
    return select_halves(count < splat16(16), v << (count & splat16(15)), U16{});
}
inline U16 shift_halves_right(U16 v, U16 count)
{
    return select_halves(count < splat16(16), v >> (count & splat16(15)), U16{});
}
inline U16 shift_halves_arithmetic(U16 v, U16 count)
{
    return as<U16>(as<S16>(v)
                                 >> as<S16>(select_halves(count < splat16(16), count, splat16(15))));
}
inline U16 rotate_halves(U16 v, U16 count)
{
    count &= splat16(15);
    return v << count | v >> ((splat16(16) - count) & splat16(15));
}

inline S32 low_signed(U32 v) { return as<S32>(v << 16) >> 16; }
inline S32 high_signed(U32 v) { return as<S32>(v) >> 16; }

inline F32 square_root(F32 v)
{
#if defined(__SSE__)
    return as<F32>(_mm_sqrt_ps(as<__m128>(v)));
#else
    for (int i = 0; i < 4; ++i)
        v[i] = std::sqrt(v[i]);
    return v;
#endif
}

inline U32 byte_mask(uint32_t bits)
{
#if defined(__SSSE3__)
    const __m128i spread = _mm_shuffle_epi8(_mm_cvtsi32_si128(static_cast<int>(bits)), _mm_setr_epi32(0, 0, 0x01010101, 0x01010101));
    const __m128i each = _mm_set1_epi64x(INT64_C(-0x7fbfdfeff7fbfdff));
    return as<U32>(_mm_cmpeq_epi8(_mm_and_si128(spread, each), each));
#else
    U8 mask{};
    for (int i = 0; i < 16; ++i)
        mask[i] = bits >> i & 1 ? 0xff : 0;
    return as<U32>(mask);
#endif
}

/* Bit 0 of every element, as a number. */
template <typename Vector> inline uint32_t low_bits(Vector v)
{
#if defined(__SSE2__)
    if constexpr (sizeof v[0] == 1)
        return static_cast<uint32_t>(_mm_movemask_epi8(_mm_slli_epi16(as<__m128i>(v), 7)));
    else if constexpr (sizeof v[0] == 2)
        return static_cast<uint32_t>(_mm_movemask_epi8(_mm_packs_epi16(_mm_slli_epi16(as<__m128i>(v), 15), _mm_setzero_si128())));
    else
        return static_cast<uint32_t>(_mm_movemask_ps(as<__m128>(_mm_slli_epi32(as<__m128i>(v), 31))));
#else
    uint32_t bits = 0;
    for (uint32_t i = 0; i < 16 / sizeof v[0]; ++i)
        bits |= static_cast<uint32_t>(v[i] & 1) << i;
    return bits;
#endif
}

inline U32 sum_bytes(U32 v)
{
    v = (v & 0x00ff00ffu) + ((v >> 8) & 0x00ff00ffu);
    return (v + (v >> 16)) & 0xffffu;
}

/* An integer times 2 to the exponent (-155 to 100). */
inline F32 to_float(U32 v, bool is_signed, int exponent)
{
#if defined(__SSE2__)
    if (exponent >= -126) {
        const auto x = as<__m128i>(v);
        const __m128 whole = is_signed ? _mm_cvtepi32_ps(x)
            : _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_srli_epi32(x, 16)), _mm_set1_ps(65536)),
                         _mm_cvtepi32_ps(_mm_and_si128(x, _mm_set1_epi32(0xffff))));
        const float scale = std::bit_cast<float>(static_cast<uint32_t>(exponent + 127) << 23);
        return saturate(as<F32>(_mm_mul_ps(whole, _mm_set1_ps(scale))));
    }
#endif
    const double scale = std::ldexp(1.0, exponent);
    F32 out{};
    for (int i = 0; i < 4; ++i)
        out[i] = static_cast<float>((is_signed ? static_cast<double>(static_cast<int32_t>(v[i])) : static_cast<double>(v[i])) * scale);
    return out;
}

/* A float times 2 to the exponent (-82 to 173), truncated and saturated. */
inline U32 to_word(F32 v, bool is_signed, int exponent)
{
    const double scale = std::ldexp(1.0, exponent);
#if defined(__SSE4_1__)
    if (exponent <= 127) {
        const __m128 x = _mm_mul_ps(as<__m128>(v), _mm_set1_ps(static_cast<float>(scale)));
        if (is_signed) {
            const __m128i over = _mm_castps_si128(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.0f)));
            return as<U32>(_mm_xor_si128(_mm_cvttps_epi32(x), over));
        }
        const __m128 positive = _mm_max_ps(x, _mm_setzero_ps()), half = _mm_set1_ps(2147483648.0f);
        const __m128 big = _mm_cmpge_ps(positive, half);
        const __m128i low = _mm_cvttps_epi32(_mm_sub_ps(positive, _mm_and_ps(big, half)));
        const __m128i over = _mm_castps_si128(_mm_cmpge_ps(positive, _mm_set1_ps(4294967296.0f)));
        return as<U32>(_mm_or_si128(_mm_xor_si128(low, _mm_slli_epi32(_mm_castps_si128(big), 31)), over));
    }
#endif
    U32 out{};
    for (int i = 0; i < 4; ++i) {
        const double x = static_cast<double>(v[i]) * scale;
        if (is_signed)
            out[i] = x >= 2147483647.0 ? 0x7fffffffu : x <= -2147483648.0 ? 0x80000000u
                                                                          : static_cast<uint32_t>(static_cast<int32_t>(x));
        else
            out[i] = x >= 4294967295.0 ? 0xffffffffu : x <= 0 ? 0 : static_cast<uint32_t>(x);
    }
    return out;
}

/* A double operation gives the default NaN, whatever NaNs went in. */
inline U32 quiet(F64 value)
{
    const U64 good = as<U64>(value == value);
    return as<U32>((as<U64>(value) & good) | (~good & 0x7ff8000000000000u));
}

inline U32 double_multiply_add(U32 a, U32 b, U32 t, double sign_ab, double sign_t)
{
    F64 out = as<F64>(t);
    for (int i = 0; i < 2; ++i)
        out[i] = std::fma(sign_ab * as<F64>(a)[i], as<F64>(b)[i], sign_t * out[i]);
    return quiet(out);
}

/* Local store holds big-endian data. */
inline U32 reverse(U32 v)
{
#if defined(__SSSE3__)
    return as<U32>(_mm_shuffle_epi8(as<__m128i>(v), _mm_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0)));
#else
    return as<U32>(U64{__builtin_bswap64(as<U64>(v)[1]), __builtin_bswap64(as<U64>(v)[0])});
#endif
}

inline U32 load_quad(const uint8_t *p)
{
    U32 v;
    std::memcpy(&v, p, 16);
    return reverse(v);
}

inline void store_quad(uint8_t *p, U32 v)
{
    v = reverse(v);
    std::memcpy(p, &v, 16);
}

inline U32 op_selb(U32 a, U32 b, U32 c) { return as<U32>((as<U64>(c) & as<U64>(b)) | (~as<U64>(c) & as<U64>(a))); }
inline U32 op_shufb(U32 a, U32 b, U32 c) { return as<U32>(shuffle(as<U8>(a), as<U8>(b), as<U8>(c))); }
inline U32 op_mpya(U32 a, U32 b, U32 c) { return as<U32>((low_signed(a) * low_signed(b)) + c); }
inline U32 op_fma(U32 a, U32 b, U32 c) { return as<U32>(saturate(multiply_add(as<F32>(a), as<F32>(b), as<F32>(c)))); }
inline U32 op_fms(U32 a, U32 b, U32 c) { return as<U32>(saturate(multiply_add(as<F32>(a), as<F32>(b), -as<F32>(c)))); }
inline U32 op_fnms(U32 a, U32 b, U32 c) { return as<U32>(saturate(multiply_add(-as<F32>(a), as<F32>(b), as<F32>(c)))); }
inline U32 op_ila(int32_t i) { return as<U32>(splat(static_cast<uint32_t>(i))); }
inline U32 op_il(int32_t i) { return as<U32>(splat(static_cast<uint32_t>(i))); }
inline U32 op_ilhu(int32_t i) { return as<U32>(splat(static_cast<uint32_t>(i) << 16)); }
inline U32 op_ilh(int32_t i) { return as<U32>(splat16(static_cast<uint32_t>(i))); }
inline U32 op_iohl(U32 t, int32_t i) { return as<U32>(t | (static_cast<uint32_t>(i) & 0xffff)); }
inline U32 op_cbd(U32 a, int32_t i) { return insert_mask(a[3] + static_cast<uint32_t>(i), 0); }
inline U32 op_chd(U32 a, int32_t i) { return insert_mask(a[3] + static_cast<uint32_t>(i), 1); }
inline U32 op_cwd(U32 a, int32_t i) { return insert_mask(a[3] + static_cast<uint32_t>(i), 2); }
inline U32 op_cdd(U32 a, int32_t i) { return insert_mask(a[3] + static_cast<uint32_t>(i), 3); }
inline U32 op_cbx(U32 a, U32 b) { return insert_mask(a[3] + b[3], 0); }
inline U32 op_chx(U32 a, U32 b) { return insert_mask(a[3] + b[3], 1); }
inline U32 op_cwx(U32 a, U32 b) { return insert_mask(a[3] + b[3], 2); }
inline U32 op_cdx(U32 a, U32 b) { return insert_mask(a[3] + b[3], 3); }
inline U32 op_a(U32 a, U32 b) { return as<U32>(a + b); }
inline U32 op_ai(U32 a, int32_t i) { return as<U32>(a + static_cast<uint32_t>(i)); }
inline U32 op_sf(U32 a, U32 b) { return as<U32>(b - a); }
inline U32 op_sfi(U32 a, int32_t i) { return as<U32>(static_cast<uint32_t>(i) - a); }
inline U32 op_ah(U32 a, U32 b) { return as<U32>(as<U16>(a) + as<U16>(b)); }
inline U32 op_ahi(U32 a, int32_t i) { return as<U32>(as<U16>(a) + splat16(static_cast<uint32_t>(i))); }
inline U32 op_sfh(U32 a, U32 b) { return as<U32>(as<U16>(b) - as<U16>(a)); }
inline U32 op_sfhi(U32 a, int32_t i) { return as<U32>(splat16(static_cast<uint32_t>(i)) - as<U16>(a)); }
inline U32 op_addx(U32 a, U32 b, U32 t) { return as<U32>(a + b + (t & 1u)); }
inline U32 op_sfx(U32 a, U32 b, U32 t) { return as<U32>(b + ~a + (t & 1u)); }
inline U32 op_cg(U32 a, U32 b) { return as<U32>((~a < b) & 1u); }
inline U32 op_bg(U32 a, U32 b) { return as<U32>((a <= b) & 1u); }
inline U32 op_mpy(U32 a, U32 b) { return as<U32>(low_signed(a) * low_signed(b)); }
inline U32 op_mpyi(U32 a, int32_t i) { return as<U32>(low_signed(a) * i); }
inline U32 op_mpyu(U32 a, U32 b) { return as<U32>((a & 0xffffu) * (b & 0xffffu)); }
inline U32 op_mpyui(U32 a, int32_t i) { return as<U32>((a & 0xffffu) * (static_cast<uint32_t>(i) & 0xffff)); }
inline U32 op_mpyh(U32 a, U32 b) { return as<U32>((a >> 16) * (b & 0xffffu) << 16); }
inline U32 op_mpys(U32 a, U32 b) { return as<U32>((low_signed(a) * low_signed(b)) >> 16); }
inline U32 op_mpyhh(U32 a, U32 b) { return as<U32>(high_signed(a) * high_signed(b)); }
inline U32 op_mpyhhu(U32 a, U32 b) { return as<U32>((a >> 16) * (b >> 16)); }
inline U32 op_mpyhha(U32 a, U32 b, U32 t) { return as<U32>((high_signed(a) * high_signed(b)) + t); }
inline U32 op_mpyhhau(U32 a, U32 b, U32 t) { return as<U32>((a >> 16) * (b >> 16) + t); }
inline U32 op_clz(U32 a) { return as<U32>(each_word(a, [](uint32_t v) { return static_cast<uint32_t>(std::countl_zero(v)); })); }
inline U32 op_xsbh(U32 a) { return as<U32>((as<S16>(a) << 8) >> 8); }
inline U32 op_xshw(U32 a) { return as<U32>(low_signed(a)); }
inline U32 op_xswd(U32 a) { return as<U32>((as<S64>(a) << 32) >> 32); }
inline U32 op_and(U32 a, U32 b) { return as<U32>(as<U64>(a) & as<U64>(b)); }
inline U32 op_or(U32 a, U32 b) { return as<U32>(as<U64>(a) | as<U64>(b)); }
inline U32 op_xor(U32 a, U32 b) { return as<U32>(as<U64>(a) ^ as<U64>(b)); }
inline U32 op_nand(U32 a, U32 b) { return as<U32>(~(as<U64>(a) & as<U64>(b))); }
inline U32 op_nor(U32 a, U32 b) { return as<U32>(~(as<U64>(a) | as<U64>(b))); }
inline U32 op_andc(U32 a, U32 b) { return as<U32>(as<U64>(a) & ~as<U64>(b)); }
inline U32 op_orc(U32 a, U32 b) { return as<U32>(as<U64>(a) | ~as<U64>(b)); }
inline U32 op_eqv(U32 a, U32 b) { return as<U32>(~(as<U64>(a) ^ as<U64>(b))); }
inline U32 op_andi(U32 a, int32_t i) { return as<U32>(a & static_cast<uint32_t>(i)); }
inline U32 op_ori(U32 a, int32_t i) { return as<U32>(a | static_cast<uint32_t>(i)); }
inline U32 op_xori(U32 a, int32_t i) { return as<U32>(a ^ static_cast<uint32_t>(i)); }
inline U32 op_andhi(U32 a, int32_t i) { return as<U32>(as<U16>(a) & splat16(static_cast<uint32_t>(i))); }
inline U32 op_orhi(U32 a, int32_t i) { return as<U32>(as<U16>(a) | splat16(static_cast<uint32_t>(i))); }
inline U32 op_xorhi(U32 a, int32_t i) { return as<U32>(as<U16>(a) ^ splat16(static_cast<uint32_t>(i))); }
inline U32 op_andbi(U32 a, int32_t i) { return as<U32>(as<U8>(a) & splat8(static_cast<uint32_t>(i))); }
inline U32 op_orbi(U32 a, int32_t i) { return as<U32>(as<U8>(a) | splat8(static_cast<uint32_t>(i))); }
inline U32 op_xorbi(U32 a, int32_t i) { return as<U32>(as<U8>(a) ^ splat8(static_cast<uint32_t>(i))); }
inline U32 op_shl(U32 a, U32 b) { return as<U32>(shift_words_left(a, b & 63u)); }
inline U32 op_shli(U32 a, int32_t i) { return as<U32>(shift_words_left(a, splat(i & 63))); }
inline U32 op_rot(U32 a, U32 b) { return as<U32>(rotate_words(a, b)); }
inline U32 op_roti(U32 a, int32_t i) { return as<U32>(rotate_words(a, splat(i & 31))); }
inline U32 op_rotm(U32 a, U32 b) { return as<U32>(shift_words_right(a, -b & 63u)); }
inline U32 op_rotmi(U32 a, int32_t i) { return as<U32>(shift_words_right(a, splat(-i & 63))); }
inline U32 op_rotma(U32 a, U32 b) { return as<U32>(shift_words_arithmetic(a, -b & 63u)); }
inline U32 op_rotmai(U32 a, int32_t i) { return as<U32>(shift_words_arithmetic(a, splat(-i & 63))); }
inline U32 op_shlh(U32 a, U32 b) { return as<U32>(shift_halves_left(as<U16>(a), as<U16>(b) & splat16(31))); }
inline U32 op_shlhi(U32 a, int32_t i) { return as<U32>(shift_halves_left(as<U16>(a), splat16(i & 31))); }
inline U32 op_roth(U32 a, U32 b) { return as<U32>(rotate_halves(as<U16>(a), as<U16>(b))); }
inline U32 op_rothi(U32 a, int32_t i) { return as<U32>(rotate_halves(as<U16>(a), splat16(i & 15))); }
inline U32 op_rothm(U32 a, U32 b) { return as<U32>(shift_halves_right(as<U16>(a), -as<U16>(b) & splat16(31))); }
inline U32 op_rothmi(U32 a, int32_t i) { return as<U32>(shift_halves_right(as<U16>(a), splat16(-i & 31))); }
inline U32 op_rotmah(U32 a, U32 b) { return as<U32>(shift_halves_arithmetic(as<U16>(a), -as<U16>(b) & splat16(31))); }
inline U32 op_rotmahi(U32 a, int32_t i) { return as<U32>(shift_halves_arithmetic(as<U16>(a), splat16(-i & 31))); }
inline U32 op_shlqby(U32 a, U32 b) { return bytes_left(a, b[3] & 31); }
inline U32 op_shlqbyi(U32 a, int32_t i) { return bytes_left(a, static_cast<uint32_t>(i & 31)); }
inline U32 op_shlqbybi(U32 a, U32 b) { return bytes_left(a, (b[3] >> 3) & 31); }
inline U32 op_shlqbi(U32 a, U32 b) { return bits_left(a, b[3] & 7); }
inline U32 op_shlqbii(U32 a, int32_t i) { return bits_left(a, static_cast<uint32_t>(i & 7)); }
inline U32 op_rotqby(U32 a, U32 b) { return bytes_around(a, b[3] & 15); }
inline U32 op_rotqbyi(U32 a, int32_t i) { return bytes_around(a, static_cast<uint32_t>(i & 15)); }
inline U32 op_rotqbybi(U32 a, U32 b) { return bytes_around(a, (b[3] >> 3) & 15); }
inline U32 op_rotqbi(U32 a, U32 b) { return bits_around(a, b[3] & 7); }
inline U32 op_rotqbii(U32 a, int32_t i) { return bits_around(a, static_cast<uint32_t>(i & 7)); }
inline U32 op_rotqmby(U32 a, U32 b) { return bytes_right(a, -b[3] & 31); }
inline U32 op_rotqmbyi(U32 a, int32_t i) { return bytes_right(a, static_cast<uint32_t>(-i & 31)); }
inline U32 op_rotqmbybi(U32 a, U32 b) { return bytes_right(a, -(b[3] >> 3) & 31); }
inline U32 op_rotqmbi(U32 a, U32 b) { return bits_right(a, -b[3] & 7); }
inline U32 op_rotqmbii(U32 a, int32_t i) { return bits_right(a, static_cast<uint32_t>(-i & 7)); }
inline U32 op_fsm(U32 a) { return as<U32>((preferred(a) & U32{1, 2, 4, 8}) != 0u); }
inline U32 op_fsmh(U32 a) { return as<U32>((as<U16>((preferred(a) & 0xffffu) * 0x10001u) & U16{1, 2, 4, 8, 16, 32, 64, 128}) != splat16(0)); }
inline U32 op_ceq(U32 a, U32 b) { return as<U32>(a == b); }
inline U32 op_ceqi(U32 a, int32_t i) { return as<U32>(a == static_cast<uint32_t>(i)); }
inline U32 op_ceqh(U32 a, U32 b) { return as<U32>(as<U16>(a) == as<U16>(b)); }
inline U32 op_ceqhi(U32 a, int32_t i) { return as<U32>(as<U16>(a) == splat16(static_cast<uint32_t>(i))); }
inline U32 op_ceqb(U32 a, U32 b) { return as<U32>(as<U8>(a) == as<U8>(b)); }
inline U32 op_ceqbi(U32 a, int32_t i) { return as<U32>(as<U8>(a) == splat8(static_cast<uint32_t>(i))); }
inline U32 op_cgt(U32 a, U32 b) { return as<U32>(as<S32>(a) > as<S32>(b)); }
inline U32 op_cgti(U32 a, int32_t i) { return as<U32>(as<S32>(a) > i); }
inline U32 op_cgth(U32 a, U32 b) { return as<U32>(as<S16>(a) > as<S16>(b)); }
inline U32 op_cgthi(U32 a, int32_t i) { return as<U32>(as<S16>(a) > static_cast<int16_t>(i)); }
inline U32 op_cgtb(U32 a, U32 b) { return as<U32>(as<S8>(a) > as<S8>(b)); }
inline U32 op_cgtbi(U32 a, int32_t i) { return as<U32>(as<S8>(a) > static_cast<int8_t>(i)); }
inline U32 op_clgt(U32 a, U32 b) { return as<U32>(a > b); }
inline U32 op_clgti(U32 a, int32_t i) { return as<U32>(a > static_cast<uint32_t>(i)); }
inline U32 op_clgth(U32 a, U32 b) { return as<U32>(as<U16>(a) > as<U16>(b)); }
inline U32 op_clgthi(U32 a, int32_t i) { return as<U32>(as<U16>(a) > splat16(static_cast<uint32_t>(i))); }
inline U32 op_clgtb(U32 a, U32 b) { return as<U32>(as<U8>(a) > as<U8>(b)); }
inline U32 op_clgtbi(U32 a, int32_t i) { return as<U32>(as<U8>(a) > splat8(static_cast<uint32_t>(i))); }
inline U32 op_fa(U32 a, U32 b) { return as<U32>(saturate(as<F32>(a) + as<F32>(b))); }
inline U32 op_fs(U32 a, U32 b) { return as<U32>(saturate(as<F32>(a) - as<F32>(b))); }
inline U32 op_fm(U32 a, U32 b) { return as<U32>(saturate(as<F32>(a) * as<F32>(b))); }
inline U32 op_fceq(U32 a, U32 b) { return as<U32>(as<F32>(a) == as<F32>(b)); }
inline U32 op_fcgt(U32 a, U32 b) { return as<U32>(as<F32>(a) > as<F32>(b)); }
inline U32 op_fcmeq(U32 a, U32 b) { return as<U32>(absolute(as<F32>(a)) == absolute(as<F32>(b))); }
inline U32 op_fcmgt(U32 a, U32 b) { return as<U32>(absolute(as<F32>(a)) > absolute(as<F32>(b))); }
inline U32 op_frest(U32 a) { return as<U32>(saturate(1.0f / as<F32>(a))); }
inline U32 op_frsqest(U32 a) { return as<U32>(saturate(1.0f / square_root(absolute(as<F32>(a))))); }
inline U32 op_fi(U32 b) { return as<U32>(as<F32>(b)); }
inline U32 op_fesd(U32 a) { return as<U32>((F64{static_cast<double>(as<F32>(a)[1]), static_cast<double>(as<F32>(a)[3])})); }
inline U32 op_frds(U32 a) { return as<U32>((F32{0, static_cast<float>(as<F64>(a)[0]), 0, static_cast<float>(as<F64>(a)[1])})); }
inline U32 op_dfa(U32 a, U32 b) { return quiet(as<F64>(a) + as<F64>(b)); }
inline U32 op_dfs(U32 a, U32 b) { return quiet(as<F64>(a) - as<F64>(b)); }
inline U32 op_dfm(U32 a, U32 b) { return quiet(as<F64>(a) * as<F64>(b)); }
inline U32 op_fscrrd() { return as<U32>(U64{}); }
inline U32 op_mfspr() { return as<U32>(U64{}); }
inline U32 op_fsmbi(int32_t i) { return byte_mask(static_cast<uint32_t>(i)); }
inline U32 op_fsmb(U32 a) { return byte_mask(a[3]); }
inline U32 op_cgx(U32 a, U32 b, U32 t)
{
    const U32 carry = t & 1u, sum = a + b;
    return (as<U32>(sum < a) | as<U32>(sum + carry < sum)) & 1u;
}
inline U32 op_bgx(U32 a, U32 b, U32 t)
{
    const S32 carry = (t & 1u) != 0u;
    return as<U32>((a < b) | (as<S32>(a == b) & carry)) & 1u;
}
inline U32 op_cntb(U32 a)
{
    U8 v = as<U8>(a);
    v -= (v >> 1) & splat8(0x55);
    v = (v & splat8(0x33)) + ((v >> 2) & splat8(0x33));
    return as<U32>((v + (v >> 4)) & splat8(0x0f));
}
inline U32 op_avgb(U32 a, U32 b)
{
    const U8 x = as<U8>(a), y = as<U8>(b);
    return as<U32>((x | y) - ((x ^ y) >> 1));
}
inline U32 op_absdb(U32 a, U32 b)
{
    const U8 x = as<U8>(a), y = as<U8>(b), over = as<U8>(x > y);
    return as<U32>((over & (x - y)) | (~over & (y - x)));
}
inline U32 op_sumb(U32 a, U32 b) { return sum_bytes(b) << 16 | sum_bytes(a); }
inline U32 op_orx(U32 a) { return U32{0, 0, 0, a[0] | a[1] | a[2] | a[3]}; }
inline U32 op_gb(U32 a) { return U32{0, 0, 0, low_bits(a)}; }
inline U32 op_gbh(U32 a) { return U32{0, 0, 0, low_bits(as<U16>(a))}; }
inline U32 op_gbb(U32 a) { return U32{0, 0, 0, low_bits(as<U8>(a))}; }
inline U32 op_csflt(U32 a, int32_t i) { return as<U32>(to_float(a, true, i - 155)); }
inline U32 op_cuflt(U32 a, int32_t i) { return as<U32>(to_float(a, false, i - 155)); }
inline U32 op_cflts(U32 a, int32_t i) { return to_word(as<F32>(a), true, 173 - i); }
inline U32 op_cfltu(U32 a, int32_t i) { return to_word(as<F32>(a), false, 173 - i); }
inline U32 op_dfma(U32 a, U32 b, U32 t) { return double_multiply_add(a, b, t, 1, 1); }
inline U32 op_dfms(U32 a, U32 b, U32 t) { return double_multiply_add(a, b, t, 1, -1); }
inline U32 op_dfnms(U32 a, U32 b, U32 t) { return double_multiply_add(a, b, t, -1, 1); }
inline U32 op_dfnma(U32 a, U32 b, U32 t) { return double_multiply_add(a, b, t, -1, -1); }

}

#endif

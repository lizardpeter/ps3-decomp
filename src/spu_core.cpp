#include "spu_core.h"

#include <array>
#include <bit>
#include <cfenv>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>

#if defined(__SSE__)
#include <immintrin.h>
#endif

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
    X(or_, i7, 11, 0x041) X(bg, i7, 11, 0x042) X(sfh, i7, 11, 0x048) X(nor, i7, 11, 0x049) \
    X(absdb, i7, 11, 0x053) X(rot, i7, 11, 0x058) X(rotm, i7, 11, 0x059) X(rotma, i7, 11, 0x05a) \
    X(shl, i7, 11, 0x05b) X(roth, i7, 11, 0x05c) X(rothm, i7, 11, 0x05d) X(rotmah, i7, 11, 0x05e) \
    X(shlh, i7, 11, 0x05f) X(roti, i7, 11, 0x078) X(rotmi, i7, 11, 0x079) X(rotmai, i7, 11, 0x07a) \
    X(shli, i7, 11, 0x07b) X(rothi, i7, 11, 0x07c) X(rothmi, i7, 11, 0x07d) X(rotmahi, i7, 11, 0x07e) \
    X(shlhi, i7, 11, 0x07f) X(a, i7, 11, 0x0c0) X(and_, i7, 11, 0x0c1) X(cg, i7, 11, 0x0c2) \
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
    X(shlqbyi, i7, 11, 0x1ff) X(nop, i7, 11, 0x201) X(cgt, i7, 11, 0x240) X(xor_, i7, 11, 0x241) \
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

/* Several encodings share a handler, so handlers get their own list. */
#define SPU_HANDLERS(X) \
    X(invalid) X(selb) X(shufb) X(mpya) X(fnms) X(fma) X(fms) X(ila) X(nop) X(brz) X(stqa) X(brnz) X(brhz) \
    X(brhnz) X(br) X(lqa) X(brsl) X(fsmbi) X(il) X(ilhu) X(ilh) X(iohl) X(ori) X(orhi) X(orbi) X(sfi) X(sfhi) \
    X(andi) X(andhi) X(andbi) X(ai) X(ahi) X(stqd) X(lqd) X(xori) X(xorhi) X(xorbi) X(cgti) X(cgthi) X(cgtbi) \
    X(hgti) X(clgti) X(clgthi) X(clgtbi) X(hlgti) X(mpyi) X(mpyui) X(ceqi) X(ceqhi) X(ceqbi) X(heqi) X(cflts) \
    X(cfltu) X(csflt) X(cuflt) X(stop) X(mfspr) X(rdch) X(rchcnt) X(sf) X(or_) X(bg) X(sfh) X(nor) X(absdb) \
    X(rot) X(rotm) X(rotma) X(shl) X(roth) X(rothm) X(rotmah) X(shlh) X(roti) X(rotmi) X(rotmai) X(shli) \
    X(rothi) X(rothmi) X(rotmahi) X(shlhi) X(a) X(and_) X(cg) X(ah) X(nand) X(avgb) X(wrch) X(biz) X(binz) \
    X(bihz) X(bihnz) X(stqx) X(bi) X(bisl) X(iret) X(bisled) X(gb) X(gbh) X(gbb) X(fsm) X(fsmh) X(fsmb) \
    X(frest) X(frsqest) X(lqx) X(rotqbybi) X(rotqmbybi) X(shlqbybi) X(cbx) X(chx) X(cwx) X(cdx) X(rotqbi) \
    X(rotqmbi) X(shlqbi) X(rotqby) X(rotqmby) X(shlqby) X(orx) X(cbd) X(chd) X(cwd) X(cdd) X(rotqbii) \
    X(rotqmbii) X(shlqbii) X(rotqbyi) X(rotqmbyi) X(shlqbyi) X(cgt) X(xor_) X(cgth) X(eqv) X(cgtb) X(sumb) \
    X(hgt) X(clz) X(xswd) X(xshw) X(cntb) X(xsbh) X(clgt) X(andc) X(fcgt) X(fa) X(fs) X(fm) X(clgth) X(orc) \
    X(fcmgt) X(dfa) X(dfs) X(dfm) X(clgtb) X(hlgt) X(addx) X(sfx) X(cgx) X(bgx) X(mpyhha) X(mpyhhau) X(dfma) \
    X(dfms) X(dfnms) X(dfnma) X(fscrrd) X(fesd) X(frds) X(ceq) X(fceq) X(mpy) X(mpyh) X(mpyhh) X(mpys) \
    X(ceqh) X(fcmeq) X(mpyu) X(mpyhhu) X(ceqb) X(fi) X(heq)

struct SpuCore::Decoded {
    uint32_t word;
    int32_t imm;
    uint8_t handler, t, a, b;
    uint8_t c, flags; /* flags: bit 0 enables interrupts, bit 1 disables them */
};

namespace {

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

enum Handler : uint8_t {
#define X(name) h_##name,
    SPU_HANDLERS(X)
#undef X
};

enum class Form : uint8_t { rrr, i18, rel, abs, i16, i10, i8, i7 };

struct Encoding {
    uint8_t handler;
    Form form;
};

constexpr std::array<Encoding, 2048> make_table()
{
    std::array<Encoding, 2048> table{};
#define X(name, form_, bits, value) \
    for (uint32_t i = 0; i < 1u << (11 - bits); ++i) \
        table[(static_cast<uint32_t>(value) << (11 - bits)) + i] = {h_##name, Form::form_};
    SPU_OPCODES(X)
#undef X
    return table;
}
constexpr auto encodings = make_table();

constexpr int32_t sign_extend(uint32_t value, int bits)
{
    return static_cast<int32_t>(value << (32 - bits)) >> (32 - bits);
}

inline U32 splat(uint32_t v) { return U32{} + v; }
inline U16 splat16(uint32_t v) { return U16{} + static_cast<uint16_t>(v); }
inline U8 splat8(uint32_t v) { return U8{} + static_cast<uint8_t>(v); }

inline unsigned __int128 whole(const Register &v) { return static_cast<unsigned __int128>(v.u64[1]) << 64 | v.u64[0]; }
inline U64 from_whole(unsigned __int128 v) { return U64{static_cast<uint64_t>(v), static_cast<uint64_t>(v >> 64)}; }
inline U64 shift_left(const Register &v, uint32_t bits) { return from_whole(bits < 128 ? whole(v) << bits : 0); }
inline U64 shift_right(const Register &v, uint32_t bits) { return from_whole(bits < 128 ? whole(v) >> bits : 0); }
inline U64 rotate_left(const Register &v, uint32_t bits)
{
    bits &= 127;
    return from_whole(bits ? whole(v) << bits | whole(v) >> (128 - bits) : whole(v));
}

/* The shuffle control that inserts a size-byte element into a register. */
inline U8 insert_mask(uint32_t address, uint32_t size)
{
    const uint32_t at = address & 15 & ~(size - 1), first = size == 1 ? 3 : size == 2 ? 2 : 0;
    U8 mask{};
    for (uint32_t i = 0; i < 16; ++i)
        mask[15 - i] = static_cast<uint8_t>(i - at < size ? first + i - at : 16 + i);
    return mask;
}

inline U8 shuffle(U8 a, U8 b, U8 control)
{
#if defined(__SSSE3__)
    const auto c = reinterpret_cast<__m128i>(control);
    const __m128i index = _mm_xor_si128(c, _mm_set1_epi8(15));
    /* Bit 4 picks the source, and the top bits pick a constant. */
    const __m128i from_a = _mm_shuffle_epi8(reinterpret_cast<__m128i>(a), _mm_and_si128(index, _mm_set1_epi8(15)));
    const __m128i from_b = _mm_shuffle_epi8(reinterpret_cast<__m128i>(b), _mm_and_si128(index, _mm_set1_epi8(15)));
    const __m128i use_b = _mm_cmpeq_epi8(_mm_and_si128(c, _mm_set1_epi8(16)), _mm_set1_epi8(16));
    const __m128i data = _mm_or_si128(_mm_andnot_si128(use_b, from_a), _mm_and_si128(use_b, from_b));
    const __m128i top = _mm_and_si128(_mm_srli_epi16(c, 5), _mm_set1_epi8(7));
    /* Top three bits: 4, 5 give 0x00, 6 gives 0xff, 7 gives 0x80. */
    const __m128i constant = _mm_shuffle_epi8(_mm_setr_epi8(0, 0, 0, 0, 0, 0, -1, -128, 0, 0, 0, 0, 0, 0, 0, 0), top);
    const __m128i use_constant = _mm_cmpgt_epi8(_mm_setzero_si128(), c);
    return reinterpret_cast<U8>(_mm_or_si128(_mm_andnot_si128(use_constant, data), constant));
#else
    U8 out;
    for (int i = 0; i < 16; ++i) {
        const uint8_t c = control[i];
        out[i] = c >= 0xe0 ? 0x80 : c >= 0xc0 ? 0xff : c >= 0x80 ? 0 : c & 16 ? b[15 - (c & 15)] : a[15 - (c & 15)];
    }
    return out;
#endif
}

/* SPU single precision has no infinities or NaNs: results saturate. */
inline F32 saturate(F32 v)
{
#if defined(__SSE__)
    return reinterpret_cast<F32>(_mm_max_ps(_mm_min_ps(reinterpret_cast<__m128>(v), _mm_set1_ps(FLT_MAX)), _mm_set1_ps(-FLT_MAX)));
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
    return reinterpret_cast<F32>(_mm_fmadd_ps(reinterpret_cast<__m128>(a), reinterpret_cast<__m128>(b), reinterpret_cast<__m128>(c)));
#else
    for (int i = 0; i < 4; ++i)
        a[i] = static_cast<float>(static_cast<double>(a[i]) * b[i] + c[i]);
    return a;
#endif
}

template <typename Function> inline F32 each(F32 v, Function function)
{
    for (int i = 0; i < 4; ++i)
        v[i] = function(v[i]);
    return v;
}

template <typename Function> inline U32 each_word(U32 a, Function function)
{
    for (int i = 0; i < 4; ++i)
        a[i] = function(a[i]);
    return a;
}

inline F32 absolute(F32 v) { return reinterpret_cast<F32>(reinterpret_cast<U32>(v) & 0x7fffffffu); }

inline U32 select_words(S32 mask, U32 a, U32 b) { return (reinterpret_cast<U32>(mask) & a) | (~reinterpret_cast<U32>(mask) & b); }
inline U16 select_halves(S16 mask, U16 a, U16 b) { return (reinterpret_cast<U16>(mask) & a) | (~reinterpret_cast<U16>(mask) & b); }

inline U32 shift_words_left(U32 v, U32 count) { return select_words(count < 32u, v << (count & 31u), U32{}); }
inline U32 shift_words_right(U32 v, U32 count) { return select_words(count < 32u, v >> (count & 31u), U32{}); }
inline U32 shift_words_arithmetic(U32 v, U32 count)
{
    return reinterpret_cast<U32>(reinterpret_cast<S32>(v) >> reinterpret_cast<S32>(select_words(count < 32u, count, splat(31))));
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
    return reinterpret_cast<U16>(reinterpret_cast<S16>(v)
                                 >> reinterpret_cast<S16>(select_halves(count < splat16(16), count, splat16(15))));
}
inline U16 rotate_halves(U16 v, U16 count)
{
    count &= splat16(15);
    return v << count | v >> ((splat16(16) - count) & splat16(15));
}

inline S32 low_signed(U32 v) { return reinterpret_cast<S32>(v << 16) >> 16; }
inline S32 high_signed(U32 v) { return reinterpret_cast<S32>(v) >> 16; }

/* SPU arithmetic truncates, and flushes denormals. */
class SpuRounding {
public:
    SpuRounding()
    {
#if defined(__SSE__)
        saved_ = _mm_getcsr();
        _mm_setcsr(0xffc0);
#else
        saved_ = std::fegetround();
        std::fesetround(FE_TOWARDZERO);
#endif
    }
    ~SpuRounding()
    {
#if defined(__SSE__)
        _mm_setcsr(saved_);
#else
        std::fesetround(saved_);
#endif
    }
    SpuRounding(const SpuRounding &) = delete;
    SpuRounding &operator=(const SpuRounding &) = delete;

private:
#if defined(__SSE__)
    unsigned saved_;
#else
    int saved_;
#endif
};

inline U64 load_quad(const uint8_t *p)
{
    uint64_t v[2];
    std::memcpy(v, p, 16);
    return U64{__builtin_bswap64(v[1]), __builtin_bswap64(v[0])};
}

inline void store_quad(uint8_t *p, U64 v)
{
    const uint64_t out[2] = {__builtin_bswap64(v[1]), __builtin_bswap64(v[0])};
    std::memcpy(p, out, 16);
}

}

SpuCore::SpuCore() : decoded_(new Decoded[local_store_size / 4](), [](Decoded *p) { delete[] p; })
{
    static_assert(h_invalid == 0);
}

void SpuCore::set_preferred(int index, uint32_t value)
{
    r[index].w = U32{0, 0, 0, value};
}

uint32_t SpuCore::fetch(uint32_t address) const
{
    uint32_t word;
    std::memcpy(&word, local_store + (address & (local_store_size - 4)), 4);
    return __builtin_bswap32(word);
}

void SpuCore::request_stop()
{
    attention_.fetch_or(stop_bit);
}

void SpuCore::clear_stop()
{
    attention_.fetch_and(~stop_bit);
}

void SpuCore::enable_interrupts(bool enable)
{
    interrupts = enable;
    if (enable)
        attention_.fetch_or(interrupt_bit);
    else
        attention_.fetch_and(~interrupt_bit);
}

void SpuCore::run()
{
    static const void *const labels[] = {
#define X(name) &&l_##name,
        SPU_HANDLERS(X)
#undef X
    };
    const SpuRounding rounding;
    enable_interrupts(interrupts);

    uint32_t at = pc & (local_store_size - 4), target = 0;
    const Decoded *op;

    const auto decode = [this](Decoded &out, uint32_t address, uint32_t raw) {
        const uint32_t word = __builtin_bswap32(raw);
        const Encoding encoding = encodings[word >> 21];
        out.word = raw;
        out.handler = encoding.handler;
        out.t = word & 127;
        out.a = word >> 7 & 127;
        out.b = word >> 14 & 127;
        out.c = 0;
        out.flags = word >> 18 & 3;
        const uint32_t i16 = word >> 7 & 0xffff;
        switch (encoding.form) {
        case Form::rrr: out.c = word & 127; out.t = word >> 21 & 127; out.imm = 0; break;
        case Form::i18: out.imm = static_cast<int32_t>(word >> 7 & 0x3ffff); break;
        case Form::rel: out.imm = static_cast<int32_t>((address + i16 * 4) & (local_store_size - 4)); break;
        case Form::abs: out.imm = static_cast<int32_t>(i16 * 4 & (local_store_size - 4)); break;
        case Form::i16: out.imm = sign_extend(i16, 16); break;
        case Form::i10: out.imm = sign_extend(word >> 14 & 0x3ff, 10); break;
        case Form::i8: out.imm = static_cast<int32_t>(word >> 14 & 0xff); break;
        case Form::i7: out.imm = static_cast<int32_t>(word >> 14 & 0x7f); break;
        }
    };

/* Local store can change under us, so every fetch checks the decoded word. */
#define DISPATCH() do { \
        Decoded &slot = decoded_[at / 4]; \
        uint32_t raw; \
        std::memcpy(&raw, local_store + at, 4); \
        if (__builtin_expect(slot.word != raw || !slot.handler, 0)) \
            decode(slot, at, raw); \
        op = &slot; \
        goto *labels[slot.handler]; \
    } while (0)
#define NEXT() do { at = (at + 4) & (local_store_size - 4); DISPATCH(); } while (0)
#define JUMP(address) do { target = (address) & (local_store_size - 4); goto taken; } while (0)
#define T r[op->t]
#define A r[op->a]
#define B r[op->b]
#define C r[op->c]
#define OP(name, field, type, expression) l_##name: T.field = reinterpret_cast<type>(expression); NEXT()

    DISPATCH();

taken:
    at = target;
    if (__builtin_expect(attention_.load(std::memory_order_relaxed) != 0, 0)) {
        if (stop_requested()) {
            pc = at;
            return;
        }
        if (interrupts && event_pending()) {
            srr0 = at;
            enable_interrupts(false);
            at = 0;
        }
    }
    DISPATCH();

l_invalid:
    pc = at;
    std::fprintf(stderr, "[SPU] invalid instruction 0x%08x at 0x%05x\n", fetch(at), at);
    return;
l_nop: NEXT();

    OP(selb, d, U64, (C.d & B.d) | (~C.d & A.d));
    OP(shufb, b, U8, shuffle(A.b, B.b, C.b));
    OP(mpya, w, U32, reinterpret_cast<U32>(low_signed(A.w) * low_signed(B.w)) + C.w);
    OP(fma, f, F32, saturate(multiply_add(A.f, B.f, C.f)));
    OP(fms, f, F32, saturate(multiply_add(A.f, B.f, -C.f)));
    OP(fnms, f, F32, saturate(multiply_add(-A.f, B.f, C.f)));

    OP(ila, w, U32, splat(static_cast<uint32_t>(op->imm)));
    OP(il, w, U32, splat(static_cast<uint32_t>(op->imm)));
    OP(ilhu, w, U32, splat(static_cast<uint32_t>(op->imm) << 16));
    OP(ilh, h, U16, splat16(static_cast<uint32_t>(op->imm)));
    OP(iohl, w, U32, T.w | (static_cast<uint32_t>(op->imm) & 0xffff));
l_fsmbi: {
        U8 mask{};
        for (int i = 0; i < 16; ++i)
            mask[i] = op->imm >> i & 1 ? 0xff : 0;
        T.b = mask;
        NEXT();
    }

l_lqa: T.d = load_quad(local_store + (op->imm & (local_store_size - 16))); NEXT();
l_lqd: T.d = load_quad(local_store + ((A.u32[3] + static_cast<uint32_t>(op->imm) * 16) & (local_store_size - 16))); NEXT();
l_lqx: T.d = load_quad(local_store + ((A.u32[3] + B.u32[3]) & (local_store_size - 16))); NEXT();
l_stqa: store_quad(local_store + (op->imm & (local_store_size - 16)), T.d); NEXT();
l_stqd: store_quad(local_store + ((A.u32[3] + static_cast<uint32_t>(op->imm) * 16) & (local_store_size - 16)), T.d); NEXT();
l_stqx: store_quad(local_store + ((A.u32[3] + B.u32[3]) & (local_store_size - 16)), T.d); NEXT();
    OP(cbd, b, U8, insert_mask(A.u32[3] + static_cast<uint32_t>(op->imm), 1));
    OP(chd, b, U8, insert_mask(A.u32[3] + static_cast<uint32_t>(op->imm), 2));
    OP(cwd, b, U8, insert_mask(A.u32[3] + static_cast<uint32_t>(op->imm), 4));
    OP(cdd, b, U8, insert_mask(A.u32[3] + static_cast<uint32_t>(op->imm), 8));
    OP(cbx, b, U8, insert_mask(A.u32[3] + B.u32[3], 1));
    OP(chx, b, U8, insert_mask(A.u32[3] + B.u32[3], 2));
    OP(cwx, b, U8, insert_mask(A.u32[3] + B.u32[3], 4));
    OP(cdx, b, U8, insert_mask(A.u32[3] + B.u32[3], 8));

    OP(a, w, U32, A.w + B.w);
    OP(ai, w, U32, A.w + static_cast<uint32_t>(op->imm));
    OP(sf, w, U32, B.w - A.w);
    OP(sfi, w, U32, static_cast<uint32_t>(op->imm) - A.w);
    OP(ah, h, U16, A.h + B.h);
    OP(ahi, h, U16, A.h + splat16(static_cast<uint32_t>(op->imm)));
    OP(sfh, h, U16, B.h - A.h);
    OP(sfhi, h, U16, splat16(static_cast<uint32_t>(op->imm)) - A.h);
    OP(addx, w, U32, A.w + B.w + (T.w & 1u));
    OP(sfx, w, U32, B.w + ~A.w + (T.w & 1u));
    OP(cg, w, U32, reinterpret_cast<U32>(~A.w < B.w) & 1u);
    OP(bg, w, U32, reinterpret_cast<U32>(A.w <= B.w) & 1u);
l_cgx: {
        const U32 carry = T.w & 1u, sum = A.w + B.w;
        T.w = (reinterpret_cast<U32>(sum < A.w) | reinterpret_cast<U32>(sum + carry < sum)) & 1u;
        NEXT();
    }
l_bgx: {
        const S32 carry = reinterpret_cast<S32>((T.w & 1u) != 0u);
        T.w = reinterpret_cast<U32>((A.w < B.w) | (reinterpret_cast<S32>(A.w == B.w) & carry)) & 1u;
        NEXT();
    }
    OP(mpy, sw, S32, low_signed(A.w) * low_signed(B.w));
    OP(mpyi, sw, S32, low_signed(A.w) * op->imm);
    OP(mpyu, w, U32, (A.w & 0xffffu) * (B.w & 0xffffu));
    OP(mpyui, w, U32, (A.w & 0xffffu) * (static_cast<uint32_t>(op->imm) & 0xffff));
    OP(mpyh, w, U32, (A.w >> 16) * (B.w & 0xffffu) << 16);
    OP(mpys, sw, S32, (low_signed(A.w) * low_signed(B.w)) >> 16);
    OP(mpyhh, sw, S32, high_signed(A.w) * high_signed(B.w));
    OP(mpyhhu, w, U32, (A.w >> 16) * (B.w >> 16));
    OP(mpyhha, w, U32, reinterpret_cast<U32>(high_signed(A.w) * high_signed(B.w)) + T.w);
    OP(mpyhhau, w, U32, (A.w >> 16) * (B.w >> 16) + T.w);
    OP(clz, w, U32, each_word(A.w, [](uint32_t v) { return static_cast<uint32_t>(std::countl_zero(v)); }));
l_cntb: {
        U8 v = A.b;
        v -= (v >> 1) & splat8(0x55);
        v = (v & splat8(0x33)) + ((v >> 2) & splat8(0x33));
        T.b = (v + (v >> 4)) & splat8(0x0f);
        NEXT();
    }
l_avgb: {
        const U8 a = A.b, b = B.b;
        T.b = (a | b) - ((a ^ b) >> 1);
        NEXT();
    }
l_absdb: {
        const U8 a = A.b, b = B.b, over = reinterpret_cast<U8>(a > b);
        T.b = (over & (a - b)) | (~over & (b - a));
        NEXT();
    }
l_sumb: {
        const auto sum = [](U32 v) {
            v = (v & 0x00ff00ffu) + ((v >> 8) & 0x00ff00ffu);
            return (v + (v >> 16)) & 0xffffu;
        };
        T.w = sum(B.w) << 16 | sum(A.w);
        NEXT();
    }
    OP(xsbh, sh, S16, (A.sh << 8) >> 8);
    OP(xshw, sw, S32, low_signed(A.w));
    OP(xswd, sd, S64, (A.sd << 32) >> 32);

    OP(and_, d, U64, A.d & B.d);
    OP(or_, d, U64, A.d | B.d);
    OP(xor_, d, U64, A.d ^ B.d);
    OP(nand, d, U64, ~(A.d & B.d));
    OP(nor, d, U64, ~(A.d | B.d));
    OP(andc, d, U64, A.d & ~B.d);
    OP(orc, d, U64, A.d | ~B.d);
    OP(eqv, d, U64, ~(A.d ^ B.d));
    OP(andi, w, U32, A.w & static_cast<uint32_t>(op->imm));
    OP(ori, w, U32, A.w | static_cast<uint32_t>(op->imm));
    OP(xori, w, U32, A.w ^ static_cast<uint32_t>(op->imm));
    OP(andhi, h, U16, A.h & splat16(static_cast<uint32_t>(op->imm)));
    OP(orhi, h, U16, A.h | splat16(static_cast<uint32_t>(op->imm)));
    OP(xorhi, h, U16, A.h ^ splat16(static_cast<uint32_t>(op->imm)));
    OP(andbi, b, U8, A.b & splat8(static_cast<uint32_t>(op->imm)));
    OP(orbi, b, U8, A.b | splat8(static_cast<uint32_t>(op->imm)));
    OP(xorbi, b, U8, A.b ^ splat8(static_cast<uint32_t>(op->imm)));
l_orx: {
        const Register v = A;
        T.w = U32{0, 0, 0, v.u32[0] | v.u32[1] | v.u32[2] | v.u32[3]};
        NEXT();
    }

    OP(shl, w, U32, shift_words_left(A.w, B.w & 63u));
    OP(shli, w, U32, shift_words_left(A.w, splat(op->imm & 63)));
    OP(rot, w, U32, rotate_words(A.w, B.w));
    OP(roti, w, U32, rotate_words(A.w, splat(op->imm & 31)));
    OP(rotm, w, U32, shift_words_right(A.w, -B.w & 63u));
    OP(rotmi, w, U32, shift_words_right(A.w, splat(-op->imm & 63)));
    OP(rotma, w, U32, shift_words_arithmetic(A.w, -B.w & 63u));
    OP(rotmai, w, U32, shift_words_arithmetic(A.w, splat(-op->imm & 63)));
    OP(shlh, h, U16, shift_halves_left(A.h, B.h & splat16(31)));
    OP(shlhi, h, U16, shift_halves_left(A.h, splat16(op->imm & 31)));
    OP(roth, h, U16, rotate_halves(A.h, B.h));
    OP(rothi, h, U16, rotate_halves(A.h, splat16(op->imm & 15)));
    OP(rothm, h, U16, shift_halves_right(A.h, -B.h & splat16(31)));
    OP(rothmi, h, U16, shift_halves_right(A.h, splat16(-op->imm & 31)));
    OP(rotmah, h, U16, shift_halves_arithmetic(A.h, -B.h & splat16(31)));
    OP(rotmahi, h, U16, shift_halves_arithmetic(A.h, splat16(-op->imm & 31)));

    OP(shlqby, d, U64, shift_left(A, (B.u32[3] & 31) * 8));
    OP(shlqbyi, d, U64, shift_left(A, (op->imm & 31) * 8));
    OP(shlqbybi, d, U64, shift_left(A, (B.u32[3] >> 3 & 31) * 8));
    OP(shlqbi, d, U64, shift_left(A, B.u32[3] & 7));
    OP(shlqbii, d, U64, shift_left(A, op->imm & 7));
    OP(rotqby, d, U64, rotate_left(A, (B.u32[3] & 15) * 8));
    OP(rotqbyi, d, U64, rotate_left(A, (op->imm & 15) * 8));
    OP(rotqbybi, d, U64, rotate_left(A, (B.u32[3] >> 3 & 15) * 8));
    OP(rotqbi, d, U64, rotate_left(A, B.u32[3] & 7));
    OP(rotqbii, d, U64, rotate_left(A, op->imm & 7));
    OP(rotqmby, d, U64, shift_right(A, (-B.u32[3] & 31) * 8));
    OP(rotqmbyi, d, U64, shift_right(A, (-op->imm & 31) * 8));
    OP(rotqmbybi, d, U64, shift_right(A, (-(B.u32[3] >> 3) & 31) * 8));
    OP(rotqmbi, d, U64, shift_right(A, -B.u32[3] & 7));
    OP(rotqmbii, d, U64, shift_right(A, -op->imm & 7));

l_gb: {
        uint32_t bits = 0;
        for (int i = 0; i < 4; ++i)
            bits |= (A.u32[i] & 1) << i;
        set_preferred(op->t, bits);
        NEXT();
    }
l_gbh: {
        uint32_t bits = 0;
        for (int i = 0; i < 8; ++i)
            bits |= static_cast<uint32_t>(A.u16[i] & 1) << i;
        set_preferred(op->t, bits);
        NEXT();
    }
l_gbb: {
        uint32_t bits = 0;
        for (int i = 0; i < 16; ++i)
            bits |= static_cast<uint32_t>(A.u8[i] & 1) << i;
        set_preferred(op->t, bits);
        NEXT();
    }
    OP(fsm, w, U32, -((splat(A.u32[3]) >> U32{0, 1, 2, 3}) & 1u));
    OP(fsmh, h, U16, -((splat16(A.u32[3]) >> U16{0, 1, 2, 3, 4, 5, 6, 7}) & splat16(1)));
l_fsmb: {
        const uint32_t bits = A.u32[3];
        U8 mask{};
        for (int i = 0; i < 16; ++i)
            mask[i] = bits >> i & 1 ? 0xff : 0;
        T.b = mask;
        NEXT();
    }

    OP(ceq, sw, S32, A.w == B.w);
    OP(ceqi, sw, S32, A.w == static_cast<uint32_t>(op->imm));
    OP(ceqh, sh, S16, A.h == B.h);
    OP(ceqhi, sh, S16, A.h == splat16(static_cast<uint32_t>(op->imm)));
    OP(ceqb, sb, S8, A.b == B.b);
    OP(ceqbi, sb, S8, A.b == splat8(static_cast<uint32_t>(op->imm)));
    OP(cgt, sw, S32, A.sw > B.sw);
    OP(cgti, sw, S32, A.sw > op->imm);
    OP(cgth, sh, S16, A.sh > B.sh);
    OP(cgthi, sh, S16, A.sh > static_cast<int16_t>(op->imm));
    OP(cgtb, sb, S8, A.sb > B.sb);
    OP(cgtbi, sb, S8, A.sb > static_cast<int8_t>(op->imm));
    OP(clgt, sw, S32, A.w > B.w);
    OP(clgti, sw, S32, A.w > static_cast<uint32_t>(op->imm));
    OP(clgth, sh, S16, A.h > B.h);
    OP(clgthi, sh, S16, A.h > splat16(static_cast<uint32_t>(op->imm)));
    OP(clgtb, sb, S8, A.b > B.b);
    OP(clgtbi, sb, S8, A.b > splat8(static_cast<uint32_t>(op->imm)));

    OP(fa, f, F32, saturate(A.f + B.f));
    OP(fs, f, F32, saturate(A.f - B.f));
    OP(fm, f, F32, saturate(A.f * B.f));
    OP(fceq, sw, S32, A.f == B.f);
    OP(fcgt, sw, S32, A.f > B.f);
    OP(fcmeq, sw, S32, absolute(A.f) == absolute(B.f));
    OP(fcmgt, sw, S32, absolute(A.f) > absolute(B.f));
    /* The estimates are exact here, so the interpolation step has nothing left to do. */
    OP(frest, f, F32, saturate(1.0f / A.f));
    OP(frsqest, f, F32, saturate(each(A.f, [](float v) { return 1.0f / std::sqrt(std::fabs(v)); })));
    OP(fi, f, F32, B.f);
l_csflt: {
        const double scale = std::ldexp(1.0, op->imm - 155);
        for (int i = 0; i < 4; ++i)
            T.f32[i] = static_cast<float>(static_cast<int32_t>(A.u32[i]) * scale);
        NEXT();
    }
l_cuflt: {
        const double scale = std::ldexp(1.0, op->imm - 155);
        for (int i = 0; i < 4; ++i)
            T.f32[i] = static_cast<float>(A.u32[i] * scale);
        NEXT();
    }
l_cflts: {
        const double scale = std::ldexp(1.0, 173 - op->imm);
        for (int i = 0; i < 4; ++i) {
            const double v = static_cast<double>(A.f32[i]) * scale;
            T.u32[i] = v >= 2147483647.0 ? 0x7fffffffu : v <= -2147483648.0 ? 0x80000000u
                                                       : static_cast<uint32_t>(static_cast<int32_t>(v));
        }
        NEXT();
    }
l_cfltu: {
        const double scale = std::ldexp(1.0, 173 - op->imm);
        for (int i = 0; i < 4; ++i) {
            const double v = static_cast<double>(A.f32[i]) * scale;
            T.u32[i] = v >= 4294967295.0 ? 0xffffffffu : v <= 0 ? 0 : static_cast<uint32_t>(v);
        }
        NEXT();
    }
    OP(fesd, df, F64, (F64{static_cast<double>(A.f32[1]), static_cast<double>(A.f32[3])}));
    OP(frds, f, F32, (F32{0, static_cast<float>(A.f64[0]), 0, static_cast<float>(A.f64[1])}));
    OP(dfa, df, F64, A.df + B.df);
    OP(dfs, df, F64, A.df - B.df);
    OP(dfm, df, F64, A.df * B.df);
#define DOUBLE(name, sign_ab, sign_t) l_##name: \
        for (int i = 0; i < 2; ++i) \
            T.f64[i] = std::fma(sign_ab A.f64[i], B.f64[i], sign_t T.f64[i]); \
        NEXT()
    DOUBLE(dfma, +, +);
    DOUBLE(dfms, +, -);
    DOUBLE(dfnms, -, +);
    DOUBLE(dfnma, -, -);
#undef DOUBLE
    OP(fscrrd, d, U64, U64{});
    OP(mfspr, d, U64, U64{});

l_br: JUMP(op->imm);
l_brsl: set_preferred(op->t, at + 4); JUMP(op->imm);
l_brz: if (!T.u32[3]) JUMP(op->imm); NEXT();
l_brnz: if (T.u32[3]) JUMP(op->imm); NEXT();
l_brhz: if (!(T.u32[3] & 0xffff)) JUMP(op->imm); NEXT();
l_brhnz: if (T.u32[3] & 0xffff) JUMP(op->imm); NEXT();

#define INDIRECT(condition, address) do { \
        const bool go = (condition); \
        const uint32_t destination = (address); \
        if (!go) \
            NEXT(); \
        if (op->flags) \
            enable_interrupts(op->flags & 1); \
        JUMP(destination); \
    } while (0)
l_bi: INDIRECT(true, A.u32[3]);
l_biz: INDIRECT(!T.u32[3], A.u32[3]);
l_binz: INDIRECT(T.u32[3] != 0, A.u32[3]);
l_bihz: INDIRECT(!(T.u32[3] & 0xffff), A.u32[3]);
l_bihnz: INDIRECT((T.u32[3] & 0xffff) != 0, A.u32[3]);
l_iret: INDIRECT(true, srr0);
l_bisl: {
        const uint32_t to = A.u32[3];
        set_preferred(op->t, at + 4);
        INDIRECT(true, to);
    }
l_bisled: {
        const uint32_t to = A.u32[3];
        set_preferred(op->t, at + 4);
        INDIRECT(event_pending(), to);
    }

l_heq: if (A.u32[3] == B.u32[3]) goto halt; NEXT();
l_heqi: if (A.u32[3] == static_cast<uint32_t>(op->imm)) goto halt; NEXT();
l_hgt: if (static_cast<int32_t>(A.u32[3]) > static_cast<int32_t>(B.u32[3])) goto halt; NEXT();
l_hgti: if (static_cast<int32_t>(A.u32[3]) > op->imm) goto halt; NEXT();
l_hlgt: if (A.u32[3] > B.u32[3]) goto halt; NEXT();
l_hlgti: if (A.u32[3] > static_cast<uint32_t>(op->imm)) goto halt; NEXT();
halt:
    pc = at;
    std::fprintf(stderr, "[SPU] halted at 0x%05x\n", at);
    return;

l_rdch: pc = at; set_preferred(op->t, read_channel(op->a)); goto channel_done;
l_rchcnt: pc = at; set_preferred(op->t, channel_count(op->a)); goto channel_done;
l_wrch: pc = at; write_channel(op->a, T.u32[3]);
channel_done:
    if (__builtin_expect(stop_requested(), 0))
        return;
    NEXT();
l_stop:
    pc = at;
    if (!stop(__builtin_bswap32(op->word) & 0x3fff))
        return;
    NEXT();
}

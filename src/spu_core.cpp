#include "spu_core.h"
#include "spu_native.h"
#include "spu_ops.h"

#include <array>
#include <bit>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>

#if defined(__SSE__)
#include <immintrin.h>
#endif

/* Several encodings share a handler, so handlers get their own list. */
#define SPU_HANDLERS(X) \
    X(invalid) X(selb) X(shufb) X(mpya) X(fnms) X(fma) X(fms) X(ila) X(nop) X(brz) X(stqa) X(brnz) X(brhz) \
    X(brhnz) X(br) X(lqa) X(brsl) X(fsmbi) X(il) X(ilhu) X(ilh) X(iohl) X(ori) X(orhi) X(orbi) X(sfi) X(sfhi) \
    X(andi) X(andhi) X(andbi) X(ai) X(ahi) X(stqd) X(lqd) X(xori) X(xorhi) X(xorbi) X(cgti) X(cgthi) X(cgtbi) \
    X(hgti) X(clgti) X(clgthi) X(clgtbi) X(hlgti) X(mpyi) X(mpyui) X(ceqi) X(ceqhi) X(ceqbi) X(heqi) X(cflts) \
    X(cfltu) X(csflt) X(cuflt) X(stop) X(mfspr) X(rdch) X(rchcnt) X(sf) X(or) X(bg) X(sfh) X(nor) X(absdb) \
    X(rot) X(rotm) X(rotma) X(shl) X(roth) X(rothm) X(rotmah) X(shlh) X(roti) X(rotmi) X(rotmai) X(shli) \
    X(rothi) X(rothmi) X(rotmahi) X(shlhi) X(a) X(and) X(cg) X(ah) X(nand) X(avgb) X(wrch) X(biz) X(binz) \
    X(bihz) X(bihnz) X(stqx) X(bi) X(bisl) X(iret) X(bisled) X(gb) X(gbh) X(gbb) X(fsm) X(fsmh) X(fsmb) \
    X(frest) X(frsqest) X(lqx) X(rotqbybi) X(rotqmbybi) X(shlqbybi) X(cbx) X(chx) X(cwx) X(cdx) X(rotqbi) \
    X(rotqmbi) X(shlqbi) X(rotqby) X(rotqmby) X(shlqby) X(orx) X(cbd) X(chd) X(cwd) X(cdd) X(rotqbii) \
    X(rotqmbii) X(shlqbii) X(rotqbyi) X(rotqmbyi) X(shlqbyi) X(cgt) X(xor) X(cgth) X(eqv) X(cgtb) X(sumb) \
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

using namespace spu;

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

/* Where translated programs can be entered, by the instruction found there. */
struct Entry {
    const SpuNative *program;
    uint32_t offset;
};
std::unordered_multimap<uint32_t, Entry> native_entries;

bool same_code(const SpuNative &program, const uint8_t *local_store, uint32_t base)
{
    const uint32_t *code = program.code;
    for (size_t i = 0; i < program.range_count; ++i) {
        const auto [offset, size] = program.ranges[i];
        if (std::memcmp(local_store + base + offset, code, size))
            return false;
        code += size / 4;
    }
    return true;
}

/* The translated program whose code is in local store and can start at the address. */
const SpuNative *find_native(const uint8_t *local_store, uint32_t address, uint32_t &base)
{
    uint32_t word;
    std::memcpy(&word, local_store + address, 4);
    const auto [first, last] = native_entries.equal_range(word);
    for (auto entry = first; entry != last; ++entry) {
        const SpuNative &program = *entry->second.program;
        base = address - entry->second.offset;
        if ((program.movable ? base <= SpuCore::local_store_size - program.size : base == program.link)
            && same_code(program, local_store, base))
            return &program;
    }
    return nullptr;
}

/* PS3_VSH_SPU_CHECK=1 reports code that has no translation, and programs that overwrite themselves. */
const bool checking = std::getenv("PS3_VSH_SPU_CHECK") != nullptr;

void report_interpreted(uint32_t address, const uint8_t *local_store)
{
    static std::mutex mutex;
    static std::map<std::pair<uint32_t, uint32_t>, uint64_t> seen;
    uint32_t word;
    std::memcpy(&word, local_store + address, 4);
    const std::lock_guard lock(mutex);
    const uint64_t count = ++seen[{address, word}];
    if (std::has_single_bit(count) && (count == 1 || count >= 1024))
        std::fprintf(stderr, "[SPU] interpreted 0x%05x (0x%08x), %llu times\n", address, __builtin_bswap32(word),
                     static_cast<unsigned long long>(count));
}

}

void SpuCore::set_programs(const SpuNative *const *programs)
{
    native_entries.clear();
    for (; *programs; ++programs) {
        const SpuNative &program = **programs;
        const uint32_t *code = program.code;
        size_t leader = 0;
        for (size_t i = 0; i < program.range_count; ++i) {
            const auto [offset, size] = program.ranges[i];
            for (; leader < program.leader_count && program.leaders[leader] < offset + size; ++leader)
                native_entries.emplace(code[(program.leaders[leader] - offset) / 4], Entry{&program, program.leaders[leader]});
            code += size / 4;
        }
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

void SpuCore::written(uint32_t address, uint32_t size)
{
    const uint64_t code = native_code_.load(std::memory_order_relaxed);
    if (address < code >> 32 && address + size > static_cast<uint32_t>(code))
        attention_.fetch_or(code_bit);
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

    uint32_t at = 0, target = pc & (local_store_size - 4);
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

taken:
    at = target;
    if (__builtin_expect(attention(), 0)) {
        attention_.fetch_and(~code_bit);
        pc = at;
        if (interrupts && event_pending()) {
            srr0 = at;
            enable_interrupts(false);
            at = 0;
        }
        if (stop_requested()) {
            pc = at;
            return;
        }
    }
    if (uint32_t base; !interrupts && !native_entries.empty()) {
        if (const SpuNative *program = find_native(local_store, at, base)) {
            pc = at;
            native_code_.store(static_cast<uint64_t>(base + program->size) << 32 | (base + program->ranges[0].offset),
                               std::memory_order_relaxed);
            const SpuNative::Next next = program->run(*this, base);
            native_code_.store(0, std::memory_order_relaxed);
            if (checking && !attention() && !same_code(*program, local_store, base))
                std::fprintf(stderr, "[SPU] %s overwrote itself before 0x%05x\n", program->name, pc);
            target = pc & (local_store_size - 4);
            if (next == SpuNative::again)
                goto taken;
            at = target;
        } else if (checking) {
            report_interpreted(at, local_store);
        }
    }
    DISPATCH();

l_invalid:
    pc = at;
    std::fprintf(stderr, "[SPU] invalid instruction 0x%08x at 0x%05x\n", fetch(at), at);
    return;
l_nop: NEXT();

#define TAKES_abc A.w, B.w, C.w
#define TAKES_abt A.w, B.w, T.w
#define TAKES_ab A.w, B.w
#define TAKES_a A.w
#define TAKES_b B.w
#define TAKES_ai A.w, op->imm
#define TAKES_ti T.w, op->imm
#define TAKES_i op->imm
#define TAKES_none
#define X(name, takes) l_##name: T.w = op_##name(TAKES_##takes); NEXT();
    SPU_PURE(X)
#undef X

l_lqa: T.w = load_quad(local_store + (op->imm & (local_store_size - 16))); NEXT();
l_lqd: T.w = load_quad(local_store + ((A.u32[3] + static_cast<uint32_t>(op->imm) * 16) & (local_store_size - 16))); NEXT();
l_lqx: T.w = load_quad(local_store + ((A.u32[3] + B.u32[3]) & (local_store_size - 16))); NEXT();
l_stqa: store_quad(local_store + (op->imm & (local_store_size - 16)), T.w); NEXT();
l_stqd: store_quad(local_store + ((A.u32[3] + static_cast<uint32_t>(op->imm) * 16) & (local_store_size - 16)), T.w); NEXT();
l_stqx: store_quad(local_store + ((A.u32[3] + B.u32[3]) & (local_store_size - 16)), T.w); NEXT();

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
    JUMP(at + 4);
}

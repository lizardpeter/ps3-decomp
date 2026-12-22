/* Runs short SPU programs and a two-thread DMA and atomics test through the LV2 interface.
 *
 *   c++ -std=gnu++20 -O2 -Wno-psabi -pthread -Isrc tests/spu_test.cpp src/spu_core.cpp src/vsh_spu.cpp \
 *       -x c src/guest_image.c -o work/spu-test && work/spu-test
 */
#include "spu_core.h"
#include "lv2_boot.h"
#include "vsh_spu.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <thread>

bool lv2_boot_logs(uint64_t) { return true; }

namespace {
int failures;
void expect(const char *what, uint64_t got, uint64_t want)
{
    if (got != want) {
        std::printf("%s: got 0x%llx, want 0x%llx\n", what, static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
        ++failures;
    }
}

/* Encoders: opcode, then fields as the instruction set orders them. */
constexpr uint32_t rr(uint32_t op, uint32_t t, uint32_t a, uint32_t b) { return op << 21 | b << 14 | a << 7 | t; }
constexpr uint32_t ri10(uint32_t op, uint32_t t, uint32_t a, int32_t i) { return op << 24 | (static_cast<uint32_t>(i) & 0x3ff) << 14 | a << 7 | t; }
constexpr uint32_t ri16(uint32_t op, uint32_t t, int32_t i) { return op << 23 | (static_cast<uint32_t>(i) & 0xffff) << 7 | t; }
constexpr uint32_t rrr(uint32_t op, uint32_t t, uint32_t a, uint32_t b, uint32_t c) { return op << 28 | t << 21 | b << 14 | a << 7 | c; }
constexpr uint32_t il(uint32_t t, int32_t v) { return ri16(0x81, t, v); }
constexpr uint32_t ilhu(uint32_t t, uint32_t v) { return ri16(0x82, t, static_cast<int32_t>(v)); }
constexpr uint32_t iohl(uint32_t t, uint32_t v) { return ri16(0xc1, t, static_cast<int32_t>(v)); }
constexpr uint32_t wrch(uint32_t channel, uint32_t t) { return rr(0x10d, t, channel, 0); }
constexpr uint32_t rdch(uint32_t t, uint32_t channel) { return rr(0x00d, t, channel, 0); }
constexpr uint32_t stop(uint32_t code) { return code; }

struct Bare final : SpuCore {
    uint32_t read_channel(uint32_t) override { return 0; }
    uint32_t channel_count(uint32_t) override { return 1; }
    void write_channel(uint32_t, uint32_t) override {}
    bool stop(uint32_t code) override { stopped = code; return false; }
    bool event_pending() override { return false; }
    void program(std::initializer_list<uint32_t> words)
    {
        uint32_t at = 0;
        for (uint32_t word : words) {
            const uint32_t raw = __builtin_bswap32(word);
            std::memcpy(local_store + at, &raw, 4);
            at += 4;
        }
        pc = 0;
        run();
    }
    uint32_t stopped{};
};

guest_image memory{};
ExecutionLock execution;

struct Host final : SpuHost {
    void enter_thread() override {}
    uint32_t send_event(uint32_t, const Event &) override { return 0; }
    bool take_event(uint32_t, Event &) override { return false; }
    uint32_t set_event_flag(uint32_t, uint64_t) override { return 0; }
    void wait_change(std::unique_lock<ExecutionLock> &lock, std::chrono::milliseconds) override
    {
        lock.unlock();
        std::this_thread::yield();
        lock.lock();
    }
    void notify_change() override {}
};
}

int main()
{
    const auto spu = std::make_unique<Bare>();
    spu->program({il(3, 40), ri10(0x1c, 4, 3, 2), rr(0x040, 5, 3, 4), stop(7)});
    expect("il and ai", spu->preferred(4), 42);
    expect("sf subtracts the first operand", spu->preferred(5), 2);
    expect("stop code", spu->stopped, 7);

    spu->program({ilhu(3, 0x0102), iohl(3, 0x0304), ilhu(4, 0x1011), iohl(4, 0x0080), rrr(0xb, 5, 3, 3, 4), stop(0)});
    expect("shufb picks bytes and constants", spu->preferred(5), 0x01020100);

    /* A loop: add 5 to r3 ten times. */
    spu->program({il(3, 0), il(4, 10), ri10(0x1c, 3, 3, 5), ri10(0x1c, 4, 4, -1), ri16(0x42, 4, -2), stop(0)});
    expect("loop", spu->preferred(3), 50);

    /* Two SPUs each add 1 to the same word 2000 times with getllar and putllc. */
    if (!guest_map(&memory, 0x10000, 0x10000, true))
        return 2;
    const uint32_t code[] = {
        ilhu(10, 0x0001), iohl(10, 0x4000),               /* r10: line address */
        il(11, 0x1000), il(12, 2000), il(13, 0xd0), il(14, 0xb4),
        wrch(16, 11), wrch(18, 10), wrch(21, 13), rdch(15, 27), /* getllar */
        ri10(0x34, 16, 11, 0), ri10(0x1c, 16, 16, 1), ri10(0x24, 16, 11, 0),
        wrch(16, 11), wrch(18, 10), wrch(21, 14), rdch(15, 27), /* putllc */
        ri16(0x42, 15, -11),                              /* retry if it failed */
        ri10(0x1c, 12, 12, -1), ri16(0x42, 12, -13),
        il(17, 9), wrch(28, 17), stop(0x102),
    };
    for (uint32_t i = 0; i < std::size(code); ++i)
        guest_write(&memory, 0x10000 + i * 4, 4, code[i]);
    const uint32_t attributes = 0x11000, image = 0x11100, segments = 0x11200, arguments = 0x11300, out = 0x11400;
    guest_write(&memory, image + 8, 4, segments);
    guest_write(&memory, image + 12, 4, 1);
    guest_write(&memory, segments, 4, 1);
    guest_write(&memory, segments + 8, 4, sizeof code);
    guest_write(&memory, segments + 16, 4, 0x10000);

    Host host;
    VshSpu system(&memory, execution, host);
    std::unique_lock lock(execution);
    const uint64_t create[8] = {out, 2, 100, attributes};
    expect("create group", system.call(0, 170, create), 0);
    const uint32_t group = static_cast<uint32_t>(guest_read(&memory, out, 4));
    for (uint64_t i = 0; i < 2; ++i) {
        const uint64_t thread[8] = {out + 8, group, i, image, attributes, arguments};
        expect("create thread", system.call(0, 172, thread), 0);
    }
    const uint64_t start[8] = {group};
    expect("start group", system.call(0, 173, start), 0);
    VshSpu::Join result{};
    uint32_t joined;
    while ((joined = system.try_join(group, result)) == 0x8001000a)
        host.wait_change(lock, std::chrono::milliseconds(1));
    expect("join", joined, 0);
    expect("every thread exited", result.cause, 2);
    expect("atomic increments", guest_read(&memory, 0x14000, 4), 4000);
    expect("destroy group", system.call(0, 171, start), 0);
    lock.unlock();

    std::printf("%s\n", failures ? "FAILED" : "all SPU checks passed");
    return failures != 0;
}

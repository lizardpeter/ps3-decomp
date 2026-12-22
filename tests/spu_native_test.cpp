/* Compares the translated SPU programs with the interpreter, from random states at every place they can start.
 *
 * tools/build_vsh.py writes the programs to work/vsh-aot/spu.
 *   c++ -std=gnu++20 -O2 -frounding-math -ffp-contract=off -Wno-psabi -Isrc tests/spu_native_test.cpp src/spu_core.cpp \
 *       work/vsh-aot/spu/spu_*.cpp -o work/spu-native-test && work/spu-native-test
 */
#include "spu_core.h"
#include "spu_native.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <sys/time.h>
#if defined(__SSE__)
#include <immintrin.h>
#endif

namespace {

/* Channels answer with a fixed sequence. In the interpreter, every branch and channel operation checks
 * whether it caught up with the state that the translated program left. */
struct Machine : SpuCore {
    const Machine *goal{};
    uint32_t operations{};
    uint64_t steps{};
    uint32_t written_values{};
    bool blind{}; /* the program switched interrupts off, and with them the check at branches */

    void reset()
    {
        clear_stop();
        goal = nullptr;
        operations = written_values = 0;
        steps = 0;
        interrupts = blind = false;
    }
    int differing_registers() const
    {
        int count = 0;
        for (int i = 0; i < 128; ++i)
            count += std::memcmp(&r[i], &goal->r[i], 16) != 0;
        return count;
    }
    void compare(int allowed, uint32_t ahead)
    {
        if (!goal)
            return;
        blind |= !interrupts;
        bool found = pc == goal->pc && operations + ahead == goal->operations && differing_registers() <= allowed;
        if (found) {
            steps += 1000; /* comparing memory takes long */
            found = !std::memcmp(local_store, goal->local_store, local_store_size);
        }
        if (found || ++steps > 20'000'000)
            request_stop();
    }
    uint32_t channel()
    {
        compare(1, 1);
        /* Small numbers now and then, as many programs loop on a count. */
        const uint32_t value = ++operations * 2654435761u;
        return operations % 3 ? value : value >> 28;
    }
    uint32_t read_channel(uint32_t) override { return channel(); }
    uint32_t channel_count(uint32_t) override { return channel() & 1; }
    void write_channel(uint32_t number, uint32_t value) override
    {
        compare(0, 1);
        ++operations;
        written_values = (written_values ^ value ^ number << 24) * 16777619u;
    }
    bool stop(uint32_t) override { return false; }
    bool event_pending() override
    {
        compare(0, 0);
        return false;
    }
};

Machine *running;
volatile std::sig_atomic_t timer_fired;
void on_timer(int)
{
    timer_fired = 1;
    running->request_stop();
}

}

int main(int argc, char **argv)
{
    const int rounds = argc > 1 ? std::atoi(argv[1]) : 4;
    const auto start = std::make_unique<Machine>(), native = std::make_unique<Machine>(), interpreted = std::make_unique<Machine>();
    std::mt19937 random(1);
    std::signal(SIGALRM, on_timer);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    int failures = 0;
    for (const SpuNative *const *next = spu_native_programs; *next; ++next) {
        const SpuNative &program = **next;
        int compared = 0, overwritten = 0, unknown = 0, wrong = 0;
        for (int round = 0; round < rounds; ++round)
            for (size_t entry = 0; entry < program.leader_count; ++entry) {
                const uint32_t base = program.movable && round % 2 ? 0x8000 : program.link;
                for (uint32_t i = 0; i < SpuCore::local_store_size; i += 4) {
                    const uint32_t value = random() % 4 ? random() : random() % 256 * 0x01000000u;
                    std::memcpy(start->local_store + i, &value, 4);
                }
                const auto load_code = [&](uint8_t *to) {
                    const uint32_t *code = program.code;
                    bool same = true;
                    for (size_t i = 0; i < program.range_count; ++i) {
                        const auto [offset, size] = program.ranges[i];
                        same &= !std::memcmp(to + base + offset, code, size);
                        std::memcpy(to + base + offset, code, size);
                        code += size / 4;
                    }
                    return same;
                };
                load_code(start->local_store);
                for (size_t i = 0; i < program.range_count; ++i) /* stop where the code ends */
                    std::memset(start->local_store + base + program.ranges[i].offset + program.ranges[i].size, 0, 4);
                for (auto &reg : start->r)
                    for (uint32_t &lane : reg.u32)
                        switch (random() % 6) {
                        case 0: lane = random() % 64; break;
                        case 1: lane = 0x3f000000 + random() % 0x2000000; break;
                        case 2: lane = 0xbf000000 + random() % 0x2000000; break;
                        case 3: lane = random(); break;
                        default: lane = 0x28000 + random() % 0x1000 * 16; break;
                        }
                start->pc = base + program.leaders[entry];
                for (Machine *m : {native.get(), interpreted.get()}) {
                    m->reset();
                    std::memcpy(m->r, start->r, sizeof start->r);
                    std::memcpy(m->local_store, start->local_store, SpuCore::local_store_size);
                    m->pc = start->pc;
                }

                running = native.get();
                const itimerval soon{{}, {0, 30}}, off{};
#if defined(__SSE__)
                const unsigned saved = _mm_getcsr();
                _mm_setcsr(0xffc0);
#endif
                setitimer(ITIMER_REAL, &soon, nullptr);
                const SpuNative::Next next_step = program.run(*native, base);
                setitimer(ITIMER_REAL, &off, nullptr);
#if defined(__SSE__)
                _mm_setcsr(saved);
#endif
                native->pc &= SpuCore::local_store_size - 4;
                if (native->pc == start->pc && !std::memcmp(native->r, start->r, sizeof start->r) && !native->operations)
                    continue; /* the timer was first, or the first instruction is left to the interpreter */
                if (!load_code(native->local_store)) {
                    ++overwritten;
                    continue;
                }
                /* Translated code leaves branches that switch interrupts on, so the interpreter stops there too. */
                uint8_t *const last = interpreted->local_store + native->pc;
                const bool at_branch = next_step == SpuNative::interpret && (*last == 0x35 || *last == 0x25);
                if (at_branch) {
                    /* The program can read that word, so both run with the stop in place. */
                    native->reset();
                    std::memcpy(native->r, start->r, sizeof start->r);
                    std::memcpy(native->local_store, start->local_store, SpuCore::local_store_size);
                    const uint32_t end = native->pc;
                    std::memset(native->local_store + end, 0, 4);
                    native->pc = start->pc;
#if defined(__SSE__)
                    _mm_setcsr(0xffc0);
#endif
                    program.run(*native, base);
#if defined(__SSE__)
                    _mm_setcsr(saved);
#endif
                    native->pc &= SpuCore::local_store_size - 4;
                    if (native->pc != end) {
                        ++unknown;
                        continue;
                    }
                    std::memset(last, 0, 4);
                } else {
                    interpreted->goal = native.get();
                    interpreted->interrupts = true;
                }
                running = interpreted.get();
                timer_fired = 0;
                const itimerval late{{}, {2, 0}};
                setitimer(ITIMER_REAL, &late, nullptr);
                interpreted->run();
                setitimer(ITIMER_REAL, &off, nullptr);
                if (timer_fired) {
                    ++unknown; /* the interpreter takes too long to get there */
                    continue;
                }
                if (at_branch) {
                    interpreted->goal = native.get();
                } else if (!interpreted->interrupts || interpreted->blind) {
                    ++unknown;
                    continue;
                }
                const auto same_code = [&] {
                    const uint32_t *code = program.code;
                    for (size_t i = 0; i < program.range_count; code += program.ranges[i++].size / 4)
                        if (std::memcmp(interpreted->local_store + base + program.ranges[i].offset, code, program.ranges[i].size))
                            return false;
                    return true;
                };
                if (at_branch)
                    std::memcpy(last, start->local_store + native->pc, 4);
                const bool intact = same_code();
                if (at_branch)
                    std::memset(last, 0, 4);
                if (!intact) {
                    ++overwritten;
                    continue;
                }
                const int registers = interpreted->differing_registers();
                const bool memory = std::memcmp(interpreted->local_store, native->local_store, SpuCore::local_store_size);
                ++compared;
                if (registers || memory || interpreted->pc != native->pc || interpreted->operations != native->operations
                    || interpreted->written_values != native->written_values) {
                    if (++wrong <= 5)
                        std::printf("%s from 0x%x: %d registers differ, memory %s, pc 0x%x (native) 0x%x, %u and %u channel operations\n",
                                    program.name, program.link + program.leaders[entry], registers, memory ? "differs" : "is the same",
                                    native->pc, interpreted->pc, native->operations, interpreted->operations);
                }
            }
        std::printf("%-16s %6d runs agree, %d differ, %d overwrote their code, %d not comparable\n", program.name,
                    compared - wrong, wrong, overwritten, unknown);
        failures += wrong;
    }
    return failures != 0;
}

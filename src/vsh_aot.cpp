#include "vsh_aot.h"
#include "vsh_prx.h"
#include "ppu_recomp.h"

#include <cinttypes>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <cstring>

namespace {
struct Dispatch {
    std::jmp_buf halt;
    ppu_context cpu{};
    guest_image *memory;
    lv2_boot *lv2;
    uint64_t stop_pc{};
    const char *reason{};
    unsigned completed_constructors{};
    VshPrxRegistry prx{};
};

thread_local Dispatch *active;
}

extern "C" {
uint8_t *vm_base;
int vm_inline_ok;
int vm_inline_st_ok;
uint32_t ppu_vm_size;
uint32_t ppu_hle_inject_base;
uint32_t g_barrier_sync_watch;
uint32_t g_null_sweep_hi;
const unsigned char *g_spu_coh_bits;
PPU_THREAD_LOCAL void (*g_trampoline_fn)(void *);
}

extern "C" [[noreturn]] void vsh_aot_stop(ppu_context *ctx, uint64_t address, const char *reason)
{
    std::fflush(stdout);
    std::fprintf(stderr, "AOT %s at 0x%08" PRIx64 " (from 0x%08" PRIx64 ")\n",
                 reason, address, ctx->cia);
    active->stop_pc = address;
    active->reason = reason;
    std::longjmp(active->halt, 1);
}

static uint64_t read_memory(uint64_t address, size_t size)
{
    const uint64_t value = guest_read(active->memory, address, size);
    if (active->memory->faulted)
        vsh_aot_stop(&active->cpu, active->cpu.cia, "guest read fault");
    return value;
}

static void write_memory(uint64_t address, size_t size, uint64_t value)
{
    guest_write(active->memory, address, size, value);
    if (active->memory->faulted)
        vsh_aot_stop(&active->cpu, active->cpu.cia, "guest write fault");
}

extern "C" uint8_t vm_read8(uint64_t address) { return static_cast<uint8_t>(read_memory(address, 1)); }
extern "C" uint16_t vm_read16(uint64_t address) { return static_cast<uint16_t>(read_memory(address, 2)); }
extern "C" uint32_t vm_read32(uint64_t address) { return static_cast<uint32_t>(read_memory(address, 4)); }
extern "C" uint64_t vm_read64(uint64_t address) { return read_memory(address, 8); }
extern "C" void vm_write8(uint64_t address, uint8_t value) { write_memory(address, 1, value); }
extern "C" void vm_write16(uint64_t address, uint16_t value) { write_memory(address, 2, value); }
extern "C" void vm_write32(uint64_t address, uint32_t value) { write_memory(address, 4, value); }
extern "C" void vm_write64(uint64_t address, uint64_t value) { write_memory(address, 8, value); }

/* The current startup host schedules one PPU thread. */
extern "C" int ppu_stwcx32(uint64_t address, uint32_t expected, uint32_t value)
{
    if (vm_read32(address) != expected)
        return 0;
    vm_write32(address, value);
    return 1;
}

extern "C" int ppu_stdcx64(uint64_t address, uint64_t expected, uint64_t value)
{
    if (vm_read64(address) != expected)
        return 0;
    vm_write64(address, value);
    return 1;
}

extern "C" uint64_t ppu_timebase_now()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now);
    const auto remainder = std::chrono::duration_cast<std::chrono::nanoseconds>(now - seconds);
    return uint64_t(seconds.count()) * PS3_TIMEBASE_FREQUENCY
        + uint64_t(remainder.count()) * PS3_TIMEBASE_FREQUENCY / 1000000000;
}

extern "C" void lv2_syscall(ppu_context *ctx)
{
    switch (ctx->gpr[11]) {
    case 52:
        ctx->gpr[3] = lv2_boot_create_ppu_thread(active->lv2, active->memory, &ctx->gpr[3]);
        if (ctx->gpr[3])
            std::printf("LV2 52 failed at 0x%08" PRIx64 ": 0x%08" PRIx64 "\n",
                        ctx->cia, ctx->gpr[3]);
        break;
    case 53: {
        const auto id = static_cast<uint32_t>(ctx->gpr[3]);
        const auto *thread = lv2_boot_get_ppu_thread(active->lv2, id);
        if (!thread) {
            ctx->gpr[3] = UINT32_C(0x80010005);
            break;
        }
        std::printf("LV2 53 requested start of PPU thread 0x%08" PRIx32 " (%s) at 0x%08" PRIx32 "\n",
                    id, thread->name, thread->entry);
        vsh_aot_stop(ctx, ctx->cia, "PPU worker scheduling required");
    }
    case 484:
        ctx->gpr[3] = active->prx.register_module(active->memory, ctx->gpr[3], ctx->gpr[4]);
        if (ctx->gpr[3])
            std::printf("LV2 484 failed at 0x%08" PRIx64 ": 0x%08" PRIx64 "\n",
                        ctx->cia, ctx->gpr[3]);
        break;
    case 486:
        ctx->gpr[3] = active->prx.register_library(active->memory, ctx->gpr[3]);
        if (ctx->gpr[3])
            std::printf("LV2 486 failed at 0x%08" PRIx64 ": 0x%08" PRIx64 "\n",
                        ctx->cia, ctx->gpr[3]);
        break;
    default:
        ctx->gpr[3] = lv2_boot_call(active->lv2, active->memory, ctx->cia,
                                   ctx->gpr[11], &ctx->gpr[3]);
        break;
    }
    if (ctx->gpr[3] == UINT32_C(0x80010003))
        vsh_aot_stop(ctx, ctx->cia, "unimplemented LV2 syscall");
}

extern "C" void ps3_indirect_call_to(ppu_context *ctx, uint32_t target)
{
    for (const func_entry *entry = function_table; entry->func; ++entry) {
        if (entry->addr == target) {
            entry->func(ctx);
            return;
        }
    }
    vsh_aot_stop(ctx, target, "unlifted indirect branch target");
}

static void run_lifted(ppu_context *ctx, uint32_t address)
{
    ps3_indirect_call_to(ctx, address);
    while (g_trampoline_fn) {
        const auto next = g_trampoline_fn;
        g_trampoline_fn = nullptr;
        next(ctx);
    }
}

extern "C" void ps3_indirect_call(ppu_context *ctx)
{
    const auto target = static_cast<uint32_t>(ctx->ctr);
    if (ctx->cia != 0x10658) {
        ps3_indirect_call_to(ctx, target);
        return;
    }
    const auto stack = ctx->gpr[1];
    std::printf("VSH constructor %u at 0x%08" PRIx32 "\n",
                active->completed_constructors + 1, target);
    run_lifted(ctx, target);
    if (ctx->gpr[1] != stack)
        vsh_aot_stop(ctx, 0x10658, "constructor stack imbalance");
    ++active->completed_constructors;
}

static void dispatch(Dispatch *state, uint32_t address)
{
    if (setjmp(state->halt) == 0) {
        run_lifted(&state->cpu, address);
        /* This top-level entry continues the legacy bootstrap's 0x1038c call. */
        constexpr uint32_t startup_return = 0x10390;
        if (state->cpu.lr != startup_return)
            vsh_aot_stop(&state->cpu, state->cpu.lr, "unexpected libc return");
        run_lifted(&state->cpu, startup_return);
        state->stop_pc = state->cpu.lr;
    }
}

extern "C" bool vsh_aot_run(boot_thread *thread, guest_image *image, lv2_boot *lv2)
{
    if (!vsh_aot_verify_image(image)) {
        std::fputs("VSH executable differs from the generated startup code\n", stderr);
        return false;
    }
    Dispatch state{.memory = image, .lv2 = lv2};
    active = &state;
    std::memcpy(state.cpu.gpr, thread->r, sizeof thread->r);
    state.cpu.lr = thread->lr;
    state.cpu.cr = thread->cr;
    state.cpu.cia = thread->pc;
    dispatch(&state, static_cast<uint32_t>(thread->pc));
    std::memcpy(thread->r, state.cpu.gpr, sizeof thread->r);
    thread->pc = state.stop_pc;
    thread->lr = state.cpu.lr;
    thread->cr = state.cpu.cr;
    g_trampoline_fn = nullptr;
    active = nullptr;
    std::printf("AOT PPU r13 = 0x%08" PRIx64 "\n", thread->r[13]);
    std::printf("AOT PPU r2 = 0x%08" PRIx64 "\n", thread->r[2]);
    std::printf("VSH constructors completed: %u\n", state.completed_constructors);
    return state.reason == nullptr;
}

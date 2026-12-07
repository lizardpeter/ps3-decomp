#include "vsh_entry.h"

void vsh_493_enter(struct ps3_ppu_entry_state *ppu, const struct ps3_guest_memory *memory)
{
    const uint64_t descriptor = 0x006d5ac8;
    const uint64_t old_sp = ppu->r1;
    const uint64_t stack_frame = old_sp - 0x70;

    ppu->r2 = memory->load_be32(memory->context, descriptor + 4);

    /* stdu writes the old stack pointer before updating r1. */
    memory->store_be64(memory->context, stack_frame, old_sp);
    ppu->r1 = stack_frame;
    ppu->r14 = 0;
    memory->store_be64(memory->context, stack_frame, ppu->r14);

    ppu->lr = 0x00010250;
    ppu->pc = 0x00010338;
}

#ifndef PS3_VSH_ENTRY_H
#define PS3_VSH_ENTRY_H

#include <stdint.h>

struct ps3_ppu_entry_state {
    uint64_t r1;
    uint64_t r2;
    uint64_t r14;
    uint64_t lr;
    uint64_t pc;
};

struct ps3_guest_memory {
    void *context;
    uint32_t (*load_be32)(void *context, uint64_t address);
    void (*store_be64)(void *context, uint64_t address, uint64_t value);
};

/* Execute VSH 4.93 at 0x10230 through its first linked branch. */
void vsh_493_enter(struct ps3_ppu_entry_state *ppu, const struct ps3_guest_memory *memory);

#endif

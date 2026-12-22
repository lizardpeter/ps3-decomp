#ifndef PS3_SPU_NATIVE_H
#define PS3_SPU_NATIVE_H

#include "spu_core.h"

#include <cstddef>
#include <cstdint>
#include <iterator>

/* An SPU program that tools/spu_lift.py translated ahead of time. */
struct SpuNative {
    struct Range {
        uint32_t offset, size;
    };
    /* What run() asks for when it returns. SpuCore::pc says where to go on. */
    enum Next { again, interpret };

    const char *name;
    uint32_t link, size;       /* usual address in local store, and the end of the code from there */
    bool movable;              /* runs at any address */
    const uint32_t *code;      /* the instructions as they are in local store, range by range */
    const Range *ranges;
    size_t range_count;
    const uint32_t *leaders;   /* offsets where run() can start, in order */
    size_t leader_count;
    Next (*run)(SpuCore &core, uint32_t base);
};

/* All translated programs, up to a null pointer. */
extern const SpuNative *const spu_native_programs[];

#endif

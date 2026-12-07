#ifndef PS3_LV2_BOOT_H
#define PS3_LV2_BOOT_H

#include "guest_image.h"

enum { LV2_BOOT_MUTEX_CAPACITY = 32 };

struct lv2_mutex {
    uint32_t id;
    uint32_t protocol;
    bool recursive;
    char name[9];
};

struct lv2_boot {
    struct lv2_mutex mutexes[LV2_BOOT_MUTEX_CAPACITY];
    size_t mutex_count;
    uint32_t next_allocation;
};

uint32_t lv2_boot_call(struct lv2_boot *lv2, struct guest_image *memory, uint64_t pc,
                      uint64_t number, const uint64_t args[3]);

#endif

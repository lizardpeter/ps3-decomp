#ifndef PS3_LV2_BOOT_H
#define PS3_LV2_BOOT_H

#include "guest_image.h"

enum { LV2_BOOT_SYNC_CAPACITY = 32 };

struct lv2_mutex {
    uint32_t id;
    uint32_t protocol;
    bool recursive;
    uint32_t locks;
    char name[9];
};

struct lv2_condition {
    uint32_t id;
    uint32_t mutex_id;
    char name[9];
};

struct lv2_light_mutex {
    uint32_t id;
    uint32_t protocol;
    uint32_t control;
    uint64_t name;
};

struct lv2_boot {
    struct lv2_mutex mutexes[LV2_BOOT_SYNC_CAPACITY];
    size_t mutex_count;
    struct lv2_condition conditions[LV2_BOOT_SYNC_CAPACITY];
    size_t condition_count;
    struct lv2_light_mutex light_mutexes[LV2_BOOT_SYNC_CAPACITY];
    size_t light_mutex_count;
    uint32_t next_allocation;
};

#define PS3_TIMEBASE_FREQUENCY UINT32_C(79800000)

#ifdef __cplusplus
extern "C" {
#endif

uint32_t lv2_boot_call(struct lv2_boot *lv2, struct guest_image *memory, uint64_t pc,
                      uint64_t number, const uint64_t args[6]);

#ifdef __cplusplus
}
#endif

#endif

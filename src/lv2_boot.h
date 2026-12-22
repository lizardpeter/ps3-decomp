#ifndef PS3_LV2_BOOT_H
#define PS3_LV2_BOOT_H

#include "guest_image.h"

enum {
    LV2_BOOT_SYNC_CAPACITY = 2048,
    LV2_BOOT_CONTAINER_CAPACITY = 32,
    LV2_BOOT_THREAD_CAPACITY = 256,
};

struct lv2_semaphore {
    uint32_t id;
    uint32_t protocol;
    int32_t value;
    int32_t maximum;
    char name[9];
};

struct lv2_mutex {
    uint32_t id;
    uint32_t protocol;
    bool recursive;
    uint32_t locks;
    uint32_t owner;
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
    uint32_t signaled; /* released while nobody slept */
    uint64_t name;
};

struct lv2_rwlock {
    uint32_t id;
    uint32_t protocol;
    uint32_t readers;
    uint32_t writers;
    char name[9];
};

struct lv2_event_queue {
    uint32_t id;
    uint64_t key;
    uint32_t protocol;
    uint32_t type;
    uint32_t capacity;
    char name[9];
};

struct lv2_event_port {
    uint32_t id;
    uint64_t name;
    uint32_t type;
    uint32_t queue_id;
};

struct lv2_memory_container {
    uint32_t size;
    uint32_t allocated;
};

struct lv2_user_allocation {
    uint32_t base;
    uint32_t size;
    struct lv2_memory_container *container;
};

struct lv2_ppu_thread {
    uint32_t id; /* 0 in a free slot */
    uint32_t generation;
    uint32_t entry;
    uint32_t toc;
    uint32_t tls;
    uint32_t stack_base;
    uint32_t stack_size;
    int32_t priority;
    uint64_t argument;
    uint64_t flags;
    char name[28];
};

struct lv2_event_flag {
    uint32_t id;
    uint32_t protocol;
    uint32_t type;
    uint64_t value;
    char name[9];
};

struct lv2_shared_memory {
    uint32_t id;
    uint32_t size;
    uint32_t mapped_addr;
};

struct lv2_light_cond {
    uint32_t id;
    uint32_t lwmutex_id;
    uint32_t control;
    uint64_t name;
};

struct lv2_boot {
    struct lv2_semaphore semaphores[LV2_BOOT_SYNC_CAPACITY];
    size_t semaphore_count;
    struct lv2_mutex mutexes[LV2_BOOT_SYNC_CAPACITY];
    size_t mutex_count;
    struct lv2_condition conditions[LV2_BOOT_SYNC_CAPACITY];
    size_t condition_count;
    struct lv2_light_mutex light_mutexes[LV2_BOOT_SYNC_CAPACITY];
    size_t light_mutex_count;
    struct lv2_light_cond light_conds[LV2_BOOT_SYNC_CAPACITY];
    size_t light_cond_count;
    struct lv2_rwlock rwlocks[LV2_BOOT_SYNC_CAPACITY];
    size_t rwlock_count;
    struct lv2_event_queue event_queues[LV2_BOOT_SYNC_CAPACITY];
    size_t event_queue_count;
    struct lv2_event_port event_ports[LV2_BOOT_SYNC_CAPACITY];
    size_t event_port_count;
    struct lv2_event_flag event_flags[LV2_BOOT_SYNC_CAPACITY];
    size_t event_flag_count;
    struct lv2_memory_container containers[LV2_BOOT_CONTAINER_CAPACITY];
    uint32_t container_count;
    struct lv2_ppu_thread threads[LV2_BOOT_THREAD_CAPACITY];
    size_t thread_count;
    uint32_t memory_committed;
    uint32_t next_allocation;
    struct {
        uint32_t base, size;
    } reserved_ranges[16];
    struct lv2_user_allocation user_allocations[GUEST_REGION_COUNT];
    size_t user_allocation_count;
    struct lv2_shared_memory shared_memories[64];
    size_t shared_memory_count;
    uint32_t rsx_event_queue_id;
    uint32_t rsx_dma_ctrl;
    uint32_t rsx_drv_info;
    struct {
        uint32_t io;
        uint32_t ea;
        uint32_t size;
    } rsx_iomap[32];
    size_t rsx_iomap_count;
    uint32_t rsx_display_w;
    uint32_t rsx_display_h;
    uint32_t rsx_display_pitch[8];
    uint32_t rsx_display_offset[8];
    uint64_t disk_sectors; /* size of the hard disk, or 0 for 32 GiB */
    int64_t clock_offset; /* guest wall clock minus host wall clock, seconds */
    int32_t timezone_minutes;
    int32_t summer_time_minutes;
    uint32_t cfg_event_queue_id;
    uint32_t cfg_handle;
    uint32_t cfg_next_listener;
    uint32_t pad_listener_handle;
    uint32_t bt_hid_listeners[4];
    uint32_t bt_hid_listener_count;
    uint32_t bt_hid_sent_count;
    bool pad_connect_sent;
    bool pad_connected;
    uint16_t pad_btn0;
    uint16_t pad_btn2;
    uint16_t pad_btn3;
    uint32_t pad_read_count;
};

#define LV2_BOOT_MAIN_PPU_ID UINT32_C(0x01000000)
#define PS3_TIMEBASE_FREQUENCY UINT32_C(79800000)

#ifdef __cplusplus
extern "C" {
#endif

struct lv2_semaphore *lv2_boot_get_semaphore(struct lv2_boot *lv2, uint32_t id);
struct lv2_mutex *lv2_boot_get_mutex(struct lv2_boot *lv2, uint32_t id);
const struct lv2_condition *lv2_boot_get_condition(const struct lv2_boot *lv2, uint32_t id);
struct lv2_event_flag *lv2_boot_get_event_flag(struct lv2_boot *lv2, uint32_t id);
uint32_t lv2_boot_change_mutex(struct lv2_mutex *mutex, uint32_t thread_id, bool lock);

struct lv2_memory_container *lv2_boot_get_container(struct lv2_boot *lv2, uint32_t id);
uint32_t lv2_boot_create_ppu_thread(struct lv2_boot *lv2, struct guest_image *memory,
                                   const uint64_t args[8]);
const struct lv2_ppu_thread *lv2_boot_get_ppu_thread(const struct lv2_boot *lv2, uint32_t id);

/* The thread must have ended. Its stack goes back to the pool. */
void lv2_boot_release_ppu_thread(struct lv2_boot *lv2, struct guest_image *memory, uint32_t id);

/* Whether to log this system call. Only the first calls of each number are, as some run hundreds of times a second,
 * unless PS3_VSH_LOG=all is set. Execution lock held. */
bool lv2_boot_logs(uint64_t number);

uint32_t lv2_boot_call(struct lv2_boot *lv2, struct guest_image *memory, uint64_t pc,
                      uint64_t number, const uint64_t args[8]);

#ifdef __cplusplus
}
#endif

#endif

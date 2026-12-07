#include "lv2_boot.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define CELL_EAGAIN UINT32_C(0x80010001)
#define CELL_EINVAL UINT32_C(0x80010002)
#define CELL_ENOMEM UINT32_C(0x80010004)
#define CELL_ENOSYS UINT32_C(0x80010003)
#define CELL_ESRCH UINT32_C(0x80010005)
#define CELL_ENOENT UINT32_C(0x80010006)
#define CELL_EDEADLK UINT32_C(0x80010008)
#define CELL_EPERM UINT32_C(0x80010009)
#define CELL_EFAULT UINT32_C(0x8001000d)
#define CELL_EEXIST UINT32_C(0x80010014)
#define CELL_EISCONN UINT32_C(0x80010015)

static uint32_t mutex_create(struct lv2_boot *lv2, struct guest_image *memory,
                             uint64_t out, uint64_t attr)
{
    const uint8_t *data = guest_span(memory, attr, 40, false);
    if (!data || !guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    const uint32_t protocol = (uint32_t)guest_read(memory, attr, 4);
    const uint32_t recursive = (uint32_t)guest_read(memory, attr + 4, 4);
    const uint32_t shared = (uint32_t)guest_read(memory, attr + 8, 4);
    if (protocol < 1 || protocol > 3 || (recursive != 0x10 && recursive != 0x20) || shared != 0x200)
        return CELL_EINVAL;
    if (lv2->mutex_count == LV2_BOOT_SYNC_CAPACITY)
        return CELL_EAGAIN;

    struct lv2_mutex *mutex = &lv2->mutexes[lv2->mutex_count];
    mutex->id = UINT32_C(0x85000000) + (uint32_t)lv2->mutex_count * 0x100;
    mutex->protocol = protocol;
    mutex->recursive = recursive == 0x10;
    memcpy(mutex->name, data + 32, 8);
    mutex->name[8] = '\0';
    guest_write(memory, out, 4, mutex->id);
    ++lv2->mutex_count;
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (%s, %s)\n",
           out, mutex->id, mutex->name, mutex->recursive ? "recursive" : "non-recursive");
    return 0;
}

/* The startup host has a single PPU thread. The lock count belongs to that thread. */
static uint32_t mutex_change_lock(struct lv2_boot *lv2, uint32_t id, bool lock)
{
    for (size_t index = 0; index < lv2->mutex_count; ++index) {
        struct lv2_mutex *mutex = &lv2->mutexes[index];
        if (mutex->id != id)
            continue;
        if (lock) {
            if (mutex->locks && !mutex->recursive)
                return CELL_EDEADLK;
            if (mutex->locks == UINT32_MAX)
                return CELL_EAGAIN;
            ++mutex->locks;
        } else {
            if (!mutex->locks)
                return CELL_EPERM;
            --mutex->locks;
        }
        return 0;
    }
    return CELL_ESRCH;
}

static uint32_t condition_create(struct lv2_boot *lv2, struct guest_image *memory,
                                 uint64_t out, uint32_t mutex_id, uint64_t attr)
{
    size_t index = 0;
    while (index < lv2->mutex_count && lv2->mutexes[index].id != mutex_id)
        ++index;
    if (index == lv2->mutex_count)
        return CELL_ESRCH;
    const uint8_t *data = guest_span(memory, attr, 24, false);
    if (!data || !guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    if (guest_read(memory, attr, 4) != 0x200)
        return CELL_EINVAL;
    if (lv2->condition_count == LV2_BOOT_SYNC_CAPACITY)
        return CELL_EAGAIN;

    struct lv2_condition *condition = &lv2->conditions[lv2->condition_count];
    condition->id = UINT32_C(0x86000000) + (uint32_t)lv2->condition_count * 0x100;
    condition->mutex_id = mutex_id;
    memcpy(condition->name, data + 16, 8);
    condition->name[8] = '\0';
    guest_write(memory, out, 4, condition->id);
    ++lv2->condition_count;
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (%s, mutex 0x%08" PRIx32 ")\n",
           out, condition->id, condition->name, mutex_id);
    return 0;
}

static uint32_t light_mutex_create(struct lv2_boot *lv2, struct guest_image *memory,
                                   const uint64_t args[6])
{
    const uint32_t protocol = (uint32_t)args[1];
    if (protocol != 1 && protocol != 2 && protocol != 4)
        return CELL_EINVAL;
    if (!guest_span(memory, args[0], 4, true) || !guest_span(memory, args[2], 20, true))
        return CELL_EFAULT;
    if (lv2->light_mutex_count == LV2_BOOT_SYNC_CAPACITY)
        return CELL_EAGAIN;

    struct lv2_light_mutex *mutex = &lv2->light_mutexes[lv2->light_mutex_count];
    mutex->id = UINT32_C(0x95000000) + (uint32_t)lv2->light_mutex_count * 0x100;
    mutex->protocol = protocol;
    mutex->control = (uint32_t)args[2];
    mutex->name = (args[3] & UINT32_C(0x80000000)) ? args[4] : 0;
    guest_write(memory, args[0], 4, mutex->id);
    ++lv2->light_mutex_count;
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (control 0x%08" PRIx32 ")\n",
           args[0], mutex->id, mutex->control);
    return 0;
}

static uint32_t rwlock_create(struct lv2_boot *lv2, struct guest_image *memory,
                              uint64_t out, uint64_t attr)
{
    const uint8_t *data = guest_span(memory, attr, 32, false);
    if (!data || !guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    const uint32_t protocol = (uint32_t)guest_read(memory, attr, 4);
    const uint32_t shared = (uint32_t)guest_read(memory, attr + 4, 4);
    if ((protocol != 1 && protocol != 2) || shared != 0x200)
        return CELL_EINVAL;
    if (lv2->rwlock_count == LV2_BOOT_SYNC_CAPACITY)
        return CELL_EAGAIN;

    struct lv2_rwlock *lock = &lv2->rwlocks[lv2->rwlock_count];
    lock->id = UINT32_C(0x88000000) + (uint32_t)lv2->rwlock_count * 0x100;
    lock->protocol = protocol;
    lock->readers = 0;
    memcpy(lock->name, data + 24, 8);
    lock->name[8] = '\0';
    guest_write(memory, out, 4, lock->id);
    ++lv2->rwlock_count;
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (%s)\n", out, lock->id, lock->name);
    return 0;
}

/* All read acquisitions in this host belong to its single PPU thread. */
static uint32_t rwlock_change_read(struct lv2_boot *lv2, uint32_t id, bool acquire)
{
    for (size_t index = 0; index < lv2->rwlock_count; ++index) {
        struct lv2_rwlock *lock = &lv2->rwlocks[index];
        if (lock->id != id)
            continue;
        if (acquire) {
            if (lock->readers == UINT32_MAX)
                return CELL_EAGAIN;
            ++lock->readers;
        } else {
            if (!lock->readers)
                return CELL_EPERM;
            --lock->readers;
        }
        return 0;
    }
    return CELL_ESRCH;
}

static uint32_t event_queue_create(struct lv2_boot *lv2, struct guest_image *memory,
                                   const uint64_t args[6])
{
    const uint64_t out = args[0], attr = args[1], key = args[2];
    const uint32_t capacity = (uint32_t)args[3];
    const uint8_t *data = guest_span(memory, attr, 16, false);
    if (!data || !guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    const uint32_t protocol = (uint32_t)guest_read(memory, attr, 4);
    const uint32_t type = (uint32_t)guest_read(memory, attr + 4, 4);
    if ((protocol != 1 && protocol != 2) || (type != 1 && type != 2)
        || capacity == 0 || capacity > 127)
        return CELL_EINVAL;
    if (key) {
        for (size_t index = 0; index < lv2->event_queue_count; ++index)
            if (lv2->event_queues[index].key == key)
                return CELL_EEXIST;
    }
    if (lv2->event_queue_count == LV2_BOOT_SYNC_CAPACITY)
        return CELL_EAGAIN;

    struct lv2_event_queue *queue = &lv2->event_queues[lv2->event_queue_count];
    queue->id = UINT32_C(0x8d000000) + (uint32_t)lv2->event_queue_count * 0x100;
    queue->key = key;
    queue->protocol = protocol;
    queue->type = type;
    queue->capacity = capacity;
    memcpy(queue->name, data + 8, 8);
    queue->name[8] = '\0';
    guest_write(memory, out, 4, queue->id);
    ++lv2->event_queue_count;
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (%s, capacity %" PRIu32 ")\n",
           out, queue->id, queue->name, capacity);
    return 0;
}

static uint32_t event_port_create(struct lv2_boot *lv2, struct guest_image *memory,
                                  uint64_t out, uint32_t type, uint64_t name)
{
    if (!guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    if (type != 1 && type != 3)
        return CELL_EINVAL;
    if (lv2->event_port_count == LV2_BOOT_SYNC_CAPACITY)
        return CELL_EAGAIN;

    struct lv2_event_port *port = &lv2->event_ports[lv2->event_port_count];
    port->id = UINT32_C(0x0e000000) + (uint32_t)lv2->event_port_count * 0x100;
    port->type = type;
    port->name = name;
    port->queue_id = 0;
    guest_write(memory, out, 4, port->id);
    ++lv2->event_port_count;
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 "\n", out, port->id);
    return 0;
}

static uint32_t event_port_connect(struct lv2_boot *lv2, uint32_t port_id, uint64_t queue_ref,
                                   bool ipc)
{
    if (ipc && !queue_ref)
        return CELL_EINVAL;
    size_t port_index = 0;
    while (port_index < lv2->event_port_count && lv2->event_ports[port_index].id != port_id)
        ++port_index;
    size_t queue_index = 0;
    while (queue_index < lv2->event_queue_count) {
        const struct lv2_event_queue *queue = &lv2->event_queues[queue_index];
        if ((ipc ? queue->key : queue->id) == queue_ref)
            break;
        ++queue_index;
    }
    if (port_index == lv2->event_port_count || queue_index == lv2->event_queue_count)
        return CELL_ESRCH;
    struct lv2_event_port *port = &lv2->event_ports[port_index];
    if (port->type != (ipc ? 3u : 1u))
        return CELL_EINVAL;
    if (port->queue_id)
        return CELL_EISCONN;
    port->queue_id = lv2->event_queues[queue_index].id;
    printf("  port 0x%08" PRIx32 " connected to queue 0x%08" PRIx32 "\n", port_id, port->queue_id);
    return 0;
}

static uint32_t memory_allocate(struct lv2_boot *lv2, struct guest_image *memory,
                                uint64_t size, uint64_t flags, uint64_t out)
{
    if (!guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    if ((flags != 0x200 && flags != 0x400) || !size)
        return CELL_EINVAL;
    const uint32_t page_size = flags == 0x200 ? 0x10000 : 0x100000;
    if (size % page_size)
        return CELL_EINVAL;
    /* Bounded user memory for the startup host. */
    const uint64_t base = ((uint64_t)lv2->next_allocation + page_size - 1) & ~(uint64_t)(page_size - 1);
    if (base >= 0x12000000 || size > 0x12000000 - base
        || !guest_map(memory, (uint32_t)base, (uint32_t)size, true))
        return CELL_ENOMEM;
    lv2->next_allocation = (uint32_t)(base + size);
    guest_write(memory, out, 4, base);
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx64 " (%" PRIu64 " bytes)\n", out, base, size);
    return 0;
}

uint32_t lv2_boot_call(struct lv2_boot *lv2, struct guest_image *memory, uint64_t pc,
                      uint64_t number, const uint64_t args[6])
{
    printf("0x%08" PRIx64 " LV2 %" PRIu64, pc, number);
    switch (number) {
    case 30:
        puts(" _sys_process_get_paramsfo (VSH has no title PARAM.SFO)");
        return CELL_ENOENT;
    case 95:
        puts(" _sys_lwmutex_create");
        return light_mutex_create(lv2, memory, args);
    case 100:
        puts(" sys_mutex_create");
        return mutex_create(lv2, memory, args[0], args[1]);
    case 102:
        puts(" sys_mutex_lock");
        return mutex_change_lock(lv2, (uint32_t)args[0], true);
    case 104:
        puts(" sys_mutex_unlock");
        return mutex_change_lock(lv2, (uint32_t)args[0], false);
    case 105:
        puts(" sys_cond_create");
        return condition_create(lv2, memory, args[0], (uint32_t)args[1], args[2]);
    case 120:
        puts(" sys_rwlock_create");
        return rwlock_create(lv2, memory, args[0], args[1]);
    case 122:
    case 123:
        puts(number == 122 ? " sys_rwlock_rlock" : " sys_rwlock_tryrlock");
        return rwlock_change_read(lv2, (uint32_t)args[0], true);
    case 124:
        puts(" sys_rwlock_runlock");
        return rwlock_change_read(lv2, (uint32_t)args[0], false);
    case 128:
        puts(" sys_event_queue_create");
        return event_queue_create(lv2, memory, args);
    case 134:
        puts(" sys_event_port_create");
        return event_port_create(lv2, memory, args[0], (uint32_t)args[1], args[2]);
    case 136:
        puts(" sys_event_port_connect_local");
        return event_port_connect(lv2, (uint32_t)args[0], (uint32_t)args[1], false);
    case 140:
        puts(" sys_event_port_connect_ipc");
        return event_port_connect(lv2, (uint32_t)args[0], args[1], true);
    case 147:
        puts(" sys_time_get_timebase_frequency");
        return PS3_TIMEBASE_FREQUENCY;
    case 348:
        puts(" sys_memory_allocate");
        return memory_allocate(lv2, memory, args[0], args[1], args[2]);
    default:
        puts(" unsupported");
        return CELL_ENOSYS;
    }
}

#include "lv2_boot.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

/* Everything that a system call prints goes through its own decision. */
static bool quiet;
#define printf(...) (quiet ? 0 : printf(__VA_ARGS__))
#define puts(text) (quiet ? 0 : puts(text))

#define CELL_EAGAIN UINT32_C(0x80010001)
#define CELL_EINVAL UINT32_C(0x80010002)
#define CELL_ENOMEM UINT32_C(0x80010004)
#define CELL_ENOSYS UINT32_C(0x80010003)
#define CELL_ESRCH UINT32_C(0x80010005)
#define CELL_EIO UINT32_C(0x8001002b)
#define CELL_ENOENT UINT32_C(0x80010006)
#define CELL_EDEADLK UINT32_C(0x80010008)
#define CELL_EPERM UINT32_C(0x80010009)
#define CELL_EBUSY UINT32_C(0x8001000a)
#define CELL_EFAULT UINT32_C(0x8001000d)
#define CELL_EEXIST UINT32_C(0x80010014)
#define CELL_EISCONN UINT32_C(0x80010015)
#define CELL_ENOTCONN UINT32_C(0x80010016)
#define CELL_EALIGN UINT32_C(0x80010010)

static bool host_random(uint8_t *data, size_t size)
{
#ifdef _WIN32
    /* RtlGenRandom, which has only this name. */
    const HMODULE library = LoadLibraryA("advapi32.dll");
    const FARPROC found = library ? GetProcAddress(library, "SystemFunction036") : NULL;
    BOOLEAN(WINAPI *fill)(void *, ULONG);
    memcpy(&fill, &found, sizeof fill);
    return fill && fill(data, (ULONG)size);
#else
    FILE *source = fopen("/dev/urandom", "rb");
    const bool done = source && fread(data, 1, size, source) == size;
    if (source)
        fclose(source);
    return done;
#endif
}

/* Every synchronization object starts with its id. Ids are multiples of 0x100, so
 * the low bit marks a free slot. A slot's next object gets a new generation, which
 * keeps stale ids from finding it. Returns NULL when the table is full. */
static void *claim_object(void *objects, size_t stride, size_t *count, uint32_t base)
{
    enum { index_shift = 8, generation_shift = 19, generations = 32 };
    size_t index = 0;
    uint32_t id = 0;
    for (; index < *count; ++index) {
        memcpy(&id, (char *)objects + index * stride, sizeof id);
        if (id & 1)
            break;
    }
    uint32_t generation = 0;
    if (index < *count)
        generation = ((id >> generation_shift) + 1) % generations;
    else if (*count == LV2_BOOT_SYNC_CAPACITY)
        return NULL;
    else
        ++*count;
    void *object = (char *)objects + index * stride;
    memset(object, 0, stride);
    id = base + (uint32_t)(index << index_shift) + (generation << generation_shift);
    memcpy(object, &id, sizeof id);
    return object;
}

static uint32_t release_object(void *objects, size_t stride, size_t count, uint32_t wanted)
{
    for (size_t index = 0; index < count; ++index) {
        char *object = (char *)objects + index * stride;
        uint32_t id;
        memcpy(&id, object, sizeof id);
        if (id != wanted)
            continue;
        memset(object, 0, stride);
        id |= 1;
        memcpy(object, &id, sizeof id);
        return 0;
    }
    return CELL_ESRCH;
}

#define CLAIM(table, count, base) claim_object(table, sizeof table[0], &count, UINT32_C(base))
#define RELEASE(table, count, id) release_object(table, sizeof table[0], count, (uint32_t)(id))

static uint32_t semaphore_create(struct lv2_boot *lv2, struct guest_image *memory,
                                 const uint64_t args[6])
{
    const uint64_t attr = args[1];
    const uint8_t *data = guest_span(memory, attr, 32, false);
    if (!data || !guest_span(memory, args[0], 4, true))
        return CELL_EFAULT;
    const uint32_t protocol = (uint32_t)guest_read(memory, attr, 4);
    const int32_t initial = (int32_t)args[2];
    const int32_t maximum = (int32_t)args[3];
    if ((protocol != 1 && protocol != 2) || initial < 0 || maximum <= 0 || initial > maximum)
        return CELL_EINVAL;
    const uint32_t shared = (uint32_t)guest_read(memory, attr + 4, 4);
    if (shared != 0x100 && shared != 0x200)
        return CELL_ENOSYS;
    struct lv2_semaphore *semaphore = CLAIM(lv2->semaphores, lv2->semaphore_count, 0x96000000);
    if (!semaphore)
        return CELL_EAGAIN;
    semaphore->protocol = protocol;
    semaphore->value = initial;
    semaphore->maximum = maximum;
    memcpy(semaphore->name, data + 24, 8);
    semaphore->name[8] = '\0';
    guest_write(memory, args[0], 4, semaphore->id);
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (%s, %" PRId32 "/%" PRId32 ")\n",
           args[0], semaphore->id, semaphore->name, initial, maximum);
    return 0;
}

struct lv2_semaphore *lv2_boot_get_semaphore(struct lv2_boot *lv2, uint32_t id)
{
    for (size_t index = 0; index < lv2->semaphore_count; ++index)
        if (lv2->semaphores[index].id == id)
            return &lv2->semaphores[index];
    return NULL;
}

static uint32_t event_flag_create(struct lv2_boot *lv2, struct guest_image *memory,
                                  const uint64_t args[6])
{
    const uint64_t out = args[0], attr = args[1], init = args[2];
    const uint8_t *data = guest_span(memory, attr, 32, false);
    if (!data || !guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    struct lv2_event_flag *flag = CLAIM(lv2->event_flags, lv2->event_flag_count, 0x98000000);
    if (!flag)
        return CELL_EAGAIN;
    flag->protocol = (uint32_t)guest_read(memory, attr, 4);
    flag->type = (uint32_t)guest_read(memory, attr + 20, 4);
    flag->value = init;
    memcpy(flag->name, data + 24, 8);
    flag->name[8] = '\0';
    guest_write(memory, out, 4, flag->id);
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (%s, init 0x%" PRIx64 ")\n",
           out, flag->id, flag->name, init);
    return 0;
}

struct lv2_event_flag *lv2_boot_get_event_flag(struct lv2_boot *lv2, uint32_t id)
{
    for (size_t index = 0; index < lv2->event_flag_count; ++index)
        if (lv2->event_flags[index].id == id)
            return &lv2->event_flags[index];
    return NULL;
}

static uint32_t mutex_create(struct lv2_boot *lv2, struct guest_image *memory,
                             uint64_t out, uint64_t attr)
{
    const uint8_t *data = guest_span(memory, attr, 40, false);
    if (!data || !guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    const uint32_t protocol = (uint32_t)guest_read(memory, attr, 4);
    const uint32_t recursive = (uint32_t)guest_read(memory, attr + 4, 4);
    const uint32_t shared = (uint32_t)guest_read(memory, attr + 8, 4);
    if (protocol < 1 || protocol > 3 || (recursive != 0x10 && recursive != 0x20)
        || (shared != 0x100 && shared != 0x200))
        return CELL_EINVAL;
    struct lv2_mutex *mutex = CLAIM(lv2->mutexes, lv2->mutex_count, 0x85000000);
    if (!mutex)
        return CELL_EAGAIN;
    mutex->protocol = protocol;
    mutex->recursive = recursive == 0x10;
    memcpy(mutex->name, data + 32, 8);
    mutex->name[8] = '\0';
    guest_write(memory, out, 4, mutex->id);
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (%s, %s)\n",
           out, mutex->id, mutex->name, mutex->recursive ? "recursive" : "non-recursive");
    return 0;
}

struct lv2_mutex *lv2_boot_get_mutex(struct lv2_boot *lv2, uint32_t id)
{
    for (size_t index = 0; index < lv2->mutex_count; ++index)
        if (lv2->mutexes[index].id == id)
            return &lv2->mutexes[index];
    return NULL;
}

static uint32_t mutex_destroy(struct lv2_boot *lv2, uint32_t id)
{
    const struct lv2_mutex *mutex = lv2_boot_get_mutex(lv2, id);
    if (!mutex)
        return CELL_ESRCH;
    if (mutex->owner)
        return CELL_EBUSY;
    for (size_t index = 0; index < lv2->condition_count; ++index)
        if (!(lv2->conditions[index].id & 1) && lv2->conditions[index].mutex_id == id)
            return CELL_EPERM;
    return RELEASE(lv2->mutexes, lv2->mutex_count, id);
}

const struct lv2_condition *lv2_boot_get_condition(const struct lv2_boot *lv2, uint32_t id)
{
    for (size_t index = 0; index < lv2->condition_count; ++index)
        if (lv2->conditions[index].id == id)
            return &lv2->conditions[index];
    return NULL;
}

uint32_t lv2_boot_change_mutex(struct lv2_mutex *mutex, uint32_t thread_id, bool lock)
{
    if (!mutex)
        return CELL_ESRCH;
    if (lock) {
        if (mutex->owner && mutex->owner != thread_id)
            return CELL_EBUSY;
        if (mutex->owner && !mutex->recursive)
            return CELL_EDEADLK;
        if (mutex->locks == UINT32_MAX)
            return CELL_EAGAIN;
        mutex->owner = thread_id;
        ++mutex->locks;
    } else {
        if (mutex->owner != thread_id)
            return CELL_EPERM;
        if (!--mutex->locks)
            mutex->owner = 0;
    }
    return 0;
}

static uint32_t condition_create(struct lv2_boot *lv2, struct guest_image *memory,
                                 uint64_t out, uint32_t mutex_id, uint64_t attr)
{
    if (!lv2_boot_get_mutex(lv2, mutex_id))
        return CELL_ESRCH;
    const uint8_t *data = guest_span(memory, attr, 24, false);
    if (!data || !guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    const uint32_t shared = (uint32_t)guest_read(memory, attr, 4);
    if (shared != 0x100 && shared != 0x200)
        return CELL_EINVAL;
    struct lv2_condition *condition = CLAIM(lv2->conditions, lv2->condition_count, 0x86000000);
    if (!condition)
        return CELL_EAGAIN;
    condition->mutex_id = mutex_id;
    memcpy(condition->name, data + 16, 8);
    condition->name[8] = '\0';
    guest_write(memory, out, 4, condition->id);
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
    struct lv2_light_mutex *mutex = CLAIM(lv2->light_mutexes, lv2->light_mutex_count, 0x95000000);
    if (!mutex)
        return CELL_EAGAIN;
    mutex->protocol = protocol;
    mutex->control = (uint32_t)args[2];
    mutex->name = (args[3] & UINT32_C(0x80000000)) ? args[4] : 0;
    guest_write(memory, args[0], 4, mutex->id);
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
    if ((protocol != 1 && protocol != 2) || (shared != 0x100 && shared != 0x200))
        return CELL_EINVAL;
    struct lv2_rwlock *lock = CLAIM(lv2->rwlocks, lv2->rwlock_count, 0x88000000);
    if (!lock)
        return CELL_EAGAIN;
    lock->protocol = protocol;
    lock->readers = 0;
    lock->writers = 0;
    memcpy(lock->name, data + 24, 8);
    lock->name[8] = '\0';
    guest_write(memory, out, 4, lock->id);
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

static uint32_t rwlock_change_write(struct lv2_boot *lv2, uint32_t id, bool acquire)
{
    for (size_t index = 0; index < lv2->rwlock_count; ++index) {
        struct lv2_rwlock *lock = &lv2->rwlocks[index];
        if (lock->id != id)
            continue;
        if (acquire) {
            if (lock->writers == UINT32_MAX)
                return CELL_EAGAIN;
            ++lock->writers;
        } else {
            if (!lock->writers)
                return CELL_EPERM;
            --lock->writers;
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
    struct lv2_event_queue *queue = CLAIM(lv2->event_queues, lv2->event_queue_count, 0x8d000000);
    if (!queue)
        return CELL_EAGAIN;
    queue->key = key;
    queue->protocol = protocol;
    queue->type = type;
    queue->capacity = capacity;
    memcpy(queue->name, data + 8, 8);
    queue->name[8] = '\0';
    guest_write(memory, out, 4, queue->id);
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
    struct lv2_event_port *port = CLAIM(lv2->event_ports, lv2->event_port_count, 0x0e000000);
    if (!port)
        return CELL_EAGAIN;
    port->type = type;
    port->name = name;
    port->queue_id = 0;
    guest_write(memory, out, 4, port->id);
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

/* The startup host models a 224 MiB user-memory pool. */
enum {
    memory_pool_size = 0x10000000,
    memory_address_limit = 0x20000000,
    memory_container_id_base = 0x3f000000,
    first_worker_id = LV2_BOOT_MAIN_PPU_ID + 1,
};

static uint32_t memory_container_create(struct lv2_boot *lv2, struct guest_image *memory,
                                        uint64_t out, uint64_t request)
{
    if (!guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    const uint64_t size = request & ~UINT64_C(0xfffff);
    if (!size || size > memory_pool_size - lv2->memory_committed)
        return CELL_ENOMEM;
    if (lv2->container_count == LV2_BOOT_CONTAINER_CAPACITY)
        return CELL_EAGAIN;

    const uint32_t index = lv2->container_count++;
    lv2->containers[index].size = (uint32_t)size;
    lv2->memory_committed += (uint32_t)size;
    const uint32_t id = memory_container_id_base + index;
    guest_write(memory, out, 4, id);
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (%" PRIu64 " bytes reserved)\n",
           out, id, size);
    return 0;
}

struct lv2_memory_container *lv2_boot_get_container(struct lv2_boot *lv2, uint32_t id)
{
    const uint32_t index = id - memory_container_id_base;
    return index < lv2->container_count && lv2->containers[index].size ? &lv2->containers[index] : NULL;
}

static uint32_t memory_allocate(struct lv2_boot *lv2, struct guest_image *memory,
                                uint64_t size, uint64_t flags, uint64_t out,
                                struct lv2_memory_container *container)
{
    if (!guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    if (flags != 0x200 && flags != 0x400 && !(container && flags == 0)) {
        printf("  memory_allocate invalid flags=0x%" PRIx64 " size=0x%" PRIx64 "\n", flags, size);
        return CELL_EINVAL;
    }
    const uint32_t page_size = flags == 0x200 ? 0x10000 : 0x100000;
    if (!size || size % page_size) {
        printf("  memory_allocate bad size=0x%" PRIx64 " page=0x%" PRIx32 "\n", size, page_size);
        return container ? CELL_EALIGN : CELL_EINVAL;
    }
    const uint32_t available = container ? container->size - container->allocated
                                         : memory_pool_size - lv2->memory_committed;
    if (size > available) {
        printf("  memory_allocate OOM size=0x%" PRIx64 " avail=0x%" PRIx32 "\n", size, available);
        return CELL_ENOMEM;
    }
    const uint64_t mask = (uint64_t)page_size - 1;
    uint64_t base = ((uint64_t)lv2->next_allocation + mask) & ~mask;
    size_t index = 0;
    while (index < memory->count && base < memory_address_limit) {
        const struct guest_region *region = &memory->regions[index++];
        const uint64_t end = (uint64_t)region->base + region->size;
        if (base < end && base + size > region->base) {
            base = (end + mask) & ~mask;
            index = 0;
        }
    }
    if (base >= memory_address_limit || size > memory_address_limit - base
        || lv2->user_allocation_count == GUEST_REGION_COUNT
        || !guest_map(memory, (uint32_t)base, (uint32_t)size, true)) {
        printf("  memory_allocate map failed base=0x%" PRIx64 " size=0x%" PRIx64 " regions=%zu/%d\n",
               base, size, memory->count, GUEST_REGION_COUNT);
        return CELL_ENOMEM;
    }

    lv2->user_allocations[lv2->user_allocation_count++] = (struct lv2_user_allocation){
        (uint32_t)base, (uint32_t)size, container,
    };

    if (container)
        container->allocated += (uint32_t)size;
    else
        lv2->memory_committed += (uint32_t)size;
    lv2->next_allocation = (uint32_t)(base + size);
    guest_write(memory, out, 4, base);
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx64 " (%" PRIu64 " bytes)\n", out, base, size);
    return 0;
}

static uint32_t memory_free(struct lv2_boot *lv2, struct guest_image *memory, uint32_t base)
{
    for (size_t index = 0; index < lv2->user_allocation_count; ++index) {
        const struct lv2_user_allocation allocation = lv2->user_allocations[index];
        if (allocation.base != base)
            continue;
        if (!guest_unmap(memory, base))
            return CELL_EINVAL;
        if (allocation.container)
            allocation.container->allocated -= allocation.size;
        else
            lv2->memory_committed -= allocation.size;
        lv2->user_allocations[index] = lv2->user_allocations[--lv2->user_allocation_count];
        if (base < lv2->next_allocation)
            lv2->next_allocation = base;
        printf("  Freed %" PRIu32 " bytes at 0x%08" PRIx32 "\n", allocation.size, base);
        return 0;
    }
    return CELL_EINVAL;
}

/* The lowest free address in [from, limit), or 0. */
static uint64_t find_gap(const struct guest_image *memory, uint64_t from, uint64_t size,
                         uint64_t align, uint64_t limit)
{
    uint64_t base = (from + align - 1) & ~(align - 1);
    for (size_t index = 0; index < memory->count && base + size <= limit;) {
        const struct guest_region *region = &memory->regions[index++];
        const uint64_t end = (uint64_t)region->base + region->size;
        if (base < end && base + size > region->base) {
            base = (end + align - 1) & ~(align - 1);
            index = 0;
        }
    }
    return size && base + size <= limit ? base : 0;
}

uint32_t lv2_boot_create_ppu_thread(struct lv2_boot *lv2, struct guest_image *memory,
                                   const uint64_t args[8])
{
    if (!guest_span(memory, args[0], 8, true) || !guest_span(memory, args[1], 8, false))
        return CELL_EFAULT;
    const uint32_t entry_descriptor = (uint32_t)guest_read(memory, args[1], 4);
    if (!guest_span(memory, entry_descriptor, 8, false))
        return CELL_EFAULT;
    struct lv2_ppu_thread thread = {
        .entry = (uint32_t)guest_read(memory, entry_descriptor, 4),
        .toc = (uint32_t)guest_read(memory, entry_descriptor + 4, 4),
        .tls = (uint32_t)guest_read(memory, args[1] + 4, 4),
        .priority = (int32_t)args[4],
        .argument = args[2],
        .flags = args[6],
    };
    if (thread.entry % 4 || !guest_span(memory, thread.entry, 4, false))
        return CELL_EFAULT;
    if (thread.priority < -512 || thread.priority > 3071)
        return CELL_EINVAL;
    if ((thread.flags & 3) == 3)
        return CELL_EPERM;
    if (args[3] || thread.flags > 2)
        return CELL_ENOSYS;

    if (args[7]) {
        for (size_t i = 0; i + 1 < sizeof thread.name; ++i) {
            const uint8_t *byte = guest_span(memory, args[7] + i, 1, false);
            if (!byte)
                return CELL_EFAULT;
            thread.name[i] = (char)*byte;
            if (!*byte)
                break;
        }
    }

    uint64_t size = args[5];
    if (size > memory_pool_size)
        return CELL_ENOMEM;
    size = size ? (size + 0xfff) & ~UINT64_C(0xfff) : 0x1000;
    if (size > memory_pool_size - lv2->memory_committed)
        return CELL_ENOMEM;
    size_t slot = 0;
    while (slot < lv2->thread_count && lv2->threads[slot].id)
        ++slot;
    if (slot == LV2_BOOT_THREAD_CAPACITY)
        return CELL_EAGAIN;
    const uint64_t base = find_gap(memory, 0xd0010000, size, 0x1000, 0xe0000000);
    if (!base || !guest_map(memory, (uint32_t)base, (uint32_t)size, true))
        return CELL_ENOMEM;

    thread.stack_base = (uint32_t)base;
    thread.stack_size = (uint32_t)size;
    if (slot == lv2->thread_count)
        ++lv2->thread_count;
    else
        thread.generation = (lv2->threads[slot].generation + 1) % 0x800;
    const uint32_t id = first_worker_id + (uint32_t)slot + (thread.generation << 12);
    thread.id = id;
    lv2->threads[slot] = thread;
    lv2->memory_committed += thread.stack_size;
    guest_write(memory, args[0], 8, id);
    printf("LV2 52 created PPU thread 0x%08" PRIx32 " (%s), entry 0x%08" PRIx32
           ", TOC 0x%08" PRIx32 ", TLS 0x%08" PRIx32 ", stack %" PRIu32 " bytes\n",
           id, thread.name, thread.entry, thread.toc, thread.tls, thread.stack_size);
    return 0;
}

const struct lv2_ppu_thread *lv2_boot_get_ppu_thread(const struct lv2_boot *lv2, uint32_t id)
{
    for (size_t index = 0; id && index < lv2->thread_count; ++index)
        if (lv2->threads[index].id == id)
            return &lv2->threads[index];
    return NULL;
}

void lv2_boot_release_ppu_thread(struct lv2_boot *lv2, struct guest_image *memory, uint32_t id)
{
    const struct lv2_ppu_thread *found = lv2_boot_get_ppu_thread(lv2, id);
    if (!found)
        return;
    struct lv2_ppu_thread *thread = &lv2->threads[found - lv2->threads];
    guest_unmap(memory, thread->stack_base);
    lv2->memory_committed -= thread->stack_size;
    *thread = (struct lv2_ppu_thread){.generation = thread->generation};
}

static uint32_t system_manager_get_params(struct guest_image *memory, const uint64_t args[6])
{
    static const struct {
        size_t width;
        uint64_t value;
    } defaults[] = {{1, 0}, {1, 0}, {4, 0x200}, {8, 7}};

    /* Standalone host values for the four outputs consumed by VSH. */
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; ++i)
        if (!guest_span(memory, args[i], defaults[i].width, true))
            return CELL_EFAULT;
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; ++i)
        guest_write(memory, args[i], defaults[i].width, defaults[i].value);
    return 0;
}

static uint32_t shared_memory_create(struct lv2_boot *lv2, struct guest_image *memory,
                                     uint64_t size, uint64_t out)
{
    enum { capacity = sizeof lv2->shared_memories / sizeof lv2->shared_memories[0] };
    if (!guest_span(memory, out, 4, true))
        return CELL_EFAULT;
    size_t slot = 0;
    while (slot < lv2->shared_memory_count && lv2->shared_memories[slot].id)
        ++slot;
    if (slot == capacity)
        return CELL_ENOMEM;
    if (slot == lv2->shared_memory_count)
        ++lv2->shared_memory_count;
    struct lv2_shared_memory *shared = &lv2->shared_memories[slot];
    shared->id = UINT32_C(0x44000000) + (uint32_t)slot;
    shared->size = (uint32_t)((size + 0xffff) & ~UINT64_C(0xffff));
    shared->mapped_addr = 0;
    guest_write(memory, out, 4, shared->id);
    printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (%" PRIu32 " bytes)\n", out, shared->id, shared->size);
    return 0;
}

static uint32_t reserve_range(struct lv2_boot *lv2, const struct guest_image *memory, uint64_t size,
                              uint64_t align, uint64_t *out)
{
    enum { capacity = sizeof lv2->reserved_ranges / sizeof lv2->reserved_ranges[0] };
    const uint64_t limit = UINT64_C(0xc0000000);
    uint64_t base = find_gap(memory, 0x30000000, size, align, limit);
    for (size_t i = 0; base && i < capacity;) {
        const uint64_t start = lv2->reserved_ranges[i].base, end = start + lv2->reserved_ranges[i].size;
        ++i;
        if (base < end && base + size > start) {
            base = find_gap(memory, end, size, align, limit);
            i = 0;
        }
    }
    size_t slot = 0;
    while (slot < capacity && lv2->reserved_ranges[slot].size)
        ++slot;
    if (!base || slot == capacity)
        return CELL_ENOMEM;
    lv2->reserved_ranges[slot].base = (uint32_t)base;
    lv2->reserved_ranges[slot].size = (uint32_t)size;
    *out = base;
    return 0;
}

bool lv2_boot_logs(uint64_t number)
{
    static uint16_t counts[1024];
    static int all = -1;
    if (all < 0) {
        const char *log = getenv("PS3_VSH_LOG");
        all = log && !strcmp(log, "all");
    }
    if (all || number >= 1024 || counts[number] < 200) {
        if (number < 1024)
            ++counts[number];
        return true;
    }
    return false;
}

uint32_t lv2_boot_call(struct lv2_boot *lv2, struct guest_image *memory, uint64_t pc,
                      uint64_t number, const uint64_t args[8])
{
    /* The guest's own messages always show. */
    quiet = number != 403 && !lv2_boot_logs(number);
    if (number < 510 || number > 514)
        printf("0x%08" PRIx64 " LV2 %" PRIu64, pc, number);
    switch (number) {
    case 1:
        puts(" sys_process_getpid");
        return 1;
    case 14:
        puts(" sys_process_is_spu_lock_line_reservation_address");
        return 0;
    case 18:
        puts(" sys_process_getppid");
        return 0;
    case 19:
        puts(" sys_process_kill");
        return 0;
    case 25:
        puts(" sys_process_get_sdk_version");
        if (!guest_span(memory, args[1], 4, true))
            return CELL_EFAULT;
        guest_write(memory, args[1], 4, UINT32_C(0x00493000));
        return 0;
    case 27:
        puts(" sys_process_is_spu_lock_line_reservation_address");
        return 0;
    case 30:
        puts(" _sys_process_get_paramsfo (VSH has no title PARAM.SFO)");
        return CELL_ENOENT;
    case 43:
        puts(" sys_ppu_thread_yield");
        return 0;
    case 44:
        puts(" sys_ppu_thread_join");
        if (args[1] && guest_span(memory, args[1], 8, true))
            guest_write(memory, args[1], 8, 0);
        return 0;
    case 45:
        puts(" sys_ppu_thread_detach");
        return 0;
    case 47: {
        puts(" sys_ppu_thread_set_priority");
        const uint32_t id = (uint32_t)args[0];
        if (id == LV2_BOOT_MAIN_PPU_ID)
            return 0;
        const struct lv2_ppu_thread *thread = lv2_boot_get_ppu_thread(lv2, id);
        if (!thread)
            return CELL_ESRCH;
        lv2->threads[thread - lv2->threads].priority = (int32_t)args[1];
        return 0;
    }
    case 48: {
        puts(" sys_ppu_thread_get_priority");
        if (!guest_span(memory, args[1], 4, true))
            return CELL_EFAULT;
        const uint32_t id = (uint32_t)args[0];
        int32_t prio = 1001;
        if (id != LV2_BOOT_MAIN_PPU_ID) {
            const struct lv2_ppu_thread *thread = lv2_boot_get_ppu_thread(lv2, id);
            if (!thread)
                return CELL_ESRCH;
            prio = thread->priority;
        }
        guest_write(memory, args[1], 4, (uint32_t)prio);
        return 0;
    }
    case 55: {
        char name[28] = {0};
        if (args[1]) {
            for (size_t i = 0; i + 1 < sizeof(name); ++i) {
                const uint8_t *ch = guest_span(memory, args[1] + i, 1, false);
                if (!ch || !*ch)
                    break;
                name[i] = (char)*ch;
            }
        }
        printf(" sys_ppu_thread_rename (0x%08" PRIx64 ", \"%s\")\n", args[0], name);
        return 0;
    }
    case 56:
        puts(" sys_ppu_thread_recover_page_fault");
        return 0;
    case 70: {
        static uint32_t next_timer_id = UINT32_C(0x70000000);
        puts(" sys_timer_create");
        if (!guest_span(memory, args[0], 4, true))
            return CELL_EFAULT;
        const uint32_t id = next_timer_id++;
        guest_write(memory, args[0], 4, id);
        printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 "\n", args[0], id);
        return 0;
    }
    case 71:
        puts(" sys_timer_destroy");
        return 0;
    case 72:
        puts(" sys_timer_get_information");
        if (args[1] && guest_span(memory, args[1], 24, true))
            memset(guest_span(memory, args[1], 24, true), 0, 24);
        return 0;
    case 73:
        puts(" _sys_timer_start");
        return 0;
    case 74:
        puts(" sys_timer_stop");
        return 0;
    case 75:
        puts(" sys_timer_connect_event_queue");
        return 0;
    case 76:
        puts(" sys_timer_disconnect_event_queue");
        return 0;
    case 82:
        puts(" sys_event_flag_create");
        return event_flag_create(lv2, memory, args);
    case 83:
        puts(" sys_event_flag_destroy");
        return RELEASE(lv2->event_flags, lv2->event_flag_count, args[0]);
    case 90:
        puts(" sys_semaphore_create");
        return semaphore_create(lv2, memory, args);
    case 91:
        puts(" sys_semaphore_destroy");
        return RELEASE(lv2->semaphores, lv2->semaphore_count, args[0]);
    case 95:
        puts(" _sys_lwmutex_create");
        return light_mutex_create(lv2, memory, args);
    case 96:
        puts(" _sys_lwmutex_destroy");
        return RELEASE(lv2->light_mutexes, lv2->light_mutex_count, args[0]);
    case 100:
        puts(" sys_mutex_create");
        return mutex_create(lv2, memory, args[0], args[1]);
    case 101:
        puts(" sys_mutex_destroy");
        return mutex_destroy(lv2, (uint32_t)args[0]);
    case 102:
        puts(" sys_mutex_lock");
        return lv2_boot_change_mutex(lv2_boot_get_mutex(lv2, (uint32_t)args[0]), LV2_BOOT_MAIN_PPU_ID, true);
    case 104:
        puts(" sys_mutex_unlock");
        return lv2_boot_change_mutex(lv2_boot_get_mutex(lv2, (uint32_t)args[0]), LV2_BOOT_MAIN_PPU_ID, false);
    case 105:
        puts(" sys_cond_create");
        return condition_create(lv2, memory, args[0], (uint32_t)args[1], args[2]);
    case 106:
        puts(" sys_cond_destroy");
        return RELEASE(lv2->conditions, lv2->condition_count, args[0]);
    case 111: {
        puts(" _sys_lwcond_create");
        if (!guest_span(memory, args[0], 4, true))
            return CELL_EFAULT;
        struct lv2_light_cond *cond = CLAIM(lv2->light_conds, lv2->light_cond_count, 0x97000000);
        if (!cond)
            return CELL_EAGAIN;
        cond->lwmutex_id = (uint32_t)args[1];
        cond->control = (uint32_t)args[2];
        cond->name = args[3];
        guest_write(memory, args[0], 4, cond->id);
        printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 " (control 0x%08" PRIx32 ")\n",
               args[0], cond->id, cond->control);
        return 0;
    }
    case 112:
        puts(" _sys_lwcond_destroy");
        return RELEASE(lv2->light_conds, lv2->light_cond_count, args[0]);
    case 118: {
        puts(" sys_event_flag_clear");
        struct lv2_event_flag *flag = lv2_boot_get_event_flag(lv2, (uint32_t)args[0]);
        if (!flag)
            return CELL_ESRCH;
        flag->value &= args[1];
        return 0;
    }
    case 120:
        puts(" sys_rwlock_create");
        return rwlock_create(lv2, memory, args[0], args[1]);
    case 121:
        puts(" sys_rwlock_destroy");
        return RELEASE(lv2->rwlocks, lv2->rwlock_count, args[0]);
    case 122:
    case 123:
        puts(number == 122 ? " sys_rwlock_rlock" : " sys_rwlock_tryrlock");
        return rwlock_change_read(lv2, (uint32_t)args[0], true);
    case 124:
        puts(" sys_rwlock_runlock");
        return rwlock_change_read(lv2, (uint32_t)args[0], false);
    case 125:
    case 126:
    case 148:
        puts(number == 125 ? " sys_rwlock_wlock" : " sys_rwlock_trywlock");
        return rwlock_change_write(lv2, (uint32_t)args[0], true);
    case 127:
        puts(" sys_rwlock_wunlock");
        return rwlock_change_write(lv2, (uint32_t)args[0], false);
    case 128:
        puts(" sys_event_queue_create");
        return event_queue_create(lv2, memory, args);
    case 129:
        puts(" sys_event_queue_destroy");
        return RELEASE(lv2->event_queues, lv2->event_queue_count, args[0]);
    case 134:
        puts(" sys_event_port_create");
        return event_port_create(lv2, memory, args[0], (uint32_t)args[1], args[2]);
    case 135:
        puts(" sys_event_port_destroy");
        for (size_t i = 0; i < lv2->event_port_count; ++i)
            if (lv2->event_ports[i].id == (uint32_t)args[0] && lv2->event_ports[i].queue_id)
                return CELL_EISCONN;
        return RELEASE(lv2->event_ports, lv2->event_port_count, args[0]);
    case 136:
        puts(" sys_event_port_connect_local");
        return event_port_connect(lv2, (uint32_t)args[0], (uint32_t)args[1], false);
    case 137:
        puts(" sys_event_port_disconnect");
        for (size_t i = 0; i < lv2->event_port_count; ++i) {
            if (lv2->event_ports[i].id != (uint32_t)args[0])
                continue;
            if (!lv2->event_ports[i].queue_id)
                return CELL_ENOTCONN;
            lv2->event_ports[i].queue_id = 0;
            return 0;
        }
        return CELL_ESRCH;
    case 139: {
        puts(" sys_event_flag_get");
        struct lv2_event_flag *flag = lv2_boot_get_event_flag(lv2, (uint32_t)args[0]);
        if (!flag)
            return CELL_ESRCH;
        if (!guest_span(memory, args[1], 8, true))
            return CELL_EFAULT;
        guest_write(memory, args[1], 8, flag->value);
        return 0;
    }
    case 140:
        puts(" sys_event_port_connect_ipc");
        return event_port_connect(lv2, (uint32_t)args[0], args[1], true);
    case 141:
        puts(" sys_timer_usleep");
        return 0;
    case 142:
        puts(" sys_timer_sleep");
        return 0;
    case 119:
        /* The clock chip only counts seconds. VSH adds /setting/dateTime/diffTime to it at 0x47b49c, and takes a
         * difference of 0 for a clock that was never set (then it is 2012). So it counts from 2000-01-01. */
        printf(" sys_rtc_read (0x%" PRIx64 ")\n", args[0]);
        if (!guest_span(memory, args[0], 8, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 8, (uint64_t)time(NULL) - UINT64_C(946684800));
        return 0;
    case 143:
        printf(" sys_time_set_timezone (tz=%" PRId64 ", dst=%" PRId64 ")\n",
               (int64_t)args[0], (int64_t)args[1]);
        lv2->timezone_minutes = (int32_t)args[0];
        lv2->summer_time_minutes = (int32_t)args[1];
        return 0;
    case 144:
        puts(" sys_time_get_timezone");
        if (!guest_span(memory, args[0], 4, true) || !guest_span(memory, args[1], 4, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 4, (uint32_t)lv2->timezone_minutes);
        guest_write(memory, args[1], 4, (uint32_t)lv2->summer_time_minutes);
        return 0;
    case 145: {
        puts(" sys_time_get_current_time");
        if (!guest_span(memory, args[0], 8, true) || !guest_span(memory, args[1], 8, true))
            return CELL_EFAULT;
        struct timespec now;
        timespec_get(&now, TIME_UTC);
        guest_write(memory, args[0], 8, (uint64_t)((int64_t)now.tv_sec + lv2->clock_offset));
        guest_write(memory, args[1], 8, (uint64_t)now.tv_nsec);
        return 0;
    }
    case 146:
        printf(" sys_time_set_current_time (%" PRId64 ")\n", (int64_t)args[0]);
        lv2->clock_offset = (int64_t)args[0] - (int64_t)time(NULL);
        return 0;
    case 147:
        puts(" sys_time_get_timebase_frequency");
        return PS3_TIMEBASE_FREQUENCY;
    case 300: {
        puts(" sys_vm_memory_map");
        if (!guest_span(memory, args[5], 4, true))
            return CELL_EFAULT;
        const uint32_t vsize = (uint32_t)((args[0] + 0xffff) & ~UINT64_C(0xffff));
        if (!vsize)
            return CELL_EINVAL;
        uint64_t addr = UINT64_C(0x60000000);
        for (size_t r = 0; r < memory->count && addr + vsize <= UINT64_C(0xb0000000);) {
            const uint64_t rbase = memory->regions[r].base;
            const uint64_t rend = rbase + memory->regions[r].size;
            if (addr < rend && addr + vsize > rbase) {
                addr = (rend + 0xffff) & ~UINT64_C(0xffff);
                r = 0;
            } else {
                ++r;
            }
        }
        if (addr + vsize > UINT64_C(0xb0000000) || !guest_map(memory, (uint32_t)addr, vsize, true))
            return CELL_ENOMEM;
        guest_write(memory, args[5], 4, addr);
        printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx64 " (vsize=%" PRIu32 ", psize=%" PRIu64 ")\n",
               args[5], addr, vsize, args[1]);
        return 0;
    }
    case 301:
        puts(" sys_vm_unmap");
        guest_unmap(memory, (uint32_t)args[0]);
        return 0;
    case 302: case 303: case 304: case 305: case 306:
    case 307: case 308: case 309: case 310:
        printf(" sys_vm_%" PRIu64 "\n", number);
        return 0;
    case 311:
        puts(" sys_vm_test");
        if (args[2] && guest_span(memory, args[2], 8, true))
            guest_write(memory, args[2], 8, 0);
        return 0;
    case 312:
        puts(" sys_vm_get_statistics");
        if (args[1] && guest_span(memory, args[1], 48, true))
            memset(guest_span(memory, args[1], 48, true), 0, 48);
        return 0;
    case 324:
    case 341:
        puts(" sys_memory_container_create");
        return memory_container_create(lv2, memory, args[0], args[1]);
    case 328:
        puts(" sys_mmapper_allocate_shared_memory_from_container_ext");
        return shared_memory_create(lv2, memory, args[1], args[6]);

    case 329:
        puts(" sys_mmapper_free_shared_memory");
        for (size_t i = 0; i < lv2->shared_memory_count; ++i) {
            if (!args[0] || lv2->shared_memories[i].id != (uint32_t)args[0])
                continue;
            if (lv2->shared_memories[i].mapped_addr)
                return CELL_EBUSY;
            lv2->shared_memories[i].id = 0;
            return 0;
        }
        return CELL_ESRCH;
    case 330: {
        puts(" sys_mmapper_allocate_address");
        if (!guest_span(memory, args[3], 4, true))
            return CELL_EFAULT;
        const uint64_t size = args[0];
        const uint64_t align = args[2] >= 0x10000000 ? args[2] : 0x10000000;
        uint64_t base;
        const uint32_t result = reserve_range(lv2, memory, size, align, &base);
        if (result)
            return result;
        guest_write(memory, args[3], 4, base);
        printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx64 " (%" PRIu64 " bytes reserved)\n",
               args[3], base, size);
        return 0;
    }
    case 331:
        puts(" sys_mmapper_free_address");
        for (size_t i = 0; i < sizeof lv2->reserved_ranges / sizeof lv2->reserved_ranges[0]; ++i)
            if (lv2->reserved_ranges[i].size && lv2->reserved_ranges[i].base == (uint32_t)args[0]) {
                lv2->reserved_ranges[i].base = lv2->reserved_ranges[i].size = 0;
                return 0;
            }
        return CELL_EINVAL;
    case 332:
        puts(" sys_mmapper_allocate_shared_memory");
        return shared_memory_create(lv2, memory, args[1], args[3]);

    case 334: {
        puts(" sys_mmapper_map_shared_memory");
        const uint32_t addr = (uint32_t)args[0];
        const uint32_t id = (uint32_t)args[1];
        for (size_t i = 0; i < lv2->shared_memory_count; ++i) {
            if (lv2->shared_memories[i].id == id) {
                if (!guest_map(memory, addr, lv2->shared_memories[i].size, true))
                    return CELL_ENOMEM;
                lv2->shared_memories[i].mapped_addr = addr;
                return 0;
            }
        }
        return CELL_ESRCH;
    }
    case 335: {
        puts(" sys_mmapper_unmap_shared_memory");
        const uint32_t addr = (uint32_t)args[0];
        for (size_t i = 0; i < lv2->shared_memory_count; ++i) {
            if (lv2->shared_memories[i].mapped_addr == addr) {
                guest_unmap(memory, addr);
                lv2->shared_memories[i].mapped_addr = 0;
                if (args[1] && guest_span(memory, args[1], 4, true))
                    guest_write(memory, args[1], 4, lv2->shared_memories[i].id);
                return 0;
            }
        }
        return CELL_EINVAL;
    }
    case 337: {
        puts(" sys_mmapper_search_and_map");
        if (!guest_span(memory, args[3], 4, true))
            return CELL_EFAULT;
        const uint32_t id = (uint32_t)args[1];
        for (size_t i = 0; i < lv2->shared_memory_count; ++i) {
            if (lv2->shared_memories[i].id == id) {
                uint64_t addr = ((uint64_t)(uint32_t)args[0] + 0xffff) & ~UINT64_C(0xffff);
                const uint32_t size = lv2->shared_memories[i].size;
                for (size_t r = 0; r < memory->count && addr < UINT64_C(0xc0000000);) {
                    const uint64_t rbase = memory->regions[r].base;
                    const uint64_t rend = rbase + memory->regions[r].size;
                    if (addr < rend && addr + size > rbase) {
                        addr = (rend + 0xffff) & ~UINT64_C(0xffff);
                        r = 0;
                    } else {
                        ++r;
                    }
                }
                if (!guest_map(memory, (uint32_t)addr, size, true))
                    return CELL_ENOMEM;
                lv2->shared_memories[i].mapped_addr = (uint32_t)addr;
                guest_write(memory, args[3], 4, addr);
                printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx64 " (%" PRIu32 " bytes)\n",
                       args[3], addr, size);
                return 0;
            }
        }
        return CELL_ESRCH;
    }
    case 339:
        puts(" sys_mmapper_allocate_shared_memory_ext");
        return shared_memory_create(lv2, memory, args[1], args[5]);

    case 342:
    case 345: {
        puts(number == 342 ? " sys_memory_container_destroy" : " sys_memory_container_destroy_parent_with_childs");
        if (number == 345 && args[1])
            return CELL_EINVAL;
        struct lv2_memory_container *container = lv2_boot_get_container(lv2, (uint32_t)args[0]);
        if (!container)
            return CELL_ESRCH;
        if (container->allocated)
            return CELL_EBUSY;
        lv2->memory_committed -= container->size;
        *container = (struct lv2_memory_container){0}; /* its place stays, as allocations point into the array */
        return 0;
    }
    case 343: { /* 0x8000000000077e0c */
        puts(" sys_memory_container_get_size");
        const struct lv2_memory_container *container = lv2_boot_get_container(lv2, (uint32_t)args[1]);
        if (!container)
            return CELL_ESRCH;
        if (!guest_span(memory, args[0], 8, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 4, container->size);
        guest_write(memory, args[0] + 4, 4, container->size - container->allocated);
        return 0;
    }
    case 352:
        puts(" sys_memory_get_user_memory_size");
        if (!guest_span(memory, args[0], 8, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 4, memory_pool_size);
        guest_write(memory, args[0] + 4, 4, memory_pool_size - lv2->memory_committed);
        return 0;
    case 353:
        /* VSH asks for this when it shuts down, and ignores the answer. */
        puts(" sys_memory_get_user_memory_stat");
        if (!guest_span(memory, args[0], 28, true))
            return CELL_EFAULT;
        for (uint32_t offset = 0; offset < 28; offset += 4)
            guest_write(memory, args[0] + offset, 4, 0);
        return 0;
    case 348:
        puts(" sys_memory_allocate");
        return memory_allocate(lv2, memory, args[0], args[1], args[2], NULL);
    case 349:
        puts(" sys_memory_free");
        return memory_free(lv2, memory, (uint32_t)args[0]);
    case 350: {
        puts(" sys_memory_allocate_from_container");
        struct lv2_memory_container *container = lv2_boot_get_container(lv2, (uint32_t)args[1]);
        if (!container)
            return CELL_ESRCH;
        return memory_allocate(lv2, memory, args[0], args[2], args[3], container);
    }
    case 351:
        puts(" sys_memory_get_page_attribute");
        if (!guest_span(memory, args[0], 1, false))
            return CELL_EINVAL;
        if (args[1]) {
            if (!guest_span(memory, args[1], 24, true))
                return CELL_EFAULT;
            guest_write(memory, args[1] + 0,  8, UINT64_C(0x40000));
            guest_write(memory, args[1] + 8,  8, UINT64_C(0x0000000f00000000));
            guest_write(memory, args[1] + 16, 4, UINT32_C(0x100000));
            guest_write(memory, args[1] + 20, 4, 0);
        }
        return 0;
    case 367:
        puts(" sys_uart_initialize");
        return 0;
    case 368:
        puts(" sys_uart_receive");
        return 0;
    case 369: {
        printf(" sys_uart_send (size %" PRIu64 ", mode %" PRIu64 "):", args[1], args[2]);
        const uint32_t size = (uint32_t)args[1];
        const uint8_t *buf = size ? guest_span(memory, args[0], size, false) : NULL;
        for (uint32_t i = 0; buf && i < size && i < 32; ++i)
            printf(" %02x", buf[i]);
        putchar('\n');
        return size;
    }
    case 375: case 376: case 377:
    case 381: case 384: case 385: case 386:
        printf(" sys_sm_%" PRIu64 " (0x%" PRIx64 ")\n", number, args[0]);
        return 0;
    case 378:
        return UINT32_C(0x80010001); /* CELL_EAGAIN: no ext event pending */
    case 379:
        puts(" sys_sm_get_platform_info");
        if (args[0] && guest_span(memory, args[0], 24, true)) {
            memset(guest_span(memory, args[0], 24, true), 0, 24);
            /* Retail 4.93 platform info */
            guest_write(memory, args[0], 4, UINT32_C(0x04930000));
        }
        return 0;
    case 380:
        puts(" sys_sm_get_params (standalone defaults)");
        return system_manager_get_params(memory, args);
    case 382:
        puts(" sys_sm_initialize");
        return 0;
    case 383:
        puts(" sys_sm_get_temperature");
        if (args[1] && guest_span(memory, args[1], 4, true))
            guest_write(memory, args[1], 4, 45);
        return 0;
    case 393:
        /* A status byte and eight bytes of flags. sysconf hides the settings of hardware whose flag is clear. */
        puts(" sys_sm_get_hw_config");
        if (!guest_span(memory, args[0], 1, true) || !guest_span(memory, args[1], 8, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 1, 0);
        guest_write(memory, args[1], 8, 0);
        return 0;
    case 398: {
        puts(" sys_console_write");
        const uint32_t len = (uint32_t)args[1];
        const uint8_t *msg = len ? guest_span(memory, args[0], len, false) : NULL;
        if (msg)
            printf("  console: %.*s%s", (int)len, (const char *)msg,
                   msg[len - 1] == '\n' ? "" : "\n");
        return 0;
    }
    case 403: {
        puts(" sys_tty_write");
        const uint32_t len = (uint32_t)args[2];
        const uint8_t *msg = len ? guest_span(memory, args[1], len, false) : NULL;
        if (msg)
            printf("  tty[%" PRIu64 "]: %.*s%s", args[0], (int)len, (const char *)msg,
                   msg[len - 1] == '\n' ? "" : "\n");
        if (args[3] && guest_span(memory, args[3], 4, true))
            guest_write(memory, args[3], 4, len);
        return 0;
    }
    case 516:
        puts(" sys_config_open");
        if (!guest_span(memory, args[1], 4, true))
            return CELL_EFAULT;
        lv2->cfg_event_queue_id = (uint32_t)args[0];
        lv2->cfg_handle = UINT32_C(0x51600001);
        guest_write(memory, args[1], 4, lv2->cfg_handle);
        return 0;
    case 517:
        puts(" sys_config_close");
        return 0;
    case 518: {
        /* sys_config_get_service_event(cfg_handle, event_id, buf, size) */
        const uint32_t buf = (uint32_t)args[2];
        const uint32_t size = (uint32_t)args[3];
        if (!buf || size < 0x28u || !guest_span(memory, buf, size, true))
            return CELL_EFAULT;
        for (uint32_t i = 0; i < size; ++i)
            guest_write(memory, buf + i, 1, 0);
        if (args[1] >= 2u && args[1] < 2u + lv2->bt_hid_listener_count) {
            const uint32_t lh = lv2->bt_hid_listeners[args[1] - 2u];
            guest_write(memory, buf + 0x00u, 4, lh);
            guest_write(memory, buf + 0x08u, 8, UINT64_C(0x52100002)); /* service_handle */
            guest_write(memory, buf + 0x10u, 8, UINT64_C(1));          /* user_id != 0x12 */
            guest_write(memory, buf + 0x18u, 8, UINT64_C(0x001122334455)); /* BT MAC / device_id */
            if (size >= 0x42u) {
                guest_write(memory, buf + 0x20u, 4, 0x1Au); /* extra payload len = 26 */
                guest_write(memory, buf + 0x28u + 0x00u, 1, 1u);     /* event = added */
                guest_write(memory, buf + 0x28u + 0x01u, 1, 4u);     /* controller type */
                guest_write(memory, buf + 0x28u + 0x0Au, 2, 0x054Cu); /* Sony VID */
                guest_write(memory, buf + 0x28u + 0x0Cu, 2, 0x0268u); /* DualShock 3 PID */
            }
            printf(" sys_config_get_service_event (ev=%" PRIu64 ", bt_hid listener=0x%08" PRIx32 ")\n",
                   args[1], lh);
            return 0;
        }
        guest_write(memory, buf + 0x00u, 4, lv2->pad_listener_handle);
        guest_write(memory, buf + 0x08u, 8, UINT64_C(0x52100001)); /* service_handle */
        guest_write(memory, buf + 0x10u, 8, 0); /* port_no = 0 */
        guest_write(memory, buf + 0x18u, 8, 0);
        guest_write(memory, buf + 0x20u, 4, 0); /* extra payload len = 0 */
        printf(" sys_config_get_service_event (ev=%" PRIu64 ", listener=0x%08" PRIx32 ")\n",
               args[1], lv2->pad_listener_handle);
        return 0;
    }
    case 519: {
        const uint32_t h = UINT32_C(0x51900001) + lv2->cfg_next_listener++;
        printf(" sys_config_add_service_listener (svc=0x%016" PRIx64 " -> 0x%08" PRIx32 ")\n",
               args[1], h);
        if (args[6] && guest_span(memory, args[6], 4, true))
            guest_write(memory, args[6], 4, h);
        if (args[1] == UINT64_C(0x8000000000000001))
            lv2->pad_listener_handle = h;
        else if (args[1] == UINT64_C(0x0000000000000011) && lv2->bt_hid_listener_count < 4u)
            lv2->bt_hid_listeners[lv2->bt_hid_listener_count++] = h;
        return 0;
    }
    case 520:
        puts(" sys_config_remove_service_listener");
        return 0;
    case 521:
        puts(" sys_config_register_service");
        if (args[6] && guest_span(memory, args[6], 4, true))
            guest_write(memory, args[6], 4, UINT32_C(0x52100001));
        return 0;
    case 522:
        puts(" sys_config_unregister_service");
        return 0;
    case 523: case 524: case 525: case 526: case 527: case 528: case 529:
        printf(" sys_config_%" PRIu64 "\n", number);
        return 0;
    case 530:
        puts(" sys_usbd_initialize");
        if (!guest_span(memory, args[0], 4, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 4, UINT32_C(0x53000001));
        return 0;
    case 531:
        puts(" sys_usbd_finalize");
        return 0;
    case 532:
        puts(" sys_usbd_get_device_list");
        return 0;
    case 535:
        puts(" sys_usbd_register_ldd");
        return 0;
    case 536:
        puts(" sys_usbd_unregister_ldd");
        return 0;
    case 556:
    case 559:
    case 563:
        puts(" sys_usbd_register_extra_ldd");
        return 0;
    case 570: case 571: case 572: case 573: case 574: case 575:
    case 576: case 577: case 578: case 579: case 580: case 581:
    case 582: case 583: case 584: case 585: case 586: case 587:
    case 588: case 589: case 590: case 591: case 592: case 593:
    case 594: case 595: case 596: case 597: case 598: case 599:
        printf(" sys_bt_%" PRIu64 "\n", number);
        return 0;
    case 600:
        printf(" sys_storage_open (dev=0x%" PRIx64 ", out=0x%" PRIx64 ")\n", args[0], args[2]);
        if (args[2] && guest_span(memory, args[2], 4, true))
            guest_write(memory, args[2], 4, UINT32_C(0x60000001));
        return 0;
    case 601:
        puts(" sys_storage_close");
        return 0;
    case 602: {
        printf(" sys_storage_read (start=%" PRIu64 ", cnt=%" PRIu64 ")\n", args[2], args[3]);
        const uint64_t bytes = args[3] * 512u;
        uint8_t *dst = bytes ? guest_span(memory, args[4], (size_t)bytes, true) : NULL;
        if (dst) {
            memset(dst, 0, (size_t)bytes);
            if (args[2] == 0 && bytes >= 0x40) {
                guest_write(memory, args[4] + 0x10, 8, UINT64_C(0x000000000face0ff));
                guest_write(memory, args[4] + 0x18, 8, UINT64_C(0x00000000deadface));
                guest_write(memory, args[4] + 0x20, 8, 1);
                guest_write(memory, args[4] + 0x30, 8, UINT64_C(0x04000000));
                guest_write(memory, args[4] + 0x38, 8, 512);
            }
        }
        if (args[5] && guest_span(memory, args[5], 4, true))
            guest_write(memory, args[5], 4, args[3]);
        return 0;
    }
    case 603:
        printf(" sys_storage_write (start=%" PRIu64 ", cnt=%" PRIu64 ")\n", args[2], args[3]);
        if (args[5] && guest_span(memory, args[5], 4, true))
            guest_write(memory, args[5], 4, args[3]);
        return 0;
    case 604:
        puts(" sys_storage_send_device_command");
        return 0;
    case 605:
        puts(" sys_storage_async_configure");
        return 0;
    case 609: {
        printf(" sys_storage_get_device_info (dev=0x%" PRIx64 ")\n", args[0]);
        const uint32_t part = (uint32_t)((args[0] >> 32) & 0xffu);
        if ((args[0] & UINT64_C(0xff000000ffffffff)) == UINT64_C(0x0100000000000007) && part >= 3)
            return CELL_ENOENT;
        uint8_t *info = guest_span(memory, args[1], 0x40, true);
        if (!info)
            return CELL_EFAULT;
        memset(info, 0, 0x40);
        memcpy(info, "PS3_HDD", 7);
        guest_write(memory, args[1] + 0x28, 8, lv2->disk_sectors ? lv2->disk_sectors : UINT64_C(0x04000000));
        guest_write(memory, args[1] + 0x30, 4, 512);                  /* sector size */
        guest_write(memory, args[1] + 0x38, 1, 1);                    /* writable */
        guest_write(memory, args[1] + 0x3c, 4, 2);                    /* region count */
        return 0;
    }
    case 610:
        puts(" sys_storage_get_device_config");
        if (args[1] && guest_span(memory, args[1], 4, true))
            guest_write(memory, args[1], 4, 0);
        return 0;
    case 611:
        puts(" sys_storage_report_devices");
        return 0;
    case 612:
        puts(" sys_storage_configure_medium_event");
        return 0;
    case 613:
        puts(" sys_storage_set_medium_polling_interval");
        return 0;
    case 614: case 615: case 616: case 617: case 618: case 619:
        printf(" sys_storage_%" PRIu64 " (cmd=0x%" PRIx64 ")\n", number, args[1]);
        return 0;
    case 621:
        printf(" sys_gamepad_ycon_if (pkt=0x%" PRIx64 ")\n", args[0]);
        return 0;
    case 630:
        puts(" sys_gpio_set");
        return 0;
    case 631:
        puts(" sys_gpio_get");
        if (args[1] && guest_span(memory, args[1], 8, true))
            guest_write(memory, args[1], 8, 0);
        return 0;
    case 633:
        puts(" sys_fsw_connect_event");
        return 0;
    case 636: case 637: case 638: case 639:
    case 640: case 641: case 642: case 643: case 644: case 645:
    case 646: case 647: case 648: case 649:
        printf(" sys_fsw_%" PRIu64 " (0x%" PRIx64 ")\n", number, args[0]);
        return 0;
    case 634:
        puts(" sys_fsw_disconnect_event");
        return 0;
    case 500: {
        /* sys_hid_manager_open(device_type, port_no, *handle) */
        if (args[0] == 1 && args[1] < 8) {
            if (!args[2] || !guest_span(memory, args[2], 4, true))
                return CELL_EFAULT;
            const uint32_t handle = 1u + (uint32_t)args[1];
            guest_write(memory, args[2], 4, handle);
            lv2->pad_connected = true;
            printf(" sys_hid_manager_open (DS3 port %" PRIu64 " -> handle %u)\n", args[1], handle);
            return 0;
        }
        return CELL_ENOENT;
    }
    case 502: {
        /* sys_hid_manager_read(handle, packet_id, buf, size) */
        const uint32_t buf = (uint32_t)args[2];
        const uint32_t size = (uint32_t)args[3];
        if (args[0] >= 1 && args[0] <= 8 && buf && size >= 48u && guest_span(memory, buf, 48u, true)) {
            for (uint32_t i = 0; i < 48u; ++i)
                guest_write(memory, buf + i, 1, 0);
            guest_write(memory, buf + 0u, 2, lv2->pad_btn0);
            guest_write(memory, buf + 2u, 2, 0x007Cu);
            guest_write(memory, buf + 4u, 2, lv2->pad_btn2);
            guest_write(memory, buf + 6u, 2, lv2->pad_btn3);
            /* Analog sticks centered at 0x0080 */
            guest_write(memory, buf + 8u, 2, 0x0080u);
            guest_write(memory, buf + 10u, 2, 0x0080u);
            guest_write(memory, buf + 12u, 2, 0x0080u);
            guest_write(memory, buf + 14u, 2, 0x0080u);
            /* Sixaxis sensors centered at 0x0200 */
            guest_write(memory, buf + 40u, 2, 0x0200u);
            guest_write(memory, buf + 42u, 2, 0x0200u);
            guest_write(memory, buf + 44u, 2, 0x0200u);
            guest_write(memory, buf + 46u, 2, 0x0200u);
            ++lv2->pad_read_count;
            if (lv2->pad_read_count <= 3u || lv2->pad_btn0 || lv2->pad_btn2 || lv2->pad_btn3)
                printf(" [PAD] read #%u btn0=0x%04x btn2=0x%04x btn3=0x%04x\n",
                       lv2->pad_read_count, lv2->pad_btn0, lv2->pad_btn2, lv2->pad_btn3);
            return 48u;
        }
        return 0;
    }
    case 503: {
        /* sys_hid_manager_ioctl(handle, cmd, buf, size) */
        const uint32_t buf = (uint32_t)args[2];
        const uint32_t size = (uint32_t)args[3];
        if (buf && size > 0 && guest_span(memory, buf, size, true)) {
            for (uint32_t i = 0; i < size; ++i)
                guest_write(memory, buf + i, 1, 0);
            if (args[0] >= 1 && args[0] <= 8 && args[1] == 2 && size >= 5u) {
                guest_write(memory, buf, 4, UINT32_C(0x054C0268)); /* Sony DualShock 3 VID/PID */
                guest_write(memory, buf + 4u, 1, 3u); /* device_type = 3 (DualShock 3 / SIXAXIS) */
            }
        }
        return 0;
    }
    case 504:
        printf(" sys_hid_manager_map_logical_id_to_port_id (type=%" PRIu64 " port=%" PRIu64 " lid=%" PRIu64 ")\n",
               args[0], args[1], args[2]);
        return 0;
    case 505:
        printf(" sys_hid_manager_unmap_logical_id_to_port_id (type=%" PRIu64 " port=%" PRIu64 ")\n",
               args[0], args[1]);
        return 0;
    case 501: case 506: case 507: case 508: case 509:
        return 0;
    case 510:
        /* sys_hid_manager_check_focus() -> 1 (VSH has focus) */
        return 1;
    case 511: case 512: case 513: case 514:
        return 0;
    case 561:
        puts(" sys_av_561");
        if (args[0] && guest_span(memory, args[0], 4, true))
            guest_write(memory, args[0], 4, 1);
        return 0;
    case 635:
        printf(" sys_btsetting_if (cmd %" PRIu64 ")\n", args[0]);
        return 0;
    case 650:
        puts(" sys_rsxaudio_initialize");
        if (!guest_span(memory, args[0], 4, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 4, UINT32_C(0x65000001));
        return 0;
    case 651:
        puts(" sys_rsxaudio_finalize");
        return 0;
    case 652: {
        puts(" sys_rsxaudio_import_shared_memory");
        if (!guest_span(memory, args[1], 8, true))
            return CELL_EFAULT;
        const uint32_t addr = UINT32_C(0xbe000000);
        if (!guest_span(memory, addr, 0x100000, true) && !guest_map(memory, addr, 0x100000, true))
            return CELL_ENOMEM;
        guest_write(memory, args[1], 8, addr);
        printf("  out[0x%08" PRIx64 "] = 0x%08" PRIx32 "\n", args[1], addr);
        return 0;
    }
    case 653:
        puts(" sys_rsxaudio_unimport_shared_memory");
        return 0;
    case 654:
        puts(" sys_rsxaudio_create_connection");
        return 0;
    case 655:
        puts(" sys_rsxaudio_close_connection");
        return 0;
    case 656:
        puts(" sys_rsxaudio_prepare_process");
        return 0;
    case 657:
        puts(" sys_rsxaudio_start_process");
        return 0;
    case 658:
        puts(" sys_rsxaudio_stop_process");
        return 0;
    case 659:
        puts(" sys_rsxaudio_get_dma_param");
        if (args[2] && guest_span(memory, args[2], 8, true))
            guest_write(memory, args[2], 8, 0);
        return 0;
    case 666:
        puts(" sys_rsx_device_open");
        return 0;
    case 667:
        puts(" sys_rsx_device_close");
        return 0;
    case 668: {
        const uint32_t size = (uint32_t)args[2] ? (uint32_t)args[2] : UINT32_C(0x0f900000);
        const uint32_t base = UINT32_C(0xc0000000);
        printf(" sys_rsx_memory_allocate (size 0x%" PRIx32 ")\n", size);
        if (!guest_span(memory, args[0], 4, true) || !guest_span(memory, args[1], 8, true))
            return CELL_EFAULT;
        if (!guest_span(memory, base, size, true) && !guest_map(memory, base, size, true))
            return CELL_ENOMEM;
        guest_write(memory, args[0], 4, UINT32_C(0x5a5a5a5b));
        guest_write(memory, args[1], 8, base);
        printf("  handle=0x5a5a5a5b addr=0x%08" PRIx32 "\n", base);
        return 0;
    }
    case 669:
        puts(" sys_rsx_memory_free");
        return 0;
    case 670: {
        puts(" sys_rsx_context_allocate");
        if (!guest_span(memory, args[0], 4, true) || !guest_span(memory, args[1], 8, true) ||
            !guest_span(memory, args[2], 8, true) || !guest_span(memory, args[3], 8, true))
            return CELL_EFAULT;
        const uint32_t dma_ctrl = UINT32_C(0x40100000);
        const uint32_t drv_info = UINT32_C(0x40200000);
        const uint32_t reports  = UINT32_C(0x40300000);
        if ((!guest_span(memory, dma_ctrl, 0x10000, true) && !guest_map(memory, dma_ctrl, 0x10000, true)) ||
            (!guest_span(memory, drv_info, 0x10000, true) && !guest_map(memory, drv_info, 0x10000, true)) ||
            (!guest_span(memory, reports,  0x10000, true) && !guest_map(memory, reports,  0x10000, true)))
            return CELL_ENOMEM;
        /* Initialize RSX DMA control (put=0, get=0, ref=0xffffffff) and DriverInfo */
        guest_write(memory, dma_ctrl + 0x48, 4, UINT32_C(0xffffffff));
        guest_write(memory, drv_info + 0x00, 4, UINT32_C(0x00000211)); /* version_driver */
        guest_write(memory, drv_info + 0x04, 4, UINT32_C(0x0000005c)); /* version_gpu */
        guest_write(memory, drv_info + 0x08, 4, UINT32_C(0x0fe00000)); /* memory_size */
        guest_write(memory, drv_info + 0x0c, 4, UINT32_C(0x00000001)); /* hardware_channel */
        guest_write(memory, drv_info + 0x10, 4, UINT32_C(500000000));  /* nvcore_frequency */
        guest_write(memory, drv_info + 0x14, 4, UINT32_C(650000000));  /* memory_frequency */
        guest_write(memory, drv_info + 0x20, 4, UINT32_C(0x00001000)); /* reportsNotifyOffset */
        guest_write(memory, drv_info + 0x24, 4, UINT32_C(0x00000000)); /* reportsOffset */
        guest_write(memory, drv_info + 0x28, 4, UINT32_C(0x00001400)); /* reportsReportOffset */
        guest_write(memory, drv_info + 0x3c, 4, (uint32_t)args[5]);    /* systemModeFlags */
        struct lv2_event_queue *q = CLAIM(lv2->event_queues, lv2->event_queue_count, 0x8d000000);
        if (q) {
            q->key = 0;
            q->protocol = 2;
            q->type = 1;
            q->capacity = 32;
            memcpy(q->name, "_rsxint\0", 8);
            guest_write(memory, drv_info + 0x12d0, 4, q->id);
            lv2->rsx_event_queue_id = q->id;
            lv2->rsx_dma_ctrl = dma_ctrl;
            lv2->rsx_drv_info = drv_info;
        }
        guest_write(memory, args[0], 4, UINT32_C(0x55555555));
        guest_write(memory, args[1], 8, dma_ctrl);
        guest_write(memory, args[2], 8, drv_info);
        guest_write(memory, args[3], 8, reports);
        return 0;
    }
    case 671:
        puts(" sys_rsx_context_free");
        return 0;
    case 672: {
        printf(" sys_rsx_context_iomap (io=0x%" PRIx64 ", ea=0x%" PRIx64 ", size=0x%" PRIx64 ")\n",
               args[1], args[2], args[3]);
        const uint32_t io = (uint32_t)args[1];
        const uint32_t ea = (uint32_t)args[2];
        const uint32_t sz = (uint32_t)args[3];
        for (size_t i = 0; i < lv2->rsx_iomap_count; ++i) {
            if (lv2->rsx_iomap[i].io == io) {
                lv2->rsx_iomap[i].ea = ea;
                lv2->rsx_iomap[i].size = sz;
                return 0;
            }
        }
        if (lv2->rsx_iomap_count < sizeof lv2->rsx_iomap / sizeof lv2->rsx_iomap[0]) {
            lv2->rsx_iomap[lv2->rsx_iomap_count].io = io;
            lv2->rsx_iomap[lv2->rsx_iomap_count].ea = ea;
            lv2->rsx_iomap[lv2->rsx_iomap_count].size = sz;
            ++lv2->rsx_iomap_count;
        }
        return 0;
    }
    case 673:
        puts(" sys_rsx_context_iounmap");
        return 0;
    case 674:
        printf(" sys_rsx_context_attribute (pkg=0x%" PRIx64 ", a3=0x%" PRIx64 ", a4=0x%" PRIx64 ")\n",
               args[1], args[2], args[3]);
        if (args[1] == 0x1 && lv2->rsx_dma_ctrl && guest_span(memory, lv2->rsx_dma_ctrl + 0x40, 8, true)) {
            guest_write(memory, lv2->rsx_dma_ctrl + 0x40, 4, (uint32_t)args[2]);
            guest_write(memory, lv2->rsx_dma_ctrl + 0x44, 4, (uint32_t)args[3]);
        } else if (args[1] == 0x104 && args[2] < 8) {
            const uint32_t idx = (uint32_t)args[2];
            const uint32_t w = (uint32_t)(args[3] >> 32);
            const uint32_t h = (uint32_t)(args[3] & UINT64_C(0xffffffff));
            const uint32_t pitch = (uint32_t)(args[4] >> 32);
            const uint32_t offset = (uint32_t)(args[4] & UINT64_C(0xffffffff));
            if (w >= 320 && w <= 1920 && h >= 240 && h <= 1080) {
                lv2->rsx_display_w = w;
                lv2->rsx_display_h = h;
                lv2->rsx_display_pitch[idx] = pitch;
                lv2->rsx_display_offset[idx] = offset;
            }
        }
        return 0;
    case 675: {
        puts(" sys_rsx_device_map");
        if (!guest_span(memory, args[0], 8, true))
            return CELL_EFAULT;
        const uint32_t addr = UINT32_C(0x40000000);
        if (!guest_span(memory, addr, 0x10000, true) && !guest_map(memory, addr, 0x10000, true))
            return CELL_ENOMEM;
        guest_write(memory, args[0], 8, addr);
        return 0;
    }
    case 676:
        puts(" sys_rsx_device_unmap");
        return 0;
    case 677:
        printf(" sys_rsx_attribute (pkg=0x%" PRIx64 ", a2=0x%" PRIx64 ", a3=0x%" PRIx64 ")\n",
               args[0], args[1], args[2]);
        return 0;
    case 699:
        printf(" sys_699 (0x%" PRIx64 ", 0x%" PRIx64 ")\n", args[0], args[1]);
        return 0;
    case 713:
        printf(" sys_net_bnet_socket (domain=%" PRIu64 ", type=%" PRIu64 ")\n", args[0], args[1]);
        return 1;
    case 701: case 702: case 703: case 704: case 705: case 706:
    case 711: case 712: case 714: case 717: case 718: case 719: case 720:
        printf(" sys_net_bnet_%" PRIu64 "\n", number);
        return 0;
    case 700: case 707: case 708: case 709: case 710: case 715: case 716:
        printf(" sys_net_bnet_%" PRIu64 " (offline)\n", number);
        return 0;
    case 721:
        puts(" sys_net_abort");
        return 0;
    case 722:
        printf(" sys_net_infoctl (cmd=%" PRIu64 ", arg=0x%" PRIx64 ")\n", args[0], args[1]);
        return 0;
    case 723:
        printf(" sys_net_control (if=0x%" PRIx64 ", code=0x%" PRIx64 ")\n", args[0], args[1]);
        return 0;
    case 724:
        printf(" sys_net_bnet_ioctl (s=%" PRIu64 ", req=0x%" PRIx64 ")\n", args[0], args[1]);
        return 0;
    case 725:
        printf(" sys_net_bnet_sysctl\n");
        return 0;
    case 726:
        printf(" sys_net_eurus_post_command (cmd=0x%" PRIx64 ")\n", args[0]);
        return 0;
    case 815: case 819: case 820: case 821: case 822: case 823:
    case 831: case 832: case 833: case 834: case 835:
    case 838: case 839: case 845: case 846: case 847: case 848: case 849:
        printf(" sys_fs_%" PRIu64 "\n", number);
        return 0;
    case 841:
        puts(" sys_fs_get_mount_info_size");
        if (args[0] && guest_span(memory, args[0], 8, true))
            guest_write(memory, args[0], 8, 0);
        return 0;
    case 842:
        puts(" sys_fs_get_mount_info");
        if (args[2] && guest_span(memory, args[2], 8, true))
            guest_write(memory, args[2], 8, 0);
        return 0;
    case 843: case 844:
        printf(" sys_fs_%" PRIu64 "\n", number);
        return 0;
    case 862:
        printf(" sys_ss_virtual_trm_manager (0x%" PRIx64 ")\n", args[0]);
        if (args[0] == 0x200e) {
            /* Decrypts 64 bytes with a key that never leaves the console's isolated SPU, so the host cannot. VSH uses
             * it for the passphrases that show a real console to Sony's servers. The project's own service does not
             * ask for them. VSH expects the eight bytes that it keeps after the initial vector, then the passphrase,
             * which is empty here. */
            const uint8_t *marker = guest_span(memory, args[1] + 16, 8, false);
            uint8_t *data = guest_span(memory, args[2], 64, true);
            if (!marker || !data)
                return CELL_EFAULT;
            memset(data, 0, 64);
            memcpy(data, marker, 8);
        }
        return 0;
    case 863:
        printf(" sys_ss_update_manager (pkg=0x%" PRIx64 ")\n", args[0]);
        return 0;
    case 864:
        puts(" sys_ss_storage_ext");
        return 0;
    case 865: {
        puts(" sys_ss_random_number_generator");
        const uint32_t size = (uint32_t)args[2];
        uint8_t *buf = size ? guest_span(memory, args[1], size, true) : NULL;
        if (size && !buf)
            return CELL_EFAULT;
        for (uint32_t done = 0; done < size;) { /* the host's kernel can't write pages that guest_watch protects */
            uint8_t block[256];
            const uint32_t part = size - done < sizeof block ? size - done : (uint32_t)sizeof block;
            if (!host_random(block, part))
                return CELL_EIO;
            memcpy(buf + done, block, part);
            done += part;
        }
        return 0;
    }
    case 866:
        printf(" sys_ss_secure_rtc (0x%" PRIx64 ")\n", args[0]);
        if (args[0] == 0x3002) { /* get time: value, then a status word */
            if (!guest_span(memory, args[2], 8, true) || !guest_span(memory, args[3], 8, true))
                return CELL_EFAULT;
            /* The secure clock counts from 2000-01-01. */
            guest_write(memory, args[2], 8, (uint64_t)time(NULL) - UINT64_C(946684800));
            guest_write(memory, args[3], 8, 0);
        }
        return 0;
    case 867: {
        printf(" sys_ss_appliance_info_manager (0x%" PRIx64 ")\n", args[0]);
        if (args[0] == 0x19004) {
            if (!guest_span(memory, args[1], 8, true))
                return CELL_EFAULT;
            guest_write(memory, args[1], 8, UINT64_C(0x0001008400090001));
            return 0;
        }
        if (args[0] == 0x19002 || args[0] == 0x19003 || args[0] == 0x19005) {
            if (!guest_span(memory, args[1], 16, true))
                return CELL_EFAULT;
            guest_write(memory, args[1], 8, UINT64_C(0x0000000100840009));
            guest_write(memory, args[1] + 8, 8, UINT64_C(0x1000000000000001));
            return 0;
        }
        return 0;
    }
    case 868:
        puts(" sys_ss_individual_info_manager");
        return 0;
    case 870:
        puts(" sys_ss_get_console_id");
        if (!guest_span(memory, args[0], 16, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 8, UINT64_C(0x0000000100840009));
        guest_write(memory, args[0] + 8, 8, UINT64_C(0x1000000000000001));
        return 0;
    case 871: {
        printf(" sys_ss_access_control_engine (0x%" PRIx64 ")\n", args[0]);
        /* The authority ID, from the header of vsh.self: of a process (1), or of this one (2). 3 asks for nothing. */
        if (args[0] == 1 && args[1] != 1 /* VSH */)
            return CELL_ESRCH;
        if (args[0] == 1 || args[0] == 2) {
            if (!guest_span(memory, args[args[0] == 1 ? 2 : 1], 8, true))
                return CELL_EFAULT;
            guest_write(memory, args[args[0] == 1 ? 2 : 1], 8, UINT64_C(0x10700005ff000001));
        }
        return 0;
    }
    case 872:
        puts(" sys_ss_get_open_psid");
        if (!guest_span(memory, args[0], 16, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 8, UINT64_C(0x1122334455667788));
        guest_write(memory, args[0] + 8, 8, UINT64_C(0x99aabbccddeeff00));
        return 0;
    case 873:
        puts(" sys_ss_get_cache_of_product_mode");
        if (!guest_span(memory, args[0], 1, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 1, 0xff);
        return 0;
    case 874:
        puts(" sys_ss_get_cache_of_flash_ext_flag");
        if (!guest_span(memory, args[0], 1, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 1, 0xfe);
        return 0;
    case 877:
        printf(" sys_ss_user_token (0x%" PRIx64 ")\n", args[0]);
        /* 0x25006 copies the kernel's system call table, for the measurement of the console that VSH sends to the
         * server. There is no kernel here to measure. VSH goes on without it. */
        return UINT32_C(0x8001051d);
    case 875:
        puts(" sys_ss_get_boot_device");
        if (!guest_span(memory, args[0], 8, true))
            return CELL_EFAULT;
        guest_write(memory, args[0], 8, 0);
        return 0;
    case 940: case 941: case 942: case 943: case 944: case 945: case 946: case 947: case 948: case 949:
    case 950: case 951: case 952: case 953: case 954: case 955: case 956: case 957: case 958: case 959:
    case 960: case 961: case 962: case 963: case 964: case 965: case 966: case 967: case 968: case 969:
    case 970: case 971: case 972: case 973: case 974: case 975: case 976: case 977: case 978: case 979:
    case 980: case 981: case 982: case 983: case 984: case 985: case 986: case 987: case 988: case 989:
        printf(" sys_dbg_%" PRIu64 "\n", number);
        return 0;
    default:
        puts(" unsupported");
        return CELL_ENOSYS;
    }
}

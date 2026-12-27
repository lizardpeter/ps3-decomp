#ifndef PS3_GUEST_IMAGE_H
#define PS3_GUEST_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { GUEST_REGION_COUNT = 512 };

struct guest_region {
    uint32_t base;
    uint32_t size;
    uint8_t *data;
    bool writable;
};

struct guest_image {
    struct guest_region regions[GUEST_REGION_COUNT];
    size_t count;
    uint16_t *page_table;
    /* Host addresses of the 4 KB pages that lie wholly in one region, or null. */
    uint8_t **read_pages, **write_pages;
    uint8_t *space; /* where guest address 0 is on the host, or null when each region has memory of its own */
    struct guest_watch *watch; /* see guest_watch_begin */
    uint64_t watch_misses;
    uint32_t generation; /* odd while the regions change */
    struct guest_retired *retired; /* unmapped memory that the RSX may still be reading */
    uint32_t tls_address, tls_file_size, tls_memory_size, malloc_page_size;
    bool faulted;
    uint64_t fault_address;
};

/* The host address of an access within one page, or null when guest_span has to look. */
static inline uint8_t *guest_page_span(uint8_t *const *pages, uint64_t address, size_t size)
{
    if (!pages || address >> 32)
        return NULL;
    uint8_t *page = pages[address >> 12];
    return page && (address & 4095) + size <= 4096 ? page + (address & 4095) : NULL;
}

#ifdef __cplusplus
extern "C" {
#endif

/* Finding out whether memory changed without reading it. guest_watch_begin needs a handler for write faults in place
 * that calls guest_write_fault (guest_fault.h has one). */
bool guest_watch_begin(struct guest_image *image);
/* A number for the contents of a range: two calls return the same one if nothing was written between them. When it
 * differs, look at the memory after the call. It also differs, without need, for ranges that can't be watched. */
uint64_t guest_watch(struct guest_image *image, uint32_t address, uint64_t size);
/* Whether a write that faulted can be repeated now. For any thread, also in a signal handler. */
bool guest_write_fault(const void *host_address);
/* Once per frame: pages that are written all the time are left alone for a while. */
void guest_watch_tick(struct guest_image *image);

bool guest_match_code(struct guest_image *image, uint32_t address, uint32_t size, uint64_t expected);
bool guest_load_vsh(struct guest_image *image, const char *path);
bool guest_map(struct guest_image *image, uint32_t address, uint32_t size, bool writable);
/* Makes a read-only region so for the host as well, once its contents are in place. */
void guest_protect(struct guest_image *image, uint32_t address);
bool guest_unmap(struct guest_image *image, uint32_t address);
/* Frees unmapped memory. The RSX calls it between commands, with the execution lock held. */
void guest_collect(struct guest_image *image);
void guest_release(struct guest_image *image);
/* guest_span for threads that don't hold the execution lock. */
uint8_t *guest_span_shared(struct guest_image *image, uint64_t address, size_t size, bool write);
uint8_t *guest_span(struct guest_image *image, uint64_t address, size_t size, bool write);
uint64_t guest_read(struct guest_image *image, uint64_t address, size_t size);
void guest_write(struct guest_image *image, uint64_t address, size_t size, uint64_t value);

/* Striped 128-byte cache-line reservation locks shared by PPU lwarx/stwcx. and SPU getllar/putllc.
 * Each stripe sits on its own 64-byte host cache line to avoid false sharing. */
extern uint8_t guest_line_locks[64][64];

static inline void guest_line_lock(uint32_t address)
{
    uint8_t *slot = &guest_line_locks[(address >> 7) & 63u][0];
    while (__atomic_test_and_set(slot, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(slot, __ATOMIC_RELAXED)) {
#if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
#endif
        }
    }
}

static inline void guest_line_unlock(uint32_t address)
{
    __atomic_clear(&guest_line_locks[(address >> 7) & 63u][0], __ATOMIC_RELEASE);
}

#ifdef __cplusplus
}
#endif

#endif

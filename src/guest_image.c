#ifdef __linux__
#define _DEFAULT_SOURCE /* for madvise */
#endif
#include "guest_image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

/* All guest memory lies in one range of host addresses, as on the PS3, so translated code only adds vm_base to an
 * address. The range is as large as the guest's address space, but the host only gives memory to what is mapped. */
uint8_t *vm_base;

enum { HOST_PAGE = 4096 };
static const size_t SPACE = ((size_t)1 << 32) + 65536; /* with room for an access across the end */

static uint8_t *space_reserve(void)
{
    if (sizeof(size_t) < 8)
        return NULL;
#ifdef _WIN32
    return VirtualAlloc(NULL, SPACE, MEM_RESERVE, PAGE_NOACCESS);
#else
    void *space = mmap(NULL, SPACE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return space == MAP_FAILED ? NULL : space;
#endif
}

/* These take whole host pages. */
static bool pages_use(uint8_t *data, size_t size)
{
#ifdef _WIN32
    return VirtualAlloc(data, size, MEM_COMMIT, PAGE_READWRITE) != NULL;
#else
    return !mprotect(data, size, PROT_READ | PROT_WRITE);
#endif
}

static void pages_drop(uint8_t *data, size_t size)
{
#ifdef _WIN32
    VirtualFree(data, size, MEM_DECOMMIT);
#else
    /* A new mapping is zero again and gives the memory back. */
    if (mmap(data, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
        mprotect(data, size, PROT_NONE);
#endif
}

static uint64_t page_start(uint64_t address) { return address & ~(uint64_t)(HOST_PAGE - 1); }
static uint64_t page_end(uint64_t address) { return page_start(address + HOST_PAGE - 1); }

enum {
    GUEST_PAGE_COUNT = 65536,
    GUEST_PAGE_EMPTY = 0xFFFFu,
    GUEST_PAGE_SHARED = 0xFFFEu,
};

static void page_table_mark(struct guest_image *image, size_t idx)
{
    if (!image->page_table)
        return;
    const struct guest_region *r = &image->regions[idx];
    const uint32_t first = r->base >> 16;
    const uint32_t last = (r->base + r->size - 1u) >> 16;
    for (uint32_t p = first; p <= last; ++p) {
        if (image->page_table[p] == GUEST_PAGE_EMPTY)
            image->page_table[p] = (uint16_t)idx;
        else
            image->page_table[p] = GUEST_PAGE_SHARED;
    }
}

static void page_table_rebuild(struct guest_image *image)
{
    if (!image->page_table)
        return;
    memset(image->page_table, 0xff, GUEST_PAGE_COUNT * sizeof(uint16_t));
    for (size_t i = 0; i < image->count; ++i)
        page_table_mark(image, i);
}

/* Enter a region in the direct page tables, or remove it. */
static void direct_pages(struct guest_image *image, const struct guest_region *r, bool present)
{
    if (!image->read_pages || !image->write_pages)
        return;
    const uint64_t end = (uint64_t)r->base + r->size;
    for (uint64_t page = ((uint64_t)r->base + 4095) >> 12; (page + 1) << 12 <= end; ++page) {
        uint8_t *data = present ? r->data + ((page << 12) - r->base) : NULL;
        image->read_pages[page] = data;
        image->write_pages[page] = r->writable ? data : NULL;
    }
}

static uint64_t read_be(const uint8_t *data, size_t size)
{
    if (size == 4) {
        return ((uint64_t)data[0] << 24) | ((uint64_t)data[1] << 16)
             | ((uint64_t)data[2] << 8) | (uint64_t)data[3];
    }
    if (size == 8) {
        return ((uint64_t)data[0] << 56) | ((uint64_t)data[1] << 48)
             | ((uint64_t)data[2] << 40) | ((uint64_t)data[3] << 32)
             | ((uint64_t)data[4] << 24) | ((uint64_t)data[5] << 16)
             | ((uint64_t)data[6] << 8) | (uint64_t)data[7];
    }
    if (size == 1)
        return data[0];
    if (size == 2)
        return ((uint64_t)data[0] << 8) | (uint64_t)data[1];
    uint64_t value = 0;
    for (size_t index = 0; index < size; ++index)
        value = (value << 8) | data[index];
    return value;
}

/* ---- Watching for writes ---- */

enum { WATCH_IMAGES = 4, WATCH_PAGES = 1 << 20, WATCH_HOT = 6 };

/* Pages of 4 KB. A watched page is read-only for the host, so the first write to it faults. */
struct guest_watch {
    uint32_t version[WATCH_PAGES]; /* goes up when a page may have been written */
    uint8_t watched[WATCH_PAGES];
    uint8_t faults[WATCH_PAGES]; /* recently; a page with many is not worth watching */
    uint32_t used[WATCH_PAGES / 1024]; /* blocks of 1024 pages that have had faults */
    uint64_t tick;
};

static struct guest_image *watched_images[WATCH_IMAGES];

static void pages_writable(uint8_t *data, size_t size, bool writable)
{
#ifdef _WIN32
    DWORD before;
    VirtualProtect(data, size, writable ? PAGE_READWRITE : PAGE_READONLY, &before);
#else
    mprotect(data, size, writable ? PROT_READ | PROT_WRITE : PROT_READ);
#endif
}

bool guest_watch_begin(struct guest_image *image)
{
    if (!image->space || !image->write_pages)
        return false;
    if (image->watch)
        return true;
    for (size_t i = 0; i < WATCH_IMAGES; ++i) {
        if (watched_images[i])
            continue;
        image->watch = calloc(1, sizeof *image->watch);
        if (!image->watch)
            return false;
        __atomic_store_n(&watched_images[i], image, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

static void watch_end(struct guest_image *image)
{
    for (size_t i = 0; i < WATCH_IMAGES; ++i)
        if (watched_images[i] == image)
            __atomic_store_n(&watched_images[i], NULL, __ATOMIC_RELEASE);
    free(image->watch);
    image->watch = NULL;
}

/* After a range got new memory. */
static void watch_forget(struct guest_image *image, uint64_t from, uint64_t to)
{
    for (uint64_t page = from >> 12; image->watch && page < (to + 4095) >> 12; ++page) {
        __atomic_store_n(&image->watch->watched[page], 0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&image->watch->version[page], 1, __ATOMIC_RELAXED);
    }
}

uint64_t guest_watch(struct guest_image *image, uint32_t address, uint64_t size)
{
    struct guest_watch *const watch = image->watch;
    if (!watch || !size)
        return ++image->watch_misses << 1 | 1;
    const uint64_t last = ((uint64_t)address + size - 1) >> 12;
    uint64_t sum = 0, run = 0;
    bool certain = last < WATCH_PAGES;
    for (uint64_t page = address >> 12; certain && page <= last; ++page) {
        bool protect = false;
        if (!__atomic_load_n(&watch->watched[page], __ATOMIC_ACQUIRE) && image->read_pages[page]) {
            /* A page that no one can write needs nothing. */
            const bool writable = image->write_pages[page];
            if (writable && __atomic_load_n(&watch->faults[page], __ATOMIC_RELAXED) >= WATCH_HOT)
                certain = false;
            else if (writable)
                protect = true;
        } else if (!image->read_pages[page]) {
            certain = false;
        }
        if (protect) {
            __atomic_add_fetch(&watch->version[page], 1, __ATOMIC_RELAXED);
            __atomic_store_n(&watch->watched[page], 1, __ATOMIC_RELEASE);
            ++run;
        }
        if (run && (!protect || page == last)) {
            const uint64_t end = protect ? page + 1 : page;
            pages_writable(image->space + ((end - run) << 12), (size_t)run << 12, false);
            run = 0;
        }
        sum += __atomic_load_n(&watch->version[page], __ATOMIC_ACQUIRE);
    }
    /* Even numbers are for certain, odd ones never come again. */
    return certain ? sum << 1 : ++image->watch_misses << 1 | 1;
}

bool guest_write_fault(const void *host_address)
{
    for (size_t i = 0; i < WATCH_IMAGES; ++i) {
        struct guest_image *const image = __atomic_load_n(&watched_images[i], __ATOMIC_ACQUIRE);
        if (!image)
            continue;
        const uint64_t offset = (uint64_t)((const uint8_t *)host_address - image->space);
        if ((const uint8_t *)host_address < image->space || offset >> 32)
            continue;
        const uint64_t page = offset >> 12;
        if (!image->write_pages[page])
            return false;
        /* The host may take back the protection of another thread's guest_watch that is about to come. Then the write
         * faults again. */
        __atomic_store_n(&image->watch->watched[page], 0, __ATOMIC_RELEASE);
        __atomic_add_fetch(&image->watch->version[page], 1, __ATOMIC_RELEASE);
        if (image->watch->faults[page] < 255)
            __atomic_add_fetch(&image->watch->faults[page], 1, __ATOMIC_RELAXED);
        __atomic_store_n(&image->watch->used[page / 1024], 1, __ATOMIC_RELAXED);
        pages_writable(image->space + (page << 12), 4096, true);
        return true;
    }
    return false;
}

void guest_watch_tick(struct guest_image *image)
{
    struct guest_watch *const watch = image->watch;
    if (!watch || ++watch->tick % 64)
        return;
    for (size_t block = 0; block < WATCH_PAGES / 1024; ++block) {
        if (!__atomic_exchange_n(&watch->used[block], 0, __ATOMIC_RELAXED))
            continue;
        bool left = false;
        for (size_t page = block * 1024; page < (block + 1) * 1024; ++page) {
            /* A hot page is tried again after some seconds, others are forgiven at once. */
            const uint8_t faults = __atomic_load_n(&watch->faults[page], __ATOMIC_RELAXED);
            const uint8_t next = faults >= WATCH_HOT ? (uint8_t)(faults > 32 ? 32 : faults - 1) : 0;
            left |= next != 0;
            __atomic_store_n(&watch->faults[page], next, __ATOMIC_RELAXED);
        }
        if (left)
            __atomic_store_n(&watch->used[block], 1, __ATOMIC_RELAXED);
    }
}

struct guest_retired {
    struct guest_retired *next;
    uint8_t *data;
    uint32_t base, size;
};

/* A new region reads as zero, also where it lies on pages that are in use or were until just now. */
static void clear_reused(struct guest_image *image, uint32_t address, uint32_t size)
{
    const uint64_t end = (uint64_t)address + size;
    for (const struct guest_retired *old = image->retired; old; old = old->next)
        if (page_start(old->base) < page_end(end) && page_start(address) < page_end((uint64_t)old->base + old->size)) {
            memset(image->space + address, 0, size);
            return;
        }
    const uint64_t first = page_end(address), last = page_start(end);
    if (first >= last) {
        memset(image->space + address, 0, size);
        return;
    }
    memset(image->space + address, 0, (size_t)(first - address));
    memset(image->space + last, 0, (size_t)(end - last));
}

/* Gives back the pages of an unmapped region that no other region uses. */
static void space_release(struct guest_image *image, uint32_t base, uint32_t size)
{
    const uint64_t end = page_end((uint64_t)base + size);
    uint64_t from = page_start(base);
    while (from < end) {
        uint64_t to = end, next = 0;
        for (size_t index = 0; index < image->count; ++index) {
            const struct guest_region *region = &image->regions[index];
            const uint64_t used = page_start(region->base), used_end = page_end((uint64_t)region->base + region->size);
            if (used <= from && from < used_end)
                next = used_end;
            else if (used > from && used < to)
                to = used;
        }
        if (next) {
            from = next;
            continue;
        }
        pages_drop(image->space + from, (size_t)(to - from));
        from = to;
    }
}

bool guest_map(struct guest_image *image, uint32_t address, uint32_t size, bool writable)
{
    const uint64_t end = (uint64_t)address + size;
    if (address < 0x10000 || size == 0 || end > UINT64_C(0x100000000)
        || image->count == GUEST_REGION_COUNT)
        return false;

    for (size_t index = 0; index < image->count; ++index) {
        const struct guest_region *region = &image->regions[index];
        if (end > region->base && address < (uint64_t)region->base + region->size)
            return false;
    }

    if (!image->page_table) {
        image->page_table = malloc(GUEST_PAGE_COUNT * sizeof(uint16_t));
        if (!image->page_table)
            return false;
        memset(image->page_table, 0xff, GUEST_PAGE_COUNT * sizeof(uint16_t));
        /* Only an optimization, so doing without them is fine. */
        image->read_pages = calloc((size_t)1 << 20, sizeof *image->read_pages);
        image->write_pages = calloc((size_t)1 << 20, sizeof *image->write_pages);
    }

    if (!image->count && !image->retired && !image->space)
        vm_base = image->space = space_reserve();
    uint8_t *data;
    if (image->space) {
        const uint64_t from = page_start(address), to = page_end(end);
        if (!pages_use(image->space + from, (size_t)(to - from)))
            return false;
        data = image->space + address;
        watch_forget(image, from, to);
        clear_reused(image, address, size);
    } else {
        data = calloc(size, 1);
        if (!data)
            return false;
    }
    __atomic_add_fetch(&image->generation, 1, __ATOMIC_SEQ_CST);
    const size_t idx = image->count++;
    image->regions[idx] = (struct guest_region){address, size, data, writable};
    page_table_mark(image, idx);
    direct_pages(image, &image->regions[idx], true);
    __atomic_add_fetch(&image->generation, 1, __ATOMIC_SEQ_CST);
    return true;
}

void guest_protect(struct guest_image *image, uint32_t address)
{
    for (size_t index = 0; image->space && index < image->count; ++index) {
        const struct guest_region *region = &image->regions[index];
        const uint64_t from = page_end(region->base), to = page_start((uint64_t)region->base + region->size);
        if (region->base != address || region->writable || from >= to)
            continue;
#ifdef _WIN32
        DWORD before;
        VirtualProtect(image->space + from, (size_t)(to - from), PAGE_READONLY, &before);
#else
        mprotect(image->space + from, (size_t)(to - from), PROT_READ);
#endif
    }
}

void guest_collect(struct guest_image *image)
{
    while (image->retired) {
        struct guest_retired *retired = image->retired;
        image->retired = retired->next;
        if (image->space)
            space_release(image, retired->base, retired->size);
        else
            free(retired->data);
        free(retired);
    }
}

bool guest_unmap(struct guest_image *image, uint32_t address)
{
    for (size_t index = 0; index < image->count; ++index) {
        if (image->regions[index].base != address)
            continue;
        const struct guest_region old = image->regions[index];
        __atomic_add_fetch(&image->generation, 1, __ATOMIC_SEQ_CST);
        direct_pages(image, &image->regions[index], false);
        image->regions[index] = image->regions[--image->count];
        page_table_rebuild(image);
        __atomic_add_fetch(&image->generation, 1, __ATOMIC_SEQ_CST);
        struct guest_retired *retired = malloc(sizeof *retired);
        if (retired) { /* without it, the memory is lost, which is better than a crash */
            *retired = (struct guest_retired){image->retired, old.data, old.base, old.size};
            image->retired = retired;
        }
        return true;
    }
    return false;
}

void guest_release(struct guest_image *image)
{
    guest_collect(image);
    watch_end(image);
    if (image->space) {
#ifdef _WIN32
        VirtualFree(image->space, 0, MEM_RELEASE);
#else
        munmap(image->space, SPACE);
#endif
    } else {
        for (size_t index = 0; index < image->count; ++index)
            free(image->regions[index].data);
    }
    free(image->page_table);
    free(image->read_pages);
    free(image->write_pages);
    *image = (struct guest_image){0};
}

uint8_t *guest_span(struct guest_image *image, uint64_t address, size_t size, bool write)
{
    uint8_t *direct = guest_page_span(write ? image->write_pages : image->read_pages, address, size);
    if (direct)
        return direct;
    if (image->page_table && address < UINT64_C(0x100000000)) {
        const uint16_t slot = image->page_table[address >> 16];
        if (slot < image->count) {
            const struct guest_region *region = &image->regions[slot];
            if (address >= region->base && size <= region->size
                && address - region->base <= region->size - size && (!write || region->writable))
                return region->data + (size_t)(address - region->base);
            return NULL;
        }
        if (slot == GUEST_PAGE_EMPTY)
            return NULL;
    }
    for (size_t index = 0; index < image->count; ++index) {
        const struct guest_region *region = &image->regions[index];
        if (address >= region->base && size <= region->size
            && address - region->base <= region->size - size && (!write || region->writable))
            return region->data + (size_t)(address - region->base);
    }
    return NULL;
}

uint8_t *guest_span_shared(struct guest_image *image, uint64_t address, size_t size, bool write)
{
    for (;;) {
        const uint32_t before = __atomic_load_n(&image->generation, __ATOMIC_SEQ_CST);
        if (before & 1)
            continue;
        uint8_t *data = guest_span(image, address, size, write);
        if (__atomic_load_n(&image->generation, __ATOMIC_SEQ_CST) == before)
            return data;
    }
}

static uint8_t *checked_span(struct guest_image *image, uint64_t address, size_t size, bool write)
{
    uint8_t *data = guest_span(image, address, size, write);
    if (!data && !image->faulted) {
        image->faulted = true;
        image->fault_address = address;
    }
    return data;
}

uint64_t guest_read(struct guest_image *image, uint64_t address, size_t size)
{
    const uint8_t *data = checked_span(image, address, size, false);
    return data ? read_be(data, size) : 0;
}

void guest_write(struct guest_image *image, uint64_t address, size_t size, uint64_t value)
{
    uint8_t *data = checked_span(image, address, size, true);
    if (!data)
        return;
    if (size == 4) {
        /* In one store, as another thread may be reading. */
        const uint32_t word = __builtin_bswap32((uint32_t)value);
        memcpy(data, &word, sizeof word);
    } else if (size == 8) {
        const uint64_t word = __builtin_bswap64(value);
        memcpy(data, &word, sizeof word);
    } else if (size == 1) {
        data[0] = (uint8_t)value;
    } else if (size == 2) {
        data[0] = (uint8_t)(value >> 8);
        data[1] = (uint8_t)value;
    } else {
        while (size) {
            data[--size] = (uint8_t)value;
            value >>= 8;
        }
    }
}

bool guest_match_code(struct guest_image *image, uint32_t address, uint32_t size, uint64_t expected)
{
    const uint8_t *data = guest_span(image, address, size, false);
    if (!data)
        return false;
    uint64_t fingerprint = UINT64_C(14695981039346656037);
    for (uint32_t byte = 0; byte < size; ++byte)
        fingerprint = (fingerprint ^ data[byte]) * UINT64_C(1099511628211);
    return fingerprint == expected;
}

static bool check_vsh_blocks(struct guest_image *image)
{
    /* Reject ELFs whose compiled startup blocks differ from retail 4.93. */
    static const struct {
        uint32_t address, size;
        uint64_t fingerprint;
    } blocks[] = {
        {0x10230, 0x20, UINT64_C(0x0cb8a2425a864f69)},
        {0x10338, 0x58, UINT64_C(0x9daae4fcb2ccc3bb)},
        {0x60c5c0, 0x128, UINT64_C(0xb9e6c10a76ffd4fe)},
        {0x60c474, 0x38, UINT64_C(0x6f7d57b7eda21b52)},
        {0x60bf9c, 0x94, UINT64_C(0x3da975a1fd189a56)},
        {0x60a140, 0x270, UINT64_C(0x629193ee53842fbb)},
        {0x60a3b0, 0x40, UINT64_C(0x6ba55e11b2d60f52)},
        {0x60c030, 0x80, UINT64_C(0x70c5d47a2317302e)},
        {0x60c4ac, 0xa8, UINT64_C(0x117dfd08ae18e2a9)},
        {0x60d078, 0xc4, UINT64_C(0x18103100c1fc9901)},
        {0x60c6e8, 0xc, UINT64_C(0xd355e779452104ac)},
        {0x60c2f8, 0x64, UINT64_C(0x4eb96f174b8d9108)},
        {0x60a4d4, 0xd8, UINT64_C(0x6d4a6e11215938c7)},
        {0x60c6f4, 0x20, UINT64_C(0xcce9e280d0b716a3)},
        {0x60c554, 0x6c, UINT64_C(0xc01da10eb9ae3ed4)},
    };
    for (size_t index = 0; index < sizeof blocks / sizeof blocks[0]; ++index)
        if (!guest_match_code(image, blocks[index].address, blocks[index].size, blocks[index].fingerprint))
            return false;
    return guest_read(image, 0x6d5ac8, 8) == UINT64_C(0x00010230006f5558);
}

static bool load_programs(struct guest_image *image, FILE *file, const uint8_t *header, long end)
{
    enum { PT_LOAD = 1, PT_TLS = 7, PT_PROCESS_PARAMS = 0x60000001, PHDR_SIZE = 56 };
    const uint64_t start = read_be(header + 32, 8);
    const uint64_t count = read_be(header + 56, 2);
    if (start < 64 || start > (uint64_t)end || count == 0
        || count > ((uint64_t)end - start) / PHDR_SIZE || read_be(header + 54, 2) != PHDR_SIZE)
        return false;

    for (uint64_t index = 0; index < count; ++index) {
        uint8_t program[PHDR_SIZE];
        if (fseek(file, (long)(start + index * PHDR_SIZE), SEEK_SET)
            || fread(program, 1, sizeof program, file) != sizeof program)
            return false;
        const uint64_t type = read_be(program, 4);
        const uint64_t flags = read_be(program + 4, 4);
        const uint64_t offset = read_be(program + 8, 8);
        const uint64_t address = read_be(program + 16, 8);
        const uint64_t bytes = read_be(program + 32, 8);
        const uint64_t size = read_be(program + 40, 8);
        if (offset > (uint64_t)end || bytes > (uint64_t)end - offset)
            return false;
        if (type == PT_LOAD && (size || bytes)) {
            if (address > UINT32_MAX || bytes > size || size > 0x1000000
                || !guest_map(image, (uint32_t)address, (uint32_t)size, (flags & 2) != 0))
                return false;
            if (fseek(file, (long)offset, SEEK_SET)
                || fread(image->regions[image->count - 1].data, 1, (size_t)bytes, file) != bytes)
                return false;
        } else if (type == PT_TLS) {
            if (address > UINT32_MAX || bytes > size || size > UINT32_MAX)
                return false;
            image->tls_address = (uint32_t)address;
            image->tls_file_size = (uint32_t)bytes;
            image->tls_memory_size = (uint32_t)size;
        } else if (type == PT_PROCESS_PARAMS) {
            uint8_t params[28];
            if (bytes < sizeof params || fseek(file, (long)offset, SEEK_SET)
                || fread(params, 1, sizeof params, file) != sizeof params
                || read_be(params + 4, 4) != 0x13bcc5f6)
                return false;
            image->malloc_page_size = (uint32_t)read_be(params + 24, 4);
        }
    }
    return image->malloc_page_size == 0x10000
        && image->tls_address == 0x6f0bdc && image->tls_file_size == 8
        && image->tls_memory_size == 0x18c && check_vsh_blocks(image);
}

bool guest_load_vsh(struct guest_image *image, const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    uint8_t header[64];
    const bool measured = !fseek(file, 0, SEEK_END);
    const long end = measured ? ftell(file) : -1;
    const bool loaded = end >= (long)sizeof header && !fseek(file, 0, SEEK_SET)
        && fread(header, 1, sizeof header, file) == sizeof header
        && !memcmp(header, "\x7f" "ELF\x02\x02\x01", 7)
        && read_be(header + 16, 2) == 2 && read_be(header + 18, 2) == 21
        && read_be(header + 24, 8) == 0x6d5ac8
        && load_programs(image, file, header, end);
    fclose(file);
    if (!loaded)
        guest_release(image);
    return loaded;
}

uint8_t guest_line_locks[64][64];

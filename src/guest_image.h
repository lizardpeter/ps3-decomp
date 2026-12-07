#ifndef PS3_GUEST_IMAGE_H
#define PS3_GUEST_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { GUEST_REGION_COUNT = 12 };

struct guest_region {
    uint32_t base;
    uint32_t size;
    uint8_t *data;
    bool writable;
};

struct guest_image {
    struct guest_region regions[GUEST_REGION_COUNT];
    size_t count;
    uint32_t tls_address, tls_file_size, tls_memory_size, malloc_page_size;
    bool faulted;
    uint64_t fault_address;
};

bool guest_load_vsh(struct guest_image *image, const char *path);
bool guest_map(struct guest_image *image, uint32_t address, uint32_t size, bool writable);
void guest_release(struct guest_image *image);
uint8_t *guest_span(struct guest_image *image, uint64_t address, size_t size, bool write);
uint64_t guest_read(struct guest_image *image, uint64_t address, size_t size);
void guest_write(struct guest_image *image, uint64_t address, size_t size, uint64_t value);

#endif

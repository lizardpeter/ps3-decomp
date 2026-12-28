#if defined(PS3_VSH_AOT) && !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include "guest_image.h"
#include "vsh_aot.h"
#ifdef PS3_VSH_AOT
#include "vsh_config.h"
#endif
#include "vsh_entry.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t read_word(void *memory, uint64_t address)
{
    return (uint32_t)guest_read(memory, address, 4);
}

static void store_doubleword(void *memory, uint64_t address, uint64_t value)
{
    guest_write(memory, address, 8, value);
}

static void open_frame(struct boot_thread *thread, struct guest_image *memory, uint32_t size)
{
    const uint64_t sp = thread->r[1];
    guest_write(memory, sp - size, 8, sp);
    thread->r[1] -= size;
}

static uint32_t toc_word(const struct boot_thread *thread, struct guest_image *memory, uint32_t offset)
{
    return (uint32_t)guest_read(memory, thread->r[2] - offset, 4);
}

static void link_branch(struct boot_thread *thread, uint32_t from, uint32_t to)
{
    thread->lr = from + 4;
    thread->pc = to;
}

static void compare_zero(struct boot_thread *thread, const unsigned field, const uint32_t value)
{
    /* The bootstrap XER summary overflow bit is zero throughout this path. */
    const unsigned shift = (7 - field) * 4;
    const unsigned condition = value == 0 ? 2 : (value >> 31) ? 8 : 4;
    thread->cr = (thread->cr & ~(0xfu << shift)) | (condition << shift);
}

static bool run_syscall(struct boot_thread *thread, struct guest_image *memory,
                        struct lv2_boot *lv2, uint32_t pc)
{
    thread->pc = pc;
    if (memory->faulted)
        return false;
    const uint32_t result = lv2_boot_call(lv2, memory, pc, thread->r[11], &thread->r[3]);
    thread->r[3] = result;
    thread->pc = pc + 4;
    if (result) {
        fprintf(stderr, "LV2 error at 0x%08" PRIx32 ": 0x%08" PRIx32 "\n", pc, result);
        return false;
    }
    return true;
}

static void vsh_startup(struct boot_thread *thread, struct guest_image *memory)
{
    uint64_t *r = thread->r;
    open_frame(thread, memory, 0xa0);
    r[0] = thread->lr;
    for (unsigned index = 26; index <= 31; ++index)
        guest_write(memory, r[1] + 0x70 + (index - 26) * 8, 8, r[index]);
    guest_write(memory, r[1] + 0xb0, 8, r[0]);

    r[31] = r[3];
    r[28] = r[4];
    r[26] = r[5];
    r[30] = r[6];
    r[29] = r[12];
    r[11] = toc_word(thread, memory, 0x7ffc);
    r[4] = (uint32_t)r[8];
    r[6] = (uint32_t)r[10];
    r[3] = r[7];
    r[5] = (uint32_t)r[9];
    r[27] = r[28];
    guest_write(memory, r[11], 4, r[29]);
    link_branch(thread, 0x1038c, 0x60c5c0);
}

static void write_mutex_attribute(struct boot_thread *thread, struct guest_image *memory,
                                  uint32_t recursive)
{
    uint64_t *r = thread->r;
    const uint64_t attr = r[1] + 0x70;
    guest_write(memory, attr, 4, r[25]);
    guest_write(memory, attr + 4, 4, recursive);
    guest_write(memory, attr + 8, 4, r[24]);
    guest_write(memory, attr + 12, 4, r[23]);
    guest_write(memory, attr + 16, 8, r[27]);
    guest_write(memory, attr + 24, 4, r[27]);
    r[31] = attr + 32;
    guest_write(memory, r[31], 8, guest_read(memory, r[30], 8));
    r[0] = 0;
    r[9] = r[31] + 7;
    guest_write(memory, r[9], 1, r[0]);
    r[26] = attr;
}

static bool vsh_tls_mutexes(struct boot_thread *thread, struct guest_image *memory,
                             struct lv2_boot *lv2)
{
    uint64_t *r = thread->r;
    r[12] = thread->cr;
    open_frame(thread, memory, 0x100);
    for (unsigned index = 21; index <= 31; ++index)
        guest_write(memory, r[1] + 0xa8 + (index - 21) * 8, 8, r[index]);
    r[22] = toc_word(thread, memory, 0x4f38);
    r[21] = r[3];
    guest_write(memory, r[1] + 0x108, 4, r[12]);
    r[0] = thread->lr;
    guest_write(memory, r[1] + 0x110, 8, r[0]);
    r[28] = guest_read(memory, r[22], 1);
    compare_zero(thread, 7, (uint32_t)r[28]);
    if (r[28]) {
        thread->pc = 0x60c748;
        return false;
    }

    r[9] = toc_word(thread, memory, 0x4f5c);
    r[27] = 0;
    r[30] = toc_word(thread, memory, 0x4f3c);
    r[11] = (uint32_t)r[4];
    r[10] = (uint32_t)r[5];
    r[25] = 2;
    r[24] = 0x200;
    r[23] = 0x2000;
    guest_write(memory, r[9] + 16, 8, (uint32_t)r[6]);
    guest_write(memory, r[9], 8, r[11]);
    guest_write(memory, r[9] + 8, 8, r[10]);

    write_mutex_attribute(thread, memory, 0x10);
    r[3] = toc_word(thread, memory, 0x4f34);
    r[4] = r[26];
    r[11] = 100;
    const bool first_created = run_syscall(thread, memory, lv2, 0x60c68c);
    if (!memory->faulted)
        compare_zero(thread, 4, (uint32_t)r[3]);
    if (!first_created) {
        if (!memory->faulted)
            thread->pc = 0x60c810;
        return false;
    }

    write_mutex_attribute(thread, memory, 0x20);
    r[3] = toc_word(thread, memory, 0x4f2c);
    r[4] = r[26];
    r[11] = 100;
    const bool second_created = run_syscall(thread, memory, lv2, 0x60c6d8);
    if (!memory->faulted)
        compare_zero(thread, 4, (uint32_t)r[3]);
    if (!second_created) {
        if (!memory->faulted)
            thread->pc = 0x60c7c8;
        return false;
    }
    link_branch(thread, 0x60c6e4, 0x60c474);
    return true;
}

static bool vsh_tls_allocation(struct boot_thread *thread, struct guest_image *memory,
                                struct lv2_boot *lv2)
{
    uint64_t *r = thread->r;
    /* 0x60c474 sets the allocation size from the ELF TLS memory size. */
    r[11] = toc_word(thread, memory, 0x4f5c);
    r[0] = thread->lr;
    open_frame(thread, memory, 0xa0);
    guest_write(memory, r[1] + 0xb0, 8, r[0]);
    r[10] = toc_word(thread, memory, 0x4f60);
    r[3] = r[1] + 0x70;
    r[4] = r[1] + 0x74;
    r[9] = guest_read(memory, r[11] + 16, 8);
    guest_write(memory, r[1] + 0x98, 8, r[31]);
    r[9] = (r[9] + 0x10057) & ~UINT64_C(0xffff);
    guest_write(memory, r[10], 4, r[9]);
    link_branch(thread, 0x60c4a8, 0x60bf9c);

    open_frame(thread, memory, 0xa0);
    r[0] = thread->lr;
    for (unsigned index = 27; index <= 31; ++index)
        guest_write(memory, r[1] + 0x78 + (index - 27) * 8, 8, r[index]);
    guest_write(memory, r[1] + 0xb0, 8, r[0]);
    r[27] = toc_word(thread, memory, 0x4f60);
    r[29] = r[4];
    r[28] = r[3];
    r[3] = guest_read(memory, r[27], 4);
    r[4] = 0x200;
    r[5] = r[29];
    r[11] = 348;
    const bool allocated = run_syscall(thread, memory, lv2, 0x60bfd8);
    if (memory->faulted)
        return false;
    r[31] = r[3];
    r[7] = 16;
    compare_zero(thread, 7, (uint32_t)r[31]);
    r[3] = (uint32_t)r[28];
    if (!allocated) {
        thread->pc = 0x60bff0;
        return false;
    }
    r[9] = toc_word(thread, memory, 0x4f5c);
    r[5] = guest_read(memory, r[27], 4);
    r[4] = guest_read(memory, r[29], 4);
    r[6] = guest_read(memory, r[9] + 16, 8) + 0x30;
    link_branch(thread, 0x60c02c, 0x60a140);
    return !memory->faulted;
}

#define VSH_POOL_MAGIC UINT64_C(0xdeadbeefabadcafe)

static bool vsh_tls_pool_init(struct boot_thread *thread, struct guest_image *memory,
                              struct lv2_boot *lv2)
{
    uint64_t *r = thread->r;
    const uint64_t sp = r[1];
    const uint64_t out = r[3], base = r[4], length = r[5], chunk = r[6];
    const uint64_t alignment = r[7] < 4 ? 4 : r[7];
    const uint64_t attr = sp - 0x48;

    /* 0x60a140 uses save slots below r1 without opening a new frame. */
    for (unsigned index = 28; index <= 31; ++index)
        guest_write(memory, sp - 0x20 + (index - 28) * 8, 8, r[index]);
    guest_write(memory, sp + 0x10, 8, thread->lr);
    if (!out || !base || (base & 7) || (alignment & (alignment - 1))
        || !chunk || chunk >= length || length > UINT32_MAX || base > UINT32_MAX
        || alignment > length || !guest_span(memory, base, (size_t)length, true)) {
        thread->pc = 0x60a16c;
        return false;
    }

    const uint64_t first_offset = ((base + 40 + alignment - 1) & ~(alignment - 1)) - base;
    const uint64_t stride = (chunk + alignment - 1) & ~(alignment - 1);
    if (first_offset + stride > length) {
        thread->pc = 0x60a16c;
        return false;
    }
    const uint64_t available = (length - first_offset) / stride;
    guest_write(memory, base, 8, VSH_POOL_MAGIC);
    guest_write(memory, out, 4, base);
    guest_write(memory, base + 8, 8, 0);
    guest_write(memory, base + 0x10, 4, length);
    guest_write(memory, base + 0x14, 4, 0);
    guest_write(memory, base + 0x18, 4, stride);
    guest_write(memory, base + 0x1c, 4, first_offset);
    for (uint64_t index = 0; index < available; ++index) {
        guest_write(memory, base + 8, 8, index + 1);
        guest_write(memory, base + first_offset + index * stride, 4, index + 1);
    }

    const uint32_t name = toc_word(thread, memory, 0x4f74);
    const uint64_t label = guest_read(memory, name, 8) & ~UINT64_C(0xff);
    guest_write(memory, attr, 4, 2);
    guest_write(memory, attr + 4, 4, 0x20);
    guest_write(memory, attr + 8, 4, 0x200);
    guest_write(memory, attr + 12, 4, 0x2000);
    guest_write(memory, attr + 16, 8, 0);
    guest_write(memory, attr + 24, 4, 0);
    guest_write(memory, attr + 32, 8, label);
    r[3] = base + 0x20;
    r[4] = attr;
    r[11] = 100;
    if (!run_syscall(thread, memory, lv2, 0x60a348)) {
        if (!memory->faulted)
            thread->pc = 0x60a16c;
        return false;
    }

    const uint64_t cond_attr = sp - 0x60;
    guest_write(memory, cond_attr, 4, 0x200);
    guest_write(memory, cond_attr + 16, 8, label);
    r[3] = base + 0x24;
    r[4] = guest_read(memory, base + 0x20, 4);
    r[5] = cond_attr;
    r[11] = 105;
    if (!run_syscall(thread, memory, lv2, 0x60a388)) {
        if (!memory->faulted)
            thread->pc = 0x60a3a0;
        return false;
    }

    compare_zero(thread, 7, 0);
    r[0] = guest_read(memory, sp + 0x10, 8);
    thread->lr = r[0];
    for (unsigned index = 28; index <= 31; ++index)
        r[index] = guest_read(memory, sp - 0x20 + (index - 28) * 8, 8);
    thread->pc = thread->lr;
    return !memory->faulted;
}

static bool vsh_tls_publish_pool(struct boot_thread *thread, struct guest_image *memory)
{
    uint64_t *r = thread->r;
    const uint64_t sp = r[1];
    r[31] = r[3];
    compare_zero(thread, 7, (uint32_t)r[3]);
    r[3] = guest_read(memory, r[28], 4);
    link_branch(thread, 0x60c078, 0x60a3b0);
    const uint64_t base = r[3];

    /* 0x60a3b0 returns the number of available chunks after checking the tag. */
    r[9] = VSH_POOL_MAGIC;
    r[11] = 0;
    if (base && guest_read(memory, base, 8) == VSH_POOL_MAGIC)
        r[11] = guest_read(memory, base + 8, 8);
    r[3] = r[11];
    thread->pc = thread->lr;

    r[9] = toc_word(thread, memory, 0x4f58);
    guest_write(memory, r[9], 8, r[3]);
    r[3] = (uint64_t)(int64_t)(int32_t)r[31];
    r[0] = guest_read(memory, sp + 0xb0, 8);
    thread->lr = r[0];
    for (unsigned index = 27; index <= 31; ++index)
        r[index] = guest_read(memory, sp + 0x78 + (index - 27) * 8, 8);
    r[1] += 0xa0;
    thread->pc = thread->lr;

    printf("TLS pool 0x%08" PRIx64 ": %" PRIu64 " available slots, stride 0x%" PRIx64 "\n",
           base, r[11], guest_read(memory, base + 0x18, 4));
    return !memory->faulted;
}

static bool vsh_tls_publish_control(struct boot_thread *thread, struct guest_image *memory,
                                    struct lv2_boot *lv2)
{
    uint64_t *r = thread->r;
    const uint64_t sp = r[1];
    const uint64_t attr = sp + 0x78;
    const uint32_t root = toc_word(thread, memory, 0x4f64);
    const uint32_t control = toc_word(thread, memory, 0x4f54);
    const uint32_t name = toc_word(thread, memory, 0x4f3c);

    /* 0x60c4d4 publishes the initial TLS pool before creating its list lock. */
    guest_write(memory, root + 4, 4, guest_read(memory, sp + 0x74, 4));
    guest_write(memory, root, 4, guest_read(memory, sp + 0x70, 4));
    guest_write(memory, attr, 4, 2);
    guest_write(memory, attr + 4, 4, 0x20);
    guest_write(memory, attr + 8, 8, guest_read(memory, name, 8) & ~UINT64_C(0xff));
    r[3] = control;
    r[4] = attr;
    link_branch(thread, 0x60c51c, 0x60d078);

    guest_write(memory, sp - 8, 8, r[31]);
    guest_write(memory, sp - 0x10, 8, r[30]);
    guest_write(memory, sp + 0x10, 8, thread->lr);
    r[31] = r[3];
    r[30] = r[4];
    r[3] = sp - 0x20;
    r[4] = guest_read(memory, attr, 4);
    r[5] = control;
    r[6] = 0x80000001;
    r[7] = guest_read(memory, attr + 8, 8);
    r[8] = 0;
    r[11] = 95;
    if (!run_syscall(thread, memory, lv2, 0x60d0e8)) {
        if (!memory->faulted)
            thread->pc = 0x60d0c4;
        return false;
    }

    guest_write(memory, control, 4, UINT32_MAX);
    guest_write(memory, control + 4, 4, 0);
    guest_write(memory, control + 8, 4,
                guest_read(memory, attr, 4) | guest_read(memory, attr + 4, 4));
    guest_write(memory, control + 12, 4, 0);
    guest_write(memory, control + 16, 4, guest_read(memory, sp - 0x20, 4));
    r[0] = guest_read(memory, sp + 0x10, 8);
    thread->lr = r[0];
    r[30] = guest_read(memory, sp - 0x10, 8);
    r[31] = guest_read(memory, sp - 8, 8);
    thread->pc = thread->lr;

    compare_zero(thread, 7, 0);
    r[0] = guest_read(memory, sp + 0xb0, 8);
    r[31] = guest_read(memory, sp + 0x98, 8);
    r[1] += 0xa0;
    thread->lr = r[0];
    thread->pc = thread->lr;
    link_branch(thread, 0x60c6f0, 0x60c2f8);
    return !memory->faulted;
}

static bool vsh_tls_take_slot(struct boot_thread *thread, struct guest_image *memory,
                              struct lv2_boot *lv2)
{
    uint64_t *r = thread->r;
    open_frame(thread, memory, 0xa0);
    guest_write(memory, r[1] + 0xb0, 8, thread->lr);
    for (unsigned index = 27; index <= 31; ++index)
        guest_write(memory, r[1] + 0x78 + (index - 27) * 8, 8, r[index]);
    const uint32_t root = toc_word(thread, memory, 0x4f64);
    const uint64_t pool = guest_read(memory, root, 4);
    r[3] = pool;
    link_branch(thread, 0x60c320, 0x60a4d4);

    const uint64_t sp = r[1];
    guest_write(memory, sp - 0x18, 8, r[29]);
    guest_write(memory, sp - 8, 8, r[31]);
    guest_write(memory, sp + 0x10, 8, thread->lr);
    if (!pool || guest_read(memory, pool, 8) != VSH_POOL_MAGIC) {
        thread->pc = 0x60c35c;
        return false;
    }
    const uint64_t mutex = guest_read(memory, pool + 0x20, 4);
    r[3] = mutex;
    r[4] = 0;
    r[11] = 102;
    if (!run_syscall(thread, memory, lv2, 0x60a538))
        return false;

    const uint64_t free_count = guest_read(memory, pool + 8, 8);
    const uint64_t head = guest_read(memory, pool + 0x14, 4);
    const uint64_t stride = guest_read(memory, pool + 0x18, 4);
    const uint64_t first = guest_read(memory, pool + 0x1c, 4);
    const uint64_t length = guest_read(memory, pool + 0x10, 4);
    if (memory->faulted || !stride || first >= length
        || (free_count && head >= (length - first) / stride)) {
        thread->pc = 0x60a53c;
        return false;
    }
    const uint64_t slot = free_count ? pool + first + head * stride : 0;
    if (slot) {
        guest_write(memory, pool + 8, 8, free_count - 1);
        guest_write(memory, pool + 0x14, 4, guest_read(memory, slot, 4));
    }
    r[3] = mutex;
    r[11] = 104;
    if (!run_syscall(thread, memory, lv2, slot ? 0x60a580 : 0x60a5a0))
        return false;

    r[3] = slot;
    r[0] = guest_read(memory, sp + 0x10, 8);
    thread->lr = r[0];
    r[29] = guest_read(memory, sp - 0x18, 8);
    r[31] = guest_read(memory, sp - 8, 8);
    thread->pc = thread->lr;
    if (!slot) {
        thread->pc = 0x60c35c;
        return false;
    }

    r[0] = guest_read(memory, sp + 0xb0, 8);
    thread->lr = r[0];
    for (unsigned index = 27; index <= 31; ++index)
        r[index] = guest_read(memory, sp + 0x78 + (index - 27) * 8, 8);
    r[1] += 0xa0;
    thread->pc = thread->lr;
    return !memory->faulted;
}

static bool vsh_tls_init_thread(struct boot_thread *thread, struct guest_image *memory)
{
    uint64_t *r = thread->r;
    const uint64_t slot = (uint32_t)r[3];
    r[31] = slot;
    link_branch(thread, 0x60c704, 0x60c554);
    open_frame(thread, memory, 0x90);
    const uint64_t sp = r[1];
    guest_write(memory, sp + 0x70, 8, r[28]);
    guest_write(memory, sp + 0x78, 8, r[29]);
    guest_write(memory, sp + 0xa0, 8, thread->lr);

    const uint32_t tls_info = toc_word(thread, memory, 0x4f5c);
    const uint64_t destination = slot + 0x30;
    const uint64_t source = guest_read(memory, tls_info + 4, 4);
    const uint64_t initialized = guest_read(memory, tls_info + 12, 4);
    const uint64_t total = guest_read(memory, tls_info + 16, 8);
    if (total < initialized || total > UINT32_MAX || memory->faulted)
        return false;
    const uint8_t *input = guest_span(memory, source, (size_t)initialized, false);
    uint8_t *output = guest_span(memory, destination, (size_t)total, true);
    if (!input || !output)
        return false;
    memmove(output, input, (size_t)initialized);
    memset(output + initialized, 0, (size_t)(total - initialized));

    r[0] = guest_read(memory, sp + 0xa0, 8);
    r[28] = guest_read(memory, sp + 0x70, 8);
    r[29] = guest_read(memory, sp + 0x78, 8);
    r[1] += 0x90;
    thread->lr = r[0];
    thread->pc = thread->lr;
    guest_write(memory, slot, 8, r[21]);
    r[11] = 147;
    thread->pc = 0x60c710;
    printf("Initial PPU TLS slot 0x%08" PRIx64 ", template %" PRIu64 " bytes, zero-fill %" PRIu64 " bytes\n",
           slot, initialized, total - initialized);
    return !memory->faulted;
}

static bool run_vsh(struct guest_image *memory, const char *flash_root, const char *flash2_root,
                    const char *flash3_root, const char *hdd0_root,
                    const char *usb0_root, const char *bdvd_root)
{
    const uint32_t stack_base = 0xd0000000;
    const uint32_t stack_size = 0x10000;
    if (!guest_map(memory, stack_base, stack_size, true)) {
        fputs("Cannot map the initial guest stack\n", stderr);
        return false;
    }
    const struct ps3_guest_memory callbacks = {memory, read_word, store_doubleword};
    struct ps3_ppu_entry_state entry = {.r1 = (uint64_t)stack_base + stack_size - 0x100, .pc = 0x10230};
    struct lv2_boot lv2 = {.next_allocation = 0x10000000};
    vsh_493_enter(&entry, &callbacks);
    struct boot_thread thread = {
        .r = {
            [1] = entry.r1, [2] = entry.r2, [4] = stack_base + stack_size - 0x20,
            [5] = stack_base + stack_size - 0x10, [7] = 0x01000000,
            [8] = memory->tls_address, [9] = memory->tls_file_size, [10] = memory->tls_memory_size,
            [11] = 0x6d5ac8, [12] = memory->malloc_page_size, [14] = entry.r14,
        },
        .pc = entry.pc, .lr = entry.lr,
    };

    printf("VSH 4.93 native x64 startup, entry 0x%08" PRIx64 ", TOC 0x%08" PRIx64 "\n",
           thread.pc, thread.r[2]);
    vsh_startup(&thread, memory);
    bool success = vsh_tls_mutexes(&thread, memory, &lv2)
        && vsh_tls_allocation(&thread, memory, &lv2)
        && vsh_tls_pool_init(&thread, memory, &lv2)
        && vsh_tls_publish_pool(&thread, memory)
        && vsh_tls_publish_control(&thread, memory, &lv2)
        && vsh_tls_take_slot(&thread, memory, &lv2)
        && vsh_tls_init_thread(&thread, memory);
#ifdef PS3_VSH_AOT
    if (success)
        success = vsh_aot_run(&thread, memory, &lv2, flash_root, flash2_root, flash3_root,
                              hdd0_root, usb0_root, bdvd_root);
#else
    (void)flash_root;
    (void)flash2_root;
    (void)flash3_root;
    (void)hdd0_root;
    (void)usb0_root;
    (void)bdvd_root;
#endif
    if (memory->faulted)
        fprintf(stderr, "Guest memory fault at 0x%08" PRIx64 "\n", memory->fault_address);
    printf("%s at guest PC 0x%08" PRIx64 " (%zu mutexes, %zu conditions, %zu lightweight mutexes)\n",
           success ? "Next block" : "Startup stopped", thread.pc,
           lv2.mutex_count, lv2.condition_count, lv2.light_mutex_count);
    return success;
}

#ifdef PS3_VSH_AOT
static void set_host_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

static void set_host_env_default(const char *name, const char *value)
{
    if (!getenv(name))
        set_host_env(name, value);
}

static void copy_cfg_field(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_size)
        len = dst_size - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void print_usage(FILE *out, const char *prog)
{
    fprintf(out,
            "Usage: %s [path/to/vsh.elf] [options]\n"
            "\n"
            "Config (auto-loads ps3-vsh.ini if present):\n"
            "  --config FILE             Load/save settings from FILE (default: ps3-vsh.ini)\n"
            "  --save-config             Save effective settings to the config file\n"
            "  --no-config               Ignore ps3-vsh.ini for this run\n"
            "\n"
            "Mounts:\n"
            "  --dev-flash DIR           /dev_flash (read-only)\n"
            "  --dev-flash2 DIR          /dev_flash2 (writable)\n"
            "  --dev-flash3 DIR          /dev_flash3 (writable)\n"
            "  --dev-hdd0 DIR            /dev_hdd0 (writable)\n"
            "  --dev-usb0 DIR            /dev_usb000 (writable)\n"
            "  --dev-bdvd DIR            /dev_bdvd (read-only)\n"
            "\n"
            "Display & performance:\n"
            "  --window                  Open interactive SDL2 window\n"
            "  --size <WxH|1440p|4k|...> Window size (e.g. 1920x1080, 2560x1440, 3840x2160, ultrawide)\n"
            "  --fullscreen              Start in borderless fullscreen\n"
            "  --aspect <fit|fill|stretch> Aspect scaling mode for ultrawide/16:10/4:3 displays\n"
            "  --fps <Hz|auto|uncapped>  Set target FPS / refresh rate (alias: --refresh)\n"
            "  --vsync / --no-vsync      Enable or disable VSync (Vulkan + SDL)\n"
            "  --display <MODE>          Guest output mode: 1080p, 1080i, 720p, or 480p\n"
            "  --renderer <MODE>         vulkan or software\n"
            "  --show-fps                Log FPS and per-thread CPU usage every 2s\n"
            "  --single-ppu              Disable multi-core parallel PPU execution\n"
            "  --internet / --no-internet Enable/disable direct host internet access (for Internet Browser)\n"
            "  -h, --help                Show this help\n"
            "\n"
            "Window hotkeys: F2=Cycle FPS/Hz  F3=VSync  F4=FPS Title  F5=Aspect  F6=Save INI  F11=Fullscreen\n",
            prog);
}
#endif

int main(int argc, char **argv)
{
    const char *vsh_path = NULL;
    const char *flash_root = NULL;
    const char *flash2_root = NULL;
    const char *flash3_root = NULL;
    const char *hdd0_root = NULL;
    const char *usb0_root = NULL;
    const char *bdvd_root = NULL;
#ifdef PS3_VSH_AOT
    struct vsh_config *cfg = vsh_config_active();
    vsh_config_init(cfg);

    const char *config_path = getenv("PS3_VSH_CONFIG");
    if (!config_path || !config_path[0])
        config_path = "ps3-vsh.ini";
    bool use_config = true;
    bool save_config = false;

    /* Pass 1: handle -h/--help and config file location flags before loading INI. */
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            print_usage(stdout, argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--no-config")) {
            use_config = false;
        } else if (!strcmp(argv[i], "--save-config")) {
            save_config = true;
        } else if (!strcmp(argv[i], "--config")) {
            if (i + 1 >= argc) {
                print_usage(stderr, argv[0]);
                return 2;
            }
            config_path = argv[++i];
        }
    }
    copy_cfg_field(cfg->config_path, sizeof(cfg->config_path), config_path);

    if (use_config && vsh_config_load(cfg, config_path)) {
        printf("[CONFIG] Loaded %s\n", config_path);
        /* Apply INI values as defaults (existing env vars still take precedence). */
        if (cfg->window == 1)
            set_host_env_default("PS3_VSH_WINDOW", "1");
        else if (cfg->window == 0)
            set_host_env_default("PS3_VSH_WINDOW", "0");
        if (cfg->size[0])
            set_host_env_default("PS3_VSH_WINDOW_SIZE", cfg->size);
        if (cfg->fullscreen == 1) {
            set_host_env_default("PS3_VSH_WINDOW", "1");
            set_host_env_default("PS3_VSH_FULLSCREEN", "1");
        } else if (cfg->fullscreen == 0) {
            set_host_env_default("PS3_VSH_FULLSCREEN", "0");
        }
        if (cfg->aspect[0])
            set_host_env_default("PS3_VSH_ASPECT", cfg->aspect);
        if (cfg->fps[0])
            set_host_env_default("PS3_VSH_REFRESH", cfg->fps);
        if (cfg->vsync == 1)
            set_host_env_default("PS3_VSH_VSYNC", "1");
        else if (cfg->vsync == 0)
            set_host_env_default("PS3_VSH_VSYNC", "0");
        if (cfg->display[0])
            set_host_env_default("PS3_VSH_DISPLAY", cfg->display);
        if (cfg->renderer[0])
            set_host_env_default("PS3_VSH_RENDERER", cfg->renderer);
        if (cfg->show_fps == 1)
            set_host_env_default("PS3_VSH_FPS", "1");
        else if (cfg->show_fps == 0)
            set_host_env_default("PS3_VSH_FPS", "0");
        if (cfg->parallel_ppu == 0)
            set_host_env_default("PS3_VSH_PARALLEL_PPU", "0");
        else if (cfg->parallel_ppu == 1)
            set_host_env_default("PS3_VSH_PARALLEL_PPU", "1");
        if (cfg->internet == 1)
            set_host_env_default("PS3_VSH_INTERNET", "1");
        else if (cfg->internet == 0)
            set_host_env_default("PS3_VSH_INTERNET", "0");
    }

    /* Pass 2: apply CLI arguments (CLI always overrides INI and env vars). */
    bool valid = true;
    for (int i = 1; valid && i < argc; ++i) {
        if (!strcmp(argv[i], "--no-config") || !strcmp(argv[i], "--save-config")) {
            continue;
        } else if (!strcmp(argv[i], "--config")) {
            ++i;
            continue;
        } else if (!strcmp(argv[i], "--window")) {
            cfg->window = 1;
            set_host_env("PS3_VSH_WINDOW", "1");
        } else if (!strcmp(argv[i], "--fullscreen")) {
            cfg->window = 1;
            cfg->fullscreen = 1;
            set_host_env("PS3_VSH_WINDOW", "1");
            set_host_env("PS3_VSH_FULLSCREEN", "1");
        } else if (!strcmp(argv[i], "--vsync")) {
            cfg->vsync = 1;
            set_host_env("PS3_VSH_VSYNC", "1");
        } else if (!strcmp(argv[i], "--no-vsync")) {
            cfg->vsync = 0;
            set_host_env("PS3_VSH_VSYNC", "0");
        } else if (!strcmp(argv[i], "--show-fps")) {
            cfg->show_fps = 1;
            set_host_env("PS3_VSH_FPS", "1");
        } else if (!strcmp(argv[i], "--single-ppu")) {
            cfg->parallel_ppu = 0;
            set_host_env("PS3_VSH_PARALLEL_PPU", "0");
        } else if (!strcmp(argv[i], "--internet")) {
            cfg->internet = 1;
            set_host_env("PS3_VSH_INTERNET", "1");
        } else if (!strcmp(argv[i], "--no-internet")) {
            cfg->internet = 0;
            set_host_env("PS3_VSH_INTERNET", "0");
        } else if (argv[i][0] != '-' && !vsh_path) {
            vsh_path = argv[i];
            copy_cfg_field(cfg->vsh_path, sizeof(cfg->vsh_path), vsh_path);
        } else if (i + 1 >= argc) {
            valid = false;
        } else if (!strcmp(argv[i], "--dev-flash")) {
            flash_root = argv[++i];
            copy_cfg_field(cfg->dev_flash, sizeof(cfg->dev_flash), flash_root);
        } else if (!strcmp(argv[i], "--dev-flash2")) {
            flash2_root = argv[++i];
            copy_cfg_field(cfg->dev_flash2, sizeof(cfg->dev_flash2), flash2_root);
        } else if (!strcmp(argv[i], "--dev-flash3")) {
            flash3_root = argv[++i];
            copy_cfg_field(cfg->dev_flash3, sizeof(cfg->dev_flash3), flash3_root);
        } else if (!strcmp(argv[i], "--dev-hdd0")) {
            hdd0_root = argv[++i];
            copy_cfg_field(cfg->dev_hdd0, sizeof(cfg->dev_hdd0), hdd0_root);
        } else if (!strcmp(argv[i], "--dev-usb0")) {
            usb0_root = argv[++i];
            copy_cfg_field(cfg->dev_usb0, sizeof(cfg->dev_usb0), usb0_root);
        } else if (!strcmp(argv[i], "--dev-bdvd")) {
            bdvd_root = argv[++i];
            copy_cfg_field(cfg->dev_bdvd, sizeof(cfg->dev_bdvd), bdvd_root);
        } else if (!strcmp(argv[i], "--fps") || !strcmp(argv[i], "--refresh")) {
            const char *v = argv[++i];
            copy_cfg_field(cfg->fps, sizeof(cfg->fps), v);
            set_host_env("PS3_VSH_REFRESH", v);
        } else if (!strcmp(argv[i], "--size")) {
            const char *v = argv[++i];
            cfg->window = 1;
            copy_cfg_field(cfg->size, sizeof(cfg->size), v);
            set_host_env("PS3_VSH_WINDOW", "1");
            set_host_env("PS3_VSH_WINDOW_SIZE", v);
        } else if (!strcmp(argv[i], "--aspect")) {
            const char *v = argv[++i];
            copy_cfg_field(cfg->aspect, sizeof(cfg->aspect), v);
            set_host_env("PS3_VSH_ASPECT", v);
        } else if (!strcmp(argv[i], "--display")) {
            const char *v = argv[++i];
            copy_cfg_field(cfg->display, sizeof(cfg->display), v);
            set_host_env("PS3_VSH_DISPLAY", v);
        } else if (!strcmp(argv[i], "--renderer")) {
            const char *v = argv[++i];
            copy_cfg_field(cfg->renderer, sizeof(cfg->renderer), v);
            set_host_env("PS3_VSH_RENDERER", v);
        } else {
            valid = false;
        }
    }

    if (!vsh_path && cfg->vsh_path[0])
        vsh_path = cfg->vsh_path;
    if (!flash_root && cfg->dev_flash[0])
        flash_root = cfg->dev_flash;
    if (!flash2_root && cfg->dev_flash2[0])
        flash2_root = cfg->dev_flash2;
    if (!flash3_root && cfg->dev_flash3[0])
        flash3_root = cfg->dev_flash3;
    if (!hdd0_root && cfg->dev_hdd0[0])
        hdd0_root = cfg->dev_hdd0;
    if (!usb0_root && cfg->dev_usb0[0])
        usb0_root = cfg->dev_usb0;
    if (!bdvd_root && cfg->dev_bdvd[0])
        bdvd_root = cfg->dev_bdvd;

    if (save_config && valid) {
        if (vsh_config_save(cfg, cfg->config_path))
            printf("[CONFIG] Saved %s\n", cfg->config_path);
        else
            fprintf(stderr, "[CONFIG] Could not write %s\n", cfg->config_path);
    }

    if (!valid || !vsh_path) {
        print_usage(stderr, argv[0]);
#else
    if (argc != 2) {
        fprintf(stderr, "Usage: %s path/to/vsh.elf\n", argv[0]);
#endif
        return 2;
    }
#ifndef PS3_VSH_AOT
    vsh_path = argv[1];
#endif
#ifdef PS3_VSH_AOT
    vsh_aot_command_line(argv);
#endif
    struct guest_image memory = {0};
    if (!guest_load_vsh(&memory, vsh_path)) {
        fprintf(stderr, "Could not load a matching retail 4.93 VSH ELF: %s\n", vsh_path);
        return 1;
    }
    const bool success = run_vsh(&memory, flash_root, flash2_root, flash3_root,
                                 hdd0_root, usb0_root, bdvd_root);
    guest_release(&memory);
    return success ? 0 : 1;
}

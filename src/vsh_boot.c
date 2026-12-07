#include "guest_image.h"
#include "lv2_boot.h"
#include "vsh_entry.h"

#include <inttypes.h>
#include <stdio.h>

struct boot_thread {
    uint64_t r[32];
    uint64_t pc, lr;
    uint32_t cr;
};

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

static bool run_vsh(struct guest_image *memory)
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
    const bool success = vsh_tls_mutexes(&thread, memory, &lv2)
        && vsh_tls_allocation(&thread, memory, &lv2);
    if (memory->faulted)
        fprintf(stderr, "Guest memory fault at 0x%08" PRIx64 "\n", memory->fault_address);
    if (success) {
        printf("TLS setup arguments: out=0x%08" PRIx64 ", memory=0x%08" PRIx64
               ", size=0x%" PRIx64 ", thread bytes=0x%" PRIx64 ", alignment=%" PRIu64 "\n",
               thread.r[3], thread.r[4], thread.r[5], thread.r[6], thread.r[7]);
    }
    printf("%s at guest PC 0x%08" PRIx64 " (%zu mutexes created)\n",
           success ? "Next block" : "Startup stopped", thread.pc, lv2.mutex_count);
    return success;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s path/to/vsh.elf\n", argv[0]);
        return 2;
    }
    struct guest_image memory = {0};
    if (!guest_load_vsh(&memory, argv[1])) {
        fprintf(stderr, "Could not load a matching retail 4.93 VSH ELF: %s\n", argv[1]);
        return 1;
    }
    const bool success = run_vsh(&memory);
    guest_release(&memory);
    return success ? 0 : 1;
}

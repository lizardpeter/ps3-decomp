#ifndef PS3_GUEST_ACCESS_H
#define PS3_GUEST_ACCESS_H

/* How translated code reads and writes guest memory. Guest address 0 is at vm_base, and all 4 GB from there are
 * reserved, so an access is one host instruction. The host reports one that isn't mapped (see guest_image.c). */

#include <cstdint>
#include <cstring>

/* Never changes while translated code runs, so the compiler may keep it in a register. */
extern "C" uint8_t *const vm_base;

/* Where the RSX's put pointer is (LV2 670). Writing it wakes the RSX. */
constexpr uint32_t vm_rsx_put = 0x40100040u;
extern "C" void vm_rsx_put_written();

/* Volatile, as other threads, the SPUs and the RSX see this memory too: accesses stay in the guest's order, and a
 * loop that waits for a change looks again every time. The types of their own tell the compiler that guest memory
 * is never the ppu_context, so a store doesn't make it read the guest's registers again. */
enum class vm_byte : uint8_t {};
enum class vm_half : uint16_t {};
enum class vm_word : uint32_t {};
enum class vm_double : uint64_t {};
template <typename T, typename Memory> static inline T vm_load(uint64_t address)
{
    typedef Memory Unaligned __attribute__((aligned(1)));
    return static_cast<T>(*reinterpret_cast<const volatile Unaligned *>(vm_base + static_cast<uint32_t>(address)));
}
template <typename T, typename Memory> static inline void vm_store(uint64_t address, T value)
{
    typedef Memory Unaligned __attribute__((aligned(1)));
    *reinterpret_cast<volatile Unaligned *>(vm_base + static_cast<uint32_t>(address)) = static_cast<Memory>(value);
}

static inline uint8_t vm_read8(uint64_t address) { return vm_load<uint8_t, vm_byte>(address); }
static inline uint16_t vm_read16(uint64_t address) { return __builtin_bswap16(vm_load<uint16_t, vm_half>(address)); }
static inline uint32_t vm_read32(uint64_t address) { return __builtin_bswap32(vm_load<uint32_t, vm_word>(address)); }
static inline uint64_t vm_read64(uint64_t address) { return __builtin_bswap64(vm_load<uint64_t, vm_double>(address)); }
static inline void vm_write8(uint64_t address, uint8_t value) { vm_store<uint8_t, vm_byte>(address, value); }
static inline void vm_write16(uint64_t address, uint16_t value) { vm_store<uint16_t, vm_half>(address, __builtin_bswap16(value)); }
static inline void vm_write32(uint64_t address, uint32_t value)
{
    vm_store<uint32_t, vm_word>(address, __builtin_bswap32(value));
    if (static_cast<uint32_t>(address) == vm_rsx_put) [[unlikely]]
        vm_rsx_put_written();
}
/* For an address that can't be the put pointer's, which is at the start or 0x40 bytes into what a register points to. */
static inline void vm_write32_elsewhere(uint64_t address, uint32_t value)
{
    vm_store<uint32_t, vm_word>(address, __builtin_bswap32(value));
}
static inline void vm_write64(uint64_t address, uint64_t value) { vm_store<uint64_t, vm_double>(address, __builtin_bswap64(value)); }

/* In guest byte order. */
template <typename T> static inline T vm_load_raw(uint64_t address)
{
    if constexpr (sizeof(T) == 8)
        return vm_load<T, vm_double>(address);
    else if constexpr (sizeof(T) == 4)
        return vm_load<T, vm_word>(address);
    else
        return vm_load<T, vm_half>(address);
}
template <typename T> static inline void vm_store_raw(uint64_t address, T value)
{
    if constexpr (sizeof(T) == 8)
        vm_store<T, vm_double>(address, value);
    else if constexpr (sizeof(T) == 4)
        vm_store<T, vm_word>(address, value);
    else
        vm_store<T, vm_half>(address, value);
}
#define VM_RAW_LD(T, ea) vm_load_raw<T>(ea)
#define VM_RAW_ST(T, ea, val) vm_store_raw<T>((ea), (val))

typedef uint8_t vm_quadword __attribute__((vector_size(16)));
static inline void vm_raw_ld16(void *data, uint64_t address)
{
    typedef vm_quadword Unaligned __attribute__((aligned(1), may_alias));
    const vm_quadword value = *reinterpret_cast<const volatile Unaligned *>(vm_base + static_cast<uint32_t>(address));
    std::memcpy(data, &value, 16);
}
static inline void vm_raw_st16(uint64_t address, const void *data)
{
    typedef vm_quadword Unaligned __attribute__((aligned(1), may_alias));
    vm_quadword value;
    std::memcpy(&value, data, 16);
    *reinterpret_cast<volatile Unaligned *>(vm_base + static_cast<uint32_t>(address)) = value;
}

/* Striped 128-byte cache-line reservation locks (defined in guest_image.c), shared with SPU getllar/putllc. */
extern "C" uint8_t guest_line_locks[64][64];

static inline void ppu_line_lock(uint32_t address)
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

static inline void ppu_line_unlock(uint32_t address)
{
    __atomic_clear(&guest_line_locks[(address >> 7) & 63u][0], __ATOMIC_RELEASE);
}

static inline int ppu_stwcx32(uint64_t address, uint32_t expected, uint32_t value)
{
    const uint32_t ea = static_cast<uint32_t>(address);
    uint32_t expected_be = __builtin_bswap32(expected);
    const uint32_t value_be = __builtin_bswap32(value);
    ppu_line_lock(ea);
    auto *ptr = reinterpret_cast<uint32_t *>(vm_base + ea);
    const int ok = __atomic_compare_exchange_n(ptr, &expected_be, value_be, false,
                                               __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) ? 1 : 0;
    ppu_line_unlock(ea);
    if (ok && ea == vm_rsx_put) [[unlikely]]
        vm_rsx_put_written();
    return ok;
}
static inline int ppu_stdcx64(uint64_t address, uint64_t expected, uint64_t value)
{
    const uint32_t ea = static_cast<uint32_t>(address);
    uint64_t expected_be = __builtin_bswap64(expected);
    const uint64_t value_be = __builtin_bswap64(value);
    ppu_line_lock(ea);
    auto *ptr = reinterpret_cast<uint64_t *>(vm_base + ea);
    const int ok = __atomic_compare_exchange_n(ptr, &expected_be, value_be, false,
                                               __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) ? 1 : 0;
    ppu_line_unlock(ea);
    return ok;
}

#endif

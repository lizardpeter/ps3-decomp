#ifndef PS3_GUEST_FAULT_H
#define PS3_GUEST_FAULT_H

/* Translated code reads and writes guest memory directly, so the host finds the accesses that a PS3 would refuse.
 * This passes them on: the thread continues in a function instead of the access. The first write to a page that
 * guest_watch protects also arrives here, and is repeated. */

#include "guest_image.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <ucontext.h>
#endif

struct GuestFault {
    uint64_t address = 0;
    uintptr_t code = 0; /* where on the host */
    bool write = false;
};
inline thread_local GuestFault guest_fault;
/* For the threads that run translated code. Doesn't return. */
inline thread_local void (*guest_fault_handler)() = nullptr;
inline std::atomic<uint8_t *> guest_fault_space{};

/* Whether an access of this thread is one of the guest's. */
inline bool take_guest_fault(uintptr_t address, uintptr_t code, bool write)
{
    const uintptr_t offset = address - reinterpret_cast<uintptr_t>(guest_fault_space.load());
    if (!guest_fault_handler || !guest_fault_space.load() || offset >> 32)
        return false;
    guest_fault = {offset, code, write};
    return true;
}

#if defined(_WIN32) && defined(__x86_64__)
inline LONG CALLBACK on_access_violation(EXCEPTION_POINTERS *info)
{
    const EXCEPTION_RECORD &what = *info->ExceptionRecord;
    CONTEXT &cpu = *info->ContextRecord;
    if (what.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && what.ExceptionInformation[0] == 1
        && guest_write_fault(reinterpret_cast<const void *>(what.ExceptionInformation[1])))
        return EXCEPTION_CONTINUE_EXECUTION;
    if (what.ExceptionCode != EXCEPTION_ACCESS_VIOLATION
        || !take_guest_fault(what.ExceptionInformation[1], cpu.Rip, what.ExceptionInformation[0] == 1))
        return EXCEPTION_CONTINUE_SEARCH;
    cpu.Rsp = (cpu.Rsp & ~DWORD64{15}) - 8 - 32;
    cpu.Rip = reinterpret_cast<DWORD64>(guest_fault_handler);
    return EXCEPTION_CONTINUE_EXECUTION;
}
#elif defined(__linux__) && defined(__x86_64__)
inline void on_segmentation_fault(int, siginfo_t *info, void *context)
{
    auto &cpu = static_cast<ucontext_t *>(context)->uc_mcontext;
    if (cpu.gregs[REG_ERR] & 2 && guest_write_fault(info->si_addr))
        return;
    if (!take_guest_fault(reinterpret_cast<uintptr_t>(info->si_addr), static_cast<uintptr_t>(cpu.gregs[REG_RIP]),
                          cpu.gregs[REG_ERR] & 2)) {
        std::signal(SIGSEGV, SIG_DFL); /* and it happens again */
        return;
    }
    cpu.gregs[REG_RSP] = ((cpu.gregs[REG_RSP] - 128) & ~15LL) - 8;
    cpu.gregs[REG_RIP] = reinterpret_cast<greg_t>(guest_fault_handler);
}
#endif

inline void watch_guest_faults(guest_image *image)
{
    static std::atomic<bool> installed;
    guest_fault_space = image->space;
    if (!installed.exchange(true)) {
#if defined(_WIN32) && defined(__x86_64__)
    AddVectoredExceptionHandler(1, on_access_violation);
#elif defined(__linux__) && defined(__x86_64__)
    struct sigaction action{};
    action.sa_sigaction = on_segmentation_fault;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &action, nullptr);
#endif
    }
#if defined(__x86_64__) && (defined(_WIN32) || defined(__linux__))
    guest_watch_begin(image);
#endif
}

#endif

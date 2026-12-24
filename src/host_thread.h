#ifndef PS3_HOST_THREAD_H
#define PS3_HOST_THREAD_H

#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

/* Asks the host to run this thread before others when all cores are busy, for guest threads that LV2 would run
 * first. VSH gives such small priorities only to sound and to interrupt handlers. The host may refuse. */
inline void set_host_priority(int32_t lv2_priority)
{
    const bool urgent = lv2_priority < 200;
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), urgent ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_NORMAL);
#elif defined(__linux__)
    if (urgent)
        setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), -10);
#else
    (void)urgent;
#endif
}

/* Windows wakes waiting threads only every 15.6 ms unless a program asks for more, and Windows 11 may ignore that
 * and slow the program down while its window is covered. Elsewhere waits are precise already. */
inline void want_precise_timers()
{
#ifdef _WIN32
    if (const HMODULE winmm = LoadLibraryA("winmm.dll"))
        if (const auto begin = reinterpret_cast<UINT(WINAPI *)(UINT)>(
                reinterpret_cast<void *>(GetProcAddress(winmm, "timeBeginPeriod"))))
            begin(1);
    struct {
        ULONG version, control, state;
    } throttling{1, 1 | 4, 0}; /* the execution speed and the timer resolution: never reduced */
    using Set = BOOL(WINAPI *)(HANDLE, int, void *, DWORD);
    if (const auto set = reinterpret_cast<Set>(reinterpret_cast<void *>(
            GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation"))))
        set(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &throttling, sizeof throttling);
#endif
}

#endif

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

#endif

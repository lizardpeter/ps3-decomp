/* Which host threads use the processor, for the log. Each thread names itself once. */
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef near
#undef far
#else
#include <pthread.h>
#include <sys/resource.h>
#include <time.h>
#endif

namespace processor_use {

struct Thread {
    std::string name;
#ifdef _WIN32
    HANDLE handle = nullptr;
#else
    clockid_t clock = 0;
#endif
    double before = 0;
};

struct Threads {
    std::mutex mutex;
    std::list<Thread> list;
    double process_before = 0;
};

inline Threads &threads()
{
    static Threads all;
    return all;
}

#ifdef _WIN32
inline double seconds(const FILETIME &kernel, const FILETIME &user)
{
    const auto ticks = [](const FILETIME &time) { return uint64_t{time.dwHighDateTime} << 32 | time.dwLowDateTime; };
    return static_cast<double>(ticks(kernel) + ticks(user)) * 1e-7;
}
#endif

inline double used(const Thread &thread)
{
#ifdef _WIN32
    FILETIME created, ended, kernel, user;
    return GetThreadTimes(thread.handle, &created, &ended, &kernel, &user) ? seconds(kernel, user) : thread.before;
#else
    timespec time;
    return clock_gettime(thread.clock, &time) ? thread.before
                                              : static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_nsec) * 1e-9;
#endif
}

inline double used_by_process()
{
#ifdef _WIN32
    FILETIME created, ended, kernel, user;
    return GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user) ? seconds(kernel, user) : 0;
#else
    rusage use;
    if (getrusage(RUSAGE_SELF, &use))
        return 0;
    return static_cast<double>(use.ru_utime.tv_sec + use.ru_stime.tv_sec)
        + static_cast<double>(use.ru_utime.tv_usec + use.ru_stime.tv_usec) * 1e-6;
#endif
}

/* Names the calling thread. It leaves the list when it ends. */
inline void name(std::string text)
{
    struct Entry {
        std::list<Thread>::iterator position;
        bool listed = false;
        ~Entry()
        {
            if (!listed)
                return;
            const std::lock_guard lock(threads().mutex);
#ifdef _WIN32
            CloseHandle(position->handle);
#endif
            threads().list.erase(position);
        }
    };
    threads();
    static thread_local Entry entry;
    const std::lock_guard lock(threads().mutex);
    if (entry.listed) {
        entry.position->name = std::move(text);
        return;
    }
    Thread thread;
    thread.name = std::move(text);
#ifdef _WIN32
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread.handle,
                         THREAD_QUERY_INFORMATION, FALSE, 0))
        return;
#else
    if (pthread_getcpuclockid(pthread_self(), &thread.clock))
        return;
#endif
    entry.position = threads().list.insert(threads().list.end(), std::move(thread));
    entry.listed = true;
}

/* Use since the last call, as a share of one core: "71 % of one core: main 22, SPU lines_0 15". */
inline std::string report(double passed)
{
    auto &all = threads();
    const std::lock_guard lock(all.mutex);
    const double process = used_by_process();
    char text[64];
    std::snprintf(text, sizeof text, "%.0f %% of one core:", (process - all.process_before) * 100 / passed);
    all.process_before = process;
    std::vector<std::pair<double, const Thread *>> order;
    for (auto &thread : all.list) {
        const double now = used(thread);
        order.emplace_back((now - thread.before) * 100 / passed, &thread);
        thread.before = now;
    }
    std::sort(order.begin(), order.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::string result = text;
    for (size_t i = 0; i < order.size() && i < 8 && order[i].first >= 0.5; ++i) {
        std::snprintf(text, sizeof text, " %.0f", order[i].first);
        result += (i ? ", " : " ") + order[i].second->name + text;
    }
    return result;
}

} // namespace processor_use

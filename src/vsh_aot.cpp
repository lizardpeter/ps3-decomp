#include "vsh_aot.h"
#include "vsh_prx.h"
#include "vsh_fs.h"
#include "vsh_pfd.h"
#include "vsh_av.h"
#include "vsh_rsx.h"
#include "execution_lock.h"
#include "host_restart.h"
#include "host_thread.h"
#include "vsh_audio.h"
#include "vsh_net.h"
#include "vsh_spu.h"
#include "spu_native.h"
#include "vsh_display.h"
#include "vsh_config.h"
#include "guest_fault.h"
#include "ppu_recomp_base.h"
#include "processor_use.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace {
using Clock = std::chrono::steady_clock;
constexpr uint32_t cell_eagain = 0x80010001;
constexpr uint32_t cell_einval = 0x80010002;
constexpr uint32_t cell_esrch = 0x80010005;
constexpr uint32_t cell_enoent = 0x80010006;
constexpr uint32_t cell_eperm = 0x80010009;
constexpr uint32_t cell_ebusy = 0x8001000a;
constexpr uint32_t cell_efault = 0x8001000d;
constexpr uint32_t cell_etimedout = 0x8001000b;
constexpr uint32_t cell_ecanceled = 0x80010013;
constexpr uint32_t cell_eisconn = 0x80010015;
constexpr uint32_t cell_enotconn = 0x80010016;

enum class WaitKind { none, mutex, condition, semaphore, event_queue, event_flag, light_mutex, light_condition, rwlock, spu_group };

struct EventMessage {
    uint64_t source;
    uint64_t data1;
    uint64_t data2;
    uint64_t data3;
};

struct PpuRunner {
    std::jmp_buf halt;
    ppu_context cpu{};
    std::thread host;
    uint32_t id{};
    int32_t priority{1001};
    bool entered{};
    bool exited{};
    uint64_t exit_status{};
    WaitKind waiting{};
    Clock::time_point deadline{Clock::time_point::max()};
    uint64_t wait_order{};
    uint32_t wait_id{};
    uint32_t lock_depth{1}; /* of the mutex that this thread waits for */
    EventMessage received_event{};
    bool queue_destroyed{};
    uint64_t wait_bitptn{};
    uint32_t wait_mode{};
    uint64_t flag_result{};
    uint32_t light_result{};
    /* While blocked, wake is signalled once the thread can go on. It then counts as woken until it runs. */
    std::condition_variable wake;
    bool blocked{}, woken{}; /* woken also while it gives way */
    Clock::time_point running_since{};
    const bool *watched{}; /* waits for this to become true */
};

struct Dispatch;

/* Tells blocked threads that something changed. Wakes only those that can go on. Execution lock held. */
struct Changes {
    Dispatch *state;
    void notify_all();
};

/* sys_timer: sends an event at a time, or again and again. Times are in microseconds, as the guest sees them. */
struct GuestTimer {
    uint32_t queue{};
    uint64_t source{}, data1{}, data2{};
    uint64_t expires{}, period{};
    bool running{};
};

struct Dispatch {
    PpuRunner main;
    std::array<PpuRunner, LV2_BOOT_THREAD_CAPACITY> workers;
    guest_image *memory{};
    lv2_boot *lv2{};
    uint64_t stop_pc{};
    const char *reason{};
    std::atomic<bool> shutting_down{};
    unsigned completed_constructors{};
    VshPrxRegistry prx{};
    VshFs fs{};
    VshPfd pfd{};
    std::map<uint32_t, std::vector<EventMessage>> event_queues;
    std::vector<uint8_t> uart_rx_queue;
    VshAvManager av{};
    ExecutionLock execution;
    Changes changed{this};
    std::condition_variable spu_changed; /* for SPU threads that wait in LV2 */
    /* Whether a system thread has work, or a sound thread waits for the SPUs to do it. LV2 runs those at once. */
    std::atomic<bool> urgent_work{};
    /* The RSX runs as soon as the guest moves its FIFO's put pointer. */
    std::condition_variable rsx_kick;
    uint64_t next_wait_order{};
    std::unique_ptr<VshSpu> spu;
    std::unique_ptr<VshAudio> audio;
    std::unique_ptr<VshNet> net;
    std::map<uint32_t, GuestTimer> timers;
    std::vector<std::array<uint64_t, 3>> usb_events;
    std::condition_variable timers_changed;
    uint32_t next_timer_id{0x11000000};
};

uint64_t rsx_put; /* where the FIFO's put pointer is, or 0 */
bool g_parallel_ppu = true;
thread_local Dispatch *active;
thread_local PpuRunner *current;
thread_local std::unique_lock<std::mutex> *execution_lock;
ExecutionLock *execution; /* the only one there is */

template <typename Visit> void for_each_runner(Dispatch *state, Visit visit)
{
    visit(state->main);
    for (auto &worker : state->workers)
        visit(worker);
}

void update_woken(Dispatch *state)
{
    int32_t best = ExecutionLock::nobody;
    for_each_runner(state, [&](const PpuRunner &runner) {
        if (runner.woken)
            best = std::min(best, runner.priority);
    });
    state->execution.set_best(best);
}

/* System threads are more urgent than this, and preempt every other thread at once. */
constexpr int32_t ordinary_priority = 1000;

/* After a thread of this priority started, stopped, blocked or was woken. The threads that mix and feed the sound are
 * system threads, down to the 650 of the one that plays the start-up chime. */
void update_urgent_work(Dispatch *state, int32_t priority)
{
    if (priority >= ordinary_priority)
        return;
    bool busy = false;
    for_each_runner(state, [&](const PpuRunner &runner) {
        busy |= runner.priority < ordinary_priority && runner.entered && !runner.exited
            && (!runner.blocked || runner.woken || (runner.priority < 0 && runner.waiting == WaitKind::spu_group));
    });
    if (state->urgent_work.exchange(busy) && !busy && state->audio)
        state->audio->settled();
}

void Changes::notify_all()
{
    bool any = false;
    for_each_runner(state, [&](PpuRunner &runner) {
        if (!runner.blocked || runner.woken)
            return;
        const bool ready = state->shutting_down || (runner.watched ? *runner.watched
            : runner.waiting == WaitKind::none || runner.waiting == WaitKind::rwlock || runner.waiting == WaitKind::spu_group);
        if (ready) {
            runner.woken = any = true;
            runner.wake.notify_one();
            if (runner.priority < ordinary_priority)
                state->urgent_work = true;
        }
    });
    if (any)
        update_woken(state);
    state->spu_changed.notify_all();
}

}


extern "C" [[noreturn]] void vsh_aot_stop(ppu_context *ctx, uint64_t address, const char *reason)
{
    if (execution_lock && !execution_lock->owns_lock())
        execution_lock->lock();
    std::fflush(stdout);
    if (!active->shutting_down) {
        std::fprintf(stderr, "AOT %s at 0x%08" PRIx64 " (from 0x%08" PRIx64
                     ", PPU 0x%08" PRIx32 ")\n", reason, address, ctx->cia, current->id);
        active->stop_pc = address;
        active->reason = reason;
        active->shutting_down = true;
        active->changed.notify_all();
    }
    std::longjmp(current->halt, 1);
}

extern "C" void vm_rsx_put_written()
{
    active->rsx_kick.notify_one();
}

/* A guest access to memory that isn't mapped, or a write to read-only memory. */
[[noreturn]] static void stop_at_guest_fault()
{
    uint32_t nearest = 0;
    uintptr_t code = 0;
    for (const vsh_function *const *table = vsh_function_tables; *table; ++table)
        for (const vsh_function *function = *table; function->code; ++function)
            if (const auto start = reinterpret_cast<uintptr_t>(function->code); start <= guest_fault.code && start > code) {
                code = start;
                nearest = function->address;
            }
    std::fprintf(stderr, "Guest %s of 0x%08" PRIx64 ", at or just before the function 0x%08" PRIx32 " (returns to 0x%08" PRIx64 ")\n",
                 guest_fault.write ? "write" : "read", guest_fault.address, nearest, current->cpu.lr);
    active->memory->faulted = true;
    active->memory->fault_address = guest_fault.address;
    vsh_aot_stop(&current->cpu, nearest, guest_fault.write ? "guest write fault" : "guest read fault");
}

extern "C" uint64_t ppu_timebase_now()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now);
    const auto remainder = std::chrono::duration_cast<std::chrono::nanoseconds>(now - seconds);
    return uint64_t(seconds.count()) * PS3_TIMEBASE_FREQUENCY
        + uint64_t(remainder.count()) * PS3_TIMEBASE_FREQUENCY / 1000000000;
}

static void run_lifted(ppu_context *ctx, uint32_t address);

static void stop_if_shutting_down()
{
    if (active->shutting_down)
        std::longjmp(current->halt, 1);
}

static Clock::time_point deadline_after(uint64_t microseconds)
{
    const auto now = Clock::now();
    const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::time_point::max() - now).count();
    if (!microseconds || microseconds >= static_cast<uint64_t>(remaining))
        return Clock::time_point::max();
    return now + std::chrono::microseconds(microseconds);
}

static bool can_progress(const PpuRunner &thread)
{
    return thread.id && !thread.exited
        && (thread.waiting == WaitKind::none || thread.deadline != Clock::time_point::max());
}

/* Waits until Changes::notify_all() wakes this thread. Returns true at its deadline instead. */
static bool block()
{
    current->blocked = true;
    update_urgent_work(active, current->priority);
    bool timed_out = false;
    while (!current->woken && !timed_out) {
        if (current->deadline == Clock::time_point::max())
            current->wake.wait(*execution_lock);
        else
            timed_out = current->wake.wait_until(*execution_lock, current->deadline) == std::cv_status::timeout;
    }
    current->blocked = false;
    if (std::exchange(current->woken, false)) {
        timed_out = false;
        update_woken(active);
        execution->arrived();
    }
    current->running_since = Clock::now();
    update_urgent_work(active, current->priority);
    return timed_out;
}

static bool wait_for_change()
{
    if (!can_progress(active->main) && !active->spu->running()
        && std::none_of(active->workers.begin(), active->workers.end(), can_progress))
        vsh_aot_stop(&current->cpu, current->cpu.cia, "all PPU threads are blocked");
    const bool timed_out = block();
    stop_if_shutting_down();
    return timed_out;
}

/* A point where the guest thread can be preempted. The PPU of a PS3 runs two threads at a time, so an ordinary
 * thread like the main one, at 1001, does not stop the next one behind it, which may be decoding sound. Here the
 * two take turns. */
static inline void safe_point(ppu_context *ctx)
{
    if (g_parallel_ppu) {
        if (active->shutting_down.load(std::memory_order_relaxed)) [[unlikely]]
            std::longjmp(current->halt, 1);
        return;
    }
    const bool system = execution->wanted(std::min(current->priority, ordinary_priority));
    if (!system && !(current->priority >= ordinary_priority && execution->shared())) [[likely]]
        return;
    if (!system && Clock::now() - current->running_since < std::chrono::milliseconds(1))
        return;
    ctx->reserve_valid = 0;
    /* It keeps its place among those that wait. */
    current->woken = true;
    update_woken(active);
    if (system)
        execution->give_way(std::min(current->priority, ordinary_priority));
    else
        execution->take_turns();
    current->woken = false;
    update_woken(active);
    execution->arrived();
    if (!system)
        current->running_since = Clock::now();
    stop_if_shutting_down();
}

/* The guest repeats a loop that waits for another thread to change memory, such as the holder of a spinlock. That
 * thread can be one that this one preempted, so even a less urgent one gets to run. */
extern "C" void vsh_aot_spin(ppu_context *ctx)
{
    ctx->reserve_valid = 0;
    if (g_parallel_ppu) {
        std::this_thread::yield();
        stop_if_shutting_down();
        return;
    }
    execution->step_aside();
    current->running_since = Clock::now();
    stop_if_shutting_down();
}

static void wait_until_set(const bool &flag)
{
    while (!flag && !active->shutting_down) {
        current->watched = &flag;
        block();
        current->watched = nullptr;
    }
    stop_if_shutting_down();
}

static bool wait_on_object(WaitKind kind, uint32_t id, uint64_t timeout)
{
    current->waiting = kind;
    current->wait_id = id;
    current->wait_order = active->next_wait_order++;
    current->deadline = deadline_after(timeout);
    active->changed.notify_all();

    while (current->waiting == kind)
        if (wait_for_change() && current->waiting == kind)
            break;

    const bool signaled = current->waiting == WaitKind::none;
    current->waiting = WaitKind::none;
    current->deadline = Clock::time_point::max();
    return signaled;
}

static auto waiters_for(WaitKind kind, uint32_t id, bool fifo,
                        std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> &waiters)
{
    auto end = waiters.begin();
    const auto append = [&](PpuRunner &candidate) {
        if (candidate.waiting == kind && candidate.wait_id == id)
            *end++ = &candidate;
    };
    append(active->main);
    for (auto &worker : active->workers)
        append(worker);
    const auto key = [fifo](const PpuRunner *thread) {
        return std::pair{fifo ? 0 : thread->priority, thread->wait_order};
    };
    std::sort(waiters.begin(), end, [&](const PpuRunner *a, const PpuRunner *b) { return key(a) < key(b); });
    return end;
}

/* Mutexes and conditions. As on LV2, a mutex goes straight from the thread that unlocks it to the next one that
 * waits, and a signalled thread waits for the mutex at once. VSH's thread pool depends on that: it signals its
 * workers only for the first job in the queue, so a worker has to get in before the next job does. */
static void hand_over(lv2_mutex *mutex)
{
    if (mutex->owner)
        return;
    std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
    if (waiters_for(WaitKind::mutex, mutex->id, mutex->protocol == 1, waiters) == waiters.begin())
        return;
    mutex->owner = waiters[0]->id;
    mutex->locks = waiters[0]->lock_depth;
    waiters[0]->waiting = WaitKind::none;
    active->changed.notify_all();
}

static uint32_t lock_mutex(uint32_t id, uint64_t timeout, bool blocking, uint32_t depth = 1)
{
    auto *mutex = lv2_boot_get_mutex(active->lv2, id);
    const auto result = lv2_boot_change_mutex(mutex, current->id, true);
    if (!result && depth > 1)
        mutex->locks = depth;
    if (result != cell_ebusy || !blocking)
        return result;
    current->lock_depth = depth;
    return wait_on_object(WaitKind::mutex, id, timeout) ? 0 : cell_etimedout;
}

static uint32_t unlock_mutex(uint32_t id)
{
    auto *mutex = lv2_boot_get_mutex(active->lv2, id);
    const auto result = lv2_boot_change_mutex(mutex, current->id, false);
    if (!result)
        hand_over(mutex);
    return result;
}

static uint32_t wait_condition(uint32_t id, uint64_t timeout)
{
    const auto *condition = lv2_boot_get_condition(active->lv2, id);
    if (!condition)
        return cell_esrch;
    const uint32_t mutex_id = condition->mutex_id;
    auto *mutex = lv2_boot_get_mutex(active->lv2, mutex_id);
    if (mutex->owner != current->id)
        return cell_eperm;
    if (lv2_boot_logs(107))
        std::printf("LV2 107 PPU 0x%08" PRIx32 " waiting on condition 0x%08" PRIx32 "\n", current->id, id);

    current->lock_depth = mutex->locks;
    current->waiting = WaitKind::condition;
    current->wait_id = id;
    current->wait_order = active->next_wait_order++;
    current->deadline = deadline_after(timeout);
    mutex->owner = 0;
    mutex->locks = 0;
    hand_over(mutex);
    while (current->waiting != WaitKind::none) {
        /* The timeout ends with the signal, which hands this thread on to the mutex. */
        if (current->waiting == WaitKind::mutex)
            current->deadline = Clock::time_point::max();
        if (wait_for_change() && current->waiting == WaitKind::condition) {
            current->waiting = WaitKind::none;
            current->deadline = Clock::time_point::max();
            const auto acquire = lock_mutex(mutex_id, 0, true, current->lock_depth);
            return acquire ? acquire : cell_etimedout;
        }
    }
    current->deadline = Clock::time_point::max();
    return 0;
}

static uint32_t signal_condition(uint32_t id, bool all)
{
    const auto *condition = lv2_boot_get_condition(active->lv2, id);
    if (!condition)
        return cell_esrch;
    auto *mutex = lv2_boot_get_mutex(active->lv2, condition->mutex_id);
    std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
    const auto end = waiters_for(WaitKind::condition, id, mutex->protocol == 1, waiters);
    for (auto it = waiters.begin(); it != end; ++it) {
        (*it)->waiting = WaitKind::mutex;
        (*it)->wait_id = mutex->id;
        (*it)->wait_order = active->next_wait_order++;
        if (!all)
            break;
    }
    hand_over(mutex);
    return 0;
}

/* Light mutexes and conditions. The guest keeps the owner in its own memory, and calls LV2 only to sleep and
 * to wake a sleeper. A mutex that is released while nobody sleeps stays signaled for the next one. */
static lv2_light_mutex *find_light_mutex(uint32_t id)
{
    for (size_t i = 0; i < active->lv2->light_mutex_count; ++i)
        if (active->lv2->light_mutexes[i].id == id)
            return &active->lv2->light_mutexes[i];
    return nullptr;
}

static uint32_t lock_light_mutex(uint32_t id, uint64_t timeout, bool blocking)
{
    auto *mutex = find_light_mutex(id);
    if (!mutex)
        return cell_esrch;
    if (std::exchange(mutex->signaled, 0))
        return 0;
    if (!blocking)
        return cell_ebusy;
    current->light_result = 0;
    return wait_on_object(WaitKind::light_mutex, id, timeout) ? current->light_result : cell_etimedout;
}

static uint32_t unlock_light_mutex(lv2_light_mutex *mutex)
{
    if (!mutex)
        return cell_esrch;
    std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
    if (waiters_for(WaitKind::light_mutex, mutex->id, mutex->protocol == 1, waiters) == waiters.begin()) {
        mutex->signaled = 1;
        return 0;
    }
    waiters[0]->waiting = WaitKind::none;
    active->changed.notify_all();
    return 0;
}

static uint32_t wait_light_condition(uint32_t id, uint32_t mutex_id, uint64_t timeout)
{
    auto *mutex = find_light_mutex(mutex_id);
    if (!mutex || std::none_of(active->lv2->light_conds, active->lv2->light_conds + active->lv2->light_cond_count,
                               [id](const lv2_light_cond &condition) { return condition.id == id; }))
        return cell_esrch;
    current->waiting = WaitKind::light_condition;
    current->wait_id = id;
    current->wait_order = active->next_wait_order++;
    current->deadline = deadline_after(timeout);
    current->light_result = 0;
    unlock_light_mutex(mutex);
    while (current->waiting != WaitKind::none) {
        /* The timeout ends with the signal, which can hand this thread on to the mutex. */
        if (current->waiting == WaitKind::light_mutex)
            current->deadline = Clock::time_point::max();
        if (wait_for_change() && current->waiting == WaitKind::light_condition) {
            current->waiting = WaitKind::none;
            current->light_result = cell_etimedout;
        }
    }
    current->deadline = Clock::time_point::max();
    return current->light_result;
}

/* Mode 1: the caller owns the mutex, so who wakes waits for it. Mode 2: nobody owns it, and who wakes has to
 * lock it. Mode 3: the caller has locked it for the thread that wakes. */
static uint32_t signal_light_condition(uint32_t id, uint32_t mutex_id, uint32_t thread, uint32_t mode, bool all)
{
    auto *mutex = mutex_id ? find_light_mutex(mutex_id) : nullptr;
    if (mode < 1 || mode > 3 || (mode != 2 && !mutex))
        return mode < 1 || mode > 3 ? cell_einval : cell_esrch;
    const bool fifo = mutex && mutex->protocol == 1;
    std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
    const auto end = waiters_for(WaitKind::light_condition, id, fifo, waiters);
    uint32_t count = 0;
    for (auto it = waiters.begin(); it != end; ++it) {
        PpuRunner &waiter = **it;
        if (thread != UINT32_MAX && waiter.id != thread)
            continue;
        ++count;
        std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> sleepers;
        if (mode == 1 || (mode == 3 && waiters_for(WaitKind::light_mutex, mutex_id, fifo, sleepers) != sleepers.begin())) {
            waiter.waiting = WaitKind::light_mutex;
            waiter.wait_id = mutex_id;
            waiter.wait_order = active->next_wait_order++;
            if (mode == 3)
                unlock_light_mutex(mutex);
        } else {
            waiter.light_result = mode == 2 ? cell_ebusy : 0;
            waiter.waiting = WaitKind::none;
        }
        if (!all)
            break;
    }
    active->changed.notify_all();
    if (all)
        return mode == 1 ? count : 0;
    return count ? 0 : mode == 1 ? cell_eperm : mode == 3 ? cell_enoent : 0;
}

static uint32_t wait_semaphore(uint32_t id, uint64_t timeout, bool blocking)
{
    auto *semaphore = lv2_boot_get_semaphore(active->lv2, id);
    if (!semaphore)
        return cell_esrch;
    if (semaphore->value) {
        --semaphore->value;
        return 0;
    }
    if (!blocking)
        return cell_ebusy;
    if (lv2_boot_logs(92))
        std::printf("LV2 92 PPU 0x%08" PRIx32 " waiting on semaphore 0x%08" PRIx32 "\n", current->id, id);
    return wait_on_object(WaitKind::semaphore, id, timeout) ? 0 : cell_etimedout;
}

static uint32_t post_semaphore(uint32_t id, int32_t count)
{
    auto *semaphore = lv2_boot_get_semaphore(active->lv2, id);
    if (!semaphore)
        return cell_esrch;
    if (count <= 0)
        return cell_einval;

    std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
    const auto end = waiters_for(WaitKind::semaphore, id, semaphore->protocol == 1, waiters);
    const auto wake = std::min(static_cast<int32_t>(end - waiters.begin()), count);
    const auto remaining = count - wake;
    if (remaining > semaphore->maximum - semaphore->value)
        return cell_ebusy;
    for (int32_t index = 0; index < wake; ++index)
        waiters[index]->waiting = WaitKind::none;
    semaphore->value += remaining;
    active->changed.notify_all();
    return 0;
}

static const lv2_event_queue *find_event_queue(uint32_t id)
{
    for (size_t i = 0; i < active->lv2->event_queue_count; ++i)
        if (active->lv2->event_queues[i].id == id)
            return &active->lv2->event_queues[i];
    return nullptr;
}

static uint32_t receive_event_queue(ppu_context *ctx, uint32_t id, uint64_t timeout)
{
    const auto *queue = find_event_queue(id);
    if (!queue)
        return cell_esrch;
    auto &pending = active->event_queues[id];
    if (!pending.empty()) {
        const auto msg = pending.front();
        pending.erase(pending.begin());
        ctx->gpr[4] = msg.source;
        ctx->gpr[5] = msg.data1;
        ctx->gpr[6] = msg.data2;
        ctx->gpr[7] = msg.data3;
        return 0;
    }
    if (std::strcmp(queue->name, "_rsxint") != 0 && id != UINT32_C(0x8d001700) && lv2_boot_logs(130)) {
        static uint32_t last_main_qid = 0;
        if (current->id == LV2_BOOT_MAIN_PPU_ID && id != last_main_qid) {
            std::printf("LV2 130 PPU 0x%08" PRIx32 " waiting on event queue 0x%08" PRIx32 " (%s) cia=0x%08" PRIx64 " lr=0x%08" PRIx64 " timeout=%" PRIu64 "\n",
                        current->id, id, queue->name, ctx->cia, ctx->lr, timeout);
            last_main_qid = id;
        } else if (current->id != LV2_BOOT_MAIN_PPU_ID) {
            std::printf("LV2 130 PPU 0x%08" PRIx32 " waiting on event queue 0x%08" PRIx32 " (%s)\n",
                        current->id, id, queue->name);
        }
    }
    if (std::strcmp(queue->name, "_3mv") == 0 && timeout >= 5000000)
        timeout = 50000;
    if (!wait_on_object(WaitKind::event_queue, id, timeout))
        return cell_etimedout;
    if (std::exchange(current->queue_destroyed, false))
        return cell_ecanceled;
    ctx->gpr[4] = current->received_event.source;
    ctx->gpr[5] = current->received_event.data1;
    ctx->gpr[6] = current->received_event.data2;
    ctx->gpr[7] = current->received_event.data3;
    return 0;
}

static uint32_t deliver_event(uint32_t queue_id, const EventMessage &msg)
{
    const auto *queue = find_event_queue(queue_id);
    if (!queue)
        return cell_esrch;
    std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
    const auto end = waiters_for(WaitKind::event_queue, queue->id, queue->protocol == 1, waiters);
    if (end != waiters.begin()) {
        waiters[0]->received_event = msg;
        waiters[0]->waiting = WaitKind::none;
        active->changed.notify_all();
        return 0;
    }
    auto &pending = active->event_queues[queue->id];
    if (pending.size() >= queue->capacity)
        return cell_ebusy;
    pending.push_back(msg);
    return 0;
}

static char *const *command_line;

void vsh_aot_command_line(char *const *arguments)
{
    command_line = arguments;
}

/* Lets threads that are blocked in a network call look again. */
constexpr uint32_t network_wait = UINT32_C(0x70000000);

static void wake_network()
{
    std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
    const auto end = waiters_for(WaitKind::event_queue, network_wait, true, waiters);
    for (auto at = waiters.begin(); at != end; ++at)
        (*at)->waiting = WaitKind::none;
    if (end != waiters.begin())
        active->changed.notify_all();
}

static uint32_t send_event_port(uint32_t port_id, uint64_t d1, uint64_t d2, uint64_t d3)
{
    const lv2_event_port *port = nullptr;
    for (size_t i = 0; i < active->lv2->event_port_count; ++i)
        if (active->lv2->event_ports[i].id == port_id) {
            port = &active->lv2->event_ports[i];
            break;
        }
    if (!port)
        return cell_esrch;
    if (!port->queue_id)
        return cell_einval;
    return deliver_event(port->queue_id, {port->name, d1, d2, d3});
}

static uint64_t system_time()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

/* sys_timer_create to sys_timer_disconnect_event_queue, 70 to 76. */
static uint32_t timer_call(uint64_t number, const uint64_t *args)
{
    if (lv2_boot_logs(number))
        std::printf("LV2 %" PRIu64 " sys_timer (0x%" PRIx64 ", 0x%" PRIx64 ", 0x%" PRIx64 ")\n", number, args[0], args[1], args[2]);
    if (number == 70) {
        if (!guest_span(active->memory, args[0], 4, true))
            return cell_efault;
        const uint32_t id = active->next_timer_id;
        active->next_timer_id += 0x100;
        active->timers[id] = {};
        guest_write(active->memory, args[0], 4, id);
        return 0;
    }
    const auto at = active->timers.find(static_cast<uint32_t>(args[0]));
    if (at == active->timers.end())
        return cell_esrch;
    GuestTimer &timer = at->second;
    switch (number) {
    case 71:
        if (timer.queue)
            return cell_eisconn;
        active->timers.erase(at);
        return 0;
    case 72: { /* next expiration, period, state, padding */
        if (!guest_span(active->memory, args[1], 24, true))
            return cell_efault;
        guest_write(active->memory, args[1], 8, timer.running ? timer.expires : 0);
        guest_write(active->memory, args[1] + 8, 8, timer.period);
        guest_write(active->memory, args[1] + 16, 4, timer.running);
        guest_write(active->memory, args[1] + 20, 4, 0);
        return 0;
    }
    case 73: { /* base time and period; without a period it fires once, at the base time */
        const uint64_t now = system_time(), base = args[1], period = args[2];
        if (period && period < 100)
            return cell_einval;
        if (!timer.queue)
            return cell_enotconn;
        if (timer.running)
            return cell_ebusy;
        if (!period && now >= base)
            return cell_etimedout;
        timer.period = period;
        timer.expires = !period ? base : !base ? now + period : now < base + period ? base + period
            : base + ((now - base) / period + 1) * period;
        timer.running = true;
        active->timers_changed.notify_one();
        return 0;
    }
    case 74:
        timer.running = false;
        return 0;
    case 75:
        if (!find_event_queue(static_cast<uint32_t>(args[1])))
            return cell_esrch;
        if (timer.queue)
            return cell_eisconn;
        timer.queue = static_cast<uint32_t>(args[1]);
        timer.source = args[2] ? args[2] : UINT64_C(1) << 32 | static_cast<uint32_t>(args[0]);
        timer.data1 = args[3];
        timer.data2 = args[4];
        return 0;
    default:
        timer.running = false;
        return std::exchange(timer.queue, 0) ? 0 : cell_enotconn;
    }
}

static void run_timers(Dispatch *state)
{
    active = state;
    processor_use::name("timers");
    std::unique_lock lock(state->execution.mutex());
    while (!state->shutting_down) {
        uint64_t next = UINT64_MAX;
        for (auto &[id, timer] : state->timers) {
            if (!timer.running)
                continue;
            if (const uint64_t now = system_time(); now >= timer.expires) {
                deliver_event(timer.queue, {timer.source, timer.data1, timer.data2, timer.expires});
                if (timer.period)
                    timer.expires = std::max(timer.expires + timer.period, now);
                else
                    timer.running = false;
            }
            if (timer.running)
                next = std::min(next, timer.expires);
        }
        if (next == UINT64_MAX)
            state->timers_changed.wait(lock);
        else
            state->timers_changed.wait_until(lock, Clock::time_point(std::chrono::microseconds(next)));
    }
}

static bool match_event_flag(uint64_t value, uint64_t bitptn, uint32_t mode)
{
    const uint32_t cond = mode & 0xf;
    if (cond == 1) // SYS_EVENT_FLAG_WAIT_AND
        return (value & bitptn) == bitptn;
    if (cond == 2) // SYS_EVENT_FLAG_WAIT_OR
        return (value & bitptn) != 0;
    return false;
}

static void apply_event_flag_clear(lv2_event_flag *flag, uint64_t bitptn, uint32_t mode)
{
    if (mode & 0x10) // SYS_EVENT_FLAG_WAIT_CLEAR
        flag->value &= ~bitptn;
    else if (mode & 0x20) // SYS_EVENT_FLAG_WAIT_CLEAR_ALL
        flag->value = 0;
}

static uint32_t wait_event_flag(uint32_t id, uint64_t bitptn, uint32_t mode,
                                uint64_t result_addr, uint64_t timeout, bool blocking)
{
    auto *flag = lv2_boot_get_event_flag(active->lv2, id);
    if (!flag)
        return cell_esrch;
    if (result_addr && !guest_span(active->memory, result_addr, 8, true))
        return 0x8001000d;
    if (match_event_flag(flag->value, bitptn, mode)) {
        const uint64_t val = flag->value;
        apply_event_flag_clear(flag, bitptn, mode);
        if (result_addr)
            guest_write(active->memory, result_addr, 8, val);
        return 0;
    }
    if (!blocking)
        return cell_ebusy;
    current->wait_bitptn = bitptn;
    current->wait_mode = mode;
    if (lv2_boot_logs(85))
        std::printf("LV2 85 PPU 0x%08" PRIx32 " waiting on event flag 0x%08" PRIx32 " (%s, bitptn 0x%" PRIx64 ")\n",
                current->id, id, flag->name, bitptn);
    if (!wait_on_object(WaitKind::event_flag, id, timeout))
        return cell_etimedout;
    if (result_addr)
        guest_write(active->memory, result_addr, 8, current->flag_result);
    return 0;
}

static uint32_t set_event_flag(uint32_t id, uint64_t bitptn)
{
    auto *flag = lv2_boot_get_event_flag(active->lv2, id);
    if (!flag)
        return cell_esrch;
    flag->value |= bitptn;
    std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
    const auto end = waiters_for(WaitKind::event_flag, id, flag->protocol == 1, waiters);
    for (auto it = waiters.begin(); it != end; ++it) {
        if (match_event_flag(flag->value, (*it)->wait_bitptn, (*it)->wait_mode)) {
            (*it)->flag_result = flag->value;
            apply_event_flag_clear(flag, (*it)->wait_bitptn, (*it)->wait_mode);
            (*it)->waiting = WaitKind::none;
        }
    }
    active->changed.notify_all();
    return 0;
}

struct SpuCallbacks final : SpuHost {
    explicit SpuCallbacks(Dispatch *dispatch) : state(dispatch) {}
    void enter_thread() override { active = state; }
    uint32_t send_event(uint32_t queue, const Event &event) override
    {
        return deliver_event(queue, {event.source, event.data1, event.data2, event.data3});
    }
    bool take_event(uint32_t queue, Event &event) override
    {
        auto &pending = state->event_queues[queue];
        if (pending.empty())
            return false;
        event = {pending.front().source, pending.front().data1, pending.front().data2, pending.front().data3};
        pending.erase(pending.begin());
        return true;
    }
    uint32_t set_event_flag(uint32_t flag, uint64_t bits) override { return ::set_event_flag(flag, bits); }
    void wait_change(std::unique_lock<ExecutionLock> &lock, std::chrono::milliseconds time) override
    {
        std::unique_lock inner(lock.mutex()->mutex(), std::adopt_lock);
        state->spu_changed.wait_for(inner, time);
        inner.release();
    }
    void notify_change() override { state->changed.notify_all(); }

    Dispatch *state;
};

static void worker_entry(Dispatch *state, PpuRunner *worker, uint32_t address)
{
    std::unique_lock lock(state->execution.mutex());
    active = state;
    current = worker;
    execution_lock = &lock;
    guest_fault_handler = stop_at_guest_fault;
    worker->entered = true;
    set_host_priority(worker->priority);
    if (const auto *thread = lv2_boot_get_ppu_thread(state->lv2, worker->id))
        processor_use::name("PPU " + std::string(thread->name, strnlen(thread->name, sizeof thread->name)));
    state->changed.notify_all();
    if (setjmp(worker->halt) == 0 && !state->shutting_down) {
        if (g_parallel_ppu)
            lock.unlock();
        run_lifted(&worker->cpu, address);
    }
    if (!lock.owns_lock())
        lock.lock();
    worker->exited = true;
    worker->waiting = WaitKind::none;
    update_urgent_work(state, worker->priority);
    worker->cpu.tail = nullptr;
    state->changed.notify_all();
}

/* Takes back an ended thread's slot, host thread and stack. */
static void reclaim_worker(PpuRunner &worker)
{
    /* Keep the execution lock, or another thread could reclaim this slot as well. The host thread
     * set exited under it, so it has already let go of it for the last time. */
    worker.host.join();
    lv2_boot_release_ppu_thread(active->lv2, active->memory, worker.id);
    std::destroy_at(&worker);
    std::construct_at(&worker);
}

static bool joinable(uint32_t id)
{
    const auto *thread = lv2_boot_get_ppu_thread(active->lv2, id);
    return thread && thread->flags & 1;
}

static bool has_waiters(uint32_t id)
{
    const auto waits = [id](const PpuRunner &thread) {
        return thread.waiting != WaitKind::none && thread.waiting != WaitKind::spu_group
            && thread.wait_id == id;
    };
    return waits(active->main) || std::any_of(active->workers.begin(), active->workers.end(), waits);
}

static uint32_t start_worker(uint32_t id)
{
    const auto *thread = lv2_boot_get_ppu_thread(active->lv2, id);
    if (!thread)
        return cell_esrch;
    auto &worker = active->workers[thread - active->lv2->threads];
    if (worker.id)
        return cell_ebusy;
    worker.id = id;
    worker.priority = thread->priority;
    worker.cpu.cia = thread->entry;
    worker.cpu.thread_id = id;
    worker.cpu.gpr[1] = thread->stack_base + thread->stack_size - 0x70;
    worker.cpu.gpr[2] = thread->toc;
    worker.cpu.gpr[3] = thread->argument;
    worker.cpu.gpr[13] = thread->tls;

    try {
        worker.host = std::thread(worker_entry, active, &worker, thread->entry);
    } catch (const std::system_error &) {
        worker.id = 0;
        return cell_eagain;
    }
    std::printf("LV2 53 started PPU 0x%08" PRIx32 " (%s) at 0x%08" PRIx32 ", priority %" PRId32 "\n",
                id, thread->name, thread->entry, thread->priority);
    wait_until_set(worker.entered);
    return 0;
}

extern "C" void lv2_syscall(ppu_context *ctx)
{
    struct SyscallLockGuard {
        bool acquired = false;
        SyscallLockGuard()
        {
            if (g_parallel_ppu && execution_lock && !execution_lock->owns_lock()) {
                execution_lock->lock();
                acquired = true;
            }
        }
        ~SyscallLockGuard()
        {
            if (acquired && execution_lock && execution_lock->owns_lock())
                execution_lock->unlock();
        }
    } syscall_lock;
    ctx->reserve_valid = 0;
    safe_point(ctx);
    const auto number = ctx->gpr[11];
    const auto object = static_cast<uint32_t>(ctx->gpr[3]);
    switch (number) {
    case 41:
        if (current == &active->main)
            vsh_aot_stop(ctx, ctx->cia, "initial PPU thread exited");
        current->exit_status = ctx->gpr[3];
        std::longjmp(current->halt, 1);
    case 44: {
        const auto *thread = lv2_boot_get_ppu_thread(active->lv2, object);
        if (!thread) {
            ctx->gpr[3] = cell_esrch;
            break;
        }
        auto &worker = active->workers[thread - active->lv2->threads];
        if (!worker.id) {
            ctx->gpr[3] = cell_esrch;
            break;
        }
        if (!(thread->flags & 1)) {
            ctx->gpr[3] = cell_einval;
            break;
        }
        std::printf("LV2 44 PPU 0x%08" PRIx32 " joining PPU 0x%08" PRIx32 " (%s)\n",
                    current->id, object, thread->name);
        wait_until_set(worker.exited);
        if (ctx->gpr[4])
            guest_write(active->memory, ctx->gpr[4], 8, worker.exit_status);
        reclaim_worker(worker);
        ctx->gpr[3] = 0;
        break;
    }
    case 45: {
        const auto *thread = lv2_boot_get_ppu_thread(active->lv2, object);
        if (!thread) {
            ctx->gpr[3] = cell_esrch;
            break;
        }
        const size_t slot = static_cast<size_t>(thread - active->lv2->threads);
        ctx->gpr[3] = thread->flags & 1 ? 0 : cell_einval;
        active->lv2->threads[slot].flags &= ~UINT64_C(1);
        break;
    }
    case 46: { /* sys_ppu_thread_get_join_state */
        if (!guest_span(active->memory, object, 4, true)) {
            ctx->gpr[3] = cell_efault;
            break;
        }
        guest_write(active->memory, object, 4, current == &active->main || joinable(current->id));
        ctx->gpr[3] = 0;
        break;
    }
    case 379: /* sys_sm_shutdown: VSH has put its files in order by now */
        std::printf("LV2 379 %s, operation 0x%" PRIx64 "\n", object & 0x200 ? "restarting" : "power off", ctx->gpr[3]);
        std::fflush(nullptr);
        if (object & 0x200)
            host_restart(command_line);
        std::_Exit(0);
    case 945: /* sys_dbg_finalize_ppu_exception_handler: this event ends the handler's thread */
        ctx->gpr[3] = deliver_event(object, {UINT64_C(0x8000111100000001), UINT64_MAX, 0, 0});
        std::printf("LV2 945 sys_dbg_finalize_ppu_exception_handler\n");
        break;
    case 52:
        for (auto &worker : active->workers)
            if (worker.id && worker.exited && !joinable(worker.id))
                reclaim_worker(worker);
        ctx->gpr[3] = lv2_boot_create_ppu_thread(active->lv2, active->memory, &ctx->gpr[3]);
        if (ctx->gpr[3])
            std::printf("LV2 52 failed at 0x%08" PRIx64 ": 0x%08" PRIx64 "\n",
                        ctx->cia, ctx->gpr[3]);
        break;
    case 53:
        ctx->gpr[3] = start_worker(object);
        break;
    case 85:
    case 86:
        ctx->gpr[3] = wait_event_flag(object, ctx->gpr[4], static_cast<uint32_t>(ctx->gpr[5]),
                                      ctx->gpr[6], number == 85 ? ctx->gpr[7] : 0, number == 85);
        break;
    case 87:
        ctx->gpr[3] = set_event_flag(object, ctx->gpr[4]);
        break;
    case 92:
    case 93:
        ctx->gpr[3] = wait_semaphore(object, ctx->gpr[4], number == 92);
        break;
    case 94:
        ctx->gpr[3] = post_semaphore(object, static_cast<int32_t>(ctx->gpr[4]));
        break;
    case 114: { /* sys_semaphore_get_value */
        const auto *semaphore = lv2_boot_get_semaphore(active->lv2, object);
        if (!semaphore)
            ctx->gpr[3] = cell_esrch;
        else if (!guest_span(active->memory, ctx->gpr[4], 4, true))
            ctx->gpr[3] = cell_efault;
        else {
            guest_write(active->memory, ctx->gpr[4], 4, static_cast<uint32_t>(semaphore->value));
            ctx->gpr[3] = 0;
        }
        break;
    }
    case 97:
    case 99:
        ctx->gpr[3] = lock_light_mutex(object, ctx->gpr[4], number == 97);
        break;
    case 98:
        ctx->gpr[3] = unlock_light_mutex(find_light_mutex(object));
        break;
    case 102:
    case 103:
        ctx->gpr[3] = lock_mutex(object, ctx->gpr[4], number == 102);
        break;
    case 104:
        ctx->gpr[3] = unlock_mutex(object);
        break;
    case 107:
        ctx->gpr[3] = wait_condition(object, ctx->gpr[4]);
        break;
    case 108:
    case 109:
        ctx->gpr[3] = signal_condition(object, number == 109);
        break;
    case 113:
        ctx->gpr[3] = wait_light_condition(object, static_cast<uint32_t>(ctx->gpr[4]), ctx->gpr[5]);
        break;
    case 115:
        ctx->gpr[3] = signal_light_condition(object, static_cast<uint32_t>(ctx->gpr[4]), static_cast<uint32_t>(ctx->gpr[5]),
                                             static_cast<uint32_t>(ctx->gpr[6]), false);
        break;
    case 116:
        ctx->gpr[3] = signal_light_condition(object, static_cast<uint32_t>(ctx->gpr[4]), UINT32_MAX,
                                             static_cast<uint32_t>(ctx->gpr[5]), true);
        break;
    case 70:
    case 71:
    case 72:
    case 73:
    case 74:
    case 75:
    case 76:
        ctx->gpr[3] = timer_call(number, &ctx->gpr[3]);
        break;
    case 122:
    case 125: { /* sys_rwlock_rlock and sys_rwlock_wlock */
        const uint64_t args[8] = {ctx->gpr[3], ctx->gpr[4]};
        const auto lock = [&] { return lv2_boot_call(active->lv2, active->memory, ctx->cia, number, args); };
        uint32_t result = lock();
        if (result == cell_ebusy) {
            current->waiting = WaitKind::rwlock;
            current->wait_id = object;
            current->deadline = deadline_after(args[1]);
            while (result == cell_ebusy) {
                const bool timed_out = wait_for_change();
                result = lock();
                if (timed_out && result == cell_ebusy)
                    result = cell_etimedout;
            }
            current->waiting = WaitKind::none;
            current->deadline = Clock::time_point::max();
        }
        ctx->gpr[3] = result;
        break;
    }
    case 124:
    case 127: /* sys_rwlock_runlock and sys_rwlock_wunlock */
        ctx->gpr[3] = lv2_boot_call(active->lv2, active->memory, ctx->cia, number, &ctx->gpr[3]);
        active->changed.notify_all();
        break;
    case 83:
    case 91:
    case 96:
    case 101:
    case 106:
    case 112:
        ctx->gpr[3] = has_waiters(object) ? cell_ebusy
            : lv2_boot_call(active->lv2, active->memory, ctx->cia, number, &ctx->gpr[3]);
        break;
    case 129: { /* sys_event_queue_destroy, by force when the second argument is 1 */
        std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
        const auto end = waiters_for(WaitKind::event_queue, object, true, waiters);
        if (find_event_queue(object) && end != waiters.begin() && ctx->gpr[4] != 1) {
            ctx->gpr[3] = cell_ebusy;
            break;
        }
        ctx->gpr[3] = lv2_boot_call(active->lv2, active->memory, ctx->cia, number, &ctx->gpr[3]);
        if (ctx->gpr[3])
            break;
        for (auto it = waiters.begin(); it != end; ++it) {
            (*it)->queue_destroyed = true;
            (*it)->waiting = WaitKind::none;
        }
        active->changed.notify_all();
        active->event_queues.erase(object);
        break;
    }
    case 130:
        ctx->gpr[3] = receive_event_queue(ctx, object, ctx->gpr[5]);
        break;
    case 131: {
        if (!find_event_queue(object)) {
            ctx->gpr[3] = UINT32_C(0x80010005);
            break;
        }
        const uint32_t max_count = (uint32_t)ctx->gpr[5];
        auto &pending = active->event_queues[object];
        uint32_t count = 0;
        while (count < max_count && !pending.empty()) {
            const EventMessage event = pending.front();
            pending.erase(pending.begin());
            const uint64_t addr = ctx->gpr[4] + (uint64_t)count * 32;
            if (!guest_span(active->memory, addr, 32, true)) {
                ctx->gpr[3] = UINT32_C(0x8001000d);
                goto tryreceive_done;
            }
            guest_write(active->memory, addr, 8, event.source);
            guest_write(active->memory, addr + 8, 8, event.data1);
            guest_write(active->memory, addr + 16, 8, event.data2);
            guest_write(active->memory, addr + 24, 8, event.data3);
            ++count;
        }
        if (ctx->gpr[6]) {
            if (!guest_span(active->memory, ctx->gpr[6], 4, true)) {
                ctx->gpr[3] = UINT32_C(0x8001000d);
                break;
            }
            guest_write(active->memory, ctx->gpr[6], 4, count);
        }
        ctx->gpr[3] = 0;
    tryreceive_done:
        break;
    }
    case 133:
        if (!find_event_queue(object)) {
            ctx->gpr[3] = UINT32_C(0x80010005);
            break;
        }
        active->event_queues[object].clear();
        ctx->gpr[3] = 0;
        break;
    case 138:
        ctx->gpr[3] = send_event_port(object, ctx->gpr[4], ctx->gpr[5], ctx->gpr[6]);
        break;
    case 141:
    case 142: {
        const uint64_t us = (number == 142) ? (ctx->gpr[3] * 1000000ULL) : ctx->gpr[3];
        if (us > 0)
            wait_on_object(WaitKind::event_queue, UINT32_C(0x14100000), us);
        ctx->gpr[3] = 0;
        break;
    }
    case 178: { /* sys_spu_thread_group_join */
        VshSpu::Join result{};
        uint32_t error = active->spu->try_join(object, result);
        if (error == cell_ebusy) {
            if (lv2_boot_logs(178))
                std::printf("LV2 178 PPU 0x%08" PRIx32 " joining SPU group 0x%08" PRIx32 "\n", current->id, object);
            current->waiting = WaitKind::spu_group;
            while ((error = active->spu->try_join(object, result)) == cell_ebusy)
                wait_for_change();
            current->waiting = WaitKind::none;
        }
        if (!error && ctx->gpr[4] && guest_span(active->memory, ctx->gpr[4], 4, true))
            guest_write(active->memory, ctx->gpr[4], 4, result.cause);
        if (!error && ctx->gpr[5] && guest_span(active->memory, ctx->gpr[5], 4, true))
            guest_write(active->memory, ctx->gpr[5], 4, result.status);
        ctx->gpr[3] = error;
        break;
    }
    case 700: case 701: case 702: case 703: case 704: case 705: case 706: case 707: case 708: case 709: case 710: case 711: case 712:
    case 713: case 714: case 715: case 716: case 717: case 718: case 719: case 720: case 721: case 722: case 723: case 724: case 725:
    case 726: {
        const std::array<uint64_t, 6> args{ctx->gpr[3], ctx->gpr[4], ctx->gpr[5], ctx->gpr[6], ctx->gpr[7], ctx->gpr[8]};
        VshNet::Result result = active->net->call(number, args.data(), current->id, false);
        if (active->net->changed())
            wake_network();
        const auto start = Clock::now();
        while (result.blocked) {
            const uint64_t waited = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
            if (result.timeout && waited < result.timeout)
                wait_on_object(WaitKind::event_queue, network_wait, result.timeout - waited);
            else if (!result.timeout)
                wait_on_object(WaitKind::event_queue, network_wait, 0);
            const bool expired = result.timeout && Clock::now() - start >= std::chrono::microseconds(result.timeout);
            result = active->net->call(number, args.data(), current->id, expired);
        }
        ctx->gpr[3] = static_cast<uint64_t>(result.value);
        break;
    }
    case 368: {
        const uint32_t max_len = static_cast<uint32_t>(ctx->gpr[4]);
        while (active->uart_rx_queue.empty() && !active->shutting_down) {
            if (lv2_boot_logs(368))
                std::printf("LV2 368 PPU 0x%08" PRIx32 " waiting for UART packet\n", current->id);
            wait_on_object(WaitKind::event_queue, UINT32_C(0x36800000), 0);
        }
        if (active->shutting_down) {
            ctx->gpr[3] = 0;
            break;
        }
        const uint32_t n = static_cast<uint32_t>(
            std::min<size_t>(max_len, active->uart_rx_queue.size()));
        uint8_t *dst = n ? guest_span(active->memory, ctx->gpr[3], n, true) : nullptr;
        if (n && !dst) {
            ctx->gpr[3] = UINT32_C(0x8001000d);
            break;
        }
        if (n) {
            std::memcpy(dst, active->uart_rx_queue.data(), n);
            active->uart_rx_queue.erase(active->uart_rx_queue.begin(),
                                        active->uart_rx_queue.begin() + n);
        }
        ctx->gpr[3] = n;
        break;
    }
    case 369: {
        const uint32_t size = static_cast<uint32_t>(ctx->gpr[4]);
        const uint8_t *buf = size ? guest_span(active->memory, ctx->gpr[3], size, false) : nullptr;
        if (size && !buf) {
            ctx->gpr[3] = UINT32_C(0x8001000d);
            break;
        }
        std::printf("0x%08" PRIx64 " LV2 369 sys_uart_send (size %" PRIu32 "):", ctx->cia, size);
        for (uint32_t i = 0; i < size && i < 32; ++i)
            std::printf(" %02x", buf[i]);
        std::putchar('\n');
        active->av.send(buf, size, active->uart_rx_queue);
        active->audio->set_mode(active->av.audio());
        if (!active->uart_rx_queue.empty()) {
            std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
            const auto end = waiters_for(WaitKind::event_queue, UINT32_C(0x36800000), true, waiters);
            for (auto it = waiters.begin(); it != end; ++it)
                (*it)->waiting = WaitKind::none;
            active->changed.notify_all();
        }
        ctx->gpr[3] = size;
        break;
    }
    case 378:
        ctx->gpr[3] = UINT32_C(0x80010001); /* CELL_EAGAIN: no ext event pending */
        break;
    case 540: { /* sys_usbd_receive_event */
        if (lv2_boot_logs(540))
            std::printf("LV2 540 PPU 0x%08" PRIx32 " waiting for USB events (handle 0x%08" PRIx32 ")\n",
                        current->id, object);
        const uint64_t out[] = {ctx->gpr[4], ctx->gpr[5], ctx->gpr[6]};
        while (active->usb_events.empty())
            wait_on_object(WaitKind::event_queue, UINT32_C(0x54000000), 0);
        const auto event = active->usb_events.front();
        active->usb_events.erase(active->usb_events.begin());
        for (int i = 0; i < 3; ++i)
            if (guest_span(active->memory, out[i], 8, true))
                guest_write(active->memory, out[i], 8, event[i]);
        ctx->gpr[3] = 0;
        break;
    }
    case 531:   /* sys_usbd_finalize tells the receiver to end */
    case 549: { /* sys_usbd_event_port_send */
        if (number == 531)
            active->usb_events.push_back({4, 0, 0});
        else
            active->usb_events.push_back({ctx->gpr[4], ctx->gpr[5], ctx->gpr[6]});
        std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
        if (waiters_for(WaitKind::event_queue, UINT32_C(0x54000000), true, waiters) != waiters.begin()) {
            waiters[0]->waiting = WaitKind::none;
            active->changed.notify_all();
        }
        if (lv2_boot_logs(number))
            std::printf("LV2 %" PRIu64 " %s\n", number, number == 531 ? "sys_usbd_finalize" : "sys_usbd_event_port_send");
        ctx->gpr[3] = 0;
        break;
    }
    case 484:
        ctx->gpr[3] = active->prx.register_module(active->memory, ctx->gpr[3], ctx->gpr[4]);
        if (ctx->gpr[3])
            std::printf("LV2 484 failed at 0x%08" PRIx64 ": 0x%08" PRIx64 "\n",
                        ctx->cia, ctx->gpr[3]);
        break;
    case 486:
        ctx->gpr[3] = active->prx.register_library(active->memory, ctx->gpr[3]);
        if (ctx->gpr[3])
            std::printf("LV2 486 failed at 0x%08" PRIx64 ": 0x%08" PRIx64 "\n",
                        ctx->cia, ctx->gpr[3]);
        break;
    case 480:
        ctx->gpr[3] = active->prx.load_module(active->memory, active->lv2, ctx->gpr[3], 0,
                                              ctx->gpr[4], ctx->gpr[5], false);
        if (ctx->gpr[3] == UINT32_C(0x80010003))
            vsh_aot_stop(ctx, ctx->cia, "PRX loading required");
        break;
    case 481:
    case 482:
        ctx->gpr[3] = active->prx.module_lifecycle(active->memory, ctx->gpr[3],
                                                   ctx->gpr[5], number == 481);
        if (ctx->gpr[3] == UINT32_C(0x80010003))
            vsh_aot_stop(ctx, ctx->cia, "PRX lifecycle handling required");
        break;
    case 483:
        ctx->gpr[3] = active->prx.unload_module(active->memory, ctx->gpr[3], ctx->gpr[4]);
        break;
    case 494:
        ctx->gpr[3] = active->prx.get_module_list(active->memory, ctx->gpr[3], ctx->gpr[4]);
        break;
    case 495:
        ctx->gpr[3] = active->prx.get_module_info(active->memory, ctx->gpr[3], ctx->gpr[5]);
        break;
    case 496:
        ctx->gpr[3] = active->prx.get_module_id_by_name(active->memory, ctx->gpr[3]);
        break;
    case 497:
        ctx->gpr[3] = active->prx.load_module(active->memory, active->lv2, ctx->gpr[3],
                                              static_cast<uint32_t>(ctx->gpr[4]), ctx->gpr[5],
                                              ctx->gpr[6], true);
        if (ctx->gpr[3] == UINT32_C(0x80010003))
            vsh_aot_stop(ctx, ctx->cia, "PRX loading required");
        break;
    case 801:
        ctx->gpr[3] = active->fs.open_file(active->memory, &ctx->gpr[3]);
        if (ctx->gpr[3] == UINT32_C(0x80010003))
            vsh_aot_stop(ctx, ctx->cia, "guest file open required");
        break;
    case 802:
        ctx->gpr[3] = active->fs.read_file(active->memory, object, ctx->gpr[4], ctx->gpr[5],
                                           ctx->gpr[6]);
        break;
    case 803:
        ctx->gpr[3] = active->fs.write_file(active->memory, object, ctx->gpr[4], ctx->gpr[5],
                                            ctx->gpr[6]);
        break;
    case 804:
        ctx->gpr[3] = active->fs.close_file(object);
        break;
    case 805:
        ctx->gpr[3] = active->fs.open_directory(active->memory, ctx->gpr[3], ctx->gpr[4]);
        if (ctx->gpr[3] == UINT32_C(0x80010003))
            vsh_aot_stop(ctx, ctx->cia, "guest filesystem mount required");
        break;
    case 806:
        ctx->gpr[3] = active->fs.read_directory(active->memory, object, ctx->gpr[4], ctx->gpr[5]);
        break;
    case 807:
        ctx->gpr[3] = active->fs.close_directory(object);
        break;
    case 808:
        ctx->gpr[3] = active->fs.stat_path(active->memory, ctx->gpr[3], ctx->gpr[4]);
        if (ctx->gpr[3] == UINT32_C(0x80010003))
            vsh_aot_stop(ctx, ctx->cia, "guest stat mount required");
        break;
    case 809:
        ctx->gpr[3] = active->fs.fstat_file(active->memory, object, ctx->gpr[4]);
        break;
    case 811:
        ctx->gpr[3] = active->fs.make_directory(active->memory, ctx->gpr[3],
                                                static_cast<uint32_t>(ctx->gpr[4]));
        if (ctx->gpr[3] == UINT32_C(0x80010003))
            vsh_aot_stop(ctx, ctx->cia, "guest mkdir mount required");
        break;
    case 812:
        ctx->gpr[3] = active->fs.rename_path(active->memory, ctx->gpr[3], ctx->gpr[4]);
        break;
    case 813:
        ctx->gpr[3] = active->fs.remove_directory(active->memory, ctx->gpr[3]);
        break;
    case 814:
        ctx->gpr[3] = active->fs.unlink_path(active->memory, ctx->gpr[3]);
        if (ctx->gpr[3] == UINT32_C(0x80010003))
            vsh_aot_stop(ctx, ctx->cia, "guest unlink mount required");
        break;
    case 817:
        ctx->gpr[3] = active->fs.control(active->memory, object, static_cast<uint32_t>(ctx->gpr[4]),
                                    ctx->gpr[5], ctx->gpr[6]);
        break;
    case 831:
        ctx->gpr[3] = active->fs.truncate_path(active->memory, ctx->gpr[3], ctx->gpr[4]);
        break;
    case 847:
        ctx->gpr[3] = active->fs.truncate_path(active->memory, ctx->gpr[3], ctx->gpr[4], true);
        std::printf("LV2 847 reserve %" PRIu64 " bytes: 0x%08" PRIx64 "\n", ctx->gpr[4], ctx->gpr[3]);
        break;
    case 861:
        ctx->gpr[3] = active->pfd.call(active->memory, active->fs, &ctx->gpr[3]);
        break;
    case 832:
        ctx->gpr[3] = active->fs.truncate_file(object, ctx->gpr[4]);
        break;
    case 818:
        ctx->gpr[3] = active->fs.lseek_file(active->memory, object,
                                            static_cast<int64_t>(ctx->gpr[4]),
                                            static_cast<uint32_t>(ctx->gpr[5]), ctx->gpr[6]);
        break;
    case 837:
        ctx->gpr[3] = active->fs.mount_request(active->memory, &ctx->gpr[3]);
        if (ctx->gpr[3] == UINT32_C(0x80010003))
            vsh_aot_stop(ctx, ctx->cia, "guest filesystem mount syscall required");
        break;
    case 840:
        ctx->gpr[3] = active->fs.disk_free(active->memory, ctx->gpr[3], ctx->gpr[4], ctx->gpr[5]);
        break;
    default:
        if (VshSpu::handles(number)) {
            ctx->gpr[3] = active->spu->call(ctx->cia, number, &ctx->gpr[3]);
            break;
        }
        if (VshAudio::handles(number)) {
            ctx->gpr[3] = active->audio->call(number, &ctx->gpr[3]);
            break;
        }
        ctx->gpr[3] = lv2_boot_call(active->lv2, active->memory, ctx->cia,
                                   ctx->gpr[11], &ctx->gpr[3]);
        if (number == 47 && !ctx->gpr[3]) /* sys_ppu_thread_set_priority */
            for_each_runner(active, [&](PpuRunner &runner) {
                if (runner.id == object && &runner != &active->main)
                    runner.priority = lv2_boot_get_ppu_thread(active->lv2, object)->priority;
            });
        break;
    }
    if (ctx->gpr[3] == UINT32_C(0x80010003))
        vsh_aot_stop(ctx, ctx->cia, "unimplemented LV2 syscall");
}

struct FastFnSlot {
    uint32_t addr;
    void (*func)(ppu_context *);
};

static std::vector<FastFnSlot> g_fn_hash;
static const FastFnSlot *g_fn_hash_data = nullptr;
static uint32_t g_fn_hash_mask = 0;

/* Per-thread direct-mapped cache (32 KB) in front of the multi-MB full hash table. */
static constexpr uint32_t kFnCacheMask = 2047;
static thread_local FastFnSlot g_fn_cache[kFnCacheMask + 1];

static void init_fn_hash()
{
    if (g_fn_hash_data)
        return;
    size_t count = 0;
    for (const vsh_function *const *table = vsh_function_tables; *table; ++table)
        for (const vsh_function *function = *table; function->code; ++function)
            ++count;
    size_t cap = 1024;
    while (cap < count * 2 + 16)
        cap <<= 1;
    g_fn_hash.assign(cap, FastFnSlot{0, nullptr});
    g_fn_hash_data = g_fn_hash.data();
    g_fn_hash_mask = static_cast<uint32_t>(cap - 1);
    for (const vsh_function *const *table = vsh_function_tables; *table; ++table)
        for (const vsh_function *function = *table; function->code; ++function) {
            uint32_t h = ((function->address >> 2) * UINT32_C(2654435761)) & g_fn_hash_mask;
            while (g_fn_hash[h].func)
                h = (h + 1) & g_fn_hash_mask;
            g_fn_hash[h] = FastFnSlot{function->address, function->code};
        }
}

extern "C" void ps3_indirect_call_to(ppu_context *ctx, uint32_t target)
{
    safe_point(ctx);
    const uint32_t cidx = ((target >> 2) ^ (target >> 13)) & kFnCacheMask;
    FastFnSlot &slot = g_fn_cache[cidx];
    if (slot.addr == target && slot.func) [[likely]] {
        slot.func(ctx);
        return;
    }
    const FastFnSlot *tbl = g_fn_hash_data;
    const uint32_t mask = g_fn_hash_mask;
    uint32_t h = ((target >> 2) * UINT32_C(2654435761)) & mask;
    while (tbl[h].func) {
        if (tbl[h].addr == target) {
            slot = tbl[h];
            tbl[h].func(ctx);
            return;
        }
        h = (h + 1) & mask;
    }
    vsh_aot_stop(ctx, target, "unlifted indirect branch target");
}

static void run_lifted(ppu_context *ctx, uint32_t address)
{
    ps3_indirect_call_to(ctx, address);
    while (const auto next = ctx->tail) {
        ctx->tail = nullptr;
        next(ctx);
    }
}

extern "C" void ps3_indirect_call(ppu_context *ctx)
{
    const auto target = static_cast<uint32_t>(ctx->ctr);
    // Host-directory-backed /dev_hdd0 has no raw UFS2 superblock for fsck_ufs
    if (target == 0x08f10e4cu || target == 0x08f11060u) {
        std::printf("  [VSH] libfs_utility_init fsck_ufs (0x%08" PRIx32 ") -> clean (0)\n", target);
        ctx->gpr[3] = 0;
        return;
    }
    if (current != &active->main || ctx->cia != 0x10658) {
        ps3_indirect_call_to(ctx, target);
        return;
    }
    const auto stack = ctx->gpr[1];
    std::printf("VSH constructor %u at 0x%08" PRIx32 "\n",
                active->completed_constructors + 1, target);
    run_lifted(ctx, target);
    if (ctx->gpr[1] != stack)
        vsh_aot_stop(ctx, 0x10658, "constructor stack imbalance");
    ++active->completed_constructors;
}

static void dispatch(Dispatch *state, uint32_t address)
{
    processor_use::name("PPU main");
    std::thread rsx_ticker([state]() {
        active = state;
        processor_use::name("renderer");
        auto rsx = std::make_unique<VshRsx>();
        /* PS3_VSH_RENDERER picks "vulkan" or "software". Without it, Vulkan is used where it works. */
        const char *renderer = std::getenv("PS3_VSH_RENDERER");
        const bool vulkan = !renderer || std::strcmp(renderer, "software") != 0;
        VshDisplay display;
        display.init(rsx->fb_w, rsx->fb_h, vulkan);
        if (vulkan) {
            rsx::VulkanWindow window;
            const bool windowed = display.active() && display.vulkan_window(window);
            if (windowed && rsx->use_vulkan(&window)) {
                rsx->wants_pixels = false;
            } else {
                if (display.active())
                    display.use_software();
                if (!windowed)
                    rsx->use_vulkan(nullptr);
            }
        }
        uint64_t vblank = 0;
        uint32_t flip_count = 0;
        uint32_t fifo_kicks = 0;
        uint32_t sem_offset = 0;
        uint32_t call_ret = 0;
        uint32_t jts_ret = 0;
        bool in_call = false;
        bool fifo_stalled = false; /* at a jump to itself, or at a semaphore */
        uint64_t waiting_since = 0; /* the vblank after which the semaphore was first found closed, plus one */
        struct PadScriptEntry {
            uint32_t start_flip;
            uint32_t end_flip;
            uint16_t btn0;
            uint16_t btn2;
            uint16_t btn3;
        };
        std::vector<PadScriptEntry> pad_script;
        if (const char *inp = std::getenv("PS3_VSH_INPUT"); inp && *inp) {
            const char *p = inp;
            while (*p) {
                char *colon = nullptr;
                unsigned long f = std::strtoul(p, &colon, 10);
                if (!colon || *colon != ':')
                    break;
                p = colon + 1;
                const char *end = p;
                while (*end && *end != ',')
                    ++end;
                std::string btn(p, static_cast<size_t>(end - p));
                uint16_t b0 = 0, b2 = 0, b3 = 0;
                if (btn == "ps") b2 = 0x0100u;
                else if (btn == "cross" || btn == "x") b3 = 0x0040u;
                else if (btn == "circle" || btn == "o") b3 = 0x0020u;
                else if (btn == "triangle") b3 = 0x0010u;
                else if (btn == "square") b3 = 0x0080u;
                else if (btn == "up") b2 = 0x0010u;
                else if (btn == "right") b2 = 0x0020u;
                else if (btn == "down") b2 = 0x0040u;
                else if (btn == "left") b2 = 0x0080u;
                else if (btn == "start") b2 = 0x0008u;
                else if (btn == "select") b2 = 0x0001u;
                if (b0 || b2 || b3)
                    pad_script.push_back({static_cast<uint32_t>(f), static_cast<uint32_t>(f + 2u), b0, b2, b3});
                p = (*end == ',') ? (end + 1) : end;
            }
        }
        auto io_to_ea = [state](uint32_t io) -> uint32_t {
            for (size_t i = 0; i < state->lv2->rsx_iomap_count; ++i) {
                const auto &m = state->lv2->rsx_iomap[i];
                if (io >= m.io && io < m.io + m.size)
                    return m.ea + (io - m.io);
            }
            return 0;
        };
        /* Single words of guest memory, for use without the execution lock. */
        const auto load = [state](uint32_t address) -> uint32_t {
            const uint8_t *data = guest_span_shared(state->memory, address, 4, false);
            uint32_t word = 0;
            if (data)
                std::memcpy(&word, data, 4);
            std::atomic_thread_fence(std::memory_order_acquire);
            return __builtin_bswap32(word);
        };
        const auto store = [state](uint32_t address, uint32_t word) {
            std::atomic_thread_fence(std::memory_order_release);
            word = __builtin_bswap32(word);
            if (uint8_t *data = guest_span_shared(state->memory, address, 4, true))
                std::memcpy(data, &word, 4);
        };
        /* Display / vblank pacing:
         * - PS3_VSH_REFRESH=uncapped|unlimited|0 -> no vblank sleep cap (delivers flips immediately)
         * - PS3_VSH_REFRESH=<Hz>                 -> target refresh rate in Hz (10..1000)
         * - PS3_VSH_REFRESH=auto (default)       -> matches host monitor refresh rate when a window is open,
         *                                           or 59.94 Hz when headless. */
        const auto host_hz = display.active() ? display.refresh_rate() : 0.0;
        const auto default_hz = host_hz > 0.0 ? host_hz : (60000.0 / 1001.0);
        bool uncapped = false;
        double refresh_hz = default_hz;
        int preset_index = 0; /* 0=Auto, 1=60, 2=120, 3=144, 4=240, 5=Uncapped, 6=30 */
        if (const char *env = std::getenv("PS3_VSH_REFRESH"); env && env[0]) {
            if (std::strcmp(env, "0") == 0 || std::strcmp(env, "uncapped") == 0 || std::strcmp(env, "unlimited") == 0) {
                uncapped = true;
                preset_index = 5;
            } else if (std::strcmp(env, "auto") != 0 && std::strcmp(env, "host") != 0) {
                char *endp = nullptr;
                const double parsed = std::strtod(env, &endp);
                if (endp != env && parsed >= 10.0 && parsed <= 1000.0)
                    refresh_hz = parsed;
            }
        }
        auto vblank_period = uncapped
            ? std::chrono::milliseconds(1)
            : std::chrono::nanoseconds(static_cast<int64_t>(1e9 / refresh_hz + 0.5));
        const auto log_pacing = [&] {
            if (uncapped)
                std::puts("[DISPLAY] Refresh pacing: uncapped (no vblank cap)");
            else
                std::printf("[DISPLAY] Refresh pacing: %.2f Hz (period %.3f ms)\n",
                            refresh_hz, static_cast<double>(vblank_period.count()) / 1e6);
            std::fflush(stdout);
        };
        log_pacing();
        auto next_vblank = Clock::now() + vblank_period;
        auto next_heartbeat = Clock::now() + std::chrono::seconds(2);
        auto next_title = Clock::now() + std::chrono::milliseconds(500);
        uint32_t title_flips = 0;
        auto title_since = Clock::now();
        uint32_t flipped_heads = 0; /* not yet reported */
        while (true) {
            if (display.active()) {
                bool refresh_changed = false;
                if (display.take_cycle_refresh()) {
                    preset_index = (preset_index + 1) % 7;
                    static constexpr double presets[7] = {0.0, 60.0, 120.0, 144.0, 240.0, -1.0, 30.0};
                    const double p = presets[preset_index];
                    if (p < 0.0) {
                        uncapped = true;
                        vblank_period = std::chrono::milliseconds(1);
                    } else {
                        uncapped = false;
                        refresh_hz = p > 0.0 ? p : default_hz;
                        vblank_period = std::chrono::nanoseconds(static_cast<int64_t>(1e9 / refresh_hz + 0.5));
                    }
                    next_vblank = Clock::now() + vblank_period;
                    log_pacing();
                    refresh_changed = true;
                }
                if (display.take_toggle_vsync()) {
                    if (rsx->vulkan())
                        rsx->vulkan()->set_vsync(display.vsync());
                    refresh_changed = true;
                }
                if (display.take_cycle_aspect()) {
                    if (rsx->vulkan())
                        rsx->vulkan()->set_aspect_mode(static_cast<rsx::VulkanRenderer::AspectMode>(display.aspect_mode()));
                    refresh_changed = true;
                }
                if (display.take_save_config()) {
                    struct vsh_config *cfg = vsh_config_active();
                    cfg->window = 1;
                    cfg->fullscreen = display.fullscreen() ? 1 : 0;
                    cfg->vsync = display.vsync() ? 1 : 0;
                    static constexpr const char *aspect_keys[3] = {"fit", "fill", "stretch"};
                    const int am = display.aspect_mode();
                    std::snprintf(cfg->aspect, sizeof(cfg->aspect), "%s",
                                  aspect_keys[am >= 0 && am < 3 ? am : 0]);
                    if (uncapped)
                        std::snprintf(cfg->fps, sizeof(cfg->fps), "uncapped");
                    else if (preset_index == 0)
                        std::snprintf(cfg->fps, sizeof(cfg->fps), "auto");
                    else
                        std::snprintf(cfg->fps, sizeof(cfg->fps), "%.0f", refresh_hz);
                    int win_w = 0, win_h = 0;
                    if (!display.fullscreen() && display.window_size(win_w, win_h))
                        std::snprintf(cfg->size, sizeof(cfg->size), "%dx%d", win_w, win_h);
                    const char *path = cfg->config_path[0] ? cfg->config_path : "ps3-vsh.ini";
                    if (vsh_config_save(cfg, path))
                        std::printf("[CONFIG] Saved live settings to %s\n", path);
                    else
                        std::fprintf(stderr, "[CONFIG] Could not write %s\n", path);
                    std::fflush(stdout);
                }
                const auto tnow = Clock::now();
                if (display.show_fps_title() && (refresh_changed || tnow >= next_title)) {
                    const double secs = std::chrono::duration<double>(tnow - title_since).count();
                    const double fps = secs > 0.05 ? static_cast<double>(flip_count - title_flips) / secs : 0.0;
                    if (secs >= 0.5) {
                        title_flips = flip_count;
                        title_since = tnow;
                    }
                    next_title = tnow + std::chrono::milliseconds(500);
                    char buf[192];
                    if (uncapped) {
                        std::snprintf(buf, sizeof(buf),
                                      "PlayStation 3 4.93 XMB | %.1f fps | Uncapped | VSync %s | %s (F2:Hz F3:VSync F5:Aspect F11:Full)",
                                      fps, display.vsync() ? "ON" : "OFF", display.aspect_name());
                    } else {
                        std::snprintf(buf, sizeof(buf),
                                      "PlayStation 3 4.93 XMB | %.1f fps | %.0f Hz | VSync %s | %s (F2:Hz F3:VSync F5:Aspect F11:Full)",
                                      fps, refresh_hz, display.vsync() ? "ON" : "OFF", display.aspect_name());
                    }
                    display.set_title(buf);
                }
            }
            std::unique_lock lock(state->execution.mutex());
            const auto fifo_waiting = [&] {
                const uint64_t put = rsx_put;
                return state->shutting_down || (put && guest_span(state->memory, put, 8, false)
                    && guest_read(state->memory, put, 4) != guest_read(state->memory, put + 4, 4));
            };
            /* An SPU can move the pointer or release a stalled FIFO without a kick, so look again after 1 ms. */
            const auto idle_wake = Clock::now() + std::chrono::milliseconds(1);
            const auto until = std::min(next_vblank, idle_wake);
            if (!(uncapped && flipped_heads)) {
                if (fifo_stalled)
                    state->rsx_kick.wait_until(lock, until);
                else
                    state->rsx_kick.wait_until(lock, until, fifo_waiting);
            }
            if (state->shutting_down)
                break;
            const auto now = Clock::now();
            const bool tick = (uncapped && flipped_heads) || (now >= next_vblank);
            if (tick) {
                next_vblank = uncapped ? (now + vblank_period) : (next_vblank + vblank_period);
                if (next_vblank < now)
                    next_vblank = now + vblank_period; /* do not make up for missed ones */
            }
            if (!tick) {
                /* The pads are read once per vblank. */
            } else if (!state->lv2->pad_connect_sent &&
                state->lv2->pad_listener_handle != 0 &&
                state->lv2->cfg_event_queue_id != 0) {
                state->lv2->pad_connect_sent = true;
                const uint32_t cfg_qid = state->lv2->cfg_event_queue_id;
                const EventMessage pad_msg{
                    UINT64_C(1), /* SYS_CONFIG_EVENT_SOURCE_SERVICE */
                    static_cast<uint64_t>(state->lv2->cfg_handle),
                    (UINT64_C(1) << 32) | UINT64_C(1), /* SERVICE_ADDED, event_id=1 */
                    (static_cast<uint64_t>(state->lv2->pad_listener_handle) << 32) | UINT64_C(0x28)
                };
                std::printf("[PAD] delivering DualShock 3 port 0 connect event on eq 0x%08" PRIx32 " (listener=0x%08" PRIx32 ")\n",
                            cfg_qid, state->lv2->pad_listener_handle);
                std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> cfg_waiters;
                const auto cfg_end = waiters_for(WaitKind::event_queue, cfg_qid, false, cfg_waiters);
                if (cfg_end != cfg_waiters.begin()) {
                    cfg_waiters[0]->received_event = pad_msg;
                    cfg_waiters[0]->waiting = WaitKind::none;
                    state->changed.notify_all();
                } else {
                    state->event_queues[cfg_qid].push_back(pad_msg);
                }
            } else if (state->lv2->pad_connect_sent &&
                       state->lv2->bt_hid_sent_count < state->lv2->bt_hid_listener_count &&
                       state->lv2->cfg_event_queue_id != 0) {
                const uint32_t idx = state->lv2->bt_hid_sent_count++;
                const uint32_t lh = state->lv2->bt_hid_listeners[idx];
                const uint32_t cfg_qid = state->lv2->cfg_event_queue_id;
                const EventMessage bt_msg{
                    UINT64_C(1), /* SYS_CONFIG_EVENT_SOURCE_SERVICE */
                    static_cast<uint64_t>(state->lv2->cfg_handle),
                    (UINT64_C(1) << 32) | static_cast<uint64_t>(2u + idx), /* SERVICE_ADDED */
                    (static_cast<uint64_t>(lh) << 32) | UINT64_C(0x42)
                };
                std::printf("[PAD] delivering DualShock 3 BT/USB HID pair event on eq 0x%08" PRIx32 " (listener=0x%08" PRIx32 ")\n",
                            cfg_qid, lh);
                std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> cfg_waiters;
                const auto cfg_end = waiters_for(WaitKind::event_queue, cfg_qid, false, cfg_waiters);
                if (cfg_end != cfg_waiters.begin()) {
                    cfg_waiters[0]->received_event = bt_msg;
                    cfg_waiters[0]->waiting = WaitKind::none;
                    state->changed.notify_all();
                } else {
                    state->event_queues[cfg_qid].push_back(bt_msg);
                }
            }
            if (tick) {
                uint16_t b0 = 0, b2 = 0, b3 = 0;
                for (const auto &e : pad_script) {
                    if (flip_count >= e.start_flip && flip_count < e.end_flip) {
                        b0 |= e.btn0;
                        b2 |= e.btn2;
                        b3 |= e.btn3;
                    }
                }
                if (!display.poll_input(b0, b2, b3)) {
                    state->fs.power_off();
                    std::fflush(nullptr);
                    std::_Exit(0);
                }
                state->lv2->pad_btn0 = b0;
                state->lv2->pad_btn2 = b2;
                state->lv2->pad_btn3 = b3;
            }
            const uint32_t qid = state->lv2->rsx_event_queue_id;
            if (!qid)
                continue;
            const uint32_t dma = state->lv2->rsx_dma_ctrl;
            const uint32_t drv = state->lv2->rsx_drv_info;
            const uint32_t reports = UINT32_C(0x40300000);
            bool flipped = false;
            rsx_put = dma ? dma + 0x40u : 0;
            fifo_stalled = false;
            guest_collect(state->memory);
            if (dma && guest_span_shared(state->memory, dma + 0x40, 12, true)) {
                /* The RSX runs beside the PPU and shares its memory, so it draws without the execution lock. */
                lock.unlock();
                rsx->settle(false);
                const uint32_t put = load(dma + 0x40);
                const uint32_t first = load(dma + 0x44);
                uint32_t get = first;
                if (put != get) {
                    if (fifo_kicks < 25)
                        std::printf("[RSX] FIFO get=0x%08" PRIx32 " -> put=0x%08" PRIx32 " (kick #%u)\n",
                                    get, put, fifo_kicks + 1);
                    ++fifo_kicks;
                    uint32_t steps = 0;
                    uint32_t clears = 0, draws = 0, labels = 0;
                    while (get != put && steps < 65536 && !fifo_stalled) {
                        const uint32_t ea = io_to_ea(get);
                        if (!ea || !guest_span_shared(state->memory, ea, 4, false)) {
                            get = put;
                            break;
                        }
                        const uint32_t command_start = get;
                        const uint32_t cmd = load(ea);
                        get += 4;
                        ++steps;
                        if (cmd == 0)
                            continue;
                        if ((cmd & 0xe0000003u) == 0x20000000u) { // JUMP
                            const uint32_t src = get - 4;
                            const uint32_t target = cmd & 0x1ffffffcu;
                            if (target == src) {
                                /* SPU-patched RSX JTS (Jump-To-Self): resume PAF command buffer at jts_ret. */
                                if (fifo_kicks <= 10)
                                    std::printf("[RSX]   JTS skip at 0x%08" PRIx32 " -> 0x%08" PRIx32 "\n",
                                                src, jts_ret ? jts_ret : put);
                                if (jts_ret) {
                                    get = jts_ret;
                                    jts_ret = 0;
                                    continue;
                                }
                                if (in_call) {
                                    get = call_ret;
                                    in_call = false;
                                    continue;
                                }
                                get = src;
                                fifo_stalled = true;
                                break;
                            }
                            if (src < 0x00400000u && target >= 0x00400000u)
                                jts_ret = src + 4;
                            get = target;
                            continue;
                        }
                        if ((cmd & 0x00000003u) == 0x00000002u) { // CALL
                            call_ret = get;
                            in_call = true;
                            get = cmd & 0xfffffffcu;
                            continue;
                        }
                        if (cmd == 0x00020000u && in_call) { // RETURN
                            get = call_ret;
                            in_call = false;
                            continue;
                        }
                        const uint32_t count = (cmd >> 18) & 0x7ffu;
                        const bool non_inc = (cmd & 0x40000000u) != 0;
                        uint32_t method = cmd & 0xfffcu;
                        for (uint32_t i = 0; i < count && get != put; ++i) {
                            const uint32_t aea = io_to_ea(get);
                            const uint32_t arg = aea ? load(aea) : 0;
                            get += 4;
                            if (method == 0x0050u || method == 0x006cu || method == 0x1d74u || method == 0x1d70u)
                                rsx->settle(true); /* the PPU waits for these to read what the RSX wrote */
                            if (method == 0x0050u) { // NV406E_SET_REFERENCE
                                store(dma + 0x48, arg);
                            } else if (method == 0x0064u || method == 0x1d6cu) { // SEMAPHORE_OFFSET
                                sem_offset = arg;
                            } else if (method == 0x0068u) { // SEMAPHORE_ACQUIRE
                                if (sem_offset < 0x10000u && load(reports + sem_offset) != arg) {
                                    /* Come back to this command until another processor has written the label. */
                                    if (!waiting_since)
                                        waiting_since = vblank + 1;
                                    if (vblank + 1 - waiting_since == 120)
                                        std::printf("[RSX] waits for label 0x%x to become 0x%x, it is 0x%x\n", sem_offset, arg,
                                                    load(reports + sem_offset));
                                    get = command_start;
                                    fifo_stalled = true;
                                    break;
                                }
                                waiting_since = 0;
                            } else if (method == 0x006cu || method == 0x1d74u) { // SEMAPHORE_RELEASE
                                if (sem_offset < 0x10000u)
                                    store(reports + sem_offset, arg);
                                if (fifo_kicks <= 10)
                                    std::printf("[RSX]   label[0x%x] = 0x%08x (m=0x%x)\n", sem_offset, arg, method);
                                ++labels;
                            } else if (method == 0x1d70u) { // BACK_END_WRITE_SEMAPHORE_RELEASE
                                /* The back end exchanges bytes 0 and 2, as in an ARGB/ABGR swizzle. */
                                const uint32_t swapped = (arg & 0xff00ff00u) | (arg >> 16 & 0xffu) | (arg & 0xffu) << 16;
                                if (sem_offset < 0x10000u)
                                    store(reports + sem_offset, swapped);
                                if (fifo_kicks <= 10)
                                    std::printf("[RSX]   be_label[0x%x] = 0x%08x (raw 0x%08x)\n", sem_offset, swapped, arg);
                                ++labels;
                            } else if (method == 0xe920u || method == 0xe924u || method == 0x3feacu || (method == 0x0100u && arg == 0x3feadu)) {
                                flipped = true;
                                /* 0xe920 flips head 0 and 0xe924 head 1, which VSH uses. */
                                flipped_heads |= method == 0xe924u ? 2 : 1;
                                ++flip_count;
                                rsx->settle(true);
                                /* A flip takes effect at once here. This label tells the next frame that it did. */
                                store(reports + 0x10, 0);
                                rsx->on_flip(state->memory, state->lv2, method == 0xe920u || method == 0xe924u ? arg : 0u);
                                if (display.active() && rsx->wants_pixels)
                                    display.present(rsx->fb.data(), rsx->fb_w, rsx->fb_h);
                            } else {
                                if (method == 0x1d94u)
                                    ++clears;
                                else if (method == 0x1814u || method == 0x1824u)
                                    ++draws;
                                rsx->method(state->memory, state->lv2, method, arg);
                            }
                            if (!non_inc)
                                method += 4;
                        }
                    }
                    if (fifo_kicks <= 25 && (clears || draws || labels || flipped))
                        std::printf("[RSX]   executed: %u labels, %u clears, %u draws%s\n",
                                    labels, clears, draws, flipped ? ", FLIP" : "");
                    if (load(dma + 0x44) == first) /* else VSH has set up the FIFO anew */
                        store(dma + 0x44, get);
                }
                lock.lock();
                if (state->shutting_down)
                    break;
            }
            if (!tick && !(uncapped && flipped_heads))
                continue;
            ++vblank;
            if (drv && guest_span(state->memory, drv + 0x1040, 0x40, true)) {
                guest_write(state->memory, drv + 0x1040, 4, 0); /* flip status = done */
                guest_write(state->memory, drv + 0x1070, 4, static_cast<uint32_t>(vblank));
            }
            /* Interrupt causes, by head: vblank is bits 0 and 1, a finished flip bits 3 and 4. */
            const uint64_t intr_bits = UINT64_C(3) | static_cast<uint64_t>(flipped_heads) << 3;
            flipped_heads = 0;
            const EventMessage msg{0, 0, intr_bits, 0};
            std::array<PpuRunner *, LV2_BOOT_THREAD_CAPACITY + 1> waiters;
            const auto end = waiters_for(WaitKind::event_queue, qid, false, waiters);
            if (end != waiters.begin()) {
                waiters[0]->received_event = msg;
                waiters[0]->waiting = WaitKind::none;
                state->changed.notify_all();
            } else {
                auto &pending = state->event_queues[qid];
                /* The interrupt cause register accumulates until it is read. */
                if (pending.empty())
                    pending.push_back(msg);
                else
                    pending.back().data2 |= intr_bits;
            }
            if (now >= next_heartbeat) {
                next_heartbeat = now + std::chrono::seconds(2);
                std::printf("[HEARTBEAT vblank=%" PRIu64 " flips=%u] main waiting=%d wait_id=0x%08" PRIx32 " cia=0x%08" PRIx64 " lr=0x%08" PRIx64 "\n",
                            vblank, flip_count, static_cast<int>(state->main.waiting), state->main.wait_id,
                            state->main.cpu.cia, state->main.cpu.lr);
                if (vblank == 60 && dma) {
                    const uint32_t dput = static_cast<uint32_t>(guest_read(state->memory, dma + 0x40, 4));
                    const uint32_t dget = static_cast<uint32_t>(guest_read(state->memory, dma + 0x44, 4));
                    const uint32_t lptr = static_cast<uint32_t>(guest_read(state->memory, 0x007366d4u, 4));
                    const uint32_t lexp = static_cast<uint32_t>(guest_read(state->memory, 0x007366c4u, 4));
                    const uint32_t lcur = (lptr && guest_span(state->memory, lptr, 4, false))
                        ? static_cast<uint32_t>(guest_read(state->memory, lptr, 4)) : 0xdeadbeefu;
                    const uint32_t gea = io_to_ea(dget);
                    const uint32_t w0 = (gea && guest_span(state->memory, gea, 16, false))
                        ? static_cast<uint32_t>(guest_read(state->memory, gea, 4)) : 0;
                    const uint32_t w1 = (gea && guest_span(state->memory, gea, 16, false))
                        ? static_cast<uint32_t>(guest_read(state->memory, gea + 4, 4)) : 0;
                    const uint32_t w2 = (gea && guest_span(state->memory, gea, 16, false))
                        ? static_cast<uint32_t>(guest_read(state->memory, gea + 8, 4)) : 0;
                    std::printf("  [RSX DIAG] get=0x%08x put=0x%08x ea=0x%08x words=[%08x %08x %08x] lbl_ptr=0x%08x cur=0x%08x exp=0x%08x\n",
                                dget, dput, gea, w0, w1, w2, lptr, lcur, lexp);
                }
                if (state->main.waiting != WaitKind::none && (state->main.wait_id >> 24) == 0x95u) {
                    for (size_t i = 0; i < state->lv2->light_mutex_count; ++i) {
                        if (state->lv2->light_mutexes[i].id == state->main.wait_id) {
                            const uint32_t c = state->lv2->light_mutexes[i].control;
                            const uint32_t ow = static_cast<uint32_t>(guest_read(state->memory, c, 4));
                            const uint32_t wt = static_cast<uint32_t>(guest_read(state->memory, c + 4, 4));
                            std::printf("  lwmutex 0x%08" PRIx32 " ctrl=0x%08" PRIx32 " owner=0x%08" PRIx32 " waiter=0x%08" PRIx32 "\n",
                                        state->main.wait_id, c, ow, wt);
                            for (size_t w = 0; w < LV2_BOOT_THREAD_CAPACITY; ++w) {
                                if (state->workers[w].id == ow) {
                                    std::printf("  owner PPU 0x%08" PRIx32 " (%s) exited=%d waiting=%d wait_id=0x%08" PRIx32 " cia=0x%08" PRIx64 " lr=0x%08" PRIx64 "\n",
                                                ow, state->lv2->threads[w].name, state->workers[w].exited,
                                                static_cast<int>(state->workers[w].waiting), state->workers[w].wait_id,
                                                state->workers[w].cpu.cia, state->workers[w].cpu.lr);
                                }
                            }
                            break;
                        }
                    }
                }
                std::fflush(stdout);
            }
            if (vblank == 180) {
                std::printf("=== LIVE PPU THREADS AT VBLANK 180 ===\n");
                for (size_t w = 0; w < LV2_BOOT_THREAD_CAPACITY; ++w) {
                    if (state->workers[w].id && !state->workers[w].exited) {
                        std::printf("  PPU 0x%08" PRIx32 " (%-24s) waiting=%d wait_id=0x%08" PRIx32 " cia=0x%08" PRIx64 " lr=0x%08" PRIx64 "\n",
                                    state->workers[w].id, state->lv2->threads[w].name,
                                    static_cast<int>(state->workers[w].waiting), state->workers[w].wait_id,
                                    state->workers[w].cpu.cia, state->workers[w].cpu.lr);
                    }
                }
                std::printf("======================================\n");
                std::fflush(stdout);
            }
        }
    });
    std::thread timers(run_timers, state);
    std::unique_lock lock(state->execution.mutex());
    execution_lock = &lock;
    PpuRunner &main = state->main;
    if (setjmp(main.halt) == 0) {
        if (g_parallel_ppu)
            lock.unlock();
        run_lifted(&main.cpu, address);
        /* This top-level entry continues the legacy bootstrap's 0x1038c call. */
        constexpr uint32_t startup_return = 0x10390;
        if (main.cpu.lr != startup_return)
            vsh_aot_stop(&main.cpu, main.cpu.lr, "unexpected libc return");
        run_lifted(&main.cpu, startup_return);
        if (!lock.owns_lock())
            lock.lock();
        state->stop_pc = main.cpu.lr;
    }
    if (!lock.owns_lock())
        lock.lock();
    main.exited = true;
    state->shutting_down = true;
    state->changed.notify_all();
    state->timers_changed.notify_all();
    lock.unlock();
    timers.join();
    if (rsx_ticker.joinable())
        rsx_ticker.join();
    for (auto &worker : state->workers)
        if (worker.host.joinable())
            worker.host.join();
}

extern "C" bool vsh_aot_run(boot_thread *thread, guest_image *image, lv2_boot *lv2,
                            const char *flash_root, const char *flash2_root,
                            const char *flash3_root, const char *hdd0_root,
                            const char *usb0_root, const char *bdvd_root)
{
    if (!vsh_aot_verify_image(image)) {
        std::fputs("VSH executable differs from the generated startup code\n", stderr);
        return false;
    }
    want_precise_timers();
    init_fn_hash();
    if (const char *par = std::getenv("PS3_VSH_PARALLEL_PPU"))
        g_parallel_ppu = par[0] != '0';
    if (!image->space) {
        std::fputs("This needs 4 GB of free address space\n", stderr);
        return false;
    }
    Dispatch state;
    state.memory = image;
    state.lv2 = lv2;
    execution = &state.execution;
    if (!state.fs.configure(flash_root, flash2_root, flash3_root, hdd0_root, usb0_root, bdvd_root)) {
        std::fputs("Cannot use the supplied guest filesystem directories\n", stderr);
        return false;
    }
    lv2->disk_sectors = state.fs.disk_size() / 512;
    if (state.fs.trust_service(image)) {
        state.prx.loaded = [&fs = state.fs](guest_image *memory, uint32_t address, uint32_t size) { fs.rename_roots(memory, address, size); };
        std::puts("[NET] VSH accepts the certificates of this project's network service");
    }
    if (const char *display = std::getenv("PS3_VSH_DISPLAY"); display && !state.av.set_display(display)) {
        std::fputs("PS3_VSH_DISPLAY must be 1080p, 1080i, 720p, or 480p\n", stderr);
        return false;
    }
    SpuCallbacks spu_callbacks(&state);
    if (!std::getenv("PS3_VSH_SPU_INTERPRET"))
        SpuCore::set_programs(spu_native_programs);
    state.spu = std::make_unique<VshSpu>(image, state.execution, spu_callbacks);
    state.audio = std::make_unique<VshAudio>(image, state.execution, [&state](uint32_t queue, const VshAudio::Event &event) {
        active = &state;
        deliver_event(queue, {event.source, event.data1, event.data2, event.data3});
    }, state.urgent_work);
    state.net = std::make_unique<VshNet>(image, [](uint32_t queue, const VshNet::Event &event) {
        deliver_event(queue, {event.source, event.data1, event.data2, event.data3});
    }, [&state] {
        const std::lock_guard lock(state.execution);
        active = &state;
        wake_network();
    });
    for (size_t i = 0; i < image->count; ++i)
        guest_protect(image, image->regions[i].base);
    watch_guest_faults(image);
    guest_fault_handler = stop_at_guest_fault;
    active = &state;
    current = &state.main;
    current->id = LV2_BOOT_MAIN_PPU_ID;
    current->cpu.thread_id = current->id;
    std::memcpy(current->cpu.gpr, thread->r, sizeof thread->r);
    current->cpu.lr = thread->lr;
    current->cpu.cr = thread->cr;
    current->cpu.cia = thread->pc;
    dispatch(&state, static_cast<uint32_t>(thread->pc));
    std::memcpy(thread->r, current->cpu.gpr, sizeof thread->r);
    state.audio.reset();
    state.net.reset();
    state.spu.reset();
    thread->pc = state.stop_pc;
    thread->lr = current->cpu.lr;
    thread->cr = current->cpu.cr;
    active = nullptr;
    current = nullptr;
    execution_lock = nullptr;
    std::printf("AOT PPU r13 = 0x%08" PRIx64 "\n", thread->r[13]);
    std::printf("AOT PPU r2 = 0x%08" PRIx64 "\n", thread->r[2]);
    std::printf("VSH constructors completed: %u\n", state.completed_constructors);
    return state.reason == nullptr;
}

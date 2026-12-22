#ifndef PS3_EXECUTION_LOCK_H
#define PS3_EXECUTION_LOCK_H

#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>

/* PPU code runs under this lock, one thread at a time. A thread that others wait for gives way at the next
 * safe point when one of them is more urgent, as LV2 would preempt it. Smaller priorities are more urgent. */
class ExecutionLock {
public:
    static constexpr int32_t nobody = std::numeric_limits<int32_t>::max();

    /* For threads of the host: devices and SPUs. They go before every PPU thread. */
    void lock()
    {
        if (mutex_.try_lock())
            return;
        ++hosts_;
        mutex_.lock();
        --hosts_;
        passed();
    }
    void unlock() { mutex_.unlock(); }

    /* For PPU threads, and to wait on a condition variable. */
    std::mutex &mutex() { return mutex_; }

    /* Whether a thread of this priority should give way. */
    bool wanted(int32_t priority) const
    {
        return hosts_.load(std::memory_order_relaxed) || best_.load(std::memory_order_relaxed) < priority;
    }

    /* Lets the more urgent threads run. Call it with the lock held; it is held again afterwards. */
    void give_way(int32_t priority)
    {
        mutex_.unlock();
        for (uint32_t turn = turns_; wanted(priority); turn = turns_)
            turns_.wait(turn);
        mutex_.lock();
    }

    /* The most urgent PPU thread that has been woken and has not run yet, or nobody. Lock held. */
    void set_best(int32_t priority)
    {
        if (best_.exchange(priority) < priority)
            passed();
    }

private:
    void passed()
    {
        ++turns_;
        turns_.notify_all();
    }

    std::mutex mutex_;
    std::atomic<uint32_t> hosts_{}, turns_{};
    std::atomic<int32_t> best_{nobody};
};

#endif

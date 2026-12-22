#ifndef PS3_VSH_SPU_H
#define PS3_VSH_SPU_H

#include "execution_lock.h"
#include "guest_image.h"

#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>

/* What SPU threads need from the PPU side of LV2. All calls are made with the
 * execution lock held. */
class SpuHost {
public:
    struct Event {
        uint64_t source, data1, data2, data3;
    };
    virtual void enter_thread() = 0; /* an SPU host thread has started */
    virtual uint32_t send_event(uint32_t queue, const Event &event) = 0;
    /* False when the queue is empty. */
    virtual bool take_event(uint32_t queue, Event &event) = 0;
    virtual uint32_t set_event_flag(uint32_t flag, uint64_t bits) = 0;
    /* Lets go of the execution lock until something changes, or for the given time. */
    virtual void wait_change(std::unique_lock<ExecutionLock> &lock, std::chrono::milliseconds time) = 0;
    /* Wakes the PPU threads and SPU threads that can go on. Execution lock held. */
    virtual void notify_change() = 0;

protected:
    ~SpuHost() = default;
};

/* LV2 SPU images, thread groups and threads (system calls 156 to 199 and 248 to 254). */
class VshSpu {
public:
    VshSpu(guest_image *memory, ExecutionLock &execution, SpuHost &host);
    ~VshSpu();

    /* Handles every SPU system call except the group join. Execution lock held. */
    static bool handles(uint64_t number);
    uint32_t call(uint64_t pc, uint64_t number, const uint64_t args[8]);

    struct Join {
        uint32_t cause, status;
    };
    /* CELL_EBUSY while the group runs. */
    uint32_t try_join(uint32_t group, Join &result);
    bool running() const;

    struct Thread;
    struct Group;
    struct Image;

private:
    uint32_t create_group(const uint64_t args[8]);
    uint32_t create_thread(const uint64_t args[8]);
    uint32_t start_group(uint32_t id);
    uint32_t import_image(const uint64_t args[8]);
    void stop_group(Group &group, uint32_t cause, uint32_t status);
    void reap(Group &group);
    Group *find_group(uint64_t id);
    Thread *find_thread(uint64_t id);

    guest_image *memory_;
    ExecutionLock &execution_;
    SpuHost &host_;
    std::mutex line_; /* makes 128-byte line updates atomic between SPUs */
    std::map<uint32_t, std::unique_ptr<Group>> groups_;
    std::map<uint32_t, Thread *> threads_;
    std::map<uint32_t, Image> images_;
    uint32_t next_group_{0x04000100}, next_thread_{0x05000100}, next_image_{0x06000100};
};

#endif

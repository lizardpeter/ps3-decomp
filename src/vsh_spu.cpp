#include "vsh_spu.h"
#include "host_thread.h"
#include "lv2_boot.h"
#include "spu_core.h"
#include "processor_use.h"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t cell_eagain = 0x80010001, cell_einval = 0x80010002, cell_enosys = 0x80010003,
    cell_esrch = 0x80010005, cell_enoent = 0x80010006, cell_enoexec = 0x80010007, cell_ebusy = 0x8001000a, cell_efault = 0x8001000d,
    cell_estat = 0x8001000f, cell_eisconn = 0x80010015, cell_enotconn = 0x80010016;

constexpr uint32_t line_size = 128;

/* Local stores and signal registers of a thread group, as its own SPUs address them. */
constexpr uint32_t group_window = 0xf0000000, window_stride = 0x100000;
constexpr uint32_t signal_window[2] = {0x5400c, 0x5c00c};

enum Channel : uint32_t {
    rd_event_stat = 0, wr_event_mask = 1, wr_event_ack = 2, rd_signal_1 = 3, rd_signal_2 = 4, wr_dec = 7,
    rd_dec = 8, rd_event_mask = 11, mfc_rd_tag_mask = 12, rd_machine_status = 13, wr_srr0 = 14, rd_srr0 = 15,
    mfc_lsa = 16, mfc_eah = 17, mfc_eal = 18, mfc_size = 19, mfc_tag = 20, mfc_command = 21, mfc_wr_tag_mask = 22,
    mfc_wr_tag_update = 23, mfc_rd_tag_stat = 24, mfc_rd_stall_stat = 25, mfc_wr_stall_ack = 26,
    mfc_rd_atomic_stat = 27, wr_out_mbox = 28, rd_in_mbox = 29, wr_out_intr_mbox = 30
};

enum Event : uint32_t {
    event_tag = 0x1, event_stall = 0x2, event_mailbox = 0x10, event_decrementer = 0x20,
    event_signal_2 = 0x100, event_signal_1 = 0x200, event_reservation = 0x400
};

enum Command : uint32_t {
    put = 0x20, get = 0x40, list_bit = 0x04, order_bits = 0x03, send_signal = 0xa0, putlluc = 0xb0, putllc = 0xb4,
    putqlluc = 0xb8, barrier = 0xc0, eieio = 0xc8, full_sync = 0xcc, getllar = 0xd0, sdcrz = 0x89
};

enum StopCode : uint32_t {
    stop_yield = 0x100, stop_group_exit = 0x101, stop_thread_exit = 0x102, stop_receive = 0x110,
    stop_try_receive = 0x111
};

constexpr uint32_t group_exit = 1, all_threads_exit = 2, terminated = 4; /* join causes */

constexpr uint64_t user_event_key = UINT64_C(0xffffffff53505501), run_event_key = UINT64_C(0xffffffff53505500);

uint32_t be32(const uint8_t *p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

bool tracing()
{
    static const bool on = std::getenv("PS3_VSH_SPU_TRACE") != nullptr;
    return on;
}

}

struct VshSpu::Image {
    struct Segment {
        uint32_t address;
        std::vector<uint8_t> data;
    };
    uint32_t entry{};
    std::vector<Segment> segments;
};

struct VshSpu::Thread final : SpuCore {
    Thread(VshSpu &system, Group &owner) : spu(system), group(owner) {}

    uint32_t read_channel(uint32_t channel) override;
    uint32_t channel_count(uint32_t channel) override;
    void write_channel(uint32_t channel, uint32_t value) override;
    bool stop(uint32_t code) override;
    bool event_pending() override { return poll_events() & event_mask; }

    void load();
    void start();
    void execute();
    void end();
    uint32_t poll_events();
    uint32_t decrementer_now() const;
    void write_signal(int which, uint32_t value);
    template <typename Ready> void wait(Ready ready);
    void wake();

    struct Transfer {
        uint32_t command, lsa, eal, size, tag;
    };
    void issue(const Transfer &transfer);
    void run_list(Transfer transfer);
    bool copy(uint32_t command, uint32_t lsa, uint32_t ea, uint32_t size);
    uint8_t *effective(uint32_t ea, uint32_t size, bool write);
    void atomic(uint32_t command, uint32_t lsa, uint32_t ea);
    void intr_mailbox(uint32_t value);
    void receive_event(bool blocking);
    void fault(const char *what, uint32_t ea, uint32_t size);

    VshSpu &spu;
    Group &group;
    uint32_t id{}, index{};
    std::string name;
    Image image;
    uint64_t arguments[4]{};
    /* The host thread stays between runs, as some groups run hundreds of times a second. */
    std::thread host;
    std::atomic<uint32_t> starts{};
    std::atomic<bool> quit{};
    bool alive{};
    uint32_t exit_status{};

    std::map<uint8_t, uint32_t> ports;                /* SPU port to event queue */
    std::vector<std::pair<uint32_t, uint32_t>> bound; /* spuq to event queue */
    uint64_t signal_config{};

    /* Channels that other threads write. */
    std::mutex mailbox;
    std::condition_variable arrived;
    std::deque<uint32_t> in_mbox;
    uint32_t signal[2]{};
    bool signal_full[2]{};

    std::deque<uint32_t> out_mbox;
    std::atomic<uint32_t> events{};
    uint32_t event_mask{};
    uint32_t decrementer{};
    Clock::time_point decrementer_start{Clock::now()};
    bool decrementer_armed{};

    Transfer staged{};
    uint32_t tag_mask{}, tag_stat{}, tag_update{};
    bool tag_ready{};
    uint32_t stall_stat{}, stalled_tags{};
    std::map<uint32_t, Transfer> stalled; /* rest of a stopped list, by tag */
    std::deque<Transfer> queued;          /* commands behind a stopped list */
    uint32_t atomic_stat{};
    bool atomic_ready{};

    bool reserved{};
    uint32_t reservation{};
    alignas(16) uint8_t reserved_line[line_size]{};
};

struct VshSpu::Group {
    uint32_t id{}, count{}, priority{}, type{};
    std::string name;
    std::vector<std::unique_ptr<Thread>> threads;
    uint32_t run_queue{};
    uint32_t running{};
    bool ended{};
    uint32_t cause{}, status{};
};

/* ---- One SPU thread ---- */

void VshSpu::Thread::load()
{
    std::memset(local_store, 0, sizeof local_store);
    for (const auto &segment : image.segments)
        std::memcpy(local_store + segment.address, segment.data.data(), segment.data.size());
    for (auto &reg : r)
        reg.d = SpuCore::Register::U64{};
    set_preferred(1, 0x3fff0);
    for (int i = 0; i < 4; ++i)
        r[3 + i].u64[1] = arguments[i];
    pc = image.entry;

    clear_stop();
    interrupts = false;
    exit_status = 0;
    in_mbox.clear();
    out_mbox.clear();
    signal_full[0] = signal_full[1] = false;
    events = 0;
    event_mask = 0;
    decrementer_armed = false;
    staged = {};
    tag_mask = tag_update = stall_stat = stalled_tags = 0;
    tag_ready = atomic_ready = reserved = false;
    stalled.clear();
    queued.clear();
}

void VshSpu::Thread::fault(const char *what, uint32_t ea, uint32_t size)
{
    std::fprintf(stderr, "[SPU] %s: %s at 0x%08" PRIx32 " (size 0x%" PRIx32 ") from 0x%05" PRIx32 "\n",
                 name.c_str(), what, ea, size, pc);
}

/* Blocks until ready() holds. Rechecks on its own, as PPU stores do not notify. */
template <typename Ready> void VshSpu::Thread::wait(Ready ready)
{
    auto pause = std::chrono::microseconds(20);
#ifdef _WIN32
    /* The shortest wait there is 1 ms, which is long for an SPU that only waits for a line of memory to change. */
    for (const auto until = Clock::now() + std::chrono::microseconds(60); Clock::now() < until;) {
        if (stop_requested() || ready())
            return;
        std::this_thread::yield();
    }
#endif
    while (!stop_requested() && !ready()) {
        std::unique_lock lock(mailbox);
        arrived.wait_for(lock, pause);
        pause = std::min(pause * 2, std::chrono::microseconds(500));
    }
}

void VshSpu::Thread::wake()
{
    { const std::lock_guard lock(mailbox); }
    arrived.notify_all();
}

uint32_t VshSpu::Thread::decrementer_now() const
{
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - decrementer_start).count();
    return decrementer - static_cast<uint32_t>(static_cast<unsigned __int128>(elapsed) * PS3_TIMEBASE_FREQUENCY / 1000000000);
}

uint32_t VshSpu::Thread::poll_events()
{
    if (reserved) {
        const uint8_t *line = guest_span_shared(spu.memory_, reservation, line_size, false);
        if (!line || std::memcmp(line, reserved_line, line_size)) {
            reserved = false;
            events |= event_reservation;
        }
    }
    if (decrementer_armed && static_cast<int32_t>(decrementer_now()) < 0) {
        decrementer_armed = false;
        events |= event_decrementer;
    }
    return events;
}

void VshSpu::Thread::write_signal(int which, uint32_t value)
{
    {
        const std::lock_guard lock(mailbox);
        signal[which] = signal_full[which] && signal_config >> which & 1 ? signal[which] | value : value;
        signal_full[which] = true;
        events |= which ? event_signal_2 : event_signal_1;
    }
    arrived.notify_all();
}

uint32_t VshSpu::Thread::read_channel(uint32_t channel)
{
    uint32_t value = 0;
    switch (channel) {
    case rd_event_stat:
        wait([&] { return (poll_events() & event_mask) != 0; });
        return events & event_mask;
    case rd_signal_1:
    case rd_signal_2: {
        const int which = channel == rd_signal_2;
        wait([&] {
            const std::lock_guard lock(mailbox);
            if (!signal_full[which])
                return false;
            value = signal[which];
            signal_full[which] = false;
            return true;
        });
        return value;
    }
    case rd_in_mbox:
        wait([&] {
            const std::lock_guard lock(mailbox);
            if (in_mbox.empty())
                return false;
            value = in_mbox.front();
            in_mbox.pop_front();
            return true;
        });
        return value;
    case rd_dec: return decrementer_now();
    case rd_event_mask: return event_mask;
    case mfc_rd_tag_mask: return tag_mask;
    case rd_machine_status: return interrupts;
    case rd_srr0: return srr0;
    case mfc_rd_tag_stat:
        if (!tag_ready)
            fault("tag status read without a request", 0, 0);
        tag_ready = false;
        return tag_stat;
    case mfc_rd_stall_stat: return std::exchange(stall_stat, 0);
    case mfc_rd_atomic_stat:
        atomic_ready = false;
        return atomic_stat;
    default:
        fault("read of an unknown channel", channel, 0);
        return 0;
    }
}

uint32_t VshSpu::Thread::channel_count(uint32_t channel)
{
    const std::lock_guard lock(mailbox);
    switch (channel) {
    case rd_event_stat: return (poll_events() & event_mask) != 0;
    case rd_signal_1: return signal_full[0];
    case rd_signal_2: return signal_full[1];
    case rd_in_mbox: return static_cast<uint32_t>(in_mbox.size());
    case wr_out_mbox: return out_mbox.empty();
    case mfc_rd_tag_stat: return tag_ready;
    case mfc_rd_stall_stat: return stall_stat != 0;
    case mfc_rd_atomic_stat: return atomic_ready;
    case mfc_command: return 16;
    default: return 1;
    }
}

void VshSpu::Thread::write_channel(uint32_t channel, uint32_t value)
{
    switch (channel) {
    case wr_event_mask: event_mask = value; break;
    case wr_event_ack: events &= ~value; break;
    case wr_dec:
        decrementer = value;
        decrementer_start = Clock::now();
        decrementer_armed = true;
        break;
    case wr_srr0: srr0 = value; break;
    case mfc_lsa: staged.lsa = value; break;
    case mfc_eah: break;
    case mfc_eal: staged.eal = value; break;
    case mfc_size: staged.size = value & 0x7fff; break;
    case mfc_tag: staged.tag = value & 31; break;
    case mfc_command:
        staged.command = value & 0xff;
        issue(staged);
        break;
    case mfc_wr_tag_mask: tag_mask = value; break;
    case mfc_wr_tag_update:
        /* Transfers finish at once, so only a stopped list holds a tag back. */
        tag_stat = tag_mask & ~stalled_tags;
        tag_ready = value == 0 || (value == 1 ? tag_stat != 0 : tag_stat == tag_mask);
        tag_update = value;
        break;
    case mfc_wr_stall_ack: {
        const auto at = stalled.find(value & 31);
        if (at == stalled.end())
            break;
        const Transfer rest = at->second;
        stalled.erase(at);
        stalled_tags &= ~(1u << rest.tag);
        run_list(rest);
        while (!(stalled_tags >> rest.tag & 1)) {
            const auto next = std::find_if(queued.begin(), queued.end(), [&](const Transfer &t) { return t.tag == rest.tag; });
            if (next == queued.end())
                break;
            const Transfer transfer = *next;
            queued.erase(next);
            issue(transfer);
        }
        if (tag_update && !tag_ready) {
            tag_stat = tag_mask & ~stalled_tags;
            tag_ready = tag_update == 1 ? tag_stat != 0 : tag_stat == tag_mask;
        }
        break;
    }
    case wr_out_mbox: {
        const std::lock_guard lock(mailbox);
        out_mbox.push_back(value);
        break;
    }
    case wr_out_intr_mbox: intr_mailbox(value); break;
    default:
        if (channel < 69 || channel > 71) /* performance monitor */
            fault("write of an unknown channel", channel, 0);
    }
}

uint8_t *VshSpu::Thread::effective(uint32_t ea, uint32_t size, bool write)
{
    if (ea < group_window)
        return guest_span_shared(spu.memory_, ea, size, write);
    const uint32_t which = (ea - group_window) / window_stride, offset = ea % window_stride;
    for (const auto &peer : group.threads)
        if (peer->index == which && offset < local_store_size && size <= local_store_size - offset)
            return peer->local_store + offset;
    return nullptr;
}

bool VshSpu::Thread::copy(uint32_t command, uint32_t lsa, uint32_t ea, uint32_t size)
{
    if (!size)
        return true;
    const bool to_memory = command & put;
    lsa &= local_store_size - 1;
    if (to_memory && size == 4 && ea >= group_window)
        for (int which = 0; which < 2; ++which)
            if (ea % window_stride == signal_window[which])
                for (const auto &peer : group.threads)
                    if (peer->index == (ea - group_window) / window_stride) {
                        peer->write_signal(which, be32(local_store + lsa));
                        return true;
                    }
    uint8_t *memory = effective(ea, size, to_memory);
    if (!memory || size > local_store_size - lsa) {
        fault(to_memory ? "bad put" : "bad get", ea, size);
        return false;
    }
    if (to_memory) {
        std::memmove(memory, local_store + lsa, size);
        if (ea >= group_window)
            for (const auto &peer : group.threads)
                if (peer->index == (ea - group_window) / window_stride)
                    peer->written(ea % window_stride, size);
    } else {
        std::memmove(local_store + lsa, memory, size);
        written(lsa, size);
    }
    return true;
}

void VshSpu::Thread::run_list(Transfer transfer)
{
    /* eal holds the local address of the next element, size the bytes of list left. */
    while (transfer.size >= 8) {
        const uint8_t *element = local_store + (transfer.eal & (local_store_size - 8));
        const uint32_t head = be32(element), ea = be32(element + 4), size = head & 0x7fff;
        transfer.eal += 8;
        transfer.size -= 8;
        if (!copy(transfer.command, (transfer.lsa & ~15u) | (ea & 15), ea, size))
            return;
        if (size)
            transfer.lsa = ((transfer.lsa & ~15u) + (ea & 15) + size + 15) & ~15u;
        if (head >> 31) {
            stalled[transfer.tag] = transfer;
            stalled_tags |= 1u << transfer.tag;
            stall_stat |= 1u << transfer.tag;
            events |= event_stall;
            return;
        }
    }
}

void VshSpu::Thread::issue(const Transfer &transfer)
{
    const uint32_t command = transfer.command;
    if (command >= putlluc && command != barrier && command != eieio && command != full_sync) {
        atomic(command, transfer.lsa, transfer.eal);
        return;
    }
    if (stalled_tags >> transfer.tag & 1) {
        queued.push_back(transfer);
        return;
    }
    switch (command) {
    case barrier:
    case eieio:
    case full_sync:
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return;
    case sdcrz:
        if (uint8_t *line = effective(transfer.eal & ~(line_size - 1), line_size, true))
            std::memset(line, 0, line_size);
        return;
    default: break;
    }
    if (command == send_signal || command == send_signal + 1 || command == send_signal + 2) {
        copy(put, transfer.lsa, transfer.eal, 4);
        return;
    }
    if (!(command & (put | get)) || command & 0x80) {
        fault("unknown DMA command", command, transfer.size);
        return;
    }
    if (command & order_bits)
        std::atomic_thread_fence(std::memory_order_seq_cst);
    if (command & list_bit)
        run_list(transfer);
    else
        copy(command, transfer.lsa, transfer.eal, transfer.size);
}

void VshSpu::Thread::atomic(uint32_t command, uint32_t lsa, uint32_t ea)
{
    lsa &= local_store_size - line_size;
    ea &= ~(line_size - 1);
    atomic_ready = command != putqlluc;
    uint8_t *line = guest_span_shared(spu.memory_, ea, line_size, command != getllar);
    if (!line) {
        fault("bad atomic", ea, line_size);
        return;
    }
    struct LineGuard {
        uint32_t ea;
        explicit LineGuard(uint32_t address) : ea(address) { guest_line_lock(ea); }
        ~LineGuard() { guest_line_unlock(ea); }
    };
    switch (command) {
    case getllar: {
        {
            const LineGuard lock(ea);
            std::memcpy(reserved_line, line, line_size);
        }
        std::memcpy(local_store + lsa, reserved_line, line_size);
        written(lsa, line_size);
        reserved = true;
        reservation = ea;
        atomic_stat = 4;
        return;
    }
    case putllc: {
        atomic_stat = 1;
        const bool held = std::exchange(reserved, false);
        if (!held || reservation != ea || std::memcmp(line, reserved_line, line_size)) {
            if (held)
                events |= event_reservation;
            return;
        }
        /* Synchronizes per 128-byte cache line with both other SPUs and PPU stwcx./stdcx. */
        const LineGuard lock(ea);
        if (std::memcmp(line, reserved_line, line_size)) {
            events |= event_reservation;
            return;
        }
        std::memcpy(line, local_store + lsa, line_size);
        atomic_stat = 0;
        break;
    }
    case putlluc:
    case putqlluc: {
        const LineGuard lock(ea);
        std::memcpy(line, local_store + lsa, line_size);
        if (reservation == ea)
            reserved = false;
        atomic_stat = 2;
        break;
    }
    default:
        fault("unknown atomic command", command, line_size);
        return;
    }
}

/* sys_spu_thread_send_event and the event flag calls: the top byte of the value picks one. */
void VshSpu::Thread::intr_mailbox(uint32_t value)
{
    uint32_t data = 0;
    {
        const std::lock_guard lock(mailbox);
        if (!out_mbox.empty()) {
            data = out_mbox.front();
            out_mbox.pop_front();
        }
    }
    const uint32_t code = value >> 24, low = value & 0xffffff;
    uint32_t result = cell_enotconn;
    {
        const std::lock_guard execution(spu.execution_);
        if (code < 128) {
            const uint8_t port = code & 63;
            const auto at = ports.find(port);
            if (at != ports.end())
                result = spu.host_.send_event(at->second, {user_event_key, id, static_cast<uint64_t>(port) << 32 | low, data});
        } else {
            result = spu.host_.set_event_flag(data, UINT64_C(1) << (low & 63));
        }
    }
    if (tracing())
        std::printf("[SPU] %s: interrupt mailbox 0x%08" PRIx32 ", data 0x%08" PRIx32 " -> 0x%" PRIx32 "\n", name.c_str(),
                    value, data, result);
    if (code < 64 || code == 128) {
        const std::lock_guard lock(mailbox);
        in_mbox.assign(1, result);
    }
}

void VshSpu::Thread::receive_event(bool blocking)
{
    uint32_t spuq = 0;
    {
        const std::lock_guard lock(mailbox);
        if (!out_mbox.empty()) {
            spuq = out_mbox.front();
            out_mbox.pop_front();
        }
    }
    std::unique_lock execution(spu.execution_);
    const auto at = std::find_if(bound.begin(), bound.end(), [&](const auto &pair) { return pair.first == spuq; });
    std::vector<uint32_t> reply;
    if (at == bound.end()) {
        reply = {cell_einval};
    } else {
        const uint32_t queue = at->second;
        SpuHost::Event event{};
        bool got = spu.host_.take_event(queue, event);
        while (!got && blocking && !stop_requested()) {
            spu.host_.wait_change(execution, std::chrono::milliseconds(2));
            got = spu.host_.take_event(queue, event);
        }
        if (got)
            reply = {0, static_cast<uint32_t>(event.data1), static_cast<uint32_t>(event.data2),
                     static_cast<uint32_t>(event.data3)};
        else
            reply = {cell_ebusy};
    }
    const std::lock_guard lock(mailbox);
    in_mbox.assign(reply.begin(), reply.end());
}

bool VshSpu::Thread::stop(uint32_t code)
{
    switch (code) {
    case stop_yield:
        std::this_thread::yield();
        return true;
    case stop_receive:
    case stop_try_receive:
        receive_event(code == stop_receive);
        return !stop_requested();
    case stop_group_exit:
    case stop_thread_exit: {
        uint32_t value = 0;
        {
            const std::lock_guard lock(mailbox);
            if (!out_mbox.empty()) {
                value = out_mbox.front();
                out_mbox.pop_front();
            }
        }
        exit_status = value;
        if (code == stop_group_exit) {
            const std::lock_guard execution(spu.execution_);
            spu.stop_group(group, group_exit, value);
        }
        return false;
    }
    default:
        fault("unknown stop code", code, 0);
        return false;
    }
}

void VshSpu::Thread::start()
{
    if (!host.joinable())
        host = std::thread([this] {
            spu.host_.enter_thread();
            set_host_priority(static_cast<int32_t>(group.priority));
            processor_use::name("SPU " + name);
            for (uint32_t seen = 0;; ++seen) {
                starts.wait(seen);
                if (quit)
                    return;
                execute();
            }
        });
    ++starts;
    starts.notify_one();
}

/* The thread does not run any more, or was told to stop. Without the execution lock. */
void VshSpu::Thread::end()
{
    if (!host.joinable())
        return;
    quit = true;
    ++starts;
    starts.notify_one();
    host.join();
}

void VshSpu::Thread::execute()
{
    run();
    const std::lock_guard execution(spu.execution_);
    alive = false;
    if (tracing())
        std::printf("[SPU] %s left at 0x%05" PRIx32 ", status 0x%" PRIx32 "\n", name.c_str(), pc, exit_status);
    if (!--group.running) {
        if (!group.cause)
            group.cause = all_threads_exit;
        group.ended = true;
        spu.host_.notify_change();
    }
}

/* ---- LV2 ---- */

VshSpu::VshSpu(guest_image *memory, ExecutionLock &execution, SpuHost &host)
    : memory_(memory), execution_(execution), host_(host)
{
}

VshSpu::~VshSpu()
{
    for (auto &[id, group] : groups_)
        for (auto &thread : group->threads) {
            thread->request_stop();
            thread->wake();
            thread->end();
        }
}

bool VshSpu::running() const
{
    return std::any_of(groups_.begin(), groups_.end(), [](const auto &entry) { return entry.second->running != 0; });
}

VshSpu::Group *VshSpu::find_group(uint64_t id)
{
    const auto at = groups_.find(static_cast<uint32_t>(id));
    return at == groups_.end() ? nullptr : at->second.get();
}

VshSpu::Thread *VshSpu::find_thread(uint64_t id)
{
    const auto at = threads_.find(static_cast<uint32_t>(id));
    return at == threads_.end() ? nullptr : at->second;
}

/* The threads of an ended group no longer need the execution lock. */
void VshSpu::reap(Group &group)
{
    execution_.unlock();
    for (auto &thread : group.threads)
        thread->end();
    execution_.lock();
}

void VshSpu::stop_group(Group &group, uint32_t cause, uint32_t status)
{
    if (group.cause)
        return;
    group.cause = cause;
    group.status = status;
    for (auto &thread : group.threads) {
        thread->request_stop();
        thread->wake();
    }
    host_.notify_change();
}

uint32_t VshSpu::try_join(uint32_t id, Join &result)
{
    Group *group = find_group(id);
    if (!group)
        return cell_esrch;
    if (!group->ended)
        return cell_ebusy;
    result = {group->cause, group->status};
    group->ended = false;
    group->cause = 0;
    return 0;
}

uint32_t VshSpu::create_group(const uint64_t args[8])
{
    /* id, thread count, priority, attributes {name size, name, type, container} */
    const uint32_t count = static_cast<uint32_t>(args[1]), attributes = static_cast<uint32_t>(args[3]);
    if (!guest_span(memory_, args[0], 4, true) || !guest_span(memory_, attributes, 12, false))
        return cell_efault;
    if (!count || count > 256)
        return cell_einval;
    auto group = std::make_unique<Group>();
    group->id = next_group_;
    next_group_ += 0x100;
    group->count = count;
    group->priority = static_cast<uint32_t>(args[2]);
    group->type = static_cast<uint32_t>(guest_read(memory_, attributes + 8, 4));
    const uint32_t length = static_cast<uint32_t>(guest_read(memory_, attributes, 4));
    if (length && length < 128)
        if (const uint8_t *text = guest_span(memory_, guest_read(memory_, attributes + 4, 4), length, false))
            group->name.assign(reinterpret_cast<const char *>(text), strnlen(reinterpret_cast<const char *>(text), length));
    guest_write(memory_, args[0], 4, group->id);
    std::printf("LV2 170 created SPU group 0x%08" PRIx32 " (%s), %" PRIu32 " threads, priority %" PRIu32 "\n", group->id,
                group->name.c_str(), count, group->priority);
    groups_.emplace(group->id, std::move(group));
    return 0;
}

uint32_t VshSpu::import_image(const uint64_t args[8])
{
    /* image, ELF address, size */
    const uint8_t *elf = guest_span(memory_, args[1], static_cast<size_t>(args[2]), false);
    const uint32_t size = static_cast<uint32_t>(args[2]);
    if (!elf || !guest_span(memory_, args[0], 16, true))
        return cell_efault;
    if (size < 52 || std::memcmp(elf, "\x7f" "ELF\x01\x02", 6))
        return cell_enoexec;
    Image image;
    image.entry = be32(elf + 24);
    const uint32_t headers = be32(elf + 28), step = be32(elf + 40) & 0xffff, count = be32(elf + 44) >> 16;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t at = headers + static_cast<uint64_t>(i) * step;
        if (at + 32 > size)
            return cell_enoexec;
        const uint8_t *header = elf + at;
        const uint32_t offset = be32(header + 4), address = be32(header + 8), bytes = be32(header + 16), total = be32(header + 20);
        if (be32(header) != 1 || !total)
            continue;
        if (bytes > total || offset > size || bytes > size - offset || total > SpuCore::local_store_size
            || address > SpuCore::local_store_size - total)
            return cell_enoexec;
        Image::Segment segment{address, std::vector<uint8_t>(total)};
        std::memcpy(segment.data.data(), elf + offset, bytes);
        image.segments.push_back(std::move(segment));
    }
    const uint32_t id = next_image_;
    next_image_ += 0x100;
    guest_write(memory_, args[0], 4, 1);
    guest_write(memory_, args[0] + 4, 4, id);
    guest_write(memory_, args[0] + 8, 4, 0);
    guest_write(memory_, args[0] + 12, 4, image.segments.size());
    std::printf("LV2 157 imported SPU image 0x%08" PRIx32 " from 0x%08" PRIx64 ", entry 0x%" PRIx32 "\n", id, args[1], image.entry);
    images_.emplace(id, std::move(image));
    return 0;
}

uint32_t VshSpu::create_thread(const uint64_t args[8])
{
    /* id, group, index, image, attributes {name, name size, option}, four 64-bit arguments */
    Group *group = find_group(args[1]);
    if (!group)
        return cell_esrch;
    const uint32_t index = static_cast<uint32_t>(args[2]), source = static_cast<uint32_t>(args[3]);
    if (index >= 256)
        return cell_einval;
    /* The number is a label. It doesn't have to be below the thread count. */
    if (group->threads.size() == group->count
        || std::any_of(group->threads.begin(), group->threads.end(), [&](const auto &t) { return t->index == index; }))
        return cell_ebusy;
    if (!guest_span(memory_, args[0], 4, true) || !guest_span(memory_, source, 16, false)
        || !guest_span(memory_, args[4], 12, false) || !guest_span(memory_, args[5], 32, false))
        return cell_efault;

    auto thread = std::make_unique<Thread>(*this, *group);
    const uint32_t type = static_cast<uint32_t>(guest_read(memory_, source, 4));
    const uint32_t entry = static_cast<uint32_t>(guest_read(memory_, source + 4, 4));
    if (type == 1) {
        const auto at = images_.find(entry);
        if (at == images_.end())
            return cell_esrch;
        thread->image = at->second;
    } else {
        thread->image.entry = entry;
        const uint32_t segments = static_cast<uint32_t>(guest_read(memory_, source + 8, 4));
        const uint32_t count = static_cast<uint32_t>(guest_read(memory_, source + 12, 4));
        if (count > 32 || !guest_span(memory_, segments, static_cast<size_t>(count) * 24, false))
            return cell_efault;
        for (uint32_t i = 0; i < count; ++i) {
            /* type, address, size, then a 64-bit union: source address or fill value */
            const uint32_t at = segments + i * 24;
            const uint32_t kind = static_cast<uint32_t>(guest_read(memory_, at, 4));
            const uint32_t address = static_cast<uint32_t>(guest_read(memory_, at + 4, 4));
            const uint32_t size = static_cast<uint32_t>(guest_read(memory_, at + 8, 4));
            const uint32_t data = static_cast<uint32_t>(guest_read(memory_, at + 16, 4));
            if (kind == 4)
                continue;
            if (size > SpuCore::local_store_size || address > SpuCore::local_store_size - size)
                return cell_einval;
            Image::Segment segment{address, std::vector<uint8_t>(size)};
            if (kind == 1) {
                const uint8_t *bytes = guest_span(memory_, data, size, false);
                if (!bytes)
                    return cell_efault;
                std::memcpy(segment.data.data(), bytes, size);
            } else {
                for (uint32_t b = 0; b < size; ++b)
                    segment.data[b] = static_cast<uint8_t>(data >> (24 - (b & 3) * 8));
            }
            thread->image.segments.push_back(std::move(segment));
        }
    }
    for (uint32_t i = 0; i < 4; ++i)
        thread->arguments[i] = guest_read(memory_, args[5] + i * 8, 8);
    thread->id = next_thread_;
    next_thread_ += 0x100;
    thread->index = index;
    thread->name = group->name + '[' + std::to_string(index) + ']';
    guest_write(memory_, args[0], 4, thread->id);
    std::printf("LV2 172 created SPU thread 0x%08" PRIx32 " (%s), entry 0x%05" PRIx32 "\n", thread->id, thread->name.c_str(),
                thread->image.entry);
    threads_.emplace(thread->id, thread.get());
    group->threads.push_back(std::move(thread));
    return 0;
}

uint32_t VshSpu::start_group(uint32_t id)
{
    Group *group = find_group(id);
    if (!group)
        return cell_esrch;
    if (group->running || group->threads.size() != group->count)
        return cell_estat;
    if (lv2_boot_logs(173))
        std::printf("LV2 173 starting SPU group 0x%08" PRIx32 " (%s)\n", id, group->name.c_str());
    group->cause = group->status = 0;
    group->ended = false;
    group->running = group->count;
    for (auto &thread : group->threads)
        thread->load();
    for (auto &thread : group->threads) {
        thread->alive = true;
        thread->start();
    }
    if (group->run_queue)
        host_.send_event(group->run_queue, {run_event_key, id, 0, 0});
    return 0;
}

bool VshSpu::handles(uint64_t number)
{
    return (number >= 156 && number <= 159) || (number >= 165 && number <= 194 && number != 178)
        || (number >= 248 && number <= 254);
}

uint32_t VshSpu::call(uint64_t pc_, uint64_t number, const uint64_t args[8])
{
    const auto trace = [&](const char *name) {
        if (lv2_boot_logs(number))
            std::printf("0x%08" PRIx64 " LV2 %" PRIu64 " %s (0x%" PRIx64 ", 0x%" PRIx64 ", 0x%" PRIx64 ", 0x%" PRIx64 ")\n", pc_,
                    number, name, args[0], args[1], args[2], args[3]);
    };
    switch (number) {
    case 156:
        trace("sys_spu_image_open");
        return cell_enoent;
    case 157: return import_image(args);
    case 158:
        if (guest_span(memory_, args[0], 16, false) && guest_read(memory_, args[0], 4) == 1)
            images_.erase(static_cast<uint32_t>(guest_read(memory_, args[0] + 4, 4)));
        return 0;
    case 165: {
        const Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        if (thread->alive)
            return cell_estat;
        if (!guest_span(memory_, args[1], 4, true))
            return cell_efault;
        guest_write(memory_, args[1], 4, thread->exit_status);
        return 0;
    }
    case 166: {
        Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        if (!guest_span(memory_, args[1], 32, false))
            return cell_efault;
        for (uint32_t i = 0; i < 4; ++i)
            thread->arguments[i] = guest_read(memory_, args[1] + i * 8, 8);
        return 0;
    }
    case 169: return 0;
    case 170: return create_group(args);
    case 171: {
        Group *group = find_group(args[0]);
        if (!group)
            return cell_esrch;
        if (group->running)
            return cell_ebusy;
        reap(*group);
        for (const auto &thread : group->threads)
            threads_.erase(thread->id);
        groups_.erase(static_cast<uint32_t>(args[0]));
        return 0;
    }
    case 172: return create_thread(args);
    case 173: return start_group(static_cast<uint32_t>(args[0]));
    case 177: {
        Group *group = find_group(args[0]);
        if (!group)
            return cell_esrch;
        if (!group->running)
            return cell_estat;
        stop_group(*group, terminated, static_cast<uint32_t>(args[1]));
        return 0;
    }
    case 179:
    case 180: {
        Group *group = find_group(args[0]);
        if (!group)
            return cell_esrch;
        if (number == 179) {
            group->priority = static_cast<uint32_t>(args[1]);
            return 0;
        }
        if (!guest_span(memory_, args[1], 4, true))
            return cell_efault;
        guest_write(memory_, args[1], 4, group->priority);
        return 0;
    }
    case 181:
    case 182: {
        /* thread, local address, value or its address, size */
        Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        const uint32_t address = static_cast<uint32_t>(args[1]), size = static_cast<uint32_t>(args[3]);
        if ((size != 1 && size != 2 && size != 4 && size != 8) || address % size || address > SpuCore::local_store_size - size)
            return cell_einval;
        if (!thread->alive)
            return cell_estat;
        uint64_t value = args[2];
        if (number == 181) {
            for (uint32_t i = 0; i < size; ++i)
                thread->local_store[address + i] = static_cast<uint8_t>(value >> (size - 1 - i) * 8);
            thread->written(address, size);
            return 0;
        }
        if (!guest_span(memory_, args[2], 8, true))
            return cell_efault;
        value = 0;
        for (uint32_t i = 0; i < size; ++i)
            value = value << 8 | thread->local_store[address + i];
        guest_write(memory_, args[2], 8, value);
        return 0;
    }
    case 184: {
        Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        if (args[1] > 1)
            return cell_einval;
        thread->write_signal(static_cast<int>(args[1]), static_cast<uint32_t>(args[2]));
        return 0;
    }
    case 185:
    case 186: {
        Group *group = find_group(args[0]);
        if (!group)
            return cell_esrch;
        const uint32_t type = static_cast<uint32_t>(number == 185 ? args[2] : args[1]);
        if (type == 1) /* the other two report exceptions and system modules, which never happen here */
            group->run_queue = number == 185 ? static_cast<uint32_t>(args[1]) : 0;
        return 0;
    }
    case 187:
    case 188: {
        Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        if (number == 187) {
            if (args[1] > 3)
                return cell_einval;
            thread->signal_config = args[1];
            return 0;
        }
        if (!guest_span(memory_, args[1], 8, true))
            return cell_efault;
        guest_write(memory_, args[1], 8, thread->signal_config);
        return 0;
    }
    case 190: {
        Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        {
            const std::lock_guard lock(thread->mailbox);
            if (thread->in_mbox.size() >= 4)
                thread->in_mbox.back() = static_cast<uint32_t>(args[1]);
            else
                thread->in_mbox.push_back(static_cast<uint32_t>(args[1]));
        }
        thread->events |= event_mailbox;
        thread->arrived.notify_all();
        return 0;
    }
    case 191: {
        /* thread, queue, event type, SPU port */
        Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        if (args[2] != 1 || args[3] > 63)
            return cell_einval;
        return thread->ports.emplace(static_cast<uint8_t>(args[3]), static_cast<uint32_t>(args[1])).second ? 0 : cell_eisconn;
    }
    case 192: {
        Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        return thread->ports.erase(static_cast<uint8_t>(args[2])) ? 0 : cell_enotconn;
    }
    case 193: {
        Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        thread->bound.emplace_back(static_cast<uint32_t>(args[2]), static_cast<uint32_t>(args[1]));
        return 0;
    }
    case 194: {
        Thread *thread = find_thread(args[0]);
        if (!thread)
            return cell_esrch;
        const uint32_t spuq = static_cast<uint32_t>(args[1]);
        return std::erase_if(thread->bound, [&](const auto &pair) { return pair.first == spuq; }) ? 0 : cell_esrch;
    }
    case 251: {
        /* group, queue, allowed ports, where to report the port that every thread had free */
        Group *group = find_group(args[0]);
        if (!group)
            return cell_esrch;
        if (!guest_span(memory_, args[3], 1, true))
            return cell_efault;
        for (uint8_t port = 0; port < 64; ++port) {
            if (!(args[2] >> port & 1)
                || std::any_of(group->threads.begin(), group->threads.end(),
                               [&](const auto &t) { return t->ports.count(port) != 0; }))
                continue;
            for (auto &thread : group->threads)
                thread->ports[port] = static_cast<uint32_t>(args[1]);
            guest_write(memory_, args[3], 1, port);
            return 0;
        }
        return cell_eisconn;
    }
    case 252: {
        Group *group = find_group(args[0]);
        if (!group)
            return cell_esrch;
        for (auto &thread : group->threads)
            thread->ports.erase(static_cast<uint8_t>(args[1]));
        return 0;
    }
    case 174:
    case 175:
    case 176:
    case 248:
    case 250:
        /* Every group has its own host threads, so scheduling hints have nothing to do. */
        trace("SPU group scheduling");
        return 0;
    default:
        trace("unknown SPU call");
        return cell_enosys;
    }
}

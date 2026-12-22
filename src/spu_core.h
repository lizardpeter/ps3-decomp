#ifndef PS3_SPU_CORE_H
#define PS3_SPU_CORE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#pragma GCC diagnostic ignored "-Wpsabi" /* Vectors never cross a library boundary */

struct SpuNative;

/* A Cell SPU: 128 registers, 256 KB of local store and the instruction set.
 * Channels and stop instructions go to the derived class. */
class SpuCore {
public:
    static constexpr uint32_t local_store_size = 0x40000;

    /* Registers are byte-reversed: the preferred word is lane 3, and shifting a
     * register left moves bytes towards lane 3. Element arithmetic is native. */
    union alignas(16) Register {
        uint8_t u8[16];
        uint16_t u16[8];
        uint32_t u32[4];
        uint64_t u64[2];
        float f32[4];
        double f64[2];
        typedef uint8_t U8 __attribute__((vector_size(16)));
        typedef int8_t S8 __attribute__((vector_size(16)));
        typedef uint16_t U16 __attribute__((vector_size(16)));
        typedef int16_t S16 __attribute__((vector_size(16)));
        typedef uint32_t U32 __attribute__((vector_size(16)));
        typedef int32_t S32 __attribute__((vector_size(16)));
        typedef uint64_t U64 __attribute__((vector_size(16)));
        typedef int64_t S64 __attribute__((vector_size(16)));
        typedef float F32 __attribute__((vector_size(16)));
        typedef double F64 __attribute__((vector_size(16)));
        U8 b;
        S8 sb;
        U16 h;
        S16 sh;
        U32 w;
        S32 sw;
        U64 d;
        S64 sd;
        F32 f;
        F64 df;
    };

    SpuCore();
    virtual ~SpuCore() = default;

    /* Programs that were translated ahead of time, up to a null pointer. Set this before any run(). */
    static void set_programs(const SpuNative *const *programs);

    /* Runs from pc until stop() returns false or a stop is requested. Code that matches a translated program
     * runs natively, and anything else is interpreted. */
    void run();

    uint32_t preferred(int index) const { return r[index].u32[3]; }
    void set_preferred(int index, uint32_t value);
    uint32_t fetch(uint32_t address) const;

    /* Any thread: leave run() at the next branch. */
    void request_stop();

    alignas(16) Register r[128]{};
    alignas(16) uint8_t local_store[local_store_size]{};
    uint32_t pc{};
    uint32_t srr0{};
    bool interrupts{};

    /* Any thread: local store was written from outside, so the code that runs may have been replaced. */
    void written(uint32_t address, uint32_t size);

    /* For translated programs. */
    bool attention() const { return attention_.load(std::memory_order_relaxed) != 0; }
    bool stop_requested() const { return attention_.load(std::memory_order_relaxed) & stop_bit; }
    virtual uint32_t read_channel(uint32_t channel) = 0;
    virtual uint32_t channel_count(uint32_t channel) = 0;
    virtual void write_channel(uint32_t channel, uint32_t value) = 0;

protected:
    void clear_stop();
    /* pc is the address of the stop. Returns false to leave run(). */
    virtual bool stop(uint32_t code) = 0;
    virtual bool event_pending() = 0;

private:
    struct Decoded;
    static constexpr uint32_t stop_bit = 1, interrupt_bit = 2, code_bit = 4;
    void enable_interrupts(bool enable);
    std::unique_ptr<Decoded[], void (*)(Decoded *)> decoded_;
    std::atomic<uint32_t> attention_{};
    /* The code of the program that runs natively: first and last address in the low and high half. */
    std::atomic<uint64_t> native_code_{};
};

#endif

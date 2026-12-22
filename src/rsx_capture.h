#ifndef PS3_RSX_CAPTURE_H
#define PS3_RSX_CAPTURE_H

#include "rsx_state.h"

#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <vector>

namespace rsx {

/* Records one frame: the state and guest memory it starts from, its methods, and what
 * the CPU and SPUs write meanwhile. tests/rsx_replay.cpp plays it back. */
class Capture {
public:
    static constexpr char magic[8] = {'R', 'S', 'X', 'C', 'A', 'P', '1', 0};
    static constexpr uint32_t page = 4096;
    enum Tag : uint32_t { region = 1, memory, method, flip };

    /* Everything a State holds besides memory. */
    struct Header {
        char magic[8];
        uint32_t regs[0x10000 / 4];
        VertexState vertex;
        float immediate[16][4];
        uint32_t program_load, constant_load, constant_words;
        uint32_t map_count, map[32][3];
        uint32_t display_w, display_h, display_pitch[8], display_offset[8];
    };

    static std::unique_ptr<Capture> open(const char *path, const State &state, const uint32_t load[3]);
    ~Capture();

    /* Call around every method. Guest changes made in between belong to the renderer. */
    void before(const State &state, uint32_t m, uint32_t arg);
    void after(const State &state, uint32_t m, uint32_t arg);
    void end(uint32_t buffer);

private:
    explicit Capture(std::FILE *file) : file_(file) {}
    static bool touches_memory(uint32_t m, uint32_t arg);
    void sync(const State &state, bool record);
    void put(uint32_t value) { std::fwrite(&value, 4, 1, file_); }

    std::FILE *file_;
    std::map<uint32_t, std::vector<uint8_t>> shadow_;
};

}

#endif

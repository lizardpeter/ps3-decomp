/* Plays back a frame that PS3_VSH_RSX_CAPTURE recorded.
 *
 *   rsx-replay [--vulkan | --compare | --compare-draws] [--repeat N] FRAME.rsxcap [OUTPUT.ppm]
 *
 * --compare draws the frame with both renderers and fails when they differ. --compare-draws
 * does so for every draw by itself. Build it with:
 *
 *   c++ -std=gnu++20 -O3 -march=native -Wno-psabi -pthread -DPS3_VSH_VULKAN -Isrc tests/rsx_replay.cpp \
 *       src/vsh_rsx.cpp src/rsx_*.cpp -x c src/guest_image.c -ldl -o work/rsx-replay
 */
#include "guest_fault.h"
#include "rsx_registers.h"
#include "vsh_rsx.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

struct Frame {
    std::unique_ptr<rsx::Capture::Header> header{new rsx::Capture::Header};
    std::vector<uint32_t> records; /* everything after the header */
    bool read(const char *path)
    {
        std::FILE *file = std::fopen(path, "rb");
        if (!file)
            return false;
        bool good = std::fread(header.get(), sizeof *header, 1, file) == 1
            && !std::memcmp(header->magic, rsx::Capture::magic, sizeof header->magic);
        if (good) {
            const long from = std::ftell(file);
            std::fseek(file, 0, SEEK_END);
            records.resize(static_cast<size_t>(std::ftell(file) - from) / 4);
            std::fseek(file, from, SEEK_SET);
            good = std::fread(records.data(), 4, records.size(), file) == records.size();
        }
        std::fclose(file);
        return good;
    }
};

struct Machine {
    guest_image memory{};
    std::unique_ptr<lv2_boot> lv2{std::make_unique<lv2_boot>()};
    VshRsx rsx;
    double seconds{};

    explicit Machine(const rsx::Capture::Header &h)
    {
        lv2->rsx_iomap_count = h.map_count;
        for (uint32_t i = 0; i < h.map_count; ++i) {
            lv2->rsx_iomap[i].io = h.map[i][0];
            lv2->rsx_iomap[i].ea = h.map[i][1];
            lv2->rsx_iomap[i].size = h.map[i][2];
        }
        lv2->rsx_display_w = h.display_w;
        lv2->rsx_display_h = h.display_h;
        std::memcpy(lv2->rsx_display_pitch, h.display_pitch, sizeof h.display_pitch);
        std::memcpy(lv2->rsx_display_offset, h.display_offset, sizeof h.display_offset);
        rsx.load(h);
    }
    ~Machine() { guest_release(&memory); }
    template <typename Function>
    void timed(Function function)
    {
        const auto began = std::chrono::steady_clock::now();
        function();
        seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    }
};

/* Calls each(m, arg) for every method and flipped(buffer) at the end. Memory goes to every machine. */
template <typename Method, typename Flip>
void walk(const Frame &frame, std::initializer_list<Machine *> machines, Method each, Flip flipped)
{
    for (size_t at = 0; at < frame.records.size();) {
        const uint32_t *r = &frame.records[at];
        switch (r[0]) {
        case rsx::Capture::region:
            for (Machine *machine : machines) {
                guest_map(&machine->memory, r[1], r[2], true);
                watch_guest_faults(&machine->memory);
            }
            at += 3;
            break;
        case rsx::Capture::memory:
            for (Machine *machine : machines)
                if (uint8_t *page = guest_span(&machine->memory, r[1], rsx::Capture::page, true))
                    std::memcpy(page, r + 2, rsx::Capture::page);
            at += 2 + rsx::Capture::page / 4;
            break;
        case rsx::Capture::method:
            each(r[1], r[2]);
            at += 3;
            break;
        default:
            flipped(r[1]);
            at += 2;
        }
    }
}

bool save(const char *path, const VshRsx &rsx)
{
    std::FILE *out = std::fopen(path, "wb");
    if (!out)
        return false;
    std::fprintf(out, "P6\n%u %u\n255\n", rsx.fb_w, rsx.fb_h);
    for (uint32_t i = 0; i < rsx.fb_w * rsx.fb_h; ++i)
        for (int shift = 16; shift >= 0; shift -= 8)
            std::fputc(static_cast<int>(rsx.fb[i] >> shift & 255), out);
    return !std::fclose(out);
}

/* Differences in 1/255 steps. */
struct Difference {
    uint32_t largest{};
    double total{};
    size_t count{}, over{}; /* channels, and those more than two steps apart */
    void add(double a, double b)
    {
        double d = std::fabs(a - b);
        if (std::isnan(a) && std::isnan(b))
            d = 0;
        else if (!(d < 1e6))
            d = 1e6;
        largest = std::max(largest, static_cast<uint32_t>(d + 0.5));
        total += d;
        ++count;
        over += d > 2.5;
    }
    void print(const char *name) const
    {
        std::printf("%s: largest difference %u, mean %.4f, %.4f%% over 2\n", name, largest,
                    count ? total / static_cast<double>(count) : 0,
                    count ? 100.0 * static_cast<double>(over) / static_cast<double>(count) : 0);
    }
};

/* Gives both renderers the same memory before every draw, so an error shows up in the draw that makes it. */
uint32_t compare_draws(const Frame &frame)
{
    using namespace rsx::registers;
    Machine software(*frame.header), vulkan(*frame.header);
    if (!vulkan.rsx.use_vulkan(nullptr))
        return 1;
    std::vector<uint32_t> regs(frame.header->regs, frame.header->regs + 0x4000);
    uint32_t draws = 0;
    walk(frame, {&software, &vulkan}, [&](uint32_t m, uint32_t arg) {
        const bool draws_now = (m == begin_end && !arg) || m == clear_surface;
        if (draws_now) {
            vulkan.rsx.vulkan()->sync(&vulkan.memory);
            for (size_t i = 0; i < software.memory.count; ++i)
                std::memcpy(vulkan.memory.regions[i].data, software.memory.regions[i].data, software.memory.regions[i].size);
        }
        software.rsx.method(&software.memory, software.lv2.get(), m, arg);
        vulkan.rsx.method(&vulkan.memory, vulkan.lv2.get(), m, arg);
        if (draws_now) {
            vulkan.rsx.vulkan()->sync(&vulkan.memory);
            const uint32_t format = regs[surface_format / 4] & 31, bytes = format == 11 ? 8 : format == 12 ? 16 : 4;
            const uint32_t width = regs[clip_horizontal / 4] >> 16, height = regs[clip_vertical / 4] >> 16;
            const uint32_t pitch = std::max(regs[pitch_a / 4], width * bytes), address = 0xc0000000u + regs[offset_a / 4];
            Difference difference;
            for (uint32_t y = 0; y < height; ++y) {
                const uint8_t *a = guest_span(&software.memory, address + static_cast<uint64_t>(y) * pitch, width * bytes, false);
                const uint8_t *b = guest_span(&vulkan.memory, address + static_cast<uint64_t>(y) * pitch, width * bytes, false);
                for (uint32_t i = 0; a && b && i < width * bytes; i += bytes == 4 ? 1 : bytes / 4)
                    if (bytes == 4)
                        difference.add(a[i], b[i]);
                    else if (bytes == 8)
                        difference.add(rsx::half_to_float(rsx::be16(a + i)) * 255, rsx::half_to_float(rsx::be16(b + i)) * 255);
                    else
                        difference.add(std::bit_cast<float>(rsx::be32(a + i)) * 255, std::bit_cast<float>(rsx::be32(b + i)) * 255);
            }
            char name[96];
            std::snprintf(name, sizeof name, "%s %u, 0x%08x %ux%u format %u", m == begin_end ? "draw" : "clear", ++draws,
                          regs[offset_a / 4], width, height, format);
            difference.print(name);
        }
        regs[m / 4] = arg;
    }, [](uint32_t) {});
    return vulkan.rsx.vulkan()->errors();
}

}

int main(int argc, char **argv)
{
    bool use_vulkan = false, both = false, each_draw = false;
    int repeat = 1;
    std::vector<const char *> paths;
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--vulkan") use_vulkan = true;
        else if (option == "--compare") both = true;
        else if (option == "--compare-draws") each_draw = true;
        else if (option == "--repeat" && i + 1 < argc) repeat = std::atoi(argv[++i]);
        else paths.push_back(argv[i]);
    }
    Frame frame;
    if (paths.empty() || !frame.read(paths[0])) {
        std::fprintf(stderr, "usage: rsx-replay [--vulkan | --compare | --compare-draws] [--repeat N] FRAME.rsxcap [OUTPUT.ppm]\n");
        return 2;
    }
    if (each_draw)
        return compare_draws(frame) ? 1 : 0;

    Machine reference(*frame.header), vulkan(*frame.header);
    const bool software = both || !use_vulkan;
    if ((both || use_vulkan) && !vulkan.rsx.use_vulkan(nullptr))
        return 1;
    Machine &shown = both || use_vulkan ? vulkan : reference;
    for (int i = 0; i < repeat; ++i) {
        const auto run = [&](Machine &machine) {
            machine.seconds = 0;
            machine.rsx.load(*frame.header);
            walk(frame, {&machine},
                 [&](uint32_t m, uint32_t arg) {
                     machine.timed([&] { machine.rsx.method(&machine.memory, machine.lv2.get(), m, arg); });
                 },
                 [&](uint32_t buffer) {
                     machine.timed([&] { machine.rsx.on_flip(&machine.memory, machine.lv2.get(), buffer); });
                 });
            std::printf("%s: %ux%u in %.1f ms\n", machine.rsx.vulkan() ? "Vulkan" : "software", machine.rsx.fb_w,
                        machine.rsx.fb_h, machine.seconds * 1000);
        };
        if (software && !i)
            run(reference);
        if (&shown == &vulkan)
            run(vulkan);
    }
    if (paths.size() > 1 && !save(paths[1], shown.rsx))
        return 2;
    int result = 0;
    if (both) {
        Difference difference;
        for (size_t i = 0; i < static_cast<size_t>(vulkan.rsx.fb_w) * vulkan.rsx.fb_h; ++i)
            for (int shift = 0; shift < 24; shift += 8)
                difference.add(vulkan.rsx.fb[i] >> shift & 255, reference.rsx.fb[i] >> shift & 255);
        difference.print("frame");
        /* Filtering precision differs between GPUs, so a few channels may be a few steps off. */
        result = static_cast<double>(difference.over) > 0.001 * static_cast<double>(difference.count);
    }
    if (vulkan.rsx.vulkan() && vulkan.rsx.vulkan()->errors()) {
        std::printf("%u validation errors\n", vulkan.rsx.vulkan()->errors());
        result = 1;
    }
    return result;
}

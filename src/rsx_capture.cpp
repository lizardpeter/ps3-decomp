#include "rsx_capture.h"
#include "rsx_registers.h"

#include <algorithm>
#include <cstring>

namespace rsx {

using namespace registers;

std::unique_ptr<Capture> Capture::open(const char *path, const State &state, const uint32_t load[3])
{
    std::FILE *file = std::fopen(path, "wb");
    if (!file)
        return nullptr;
    std::unique_ptr<Capture> capture(new Capture(file));
    const auto header = std::make_unique<Header>();
    std::memcpy(header->magic, magic, sizeof magic);
    std::memcpy(header->regs, state.regs_, sizeof header->regs);
    header->vertex = state.vertex_;
    std::memcpy(header->immediate, state.immediate_, sizeof header->immediate);
    header->program_load = load[0];
    header->constant_load = load[1];
    header->constant_words = load[2];
    header->map_count = static_cast<uint32_t>(state.lv2_->rsx_iomap_count);
    for (uint32_t i = 0; i < header->map_count; ++i) {
        const auto &map = state.lv2_->rsx_iomap[i];
        header->map[i][0] = map.io;
        header->map[i][1] = map.ea;
        header->map[i][2] = map.size;
    }
    header->display_w = state.lv2_->rsx_display_w;
    header->display_h = state.lv2_->rsx_display_h;
    std::copy_n(state.lv2_->rsx_display_pitch, 8, header->display_pitch);
    std::copy_n(state.lv2_->rsx_display_offset, 8, header->display_offset);
    std::fwrite(header.get(), sizeof *header, 1, file);
    capture->sync(state, true);
    return capture;
}

Capture::~Capture() { std::fclose(file_); }

bool Capture::touches_memory(uint32_t m, uint32_t arg)
{
    return (m == begin_end && !arg) || m == clear_surface || m == copy_notify || m == scaled_in
        || m == draw_index_array || (m >= cpu_image_color && m < cpu_image_color + 0x1c00);
}

/* Bring the shadow copy up to date, writing down each changed page when asked. */
void Capture::sync(const State &state, bool record)
{
    static const uint8_t zero[page]{};
    for (size_t i = 0; i < state.mem_->count; ++i) {
        const guest_region &area = state.mem_->regions[i];
        auto &copy = shadow_[area.base];
        if (copy.size() != area.size) {
            copy.assign(area.size, 0);
            put(region);
            put(area.base);
            put(area.size);
        }
        for (uint32_t at = 0; at < area.size; at += page) {
            const uint32_t bytes = std::min(page, area.size - at);
            if (!std::memcmp(copy.data() + at, area.data + at, bytes))
                continue;
            std::memcpy(copy.data() + at, area.data + at, bytes);
            if (!record)
                continue;
            put(memory);
            put(area.base + at);
            std::fwrite(area.data + at, bytes, 1, file_);
            std::fwrite(zero, page - bytes, 1, file_);
        }
    }
}

void Capture::before(const State &state, uint32_t m, uint32_t arg)
{
    if (touches_memory(m, arg))
        sync(state, true);
    put(method);
    put(m);
    put(arg);
}

void Capture::after(const State &state, uint32_t m, uint32_t arg)
{
    if (touches_memory(m, arg))
        sync(state, false);
}

void Capture::end(uint32_t buffer)
{
    put(flip);
    put(buffer);
}

}

#ifndef PS3_VSH_RSX_H
#define PS3_VSH_RSX_H

#include "guest_image.h"
#include "lv2_boot.h"
#include "rsx_shader.h"
#include "rsx_texture.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

/*
 * Software RSX. Methods land in a register file and are interpreted when a
 * primitive ends, a surface is cleared, or a 2D engine is triggered, so every
 * draw runs the guest's own vertex and fragment programs on its own state.
 */
class VshRsx {
public:
    static constexpr uint32_t MAX_FB_W = 1920;
    static constexpr uint32_t MAX_FB_H = 1080;

    VshRsx();
    ~VshRsx();
    VshRsx(const VshRsx &) = delete;
    VshRsx &operator=(const VshRsx &) = delete;

    /* m is the FIFO method with its subchannel in bits 13-15. */
    void method(guest_image *mem, const lv2_boot *lv2, uint32_t m, uint32_t arg);
    /* Copy the flipped display buffer to fb, and dump it when asked to. */
    void on_flip(guest_image *mem, const lv2_boot *lv2, uint32_t buffer);

    /* Host copy of the displayed frame, XRGB8888. */
    std::vector<uint32_t> fb;
    uint32_t fb_w{720};
    uint32_t fb_h{480};
    uint32_t frame_index{};

private:
    struct Surface;
    struct Vertex;
    struct Triangle;
    struct Draw;

    uint32_t resolve(uint32_t location, uint32_t offset) const;
    uint32_t reg(uint32_t m) const { return regs_[m / 4]; }
    float regf(uint32_t m) const;
    bool rendering() const;

    bool bind_surface(Surface &surface) const;
    void clear(uint32_t mask);
    void fetch_attribute(int index, uint32_t vertex, float out[4]) const;
    void fetch_inline(uint32_t vertex, float in[16][4]) const;
    void end_primitive();
    void setup_triangle(Draw &draw, const Vertex &a, const Vertex &b, const Vertex &c) const;
    void clip_triangle(Draw &draw, const Vertex &a, const Vertex &b, const Vertex &c) const;
    void raster_band(const Draw &draw, int top, int bottom) const;
    void shade_block(const Draw &draw, const Triangle &triangle, int x, int y,
                     const uint8_t coverage[8]) const;
    void write_argb8(const Draw &draw, int x, int y, const rsx::LaneMask &write,
                     const rsx::Lanes shaded[4]) const;
    void write_fragment(const Draw &draw, int x, int y, uint32_t samples, const float color[4][4],
                        const float depth[4], bool front) const;
    void parallel_rows(int top, int bottom, size_t cost, const std::function<void(int, int)> &work);

    void copy_buffer();
    void image_from_cpu(uint32_t index, uint32_t value);
    void scaled_image();

    guest_image *mem_{};
    const lv2_boot *lv2_{};
    uint32_t regs_[0x10000 / 4]{};
    rsx::VertexState vertex_;
    uint32_t program_load_{}, constant_load_{}, constant_words_{};
    float immediate_[16][4]{};
    std::vector<uint32_t> elements_;
    std::vector<uint32_t> inline_data_;
    uint32_t draws_{};
    rsx::TextureCache textures_;

    std::vector<std::thread> workers_;
    std::mutex pool_mutex_;
    std::condition_variable pool_wake_, pool_done_;
    const std::function<void(int, int)> *job_{};
    int job_next_{}, job_bottom_{}, job_step_{};
    unsigned job_running_{};
    uint64_t job_serial_{};
    bool stopping_{};
};

#endif

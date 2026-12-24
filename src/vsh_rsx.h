#ifndef PS3_VSH_RSX_H
#define PS3_VSH_RSX_H

#include "guest_image.h"
#include "lv2_boot.h"
#include "rsx_capture.h"
#include "rsx_shader.h"
#include "rsx_state.h"
#include "rsx_texture.h"
#include "rsx_vulkan.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

/*
 * The RSX. Methods land in a register file and take effect when a primitive ends,
 * a surface is cleared, or a 2D engine is triggered, so every draw runs the guest's
 * own vertex and fragment programs on its own state. The GPU draws after use_vulkan();
 * the software renderer here is the reference, and the fallback.
 */
class VshRsx : private rsx::State {
public:
    static constexpr uint32_t MAX_FB_W = 1920;
    static constexpr uint32_t MAX_FB_H = 1080;

    VshRsx();
    ~VshRsx();
    VshRsx(const VshRsx &) = delete;
    VshRsx &operator=(const VshRsx &) = delete;

    /* Draw with Vulkan from now on. window may be null. Returns false without a usable driver. */
    bool use_vulkan(const rsx::VulkanWindow *window);
    rsx::VulkanRenderer *vulkan() const { return vulkan_.get(); }
    /* Whether on_flip fills fb. Vulkan presents by itself, so a window does not need it. */
    bool wants_pixels{true};

    /* m is the FIFO method with its subchannel in bits 13-15. */
    void method(guest_image *mem, const lv2_boot *lv2, uint32_t m, uint32_t arg);
    /* Copy the flipped display buffer to fb, and dump it when asked to. buffer is its index or offset. */
    void on_flip(guest_image *mem, const lv2_boot *lv2, uint32_t buffer);
    /* What the RSX has written has to be in memory before it signals that it is done. wait = false: only what the
     * GPU has finished by now. */
    void settle(bool wait);

    /* Host copy of the displayed frame, XRGB8888. */
    std::vector<uint32_t> fb;
    uint32_t fb_w{720};
    uint32_t fb_h{480};
    uint32_t frame_index{};

    /* Restore what a capture starts from. */
    void load(const rsx::Capture::Header &header);

private:
    void run_method(uint32_t m, uint32_t arg);

    struct Surface;
    struct Vertex;
    struct Triangle;
    struct Draw;

    bool rendering() const;

    bool bind_surface(Surface &surface) const;
    void clear(uint32_t mask);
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
    /* The 2D engines work on guest memory. These keep GPU render targets in step. */
    void before_access(uint64_t address, uint64_t size);
    void after_write(uint64_t address, uint64_t size);
    void image_from_cpu(uint32_t index, uint32_t value);
    void scaled_image();

    uint32_t program_load_{}, constant_load_{}, constant_words_{};
    std::vector<uint32_t> elements_;
    uint32_t draws_{};
    rsx::TextureCache textures_;
    std::unique_ptr<rsx::Capture> capture_;
    std::unique_ptr<rsx::VulkanRenderer> vulkan_;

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

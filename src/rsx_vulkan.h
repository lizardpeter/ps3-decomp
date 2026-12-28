#ifndef PS3_RSX_VULKAN_H
#define PS3_RSX_VULKAN_H

#include "guest_image.h"
#include "rsx_state.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace rsx {

/* What the renderer needs from a window toolkit. Handles are untyped so that callers
 * need no Vulkan headers. */
struct VulkanWindow {
    void *get_instance_proc_addr{};
    std::vector<const char *> extensions;
    std::function<bool(void *instance, uint64_t &surface)> create_surface;
    std::function<void(uint32_t &width, uint32_t &height)> size;
};

/* Draws with the GPU. Render targets live in GPU images, and guest memory is brought up to
 * date only when something else reads it. */
class VulkanRenderer {
public:
    /* window may be null for offscreen use. Returns null without a Vulkan 1.3 driver. */
    static std::unique_ptr<VulkanRenderer> create(const VulkanWindow *window);
    virtual ~VulkanRenderer() = default;

    /* Draw the current primitive, from elements or from the state's inline data. */
    virtual void draw(const State &state, const std::vector<uint32_t> &elements) = 0;
    virtual void clear(const State &state, uint32_t mask) = 0;

    /* Call before anything else touches a range that may hold a render target, and after writing to it. */
    virtual void before_access(guest_image *memory, uint32_t address, uint64_t size) = 0;
    /* Reads part of a render target without waiting for the GPU. then gets the range as it would be in guest memory,
     * in settle or when something needs [written, written + written_size), which it changes. False when the range is
     * not in one render target: use before_access. */
    typedef std::function<void(const uint8_t *data)> Then;
    virtual bool read_later(guest_image *memory, uint32_t address, uint64_t size, uint32_t written, uint64_t written_size,
                            Then then) = 0;
    /* Finishes what read_later began: all of it, or what the GPU has done already. */
    virtual void settle(bool wait) = 0;
    virtual void after_write(guest_image *memory, uint32_t address, uint64_t size) = 0;

    /* Show a display buffer. pixels, when set, receives it as XRGB8888. */
    virtual void flip(const State &state, uint32_t address, uint32_t pitch, uint32_t width, uint32_t height,
                      uint32_t *pixels) = 0;

    /* Write every render target back, and forget all of them. Tests use this to compare memory. */
    virtual void sync(guest_image *memory) = 0;
    /* Problems the validation layer reported. PS3_VSH_VULKAN_VALIDATE=1 enables it. */
    virtual uint32_t errors() const = 0;

    enum class AspectMode { fit = 0, fill = 1, stretch = 2 };
    /* Live presentation toggles (F3 = VSync, F5 = aspect scaling). */
    virtual void set_vsync(bool enabled) = 0;
    virtual void set_aspect_mode(AspectMode mode) = 0;
};

}

#endif

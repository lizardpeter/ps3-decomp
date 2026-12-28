#ifndef PS3_VSH_DISPLAY_H
#define PS3_VSH_DISPLAY_H

#include <cstdint>

namespace rsx {
struct VulkanWindow;
}

class VshDisplay {
public:
    VshDisplay() = default;
    ~VshDisplay();

    VshDisplay(const VshDisplay &) = delete;
    VshDisplay &operator=(const VshDisplay &) = delete;

    /* Initialize a live window when PS3_VSH_WINDOW=1 and compiled with PS3_VSH_SDL2.
       With vulkan set, the window waits for a Vulkan renderer and present() must not be called
       unless use_software() was. */
    bool init(uint32_t width, uint32_t height, bool vulkan = false);
    /* What a Vulkan renderer needs to draw into the window. Returns false without a Vulkan window. */
    bool vulkan_window(rsx::VulkanWindow &window) const;
    /* Give up on Vulkan and prepare for present(). */
    bool use_software();
    bool active() const { return active_; }
    /* Native refresh rate (Hz) of the display holding the window, or 0 if unavailable. */
    double refresh_rate() const;

    /* Present an ARGB8888 framebuffer to the window. */
    void present(const uint32_t *argb, uint32_t width, uint32_t height);

    /* Poll window events and OR live keyboard/gamepad state into DualShock 3 button masks.
       Returns false if the user closed the window. */
    bool poll_input(uint16_t &btn0, uint16_t &btn2, uint16_t &btn3);

    /* Live hotkey triggers (F2 = cycle refresh, F3 = toggle vsync, F4 = title FPS, F5 = cycle aspect, F6 = save INI). */
    bool take_cycle_refresh();
    bool take_toggle_vsync();
    bool take_cycle_aspect();
    bool take_save_config();
    bool vsync() const { return vsync_; }
    bool fullscreen() const { return fullscreen_; }
    bool window_size(int &w, int &h) const;
    int aspect_mode() const { return aspect_mode_; } /* 0=fit, 1=fill, 2=stretch */
    const char *aspect_name() const;
    bool show_fps_title() const { return show_fps_title_; }
    void set_title(const char *title);

private:
    bool create_window(uint32_t flags);
    void apply_software_vsync();

    bool active_{};
    bool vsync_{true};
    bool fullscreen_{};
    bool show_fps_title_{true};
    bool cycle_refresh_pending_{};
    bool toggle_vsync_pending_{};
    bool cycle_aspect_pending_{};
    bool save_config_pending_{};
    int aspect_mode_{0};
    uint32_t tex_w_{};
    uint32_t tex_h_{};
    void *window_{};
    void *renderer_{};
    void *texture_{};
    void *controller_{};
};

#endif

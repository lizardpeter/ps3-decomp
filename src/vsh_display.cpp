#include "vsh_display.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "rsx_vulkan.h"

#ifdef PS3_VSH_SDL2
#include <SDL.h>
#include <SDL_vulkan.h>
#endif

VshDisplay::~VshDisplay()
{
#ifdef PS3_VSH_SDL2
    if (controller_)
        SDL_GameControllerClose(static_cast<SDL_GameController *>(controller_));
    if (texture_)
        SDL_DestroyTexture(static_cast<SDL_Texture *>(texture_));
    if (renderer_)
        SDL_DestroyRenderer(static_cast<SDL_Renderer *>(renderer_));
    if (window_)
        SDL_DestroyWindow(static_cast<SDL_Window *>(window_));
    if (active_)
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER);
#endif
}

bool VshDisplay::create_window(uint32_t flags)
{
#ifdef PS3_VSH_SDL2
    int win_w = tex_w_ <= 720 ? static_cast<int>(tex_w_ * 2) : 1280;
    int win_h = tex_h_ <= 480 ? static_cast<int>(tex_h_ * 2) : 720;
    if (const char *sz = std::getenv("PS3_VSH_WINDOW_SIZE"); sz && sz[0]) {
        if (std::strcmp(sz, "1080p") == 0) {
            win_w = 1920; win_h = 1080;
        } else if (std::strcmp(sz, "1440p") == 0 || std::strcmp(sz, "2k") == 0) {
            win_w = 2560; win_h = 1440;
        } else if (std::strcmp(sz, "4k") == 0 || std::strcmp(sz, "2160p") == 0) {
            win_w = 3840; win_h = 2160;
        } else if (std::strcmp(sz, "ultrawide") == 0 || std::strcmp(sz, "uw1440p") == 0) {
            win_w = 3440; win_h = 1440;
        } else {
            int pw = 0, ph = 0;
            if (std::sscanf(sz, "%dx%d", &pw, &ph) == 2 && pw >= 320 && ph >= 240 && pw <= 7680 && ph <= 4320) {
                win_w = pw; win_h = ph;
            }
        }
    }
    uint32_t win_flags = SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | flags;
    if (const char *fs = std::getenv("PS3_VSH_FULLSCREEN"); fs && fs[0] == '1') {
        win_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
        fullscreen_ = true;
    }
    window_ = SDL_CreateWindow("PlayStation 3 4.93 XMB (ps3-vsh-boot)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               win_w, win_h, win_flags);
    return window_ != nullptr;
#else
    (void)flags;
    return false;
#endif
}

bool VshDisplay::vulkan_window(rsx::VulkanWindow &window) const
{
#ifdef PS3_VSH_SDL2
    auto *win = static_cast<SDL_Window *>(window_);
    if (!win || renderer_ || !(SDL_GetWindowFlags(win) & SDL_WINDOW_VULKAN))
        return false;
    unsigned count = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(win, &count, nullptr))
        return false;
    window.extensions.resize(count);
    if (!SDL_Vulkan_GetInstanceExtensions(win, &count, window.extensions.data()))
        return false;
    window.get_instance_proc_addr = SDL_Vulkan_GetVkGetInstanceProcAddr();
    window.create_surface = [win](void *instance, uint64_t &handle) {
        VkSurfaceKHR surface{};
        if (!SDL_Vulkan_CreateSurface(win, static_cast<VkInstance>(instance), &surface))
            return false;
        static_assert(sizeof surface == sizeof handle);
        std::memcpy(&handle, &surface, sizeof handle);
        return true;
    };
    window.size = [win](uint32_t &width, uint32_t &height) {
        int w = 0, h = 0;
        SDL_Vulkan_GetDrawableSize(win, &w, &h);
        width = static_cast<uint32_t>(w);
        height = static_cast<uint32_t>(h);
    };
    return window.get_instance_proc_addr != nullptr;
#else
    (void)window;
    return false;
#endif
}

bool VshDisplay::use_software()
{
#ifdef PS3_VSH_SDL2
    if (renderer_)
        return true;
    /* A window made for Vulkan cannot always take another renderer. */
    if (window_ && SDL_GetWindowFlags(static_cast<SDL_Window *>(window_)) & SDL_WINDOW_VULKAN) {
        SDL_DestroyWindow(static_cast<SDL_Window *>(window_));
        window_ = nullptr;
    }
    if (!window_ && !create_window(0)) {
        std::fprintf(stderr, "[DISPLAY] SDL_CreateWindow failed: %s\n", SDL_GetError());
        active_ = false;
        return false;
    }
    auto *win = static_cast<SDL_Window *>(window_);
    const uint32_t ren_flags = SDL_RENDERER_ACCELERATED | (vsync_ ? SDL_RENDERER_PRESENTVSYNC : 0u);
    auto *ren = SDL_CreateRenderer(win, -1, ren_flags);
    if (!ren)
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) {
        std::fprintf(stderr, "[DISPLAY] SDL_CreateRenderer failed: %s\n", SDL_GetError());
        active_ = false;
        return false;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    renderer_ = ren;
    tex_w_ = tex_h_ = 0; /* present() makes the texture */
    return true;
#else
    return false;
#endif
}

void VshDisplay::apply_software_vsync()
{
#ifdef PS3_VSH_SDL2
    if (!renderer_ || !window_)
        return;
    if (texture_) {
        SDL_DestroyTexture(static_cast<SDL_Texture *>(texture_));
        texture_ = nullptr;
    }
    SDL_DestroyRenderer(static_cast<SDL_Renderer *>(renderer_));
    renderer_ = nullptr;
    tex_w_ = tex_h_ = 0;
    use_software();
#endif
}

void VshDisplay::set_title(const char *title)
{
#ifdef PS3_VSH_SDL2
    if (window_ && title)
        SDL_SetWindowTitle(static_cast<SDL_Window *>(window_), title);
#else
    (void)title;
#endif
}

bool VshDisplay::take_cycle_refresh()
{
    const bool v = cycle_refresh_pending_;
    cycle_refresh_pending_ = false;
    return v;
}

bool VshDisplay::take_toggle_vsync()
{
    const bool v = toggle_vsync_pending_;
    toggle_vsync_pending_ = false;
    return v;
}

bool VshDisplay::take_cycle_aspect()
{
    const bool v = cycle_aspect_pending_;
    cycle_aspect_pending_ = false;
    return v;
}

bool VshDisplay::take_save_config()
{
    const bool v = save_config_pending_;
    save_config_pending_ = false;
    return v;
}

bool VshDisplay::window_size(int &w, int &h) const
{
#ifdef PS3_VSH_SDL2
    if (!window_)
        return false;
    SDL_GetWindowSize(static_cast<SDL_Window *>(window_), &w, &h);
    return w > 0 && h > 0;
#else
    (void)w;
    (void)h;
    return false;
#endif
}

const char *VshDisplay::aspect_name() const
{
    static constexpr const char *names[3] = {"Fit 16:9", "Fill", "Stretch"};
    return names[aspect_mode_ >= 0 && aspect_mode_ < 3 ? aspect_mode_ : 0];
}

double VshDisplay::refresh_rate() const
{
#ifdef PS3_VSH_SDL2
    if (!window_)
        return 0.0;
    auto *win = static_cast<SDL_Window *>(window_);
    int idx = SDL_GetWindowDisplayIndex(win);
    if (idx < 0)
        idx = 0;
    SDL_DisplayMode mode{};
    if (SDL_GetCurrentDisplayMode(idx, &mode) == 0 && mode.refresh_rate > 0)
        return static_cast<double>(mode.refresh_rate);
#endif
    return 0.0;
}

bool VshDisplay::init(uint32_t width, uint32_t height, bool vulkan)
{
    vsync_ = true;
    if (const char *v = std::getenv("PS3_VSH_VSYNC"); v && v[0] == '0')
        vsync_ = false;
    if (const char *r = std::getenv("PS3_VSH_REFRESH");
        r && (std::strcmp(r, "0") == 0 || std::strcmp(r, "uncapped") == 0 || std::strcmp(r, "unlimited") == 0))
        vsync_ = false;
    aspect_mode_ = 0;
    if (const char *a = std::getenv("PS3_VSH_ASPECT"); a && a[0]) {
        if (std::strcmp(a, "fill") == 0)
            aspect_mode_ = 1;
        else if (std::strcmp(a, "stretch") == 0)
            aspect_mode_ = 2;
    }
    const char *env = std::getenv("PS3_VSH_WINDOW");
    if (!env || env[0] == '\0' || env[0] == '0')
        return false;
#ifdef PS3_VSH_SDL2
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "[DISPLAY] SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }
    tex_w_ = width;
    tex_h_ = height;
    if (!(vulkan && create_window(SDL_WINDOW_VULKAN)) && !use_software()) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER);
        return false;
    }
    SDL_GameController *pad = nullptr;
    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        if (SDL_IsGameController(i)) {
            pad = SDL_GameControllerOpen(i);
            if (pad) {
                std::printf("[DISPLAY] Opened gamepad: %s\n", SDL_GameControllerName(pad));
                break;
            }
        }
    }
    controller_ = pad;
    active_ = true;
    int win_w = static_cast<int>(width), win_h = static_cast<int>(height);
    if (window_)
        SDL_GetWindowSize(static_cast<SDL_Window *>(window_), &win_w, &win_h);
    std::printf("[DISPLAY] Live SDL2 window open (%dx%d%s, aspect=%s, vsync=%s, F2=Cycle FPS/Hz, F3=VSync, F4=FPS Title, F5=Aspect, F6=Save INI, F11=Fullscreen)\n",
                win_w, win_h, fullscreen_ ? " fullscreen" : "", aspect_name(), vsync_ ? "on" : "off");
    std::fflush(stdout);
    return true;
#else
    (void)width;
    (void)height;
    (void)vulkan;
    std::fprintf(stderr, "[DISPLAY] PS3_VSH_WINDOW=1 requested, but binary was built without -DPS3_VSH_SDL2\n");
    return false;
#endif
}

void VshDisplay::present(const uint32_t *argb, uint32_t width, uint32_t height)
{
#ifdef PS3_VSH_SDL2
    if (!active_ || !renderer_ || !argb || !width || !height)
        return;
    auto *ren = static_cast<SDL_Renderer *>(renderer_);
    auto *tex = static_cast<SDL_Texture *>(texture_);
    if (width != tex_w_ || height != tex_h_) {
        if (tex)
            SDL_DestroyTexture(tex);
        tex = SDL_CreateTexture(
            ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
            static_cast<int>(width), static_cast<int>(height));
        if (!tex)
            return;
        texture_ = tex;
        tex_w_ = width;
        tex_h_ = height;
    }
    SDL_UpdateTexture(tex, nullptr, argb, static_cast<int>(width * sizeof(uint32_t)));
    int out_w = 0, out_h = 0;
    SDL_GetRendererOutputSize(ren, &out_w, &out_h);
    SDL_Rect src{0, 0, static_cast<int>(width), static_cast<int>(height)};
    SDL_Rect dst{0, 0, out_w, out_h};
    if (out_w > 0 && out_h > 0) {
        if (aspect_mode_ == 0) { /* Fit 16:9 */
            const int wide = out_w < out_h * 16 / 9 ? out_w : out_h * 16 / 9;
            const int tall = out_h < out_w * 9 / 16 ? out_h : out_w * 9 / 16;
            dst = {(out_w - wide) / 2, (out_h - tall) / 2, wide, tall};
        } else if (aspect_mode_ == 1) { /* Fill */
            if (static_cast<int64_t>(out_w) * 9 > static_cast<int64_t>(out_h) * 16) {
                const int crop_h = static_cast<int>(static_cast<int64_t>(height) * out_h * 16 / (static_cast<int64_t>(out_w) * 9));
                src.h = crop_h > 0 ? crop_h : 1;
                src.y = (static_cast<int>(height) - src.h) / 2;
            } else if (static_cast<int64_t>(out_w) * 9 < static_cast<int64_t>(out_h) * 16) {
                const int crop_w = static_cast<int>(static_cast<int64_t>(width) * out_w * 9 / (static_cast<int64_t>(out_h) * 16));
                src.w = crop_w > 0 ? crop_w : 1;
                src.x = (static_cast<int>(width) - src.w) / 2;
            }
        }
    }
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, &src, &dst);
    SDL_RenderPresent(ren);
#else
    (void)argb;
    (void)width;
    (void)height;
#endif
}

bool VshDisplay::poll_input(uint16_t &btn0, uint16_t &btn2, uint16_t &btn3)
{
#ifdef PS3_VSH_SDL2
    if (!active_)
        return true;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT)
            return false;
        if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
            if (ev.key.keysym.scancode == SDL_SCANCODE_F2) {
                cycle_refresh_pending_ = true;
            } else if (ev.key.keysym.scancode == SDL_SCANCODE_F3) {
                vsync_ = !vsync_;
                apply_software_vsync();
                toggle_vsync_pending_ = true;
                std::printf("[DISPLAY] VSync %s\n", vsync_ ? "ON" : "OFF");
                std::fflush(stdout);
            } else if (ev.key.keysym.scancode == SDL_SCANCODE_F4) {
                show_fps_title_ = !show_fps_title_;
                if (!show_fps_title_)
                    set_title("PlayStation 3 4.93 XMB (ps3-vsh-boot)");
            } else if (ev.key.keysym.scancode == SDL_SCANCODE_F5) {
                aspect_mode_ = (aspect_mode_ + 1) % 3;
                cycle_aspect_pending_ = true;
                std::printf("[DISPLAY] Aspect mode: %s\n", aspect_name());
                std::fflush(stdout);
            } else if (ev.key.keysym.scancode == SDL_SCANCODE_F6) {
                save_config_pending_ = true;
            } else if (ev.key.keysym.scancode == SDL_SCANCODE_F11 && window_) {
                fullscreen_ = !fullscreen_;
                SDL_SetWindowFullscreen(static_cast<SDL_Window *>(window_),
                                        fullscreen_ ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0u);
            }
        }
        if (ev.type == SDL_CONTROLLERDEVICEADDED && !controller_) {
            if (SDL_IsGameController(ev.cdevice.which)) {
                controller_ = SDL_GameControllerOpen(ev.cdevice.which);
                if (controller_)
                    std::printf("[DISPLAY] Connected gamepad: %s\n",
                                SDL_GameControllerName(static_cast<SDL_GameController *>(controller_)));
            }
        } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED && controller_) {
            auto *pad = static_cast<SDL_GameController *>(controller_);
            if (SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == ev.cdevice.which) {
                SDL_GameControllerClose(pad);
                controller_ = nullptr;
            }
        }
    }
    const uint8_t *keys = SDL_GetKeyboardState(nullptr);
    if (keys) {
        if (keys[SDL_SCANCODE_UP] || keys[SDL_SCANCODE_W]) btn2 |= 0x0010u;
        if (keys[SDL_SCANCODE_RIGHT] || keys[SDL_SCANCODE_D]) btn2 |= 0x0020u;
        if (keys[SDL_SCANCODE_DOWN] || keys[SDL_SCANCODE_S]) btn2 |= 0x0040u;
        if (keys[SDL_SCANCODE_LEFT] || keys[SDL_SCANCODE_A]) btn2 |= 0x0080u;
        if (keys[SDL_SCANCODE_RETURN] || keys[SDL_SCANCODE_SPACE] || keys[SDL_SCANCODE_Z]) btn3 |= 0x0040u; // Cross
        if (keys[SDL_SCANCODE_ESCAPE] || keys[SDL_SCANCODE_BACKSPACE] || keys[SDL_SCANCODE_X]) btn3 |= 0x0020u; // Circle
        if (keys[SDL_SCANCODE_T] || keys[SDL_SCANCODE_I]) btn3 |= 0x0010u; // Triangle
        if (keys[SDL_SCANCODE_Q] || keys[SDL_SCANCODE_J]) btn3 |= 0x0080u; // Square
        if (keys[SDL_SCANCODE_P]) btn2 |= 0x0008u; // Start
        if (keys[SDL_SCANCODE_TAB]) btn2 |= 0x0001u; // Select
        if (keys[SDL_SCANCODE_HOME] || keys[SDL_SCANCODE_F1]) btn2 |= 0x0100u; // PS button
    }
    if (controller_) {
        auto *pad = static_cast<SDL_GameController *>(controller_);
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP)) btn2 |= 0x0010u;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) btn2 |= 0x0020u;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN)) btn2 |= 0x0040u;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT)) btn2 |= 0x0080u;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A)) btn3 |= 0x0040u; // Cross
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_B)) btn3 |= 0x0020u; // Circle
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_Y)) btn3 |= 0x0010u; // Triangle
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_X)) btn3 |= 0x0080u; // Square
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START)) btn2 |= 0x0008u;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK)) btn2 |= 0x0001u;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_GUIDE)) btn2 |= 0x0100u;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) btn3 |= 0x0004u; // L1
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) btn3 |= 0x0008u; // R1
    }
    (void)btn0;
    return true;
#else
    (void)btn0;
    (void)btn2;
    (void)btn3;
    return true;
#endif
}

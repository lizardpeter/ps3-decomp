#include "vsh_display.h"

#include <cstdio>
#include <cstdlib>

#ifdef PS3_VSH_SDL2
#include <SDL.h>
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
        SDL_Quit();
#endif
}

bool VshDisplay::init(uint32_t width, uint32_t height)
{
    const char *env = std::getenv("PS3_VSH_WINDOW");
    if (!env || env[0] == '\0' || env[0] == '0')
        return false;
#ifdef PS3_VSH_SDL2
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "[DISPLAY] SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }
    const int win_w = (width <= 720) ? static_cast<int>(width * 2) : 1280;
    const int win_h = (height <= 480) ? static_cast<int>(height * 2) : 720;
    auto *win = SDL_CreateWindow(
        "PlayStation 3 4.93 XMB (ps3-vsh-boot)",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        win_w, win_h,
        SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
    if (!win) {
        std::fprintf(stderr, "[DISPLAY] SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return false;
    }
    auto *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren)
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) {
        std::fprintf(stderr, "[DISPLAY] SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        return false;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_RenderSetLogicalSize(ren, static_cast<int>(width), static_cast<int>(height));
    auto *tex = SDL_CreateTexture(
        ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
        static_cast<int>(width), static_cast<int>(height));
    if (!tex) {
        std::fprintf(stderr, "[DISPLAY] SDL_CreateTexture failed: %s\n", SDL_GetError());
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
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
    window_ = win;
    renderer_ = ren;
    texture_ = tex;
    tex_w_ = width;
    tex_h_ = height;
    controller_ = pad;
    active_ = true;
    std::printf("[DISPLAY] Live SDL2 window open (%ux%u, Arrows/WASD=D-Pad, Enter/Z=Cross, Esc/X=Circle, T=Triangle, Q=Square, Home=PS)\n",
                width, height);
    std::fflush(stdout);
    return true;
#else
    (void)width;
    (void)height;
    std::fprintf(stderr, "[DISPLAY] PS3_VSH_WINDOW=1 requested, but binary was built without -DPS3_VSH_SDL2\n");
    return false;
#endif
}

void VshDisplay::present(const uint32_t *argb, uint32_t width, uint32_t height)
{
#ifdef PS3_VSH_SDL2
    if (!active_ || !argb || !width || !height)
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
        SDL_RenderSetLogicalSize(ren, static_cast<int>(width), static_cast<int>(height));
    }
    SDL_UpdateTexture(tex, nullptr, argb, static_cast<int>(width * sizeof(uint32_t)));
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, nullptr, nullptr);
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

#ifndef PS3_VSH_RSX_H
#define PS3_VSH_RSX_H

#include "guest_image.h"
#include "lv2_boot.h"

#include <cstdint>

struct VshRsx {
    struct VertexAttr {
        uint32_t offset{};
        uint8_t location{}; // 0 = LOCAL (0xc0000000), 1 = MAIN (iomap)
        uint8_t type{};     // 1=S1, 2=F32, 3=F16, 4=U8N, 5=S16, 7=U8
        uint8_t size{};     // 0=disabled, 1..4 components
        uint8_t stride{};
        float def[4]{0.0f, 0.0f, 0.0f, 1.0f};
    };

    struct TexUnit {
        uint32_t offset{};
        uint32_t format{};
        uint32_t control0{};
        uint32_t control1{};
        uint32_t image_rect{};
        uint32_t control3{};
    };

    // Surface / viewport
    uint32_t color_a_offset{};
    uint32_t color_a_pitch{720 * 4};
    uint32_t surface_format{};
    uint32_t clip_w{720};
    uint32_t clip_h{480};
    uint32_t clear_color{0xff000000u};
    float vp_scale[4]{360.0f, -240.0f, 0.5f, 0.0f};
    float vp_offset[4]{360.0f, 240.0f, 0.5f, 0.0f};

    // Blend
    bool blend_enable{};
    uint32_t blend_sfactor{0x0302u};
    uint32_t blend_dfactor{0x0303u};

    // Vertex / index / constants
    VertexAttr attrs[16]{};
    uint32_t prim_mode{};
    uint32_t index_offset{};
    uint8_t index_location{};
    uint8_t index_type{}; // 0=U32, 1=U16
    uint32_t const_load_idx{};
    float vconst[468][4]{};

    // Textures
    TexUnit tex[16]{};

    // Framebuffer (up to 1920x1080 ARGB8888 host copy)
    static constexpr uint32_t MAX_FB_W = 1920;
    static constexpr uint32_t MAX_FB_H = 1080;
    uint32_t fb[MAX_FB_W * MAX_FB_H]{};
    uint32_t fb_w{720};
    uint32_t fb_h{480};
    uint32_t fb_pitch{720 * 4};

    // Stats / diagnostics
    uint32_t frame_index{};
    uint32_t draws_in_frame{};
    bool dumped_draw_diag{};
    uint32_t dumped_frames{};
    uint32_t last_const_slot{};

    void method(guest_image *mem, const lv2_boot *lv2, uint32_t m, uint32_t arg);
    void on_flip(guest_image *mem, uint32_t display_offset, const char *ppm_path);

private:
    bool is_main_display_target(const lv2_boot *lv2, uint32_t offset) const;
    uint32_t resolve_addr(const lv2_boot *lv2, uint8_t location, uint32_t offset) const;
    void read_attr(guest_image *mem, const lv2_boot *lv2, int idx, uint32_t vtx, float out[4]) const;
    void sample_tex0_point(guest_image *mem, const lv2_boot *lv2, uint32_t tx, uint32_t ty, float out[4]) const;
    void sample_tex0(guest_image *mem, const lv2_boot *lv2, float u, float v, float out[4]) const;
    void draw_vertices(guest_image *mem, const lv2_boot *lv2, uint32_t first, uint32_t count, bool indexed);
    void raster_tri(guest_image *mem, const lv2_boot *lv2,
                    const float p0[4], const float uv0[2], const float c0[4],
                    const float p1[4], const float uv1[2], const float c1[4],
                    const float p2[4], const float uv2[2], const float c2[4]);
};

#endif

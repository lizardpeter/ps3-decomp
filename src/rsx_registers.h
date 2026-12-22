#ifndef PS3_RSX_REGISTERS_H
#define PS3_RSX_REGISTERS_H

#include <cstdint>
#include <cstring>

namespace rsx {

namespace registers {

/* NV4097 methods. */
enum : uint32_t {
    dma_color_b = 0x18c, dma_color_a = 0x194, dma_zeta = 0x198, dma_color_c = 0x1b4, dma_color_d = 0x1b8,
    clip_horizontal = 0x200, clip_vertical = 0x204, surface_format = 0x208, pitch_a = 0x20c,
    offset_a = 0x210, offset_zeta = 0x214, offset_b = 0x218, pitch_b = 0x21c, color_target = 0x220,
    pitch_zeta = 0x22c, pitch_c = 0x280, pitch_d = 0x284, offset_c = 0x288, offset_d = 0x28c,
    window_offset = 0x2b8, alpha_test_enable = 0x304, alpha_func = 0x308, alpha_ref = 0x30c,
    blend_enable = 0x310, blend_sfactor = 0x314, blend_dfactor = 0x318, blend_color = 0x31c,
    blend_equation = 0x320, color_mask = 0x324, stencil_enable = 0x328, stencil_write_mask = 0x32c,
    stencil_func = 0x330, stencil_ref = 0x334, stencil_mask = 0x338, stencil_fail = 0x33c,
    stencil_zfail = 0x340, stencil_zpass = 0x344, two_sided_stencil = 0x348,
    back_stencil_write_mask = 0x34c, blend_enable_mrt = 0x36c, color_mask_mrt = 0x370,
    shade_mode = 0x368, line_width = 0x3b8, scissor_horizontal = 0x8c0, scissor_vertical = 0x8c4,
    shader_program = 0x8e4, viewport_horizontal = 0xa00, viewport_vertical = 0xa04,
    viewport_offset = 0xa20, viewport_scale = 0xa30, depth_func = 0xa6c, depth_write = 0xa70,
    depth_test = 0xa74, texcoord_control = 0xb40, transform_program = 0xb80, two_side_light = 0x142c,
    array_offset = 0x1680, base_offset = 0x1738, base_index = 0x173c, array_format = 0x1740,
    begin_end = 0x1808, element16 = 0x180c, element32 = 0x1810, draw_arrays = 0x1814,
    inline_array = 0x1818, index_address = 0x181c, index_dma = 0x1820, draw_index_array = 0x1824,
    cull_face = 0x1830, front_face = 0x1834, cull_enable = 0x183c, texture_control3 = 0x1840,
    data2f = 0x1880, data4ub = 0x1940, texture_base = 0x1a00, data4f = 0x1c00, shader_control = 0x1d60,
    shader_window = 0x1d88, clear_depth = 0x1d8c, clear_color = 0x1d90, clear_surface = 0x1d94,
    clear_rect_horizontal = 0x1d98, clear_rect_vertical = 0x1d9c, restart_enable = 0x1dac,
    restart_index = 0x1db0, program_load = 0x1e9c, program_start = 0x1ea0, point_size = 0x1ee0,
    constant_load = 0x1efc, transform_constant = 0x1f00, shader_packer = 0x1fec, branch_bits = 0x1ff8,
};

/* 2D classes on the subchannels libgcm binds. */
enum : uint32_t {
    copy_source_dma = 0x2184, copy_target_dma = 0x2188, copy_source = 0x230c, copy_target = 0x2310,
    copy_source_pitch = 0x2314, copy_target_pitch = 0x2318, copy_length = 0x231c, copy_lines = 0x2320,
    copy_format = 0x2324, copy_notify = 0x2328,
    surface2d_target_dma = 0x6188, surface2d_format = 0x6300, surface2d_pitch = 0x6304,
    surface2d_target = 0x630c,
    swizzle2d_dma = 0x8184, swizzle2d_format = 0x8300, swizzle2d_offset = 0x8304,
    cpu_image_point = 0xa304, cpu_image_out = 0xa308, cpu_image_in = 0xa30c, cpu_image_color = 0xa400,
    scaled_dma = 0xc184, scaled_surface = 0xc198, scaled_format = 0xc300, scaled_clip_point = 0xc308,
    scaled_clip_size = 0xc30c, scaled_out_point = 0xc310, scaled_out_size = 0xc314, scaled_dsdx = 0xc318,
    scaled_dtdy = 0xc31c, scaled_in_size = 0xc400, scaled_in_format = 0xc404, scaled_offset = 0xc408,
    scaled_in = 0xc40c,
};
constexpr uint32_t context_swizzle2d = 0x31337a73;

}

inline uint32_t be32(const uint8_t *p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

inline void put32(uint8_t *p, uint32_t v)
{
    v = __builtin_bswap32(v);
    std::memcpy(p, &v, 4);
}

inline uint16_t be16(const uint8_t *p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }

inline void put16(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}

/* Bytes in one component of a vertex attribute. */
uint32_t component_size(uint32_t type);

}

#endif

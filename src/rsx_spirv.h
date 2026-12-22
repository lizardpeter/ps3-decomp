#ifndef PS3_RSX_SPIRV_H
#define PS3_RSX_SPIRV_H

#include "rsx_shader.h"

#include <cstdint>
#include <vector>

/* Translates NV40 programs to SPIR-V. Constants are uniforms, including those embedded
 * in fragment programs, so patching one never needs a new shader. */
namespace rsx::spirv {

/* Both stages read one uniform block, an array of vec4. */
namespace vertex_uniform {
enum : uint32_t { scale, offset, branch, constants, count = constants + vertex_constant_count };
}
namespace fragment_uniform {
enum : uint32_t {
    window,   /* fragment coordinate scale x, y; window y = z + w * y */
    alpha,    /* reference, function bits */
    coord,    /* per unit: xy to normalized coordinates, zw to texels */
    border = coord + 16,
    constants = border + 16,
};
}

/* Descriptor bindings in set 0. */
enum : uint32_t { vertex_binding, fragment_binding, texture_binding };

struct VertexShader {
    std::vector<uint32_t> code;
    uint32_t inputs{}; /* bit n: attribute n is read, at location n */
};

/* The instructions that can run from the start address. Equal keys give equal shaders. */
std::vector<uint32_t> vertex_key(const VertexState &state);
/* outputs bit n: output n is passed on, at location n. Output 0 is the position. */
VertexShader translate_vertex(const VertexState &state, uint32_t outputs);
/* Takes vertices that have already been transformed. */
VertexShader passthrough_vertex(uint32_t outputs);

struct FragmentVariant {
    enum Target : uint8_t { unorm, half, full };
    uint8_t targets{1};     /* bit n: color target n is bound */
    uint8_t target{};       /* Target */
    uint8_t swizzle{};      /* 1: B8, 2: G8B8 */
    bool full_registers{};  /* outputs come from R rather than H registers */
    bool depth{};
    bool srgb{};
    bool flat{};
    bool two_sided{};
    uint16_t two_components{}; /* bit n: texture coordinate n reads (x, y, 0, w) */

    bool operator==(const FragmentVariant &) const = default;
};

/* Vertex outputs that the program needs. */
uint32_t fragment_outputs(const FragmentProgram &program, bool two_sided);
/* Uniform index of each constant is fragment_uniform::constants plus its order in the program. */
std::vector<uint32_t> translate_fragment(const FragmentProgram &program, const FragmentVariant &variant);

}

#endif

#ifndef PS3_RSX_SHADER_H
#define PS3_RSX_SHADER_H

#include <cstddef>
#include <cstdint>
#include <vector>

#pragma GCC diagnostic ignored "-Wpsabi" /* Lanes never cross a library boundary */

/* NV40 vertex and fragment program execution for the software RSX. */
namespace rsx {

constexpr size_t vertex_instruction_count = 512;
constexpr size_t vertex_constant_count = 512;

struct VertexState {
    uint32_t program[vertex_instruction_count * 4]{};
    float constants[vertex_constant_count][4]{};
    uint32_t start{};
    uint32_t branch_bits{};
};

/* Runs the bound program for one vertex. Unwritten outputs read (0, 0, 0, 1). */
void run_vertex(const VertexState &state, const float in[16][4], float out[16][4]);

/* Fragments are shaded in blocks of 4x2 pixels, so each block holds two quads
 * and screen-space derivatives come from neighbouring lanes. */
constexpr int lanes = 8;
typedef float Lanes __attribute__((vector_size(sizeof(float) * lanes)));
typedef int32_t LaneMask __attribute__((vector_size(sizeof(int32_t) * lanes)));

struct FragmentSource {
    enum Kind : uint8_t { temp, input, constant };
    Kind kind{};
    bool half{}, negate{}, absolute{}, one_over_w{};
    uint8_t index{}, clamp{};
    uint8_t swizzle[4]{0, 1, 2, 3};
};

struct FragmentOp {
    uint8_t opcode{}, dst{}, mask{}, clamp{}, texture{};
    uint8_t condition{7}, condition_register{}, condition_update{};
    uint8_t condition_swizzle[4]{0, 1, 2, 3};
    bool half{}, saturate{}, no_dst{}, set_condition{}, expand{}, has_constant{};
    float scale{1.0f};
    float constant[4]{};
    FragmentSource src[3]{};
    uint32_t else_index{}, end_index{}, repeat{}; /* branch targets index ops */
};

struct FragmentProgram {
    std::vector<FragmentOp> ops;
    uint32_t inputs{};   /* bit n: attribute n is read */
    uint32_t textures{}; /* bit n: unit n is sampled */
    /* Registers below these are used; the rest never need clearing. */
    uint8_t full_count{5}, half_count{9};
    bool valid{};
    std::vector<uint32_t> code; /* the instruction words, without constants */
};

enum FragmentOpcode : uint8_t {
    op_nop = 0x00, op_mov, op_mul, op_add, op_mad, op_dp3, op_dp4, op_dst, op_min, op_max,
    op_slt, op_sge, op_sle, op_sgt, op_sne, op_seq, op_frc, op_flr, op_kil, op_pk4, op_up4,
    op_ddx, op_ddy, op_tex, op_txp, op_txd, op_rcp, op_rsq, op_ex2, op_lg2, op_lit, op_lrp,
    op_str, op_sfl, op_cos, op_sin, op_pk2, op_up2, op_pow, op_pkb, op_upb, op_pk16, op_up16,
    op_bem, op_pkg, op_upg, op_dp2a, op_txl, op_txb = 0x31, op_refl = 0x36, op_dp2 = 0x38,
    op_nrm, op_div, op_divsq, op_lif, op_fenct, op_fencb,
    op_brk = 0x40, op_cal, op_ife, op_loop, op_rep, op_ret,
};

enum FragmentInput { input_position, input_color0, input_color1, input_fog, input_texcoord0,
                     input_facing = 14, input_count };

/* The vertex output that feeds each fragment input. */
constexpr int input_outputs[input_count] = {0, 1, 2, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 6, 0};

struct FragmentBlock {
    Lanes in[input_count][4];
    Lanes one_over_w;
    LaneMask alive; /* all ones while the lane has not been killed */
    Lanes full[48][4];
    Lanes half[48][4];
};

class TextureSampler {
public:
    enum class Lod { derivative, bias, absolute };
    virtual void sample(int unit, const Lanes coord[4], Lod lod, const Lanes &level,
                        Lanes out[4]) const = 0;

protected:
    ~TextureSampler() = default;
};

/* data points at the big-endian program in guest memory, limited to size bytes. */
FragmentProgram decode_fragment(const uint8_t *data, size_t size);
void run_fragment(const FragmentProgram &program, const TextureSampler &sampler, FragmentBlock &block);

}

#endif

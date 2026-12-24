#include "vsh_rsx.h"
#include "rsx_registers.h"
#include "processor_use.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace rsx::registers;
using rsx::Lanes;
using rsx::be16;
using rsx::be32;
using rsx::ColorFormat;
using rsx::channel_mask;
using rsx::color_format;
using rsx::put16;
using rsx::put32;

namespace {

/* Low three bits of a GL comparison: 1 less, 2 equal, 4 greater. */
template <typename T>
inline bool compare(uint32_t function, T a, T b)
{
    return (function & 1 && a < b) || (function & 2 && a == b) || (function & 4 && a > b);
}

uint32_t to_unorm(float v, float limit)
{
    return v > 0 ? static_cast<uint32_t>(std::min(v, 1.0f) * limit + 0.5f) : 0;
}

float to_srgb(float v)
{
    v = std::clamp(v, 0.0f, 1.0f);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f;
}

/* The frames that PS3_VSH_DUMP_FRAMES=N,N,... asks to keep. */
const std::vector<uint32_t> &chosen_frames()
{
    static const std::vector<uint32_t> frames = [] {
        std::vector<uint32_t> found;
        const char *text = std::getenv("PS3_VSH_DUMP_FRAMES");
        for (char *end = nullptr; text && *text; text = *end ? end + 1 : end) {
            found.push_back(static_cast<uint32_t>(std::strtoul(text, &end, 10)));
            if (end == text)
                break;
        }
        return found;
    }();
    return frames;
}

bool frame_wanted(uint32_t frame)
{
    static const bool fast = std::getenv("PS3_VSH_FAST_RENDER") != nullptr;
    if (fast && !chosen_frames().empty()) /* also the one before, which some effects read */
        return std::any_of(chosen_frames().begin(), chosen_frames().end(),
                           [&](uint32_t chosen) { return chosen == frame + 1 || chosen == frame + 2; });
    static const uint32_t from = [] {
        const char *text = std::getenv("PS3_VSH_DUMP_FROM_FRAME");
        return text ? static_cast<uint32_t>(std::atoi(text)) : 0u;
    }();
    return !fast || !from || frame + 1 >= from;
}

/* PS3_VSH_RSX_TRACE=N describes every draw of frame N. */
uint32_t trace_frame()
{
    static const uint32_t frame = [] {
        const char *text = std::getenv("PS3_VSH_RSX_TRACE");
        return text ? static_cast<uint32_t>(std::atoi(text)) : 0u;
    }();
    return frame;
}

void read_color(ColorFormat format, const uint8_t *p, float out[4])
{
    constexpr float inv = 1.0f / 255.0f;
    out[3] = 1;
    switch (format.layout) {
    case ColorFormat::argb8:
        for (int c = 0; c < 3; ++c) out[c] = static_cast<float>(p[1 + c]) * inv;
        if (!format.opaque) out[3] = static_cast<float>(p[0]) * inv;
        break;
    case ColorFormat::abgr8:
        for (int c = 0; c < 3; ++c) out[c] = static_cast<float>(p[3 - c]) * inv;
        if (!format.opaque) out[3] = static_cast<float>(p[0]) * inv;
        break;
    case ColorFormat::rgb565: {
        const uint32_t v = be16(p);
        out[0] = static_cast<float>(v >> 11) / 31;
        out[1] = static_cast<float>(v >> 5 & 63) / 63;
        out[2] = static_cast<float>(v & 31) / 31;
        break;
    }
    case ColorFormat::xrgb1555: {
        const uint32_t v = be16(p);
        for (int c = 0; c < 3; ++c) out[c] = static_cast<float>(v >> (10 - 5 * c) & 31) / 31;
        break;
    }
    case ColorFormat::b8: out[0] = out[1] = 0; out[2] = static_cast<float>(p[0]) * inv; break;
    case ColorFormat::g8b8:
        out[0] = 0; out[1] = static_cast<float>(p[0]) * inv; out[2] = static_cast<float>(p[1]) * inv; break;
    case ColorFormat::half4:
        for (int c = 0; c < 4; ++c) out[c] = rsx::half_to_float(be16(p + c * 2));
        break;
    case ColorFormat::float4:
        for (int c = 0; c < 4; ++c) out[c] = std::bit_cast<float>(be32(p + c * 4));
        break;
    case ColorFormat::float1: out[0] = std::bit_cast<float>(be32(p)); out[1] = out[2] = 0; break;
    default: out[0] = out[1] = out[2] = 0; break;
    }
}

void write_color(ColorFormat format, uint8_t *p, const float in[4], uint32_t mask)
{
    /* mask: bit 0 R, 1 G, 2 B, 3 A */
    const auto merge = [&](uint32_t old, uint32_t value, uint32_t field, int channel) {
        return mask >> channel & 1 ? (old & ~field) | (value & field) : old;
    };
    switch (format.layout) {
    case ColorFormat::argb8:
        for (int c = 0; c < 3; ++c)
            if (mask >> c & 1) p[1 + c] = static_cast<uint8_t>(to_unorm(in[c], 255));
        if (format.opaque) p[0] = 255;
        else if (mask & 8) p[0] = static_cast<uint8_t>(to_unorm(in[3], 255));
        break;
    case ColorFormat::abgr8:
        for (int c = 0; c < 3; ++c)
            if (mask >> c & 1) p[3 - c] = static_cast<uint8_t>(to_unorm(in[c], 255));
        if (format.opaque) p[0] = 255;
        else if (mask & 8) p[0] = static_cast<uint8_t>(to_unorm(in[3], 255));
        break;
    case ColorFormat::rgb565: {
        uint32_t v = be16(p);
        v = merge(v, to_unorm(in[0], 31) << 11, 0xf800, 0);
        v = merge(v, to_unorm(in[1], 63) << 5, 0x07e0, 1);
        put16(p, merge(v, to_unorm(in[2], 31), 0x001f, 2));
        break;
    }
    case ColorFormat::xrgb1555: {
        uint32_t v = be16(p) | 0x8000;
        v = merge(v, to_unorm(in[0], 31) << 10, 0x7c00, 0);
        v = merge(v, to_unorm(in[1], 31) << 5, 0x03e0, 1);
        put16(p, merge(v, to_unorm(in[2], 31), 0x001f, 2));
        break;
    }
    case ColorFormat::b8:
        if (mask & 4) p[0] = static_cast<uint8_t>(to_unorm(in[2], 255));
        break;
    case ColorFormat::g8b8:
        if (mask & 2) p[0] = static_cast<uint8_t>(to_unorm(in[1], 255));
        if (mask & 4) p[1] = static_cast<uint8_t>(to_unorm(in[2], 255));
        break;
    case ColorFormat::half4:
        for (int c = 0; c < 4; ++c)
            if (mask >> c & 1) put16(p + c * 2, rsx::float_to_half(in[c]));
        break;
    case ColorFormat::float4:
        for (int c = 0; c < 4; ++c)
            if (mask >> c & 1) put32(p + c * 4, std::bit_cast<uint32_t>(in[c]));
        break;
    case ColorFormat::float1:
        if (mask & 1) put32(p, std::bit_cast<uint32_t>(in[0]));
        break;
    default: break;
    }
}

uint32_t stencil_result(uint32_t operation, uint32_t value, uint32_t ref)
{
    switch (operation) {
    case 0: return 0;
    case 0x1e01: return ref;
    case 0x1e02: return std::min(value + 1, 255u);
    case 0x1e03: return value ? value - 1 : 0;
    case 0x150a: return ~value & 255;
    case 0x8507: return (value + 1) & 255;
    case 0x8508: return (value - 1) & 255;
    default: return value;
    }
}

float blend_factor(uint32_t code, int c, const float src[4], const float dst[4], const float constant[4])
{
    switch (code) {
    case 0: return 0;
    case 1: return 1;
    case 0x300: return src[c];
    case 0x301: return 1 - src[c];
    case 0x302: return src[3];
    case 0x303: return 1 - src[3];
    case 0x304: return dst[3];
    case 0x305: return 1 - dst[3];
    case 0x306: return dst[c];
    case 0x307: return 1 - dst[c];
    case 0x308: return c == 3 ? 1 : std::min(src[3], 1 - dst[3]);
    case 0x8001: return constant[c];
    case 0x8002: return 1 - constant[c];
    case 0x8003: return constant[3];
    case 0x8004: return 1 - constant[3];
    default: return 1;
    }
}

float blend_combine(uint32_t equation, float s, float sf, float d, float df)
{
    switch (equation) {
    case 0x8007: return std::min(s, d);
    case 0x8008: return std::max(s, d);
    case 0x800a: return s * sf - d * df;
    case 0x800b: case 0xf005: return d * df - s * sf;
    default: return s * sf + d * df;
    }
}

/* Sub-pixel sample positions in 1/16 pixel, one table per antialias mode. */
struct SampleLayout { int across, down; int x[4], y[4]; };
constexpr SampleLayout single_sample{1, 1, {8}, {8}};
constexpr SampleLayout diagonal2{2, 1, {4, 12}, {4, 12}};
constexpr SampleLayout square4{2, 2, {4, 12, 4, 12}, {4, 4, 12, 12}};
constexpr SampleLayout rotated4{2, 2, {6, 14, 2, 10}, {2, 6, 10, 14}};

const SampleLayout &sample_layout(uint32_t format)
{
    switch (format >> 12 & 15) {
    case 3: return diagonal2;
    case 4: return square4;
    case 5: return rotated4;
    default: return single_sample;
    }
}

}

struct VshRsx::Surface {
    struct Target {
        uint8_t *data{};
        uint32_t pitch{};
        uint32_t mask{};
        bool blend{};
    } color[4], depth;
    ColorFormat format{};
    uint32_t depth_bytes{};
    const SampleLayout *samples{};
    int left{}, top{}, right{}, bottom{};
    int columns{}, rows{}; /* pixels backed by memory */
};

struct VshRsx::Vertex {
    float clip[4];
    float out[16][4];
};

struct VshRsx::Triangle {
    int64_t edge_x[3], edge_y[3], edge_c[3];
    int left, top, right, bottom;
    float w[3], z[3]; /* a, b, c of a*x + b*y + c */
    float attribute[rsx::input_count][4][3];
    bool front;
};

struct VshRsx::Draw {
    Surface surface;
    rsx::FragmentProgram program;
    rsx::Textures textures;
    std::vector<Triangle> triangles;
    uint32_t control;
    uint32_t alpha_function;
    float alpha_reference;
    uint32_t blend_s, blend_d, equation;
    float constant[4];
    uint32_t depth_function, stencil[2][7];
    bool depth_test, depth_write, stencil_test, srgb, simple_output;
    bool interpolated[rsx::input_count];
};

VshRsx::VshRsx() : fb(MAX_FB_W * MAX_FB_H)
{
    for (auto &attribute : immediate_)
        attribute[3] = 1;
    regs_[color_mask / 4] = 0x01010101;
    regs_[color_target / 4] = 1;
    regs_[depth_func / 4] = 0x201;
    regs_[blend_equation / 4] = 0x80068006;
    regs_[scissor_horizontal / 4] = regs_[scissor_vertical / 4] = 4096u << 16;
    regs_[viewport_horizontal / 4] = regs_[viewport_vertical / 4] = 4096u << 16;
    regs_[stencil_write_mask / 4] = regs_[stencil_mask / 4] = 0xff;
    regs_[restart_index / 4] = 0xffffffff;
    regs_[line_width / 4] = 8;
    regs_[point_size / 4] = std::bit_cast<uint32_t>(1.0f);
    regs_[cull_face / 4] = 0x405;
    regs_[front_face / 4] = 0x901;

    const unsigned count = std::min(std::max(1u, std::thread::hardware_concurrency()), 16u) - 1;
    for (unsigned i = 0; i < count; ++i)
        workers_.emplace_back([this] {
            uint64_t seen = 0;
            std::unique_lock lock(pool_mutex_);
            while (true) {
                pool_wake_.wait(lock, [&] { return stopping_ || job_serial_ != seen; });
                if (stopping_)
                    return;
                seen = job_serial_;
                if (!job_)
                    continue;
                ++job_running_;
                while (job_ && job_next_ < job_bottom_) {
                    const int top = job_next_, bottom = std::min(job_bottom_, top + job_step_);
                    job_next_ = bottom;
                    const auto &work = *job_;
                    lock.unlock();
                    work(top, bottom);
                    lock.lock();
                }
                if (!--job_running_)
                    pool_done_.notify_one();
            }
        });
}

VshRsx::~VshRsx()
{
    {
        std::lock_guard lock(pool_mutex_);
        stopping_ = true;
    }
    pool_wake_.notify_all();
    for (auto &worker : workers_)
        worker.join();
}

/* Split [top, bottom) into bands. Each band starts on an even row so quads stay whole. */
void VshRsx::parallel_rows(int top, int bottom, size_t cost, const std::function<void(int, int)> &work)
{
    top &= ~1;
    if (workers_.empty() || cost < 20000 || bottom - top < 16) {
        work(top, bottom);
        return;
    }
    std::unique_lock lock(pool_mutex_);
    job_ = &work;
    job_next_ = top;
    job_bottom_ = bottom;
    job_step_ = std::max(8, (bottom - top) / static_cast<int>((workers_.size() + 1) * 4)) & ~1;
    ++job_serial_;
    pool_wake_.notify_all();
    while (job_next_ < job_bottom_) {
        const int from = job_next_, to = std::min(job_bottom_, from + job_step_);
        job_next_ = to;
        lock.unlock();
        work(from, to);
        lock.lock();
    }
    pool_done_.wait(lock, [&] { return !job_running_; });
    job_ = nullptr;
}

bool VshRsx::rendering() const { return frame_wanted(frame_index); }

bool VshRsx::bind_surface(Surface &s) const
{
    const uint32_t format = reg(surface_format);
    s.format = color_format(format);
    s.samples = &sample_layout(format);
    const uint32_t width = reg(clip_horizontal) >> 16, height = reg(clip_vertical) >> 16;
    s.left = static_cast<int>(reg(clip_horizontal) & 0xffff);
    s.top = static_cast<int>(reg(clip_vertical) & 0xffff);
    s.right = s.left + static_cast<int>(width);
    s.bottom = s.top + static_cast<int>(height);
    const size_t rows = static_cast<size_t>(s.bottom) * static_cast<size_t>(s.samples->down);
    const size_t columns = static_cast<size_t>(s.right) * static_cast<size_t>(s.samples->across);
    if (!width || !height)
        return false;

    const uint32_t target = reg(color_target);
    static constexpr struct { uint32_t offset, pitch, dma, bit; } table[4] = {
        {offset_a, pitch_a, dma_color_a, 1}, {offset_b, pitch_b, dma_color_b, 2},
        {offset_c, pitch_c, dma_color_c, 4}, {offset_d, pitch_d, dma_color_d, 8}};
    bool any = false;
    for (int i = 0; i < 4; ++i) {
        if (!(target & table[i].bit) || !s.format.bytes)
            continue;
        const uint32_t address = resolve(reg(table[i].dma) & 1, reg(table[i].offset));
        const uint32_t row = static_cast<uint32_t>(columns) * s.format.bytes;
        const bool swizzle = (format >> 8 & 15) == 2;
        s.color[i].pitch = swizzle ? row : std::max(reg(table[i].pitch), row);
        s.color[i].data = address ? guest_span_shared(mem_, address,
            (rows - 1) * s.color[i].pitch + row, true) : nullptr;
        const uint32_t extra = reg(color_mask_mrt);
        s.color[i].mask = i ? (extra >> (i * 4) & 8 ? 1u : 0u) | (extra >> (i * 4) & 4 ? 2u : 0u)
                            | (extra >> (i * 4) & 2 ? 4u : 0u) | (extra >> (i * 4) & 1 ? 8u : 0u)
                            : channel_mask(reg(color_mask));
        s.color[i].blend = i ? reg(blend_enable_mrt) >> i & 1 : reg(blend_enable) & 1;
        any |= s.color[i].data != nullptr;
    }
    s.depth_bytes = (format >> 5 & 7) == 1 ? 2 : (format >> 5 & 7) == 2 ? 4 : 0;
    if (s.depth_bytes && reg(pitch_zeta)) {
        const uint32_t address = resolve(reg(dma_zeta) & 1, reg(offset_zeta));
        const uint32_t row = static_cast<uint32_t>(columns) * s.depth_bytes;
        s.depth.pitch = std::max(reg(pitch_zeta), row);
        s.depth.data = address ? guest_span_shared(mem_, address, (rows - 1) * s.depth.pitch + row, true) : nullptr;
    }
    s.columns = s.right;
    s.rows = s.bottom;
    const auto limit = [](uint32_t value, int &low, int &high) {
        low = std::max(low, static_cast<int>(value & 0xffff));
        high = std::min(high, static_cast<int>((value & 0xffff) + (value >> 16)));
    };
    limit(reg(scissor_horizontal), s.left, s.right);
    limit(reg(scissor_vertical), s.top, s.bottom);
    return (any || s.depth.data) && s.left < s.right && s.top < s.bottom;
}

void VshRsx::clear(uint32_t mask)
{
    if (vulkan_) {
        if (rendering())
            vulkan_->clear(*this, mask);
        return;
    }
    Surface s;
    if (!rendering() || !bind_surface(s))
        return;
    const int across = s.samples->across, down = s.samples->down;
    if (mask & 0xf0) {
        const uint32_t value = reg(clear_color);
        const float color[4] = {static_cast<float>(value >> 16 & 255) / 255, static_cast<float>(value >> 8 & 255) / 255,
                                static_cast<float>(value & 255) / 255, static_cast<float>(value >> 24) / 255};
        const uint32_t channels = mask >> 4 & 15;
        for (const auto &target : s.color) {
            if (!target.data)
                continue;
            for (int y = s.top * down; y < s.bottom * down; ++y) {
                uint8_t *row = target.data + static_cast<size_t>(y) * target.pitch;
                for (int x = s.left * across; x < s.right * across; ++x)
                    write_color(s.format, row + static_cast<size_t>(x) * s.format.bytes, color, channels);
            }
        }
    }
    if (mask & 3 && s.depth.data) {
        const uint32_t value = reg(clear_depth);
        const uint32_t keep = (mask & 1 ? 0 : 0xffffff00u) | (mask & 2 ? 0 : 0xffu);
        for (int y = s.top * down; y < s.bottom * down; ++y) {
            uint8_t *row = s.depth.data + static_cast<size_t>(y) * s.depth.pitch;
            for (int x = s.left * across; x < s.right * across; ++x) {
                if (s.depth_bytes == 4)
                    put32(row + x * 4, (be32(row + x * 4) & keep) | (value & ~keep));
                else if (mask & 1)
                    put16(row + x * 2, value & 0xffff);
            }
        }
    }
    textures_.written();
}

void VshRsx::end_primitive()
{
    const uint32_t primitive = reg(begin_end);
    std::vector<uint32_t> elements;
    elements.swap(elements_);
    std::vector<uint32_t> words;
    words.swap(inline_data_);
    if (!primitive || (elements.empty() && words.empty()))
        return;
    ++draws_;
    if (vulkan_) {
        if (rendering()) {
            inline_data_.swap(words);
            vulkan_->draw(*this, elements);
            inline_data_.clear();
        }
        return;
    }
    Draw draw{};
    if (!rendering() || !bind_surface(draw.surface))
        return;

    const uint32_t program = reg(shader_program);
    const uint32_t code = resolve((program & 3) == 2, program & ~3u);
    size_t available = 0;
    const uint8_t *text = nullptr;
    for (size_t size = 16384; code && size >= 256 && !text; size /= 2)
        if ((text = guest_span_shared(mem_, code, size, false)))
            available = size;
    if (!text)
        return;
    draw.program = rsx::decode_fragment(text, available);
    if (!draw.program.valid)
        return;
    for (uint32_t i = 0; i < 16; ++i)
        if (draw.program.textures >> i & 1) {
            const uint32_t *unit = &regs_[(texture_base + i * 32) / 4];
            textures_.bind(mem_, resolve((unit[1] & 3) == 2, unit[0] & 0x7fffffff), unit,
                           reg(texture_control3 + i * 4), draw.textures.units[i]);
        }

    draw.control = reg(shader_control);
    draw.alpha_function = reg(alpha_test_enable) & 1 ? reg(alpha_func) & 7 : 7;
    draw.alpha_reference = draw.surface.format.layout == ColorFormat::half4
        ? rsx::half_to_float(static_cast<uint16_t>(reg(alpha_ref)))
        : static_cast<float>(reg(alpha_ref) & 255) / 255;
    draw.blend_s = reg(blend_sfactor);
    draw.blend_d = reg(blend_dfactor);
    draw.equation = reg(blend_equation);
    for (int c = 0; c < 4; ++c)
        draw.constant[c] = static_cast<float>(reg(blend_color) >> (c == 3 ? 24 : 16 - 8 * c) & 255) / 255;
    draw.depth_test = reg(depth_test) & 1;
    draw.depth_write = draw.depth_test && reg(depth_write) & 1;
    draw.depth_function = reg(depth_func) & 7;
    draw.stencil_test = reg(stencil_enable) & 1 && draw.surface.depth_bytes == 4;
    for (uint32_t side = 0; side < 2; ++side) {
        const uint32_t from = side && reg(two_sided_stencil) & 1 ? back_stencil_write_mask : stencil_write_mask;
        for (uint32_t i = 0; i < 7; ++i)
            draw.stencil[side][i] = reg(from + i * 4);
    }
    draw.srgb = reg(shader_packer) & 1 && draw.surface.format.bytes == 4;
    draw.simple_output = draw.surface.format.layout == ColorFormat::argb8 && draw.surface.color[0].data
        && !draw.surface.color[1].data && !draw.surface.color[2].data && !draw.surface.color[3].data
        && draw.surface.samples == &single_sample && !draw.srgb
        && !(draw.surface.depth.data && (draw.depth_test || draw.stencil_test));
    for (int i = 0; i < rsx::input_count; ++i)
        draw.interpolated[i] = draw.program.inputs >> i & 1 && i != rsx::input_position && i != rsx::input_facing;

    /* Shade each distinct vertex once. */
    std::vector<Vertex> vertices;
    std::vector<uint32_t> order;
    const bool restart = reg(restart_enable) & 1;
    const uint32_t restart_value = reg(restart_index);
    constexpr uint32_t cut = UINT32_MAX;
    const auto shade = [&](uint32_t index, bool from_words) {
        float in[16][4];
        if (from_words)
            fetch_inline(index, in);
        else
            for (int i = 0; i < 16; ++i)
                fetch_attribute(i, index, in[i]);
        Vertex v;
        rsx::run_vertex(vertex_, in, v.out);
        std::copy_n(v.out[0], 4, v.clip);
        vertices.push_back(v);
        return static_cast<uint32_t>(vertices.size() - 1);
    };
    if (!words.empty()) {
        const size_t stride = inline_stride();
        inline_data_.swap(words);
        for (uint32_t i = 0; stride && i < inline_data_.size() * 4 / stride; ++i)
            order.push_back(shade(i, true));
        inline_data_.clear();
    } else {
        std::unordered_map<uint32_t, uint32_t> seen;
        for (const uint32_t element : elements) {
            if (restart && element == restart_value) {
                order.push_back(cut);
                continue;
            }
            const auto [entry, added] = seen.try_emplace(element, 0);
            if (added)
                entry->second = shade(element + reg(base_index), false);
            order.push_back(entry->second);
        }
    }

    const auto triangle = [&](uint32_t a, uint32_t b, uint32_t c) {
        clip_triangle(draw, vertices[a], vertices[b], vertices[c]);
    };
    const float scale_x = std::fabs(regf(viewport_scale)), scale_y = std::fabs(regf(viewport_scale + 4));
    const auto offset_vertex = [&](const Vertex &v, float dx, float dy) {
        Vertex moved = v;
        moved.clip[0] += dx / std::max(scale_x, 1e-6f) * v.clip[3];
        moved.clip[1] += dy / std::max(scale_y, 1e-6f) * v.clip[3];
        return moved;
    };
    const auto quad = [&](const Vertex &a, const Vertex &b, const Vertex &c, const Vertex &d) {
        const uint32_t cull = regs_[cull_enable / 4]; /* lines and points have no facing */
        regs_[cull_enable / 4] = 0;
        clip_triangle(draw, a, b, c);
        clip_triangle(draw, a, c, d);
        regs_[cull_enable / 4] = cull;
    };
    const auto line = [&](uint32_t ia, uint32_t ib) {
        const Vertex &a = vertices[ia], &b = vertices[ib];
        if (!(a.clip[3] > 0) || !(b.clip[3] > 0))
            return;
        const float dx = (b.clip[0] / b.clip[3] - a.clip[0] / a.clip[3]) * scale_x;
        const float dy = (b.clip[1] / b.clip[3] - a.clip[1] / a.clip[3]) * scale_y;
        const float length = std::hypot(dx, dy);
        if (!(length > 0))
            return;
        const float half = std::max(static_cast<float>(reg(line_width)) / 8, 1.0f) / 2;
        const float nx = -dy / length * half, ny = dx / length * half;
        quad(offset_vertex(a, nx, ny), offset_vertex(b, nx, ny), offset_vertex(b, -nx, -ny), offset_vertex(a, -nx, -ny));
    };

    for (size_t start = 0; start < order.size();) {
        const size_t end = static_cast<size_t>(std::find(order.begin() + static_cast<ptrdiff_t>(start), order.end(), cut)
                                               - order.begin());
        const uint32_t *v = order.data() + start;
        rsx::each_primitive(primitive, end - start,
            [&](size_t a, size_t b, size_t c) { triangle(v[a], v[b], v[c]); },
            [&](size_t a, size_t b) { line(v[a], v[b]); },
            [&](size_t i) {
                const Vertex &p = vertices[v[i]];
                const float half = regf(point_size) / 2;
                quad(offset_vertex(p, -half, -half), offset_vertex(p, half, -half),
                     offset_vertex(p, half, half), offset_vertex(p, -half, half));
            });
        start = end + 1;
    }
    if (draw.triangles.empty())
        return;
    int top = draw.surface.bottom, bottom = draw.surface.top;
    size_t cost = 0;
    for (const Triangle &t : draw.triangles) {
        top = std::min(top, t.top);
        bottom = std::max(bottom, t.bottom);
        cost += static_cast<size_t>(t.right - t.left) * static_cast<size_t>(t.bottom - t.top) / 2;
    }
    const auto began = std::chrono::steady_clock::now();
    parallel_rows(top, bottom, cost, [&](int from, int to) { raster_band(draw, from, to); });
    if (trace_frame() == frame_index + 1) {
        const std::chrono::duration<double, std::milli> spent = std::chrono::steady_clock::now() - began;
        std::printf("[RSX] draw %u: primitive %u, %zu vertices, %zu triangles, target 0x%08x format 0x%x %dx%d, "
                    "blend %u 0x%x/0x%x, depth %d, vp %u fp 0x%08x (%zu ops, inputs 0x%x), %.1f ms\n",
                    draws_, primitive, vertices.size(), draw.triangles.size(), reg(offset_a), reg(surface_format) & 0xffff,
                    draw.surface.right, draw.surface.bottom, reg(blend_enable) & 1, draw.blend_s, draw.blend_d,
                    draw.depth_test, vertex_.start, program, draw.program.ops.size(), draw.program.inputs, spent.count());
        for (uint32_t i = 0; i < 16; ++i)
            if (draw.program.textures >> i & 1) {
                const uint32_t *unit = &regs_[(texture_base + i * 32) / 4];
                std::printf("[RSX]   unit %u: 0x%08x format 0x%08x address 0x%08x remap 0x%08x filter 0x%08x size 0x%08x%s\n",
                            i, unit[0], unit[1], unit[2], unit[4], unit[5], unit[6],
                            draw.textures.units[i].kind == rsx::Texture::Kind::none ? " (unbound)" : "");
            }
    }
    textures_.written();
}

/* Clip against w > 0 and a guard band that keeps fixed-point coordinates in range. */
void VshRsx::clip_triangle(Draw &draw, const Vertex &a, const Vertex &b, const Vertex &c) const
{
    constexpr float guard = 8;
    const auto distance = [](const Vertex &v, int plane) {
        switch (plane) {
        case 0: return v.clip[3] - 1e-5f;
        case 1: return guard * v.clip[3] + v.clip[0];
        case 2: return guard * v.clip[3] - v.clip[0];
        case 3: return guard * v.clip[3] + v.clip[1];
        default: return guard * v.clip[3] - v.clip[1];
        }
    };
    bool inside = true;
    for (int plane = 0; plane < 5; ++plane) {
        const float d[3] = {distance(a, plane), distance(b, plane), distance(c, plane)};
        if (!(d[0] >= 0) && !(d[1] >= 0) && !(d[2] >= 0))
            return;
        inside &= d[0] >= 0 && d[1] >= 0 && d[2] >= 0;
    }
    if (inside) {
        setup_triangle(draw, a, b, c);
        return;
    }
    std::vector<Vertex> polygon{a, b, c}, next;
    for (int plane = 0; plane < 5 && polygon.size() > 2; ++plane) {
        next.clear();
        for (size_t i = 0; i < polygon.size(); ++i) {
            const Vertex &p = polygon[i], &q = polygon[(i + 1) % polygon.size()];
            const float dp = distance(p, plane), dq = distance(q, plane);
            if (dp >= 0)
                next.push_back(p);
            if ((dp >= 0) != (dq >= 0)) {
                const float t = dp / (dp - dq);
                Vertex cut;
                for (int k = 0; k < 4; ++k)
                    cut.clip[k] = p.clip[k] + (q.clip[k] - p.clip[k]) * t;
                for (int k = 0; k < 16; ++k)
                    for (int j = 0; j < 4; ++j)
                        cut.out[k][j] = p.out[k][j] + (q.out[k][j] - p.out[k][j]) * t;
                next.push_back(cut);
            }
        }
        polygon.swap(next);
    }
    for (size_t i = 1; i + 1 < polygon.size(); ++i)
        setup_triangle(draw, polygon[0], polygon[i], polygon[i + 1]);
}

void VshRsx::setup_triangle(Draw &draw, const Vertex &a, const Vertex &b, const Vertex &c) const
{
    const Vertex *v[3] = {&a, &b, &c};
    const float *scale = reinterpret_cast<const float *>(&regs_[viewport_scale / 4]);
    const float *offset = reinterpret_cast<const float *>(&regs_[viewport_offset / 4]);
    const float shift[2] = {static_cast<float>(reg(window_offset) & 0xffff), static_cast<float>(reg(window_offset) >> 16)};
    float sx[3], sy[3], sz[3], sw[3];
    int64_t x[3], y[3];
    for (int i = 0; i < 3; ++i) {
        sw[i] = 1 / v[i]->clip[3];
        sx[i] = v[i]->clip[0] * sw[i] * scale[0] + offset[0] + shift[0];
        sy[i] = v[i]->clip[1] * sw[i] * scale[1] + offset[1] + shift[1];
        sz[i] = v[i]->clip[2] * sw[i] * scale[2] + offset[2];
        if (!(std::fabs(sx[i]) < 1e6f) || !(std::fabs(sy[i]) < 1e6f))
            return;
        x[i] = std::llround(sx[i] * 256);
        y[i] = std::llround(sy[i] * 256);
        sx[i] = static_cast<float>(x[i]) / 256;
        sy[i] = static_cast<float>(y[i]) / 256;
    }
    int64_t area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
    if (!area)
        return;
    Triangle t;
    /* Window y points down, so a positive area runs clockwise on screen. */
    t.front = (area > 0) == (reg(front_face) == 0x900);
    if (reg(cull_enable) & 1) {
        const uint32_t face = reg(cull_face);
        if (face == 0x408 || (face == 0x404) == t.front)
            return;
    }
    if (area < 0) {
        std::swap(v[1], v[2]);
        std::swap(x[1], x[2]); std::swap(y[1], y[2]);
        std::swap(sx[1], sx[2]); std::swap(sy[1], sy[2]);
        std::swap(sz[1], sz[2]); std::swap(sw[1], sw[2]);
        area = -area;
    }
    const Surface &s = draw.surface;
    t.left = std::max(s.left, static_cast<int>(*std::min_element(x, x + 3) >> 8));
    t.right = std::min(s.right, static_cast<int>(*std::max_element(x, x + 3) >> 8) + 1);
    t.top = std::max(s.top, static_cast<int>(*std::min_element(y, y + 3) >> 8));
    t.bottom = std::min(s.bottom, static_cast<int>(*std::max_element(y, y + 3) >> 8) + 1);
    if (t.left >= t.right || t.top >= t.bottom)
        return;
    for (int i = 0; i < 3; ++i) {
        const int j = (i + 1) % 3;
        t.edge_x[i] = y[i] - y[j];
        t.edge_y[i] = x[j] - x[i];
        t.edge_c[i] = -(t.edge_x[i] * x[i] + t.edge_y[i] * y[i]);
        /* Top-left rule: samples exactly on the other edges belong to the neighbour. */
        const bool top_left = t.edge_x[i] > 0 || (t.edge_x[i] == 0 && t.edge_y[i] > 0);
        t.edge_c[i] -= !top_left;
    }
    const float inverse = 65536.0f / static_cast<float>(area);
    const auto plane = [&](float p0, float p1, float p2, float out[3]) {
        out[0] = ((p1 - p0) * (sy[2] - sy[0]) - (p2 - p0) * (sy[1] - sy[0])) * inverse;
        out[1] = ((p2 - p0) * (sx[1] - sx[0]) - (p1 - p0) * (sx[2] - sx[0])) * inverse;
        out[2] = p0 - out[0] * sx[0] - out[1] * sy[0];
    };
    plane(sw[0], sw[1], sw[2], t.w);
    plane(sz[0], sz[1], sz[2], t.z);
    const bool back_colors = reg(two_side_light) & 1 && !t.front;
    const bool flat = reg(shade_mode) == 0x1d00;
    for (int i = 0; i < rsx::input_count; ++i) {
        if (!draw.interpolated[i])
            continue;
        const bool is_color = i == rsx::input_color0 || i == rsx::input_color1;
        const int from = rsx::input_outputs[i] + (is_color && back_colors ? 2 : 0);
        for (int k = 0; k < 4; ++k) {
            if (flat && is_color) /* the last vertex provokes */
                plane(c.out[from][k] * sw[0], c.out[from][k] * sw[1], c.out[from][k] * sw[2], t.attribute[i][k]);
            else
                plane(v[0]->out[from][k] * sw[0], v[1]->out[from][k] * sw[1], v[2]->out[from][k] * sw[2],
                      t.attribute[i][k]);
        }
    }
    draw.triangles.push_back(t);
}

void VshRsx::raster_band(const Draw &draw, int band_top, int band_bottom) const
{
    const SampleLayout &layout = *draw.surface.samples;
    const int samples = layout.across * layout.down;
    for (const Triangle &t : draw.triangles) {
        const int top = std::max(t.top, band_top), bottom = std::min(t.bottom, band_bottom);
        for (int y = top & ~1; y < bottom; y += 2) {
            for (int x = t.left & ~3; x < t.right; x += 4) {
                /* Skip a block that lies wholly outside one edge. */
                bool outside = false, inside = x >= t.left && x + 4 <= t.right && y >= top && y + 2 <= bottom;
                for (int e = 0; e < 3 && !outside; ++e) {
                    const int64_t right = t.edge_x[e] * 1024, down = t.edge_y[e] * 512;
                    const int64_t corner = (t.edge_x[e] * x + t.edge_y[e] * y) * 256 + t.edge_c[e];
                    outside = corner + std::max<int64_t>(right, 0) + std::max<int64_t>(down, 0) < 0;
                    inside &= corner + std::min<int64_t>(right, 0) + std::min<int64_t>(down, 0) >= 0;
                }
                if (outside)
                    continue;
                uint8_t coverage[8]{};
                if (inside) {
                    std::memset(coverage, (1 << samples) - 1, sizeof coverage);
                    shade_block(draw, t, x, y, coverage);
                    continue;
                }
                uint32_t any = 0;
                for (int i = 0; i < 8; ++i) {
                    const int px = x + (i & 3), py = y + (i >> 2);
                    if (px < t.left || px >= t.right || py < top || py >= bottom)
                        continue;
                    for (int n = 0; n < samples; ++n) {
                        const int64_t fx = px * 256 + layout.x[n] * 16, fy = py * 256 + layout.y[n] * 16;
                        bool in = true;
                        for (int e = 0; e < 3; ++e)
                            in &= t.edge_x[e] * fx + t.edge_y[e] * fy + t.edge_c[e] >= 0;
                        coverage[i] |= static_cast<uint8_t>(in << n);
                    }
                    any |= coverage[i];
                }
                if (any)
                    shade_block(draw, t, x, y, coverage);
            }
        }
    }
}

void VshRsx::shade_block(const Draw &draw, const Triangle &t, int x, int y, const uint8_t coverage[8]) const
{
    static constexpr Lanes column = {0.5f, 1.5f, 2.5f, 3.5f, 0.5f, 1.5f, 2.5f, 3.5f};
    static constexpr Lanes row = {0.5f, 0.5f, 0.5f, 0.5f, 1.5f, 1.5f, 1.5f, 1.5f};
    const Lanes px = column + static_cast<float>(x), py = row + static_cast<float>(y);
    const auto at = [&](const float plane[3]) { return plane[0] * px + plane[1] * py + plane[2]; };

    rsx::FragmentBlock block;
    std::memset(block.full, 0, sizeof block.full[0] * draw.program.full_count);
    std::memset(block.half, 0, sizeof block.half[0] * draw.program.half_count);
    block.alive = rsx::LaneMask{} - 1;
    block.one_over_w = at(t.w);
    const Lanes w = 1.0f / block.one_over_w;
    const uint32_t inputs = draw.program.inputs;
    for (int i = 0; i < rsx::input_count; ++i) {
        if (!draw.interpolated[i])
            continue;
        for (int c = 0; c < 4; ++c)
            block.in[i][c] = at(t.attribute[i][c]) * w;
        if (i == rsx::input_color0 || i == rsx::input_color1) {
            for (int c = 0; c < 4; ++c) {
                Lanes &v = block.in[i][c];
                v = v > 0.0f ? v : Lanes{};
                v = v < 1.0f ? v : Lanes{} + 1.0f;
            }
        } else if (i >= rsx::input_texcoord0 && reg(texcoord_control + static_cast<uint32_t>(i - rsx::input_texcoord0) * 4) & 1) {
            block.in[i][2] = Lanes{};
            block.in[i][3] = w;
        }
    }
    if (inputs >> rsx::input_position & 1) {
        const uint32_t window = reg(shader_window);
        block.in[0][0] = px;
        block.in[0][1] = window >> 12 & 1 ? static_cast<float>(window & 0xfff) - py : py; /* bottom or top origin */
        block.in[0][2] = at(t.z);
        block.in[0][3] = block.one_over_w;
    }
    if (inputs >> rsx::input_facing & 1)
        for (auto &v : block.in[rsx::input_facing])
            v = Lanes{} + (t.front ? 1.0f : -1.0f);

    rsx::run_fragment(draw.program, draw.textures, block);

    const bool full = draw.control & 0x40;
    static constexpr int full_outputs[4] = {0, 2, 3, 4}, half_outputs[4] = {0, 4, 6, 8};
    const SampleLayout &layout = *draw.surface.samples;
    if (draw.simple_output) {
        rsx::LaneMask write = block.alive;
        const Lanes *color = full ? block.full[0] : block.half[0];
        for (int i = 0; i < 8; ++i)
            if (!coverage[i] || (draw.alpha_function != 7 && !compare(draw.alpha_function, color[3][i], draw.alpha_reference)))
                write[i] = 0;
        write_argb8(draw, x, y, write, color);
        return;
    }
    for (int i = 0; i < 8; ++i) {
        if (!coverage[i] || !block.alive[i])
            continue;
        float color[4][4], depth[4];
        for (int n = 0; n < 4; ++n) {
            const Lanes *from = full ? block.full[full_outputs[n]] : block.half[half_outputs[n]];
            for (int c = 0; c < 4; ++c)
                color[n][c] = from[c][i];
            const int cx = x + (i & 3), cy = y + (i >> 2);
            depth[n] = draw.control & 0xe ? block.full[1][2][i]
                : t.z[0] * (static_cast<float>(cx) + static_cast<float>(layout.x[n]) / 16)
                + t.z[1] * (static_cast<float>(cy) + static_cast<float>(layout.y[n]) / 16) + t.z[2];
        }
        if (draw.alpha_function != 7 && !compare(draw.alpha_function, color[0][3], draw.alpha_reference))
            continue;
        write_fragment(draw, x + (i & 3), y + (i >> 2), coverage[i], color, depth, t.front);
    }
}

namespace {

inline Lanes unit(const Lanes &v)
{
    const Lanes positive = v > 0.0f ? v : Lanes{};
    return positive < 1.0f ? positive : Lanes{} + 1.0f;
}

/* blend_factor and blend_combine for eight fragments at once. */
Lanes factor_lanes(uint32_t code, int c, const Lanes src[4], const Lanes dst[4], const float constant[4])
{
    const Lanes one = Lanes{} + 1.0f;
    switch (code) {
    case 0: return Lanes{};
    case 0x300: return src[c];
    case 0x301: return one - src[c];
    case 0x302: return src[3];
    case 0x303: return one - src[3];
    case 0x304: return dst[3];
    case 0x305: return one - dst[3];
    case 0x306: return dst[c];
    case 0x307: return one - dst[c];
    case 0x308: return c == 3 ? one : src[3] < one - dst[3] ? src[3] : one - dst[3];
    case 0x8001: return Lanes{} + constant[c];
    case 0x8002: return one - constant[c];
    case 0x8003: return Lanes{} + constant[3];
    case 0x8004: return one - constant[3];
    default: return one;
    }
}

}

/* The common case: one A8R8G8B8 target, no multisampling, depth, or stencil. */
void VshRsx::write_argb8(const Draw &draw, int x, int y, const rsx::LaneMask &write, const Lanes shaded[4]) const
{
    const Surface &s = draw.surface;
    const Surface::Target &target = s.color[0];
    const size_t columns = static_cast<size_t>(std::min(4, s.columns - x));
    const int lines = y + 1 < s.rows ? 2 : 1;
    uint8_t *rows[2] = {target.data + static_cast<size_t>(y) * target.pitch + static_cast<size_t>(x) * 4, nullptr};
    rows[1] = rows[0] + target.pitch;
    typedef uint32_t Words __attribute__((vector_size(32)));
    Words old{};
    for (int line = 0; line < lines; ++line)
        std::memcpy(reinterpret_cast<uint8_t *>(&old) + line * 16, rows[line], columns * 4);

    Lanes color[4];
    for (int c = 0; c < 4; ++c)
        color[c] = unit(shaded[c]);
    /* Guest bytes run A, R, G, B, so A is the low byte of a host word. */
    static constexpr int shift[4] = {8, 16, 24, 0};
    if (target.blend) {
        Lanes before[4], mixed[4];
        for (int c = 0; c < 4; ++c)
            before[c] = c == 3 && s.format.opaque ? Lanes{} + 1.0f
                : __builtin_convertvector((old >> static_cast<uint32_t>(shift[c])) & 255u, Lanes) * (1.0f / 255.0f);
        for (int c = 0; c < 4; ++c) {
            const int half = c == 3 ? 16 : 0;
            const uint32_t equation = draw.equation >> half & 0xffff;
            if (equation == 0x8007 || equation == 0x8008) {
                const rsx::LaneMask less = color[c] < before[c];
                mixed[c] = (equation == 0x8007 ? less : ~less) ? color[c] : before[c];
                continue;
            }
            const Lanes from = color[c] * factor_lanes(draw.blend_s >> half & 0xffff, c, color, before, draw.constant);
            const Lanes to = before[c] * factor_lanes(draw.blend_d >> half & 0xffff, c, color, before, draw.constant);
            mixed[c] = unit(equation == 0x800a ? from - to
                            : equation == 0x800b || equation == 0xf005 ? to - from : from + to);
        }
        std::copy_n(mixed, 4, color);
    }
    Words packed{};
    uint32_t channels = 0;
    for (int c = 0; c < 4; ++c)
        if (target.mask >> c & 1 || (c == 3 && s.format.opaque)) {
            const Lanes value = c == 3 && s.format.opaque ? Lanes{} + 255.5f : color[c] * 255.0f + 0.5f;
            packed |= (Words)__builtin_convertvector(value, rsx::LaneMask) << static_cast<uint32_t>(shift[c]);
            channels |= 255u << shift[c];
        }
    const Words keep = ~((Words)write & channels);
    packed = (packed & ~keep) | (old & keep);
    for (int line = 0; line < lines; ++line)
        if (write[line * 4] | write[line * 4 + 1] | write[line * 4 + 2] | write[line * 4 + 3])
            std::memcpy(rows[line], reinterpret_cast<const uint8_t *>(&packed) + line * 16, columns * 4);
}

void VshRsx::write_fragment(const Draw &draw, int x, int y, uint32_t samples, const float color[4][4],
                            const float depth[4], bool front) const
{
    const Surface &s = draw.surface;
    const int across = s.samples->across;
    for (int n = 0; samples >> n; ++n) {
        if (!(samples >> n & 1))
            continue;
        const size_t column = static_cast<size_t>(x * across + n % across);
        const size_t row = static_cast<size_t>(y * s.samples->down + n / across);
        if (s.depth.data && (draw.depth_test || draw.stencil_test)) {
            uint8_t *p = s.depth.data + row * s.depth.pitch + column * s.depth_bytes;
            const uint32_t stored = s.depth_bytes == 4 ? be32(p) : static_cast<uint32_t>(be16(p)) << 8;
            const float z = std::clamp(depth[n], 0.0f, 1.0f);
            const uint32_t value = s.depth_bytes == 4
                ? static_cast<uint32_t>(static_cast<double>(z) * 0xffffff + 0.5) : to_unorm(z, 65535);
            const uint32_t old_depth = s.depth_bytes == 4 ? stored >> 8 : be16(p);
            const bool near = !draw.depth_test || compare(draw.depth_function, value, old_depth);
            uint32_t stencil = stored & 255;
            bool pass = true;
            if (draw.stencil_test) {
                /* write mask, func, ref, mask, fail, zfail, zpass */
                const uint32_t *op = draw.stencil[front ? 0 : 1];
                pass = compare(op[1] & 7, op[2] & op[3] & 255, stencil & op[3]);
                const uint32_t next = stencil_result(!pass ? op[4] : !near ? op[5] : op[6], stencil, op[2] & 255);
                stencil = (stencil & ~op[0]) | (next & op[0] & 255);
            }
            const bool write = pass && near && draw.depth_write;
            if (s.depth_bytes == 4)
                put32(p, (write ? value : old_depth) << 8 | stencil);
            else if (write)
                put16(p, value);
            if (!pass || !near)
                continue;
        }
        for (int i = 0; i < 4; ++i) {
            const Surface::Target &target = s.color[i];
            if (!target.data || !target.mask)
                continue;
            uint8_t *p = target.data + row * target.pitch + column * s.format.bytes;
            float out[4];
            std::copy_n(color[i], 4, out);
            if (draw.srgb)
                for (int c = 0; c < 3; ++c) out[c] = to_srgb(out[c]);
            if (target.blend) {
                float old[4];
                read_color(s.format, p, old);
                if (s.format.bytes <= 4 && s.format.layout != ColorFormat::float1)
                    for (float &v : out) v = v > 0 ? std::min(v, 1.0f) : 0;
                float mixed[4];
                for (int c = 0; c < 4; ++c) {
                    const int shift = c == 3 ? 16 : 0;
                    mixed[c] = blend_combine(draw.equation >> shift & 0xffff,
                        out[c], blend_factor(draw.blend_s >> shift & 0xffff, c, out, old, draw.constant),
                        old[c], blend_factor(draw.blend_d >> shift & 0xffff, c, out, old, draw.constant));
                }
                std::copy_n(mixed, 4, out);
            }
            write_color(s.format, p, out, target.mask);
        }
    }
}

bool VshRsx::use_vulkan(const rsx::VulkanWindow *window)
{
    vulkan_ = rsx::VulkanRenderer::create(window);
    return vulkan_ != nullptr;
}

void VshRsx::before_access(uint64_t address, uint64_t size)
{
    if (vulkan_ && size)
        vulkan_->before_access(mem_, static_cast<uint32_t>(address), size);
}

void VshRsx::after_write(uint64_t address, uint64_t size)
{
    textures_.written();
    if (vulkan_ && size)
        vulkan_->after_write(mem_, static_cast<uint32_t>(address), size);
}

/* NV0039: copy a rectangle of bytes. */
void VshRsx::copy_buffer()
{
    const uint32_t length = reg(copy_length), lines = reg(copy_lines);
    const uint32_t in_step = reg(copy_format) & 255, out_step = reg(copy_format) >> 8 & 255;
    const int32_t in_pitch = static_cast<int32_t>(reg(copy_source_pitch));
    const int32_t out_pitch = static_cast<int32_t>(reg(copy_target_pitch));
    const uint32_t from = resolve(reg(copy_source_dma) & 1, reg(copy_source));
    const uint32_t to = resolve(reg(copy_target_dma) & 1, reg(copy_target));
    if (!from || !to || !length)
        return;
    if (!lines)
        return;
    const auto range = [&](uint32_t start, int32_t pitch, uint32_t step) {
        const int64_t last = static_cast<int64_t>(lines - 1) * pitch;
        return std::pair(static_cast<uint64_t>(start + std::min<int64_t>(last, 0)),
                         static_cast<uint64_t>(std::abs(last)) + (length - 1) * static_cast<uint64_t>(step) + 1);
    };
    const auto [in_start, in_size] = range(from, in_pitch, in_step);
    const auto [out_start, out_size] = range(to, out_pitch, out_step);
    before_access(in_start, in_size);
    before_access(out_start, out_size);
    std::vector<uint8_t> line(length);
    for (uint32_t y = 0; y < lines; ++y) {
        const uint8_t *in = guest_span_shared(mem_, from + static_cast<int64_t>(y) * in_pitch,
                                       (length - 1) * static_cast<size_t>(in_step) + 1, false);
        uint8_t *out = guest_span_shared(mem_, to + static_cast<int64_t>(y) * out_pitch,
                                  (length - 1) * static_cast<size_t>(out_step) + 1, true);
        if (!in || !out)
            return;
        for (uint32_t x = 0; x < length; ++x) line[x] = in[x * in_step];
        for (uint32_t x = 0; x < length; ++x) out[x * out_step] = line[x];
    }
    after_write(out_start, out_size);
}

/* NV308A: pixels written straight into a 2D surface. libgcm patches fragment constants this way.
 * It pads the data to an even word count, so the input can be wider than the output. */
void VshRsx::image_from_cpu(uint32_t index, uint32_t value)
{
    const uint32_t point = reg(cpu_image_point), out = reg(cpu_image_out), in = reg(cpu_image_in);
    const uint32_t bytes = (reg(surface2d_format) & 15) == 4 ? 2 : 4;
    const uint32_t per_word = 4 / bytes;
    const uint32_t row_words = ((in & 0xffff) + per_word - 1) / per_word;
    if (!row_words)
        return;
    const uint32_t row = index / row_words, first = index % row_words * per_word;
    const uint32_t address = resolve(reg(surface2d_target_dma) & 1, reg(surface2d_target));
    if (!address || row >= std::min(out >> 16, in >> 16))
        return;
    const uint64_t line = static_cast<uint64_t>(address)
        + static_cast<uint64_t>((point >> 16) + row) * (reg(surface2d_pitch) >> 16) + (point & 0xffff) * bytes;
    before_access(line + first * bytes, 4);
    for (uint32_t i = 0; i < per_word; ++i) {
        const uint32_t column = first + i;
        if (column >= std::min(out & 0xffff, in & 0xffff))
            break;
        uint8_t *p = guest_span_shared(mem_, line + column * bytes, bytes, true);
        for (uint32_t b = 0; p && b < bytes; ++b)
            p[b] = static_cast<uint8_t>(value >> (24 - (i * bytes + b) * 8));
    }
    after_write(line + first * bytes, 4);
}

/* NV3089: scaled copy from memory to a pitched or swizzled 2D surface. */
void VshRsx::scaled_image()
{
    const uint32_t out_point = reg(scaled_out_point), out_size = reg(scaled_out_size);
    const uint32_t clip_point = reg(scaled_clip_point), clip_size = reg(scaled_clip_size);
    const uint32_t in_width = reg(scaled_in_size) & 0xffff, in_height = reg(scaled_in_size) >> 16;
    const uint32_t in_pitch = reg(scaled_in_format) & 0xffff, format = reg(scaled_format);
    const uint32_t in_bytes = format == 7 ? 2 : format == 8 || format == 9 ? 1 : 4;
    const bool swizzle = reg(scaled_surface) == context_swizzle2d;
    const uint32_t target_format = swizzle ? reg(swizzle2d_format) & 15 : reg(surface2d_format) & 15;
    const uint32_t out_bytes = target_format == 4 ? 2 : target_format == 1 ? 1 : 4;
    const uint32_t from = resolve(reg(scaled_dma) & 1, reg(scaled_offset));
    const uint32_t to = swizzle ? resolve(reg(swizzle2d_dma) & 1, reg(swizzle2d_offset))
                                : resolve(reg(surface2d_target_dma) & 1, reg(surface2d_target));
    if (!from || !to || !in_width || !in_height)
        return;
    const uint32_t out_pitch = reg(surface2d_pitch) >> 16;
    const uint32_t log_w = reg(swizzle2d_format) >> 16 & 255, log_h = reg(swizzle2d_format) >> 24;
    const int left = static_cast<int16_t>(out_point), top = static_cast<int16_t>(out_point >> 16);
    const int x0 = std::max(left, static_cast<int>(static_cast<int16_t>(clip_point)));
    const int y0 = std::max(top, static_cast<int>(static_cast<int16_t>(clip_point >> 16)));
    const int x1 = std::min(left + static_cast<int>(out_size & 0xffff), static_cast<int16_t>(clip_point) + static_cast<int>(clip_size & 0xffff));
    const int y1 = std::min(top + static_cast<int>(out_size >> 16), static_cast<int16_t>(clip_point >> 16) + static_cast<int>(clip_size >> 16));
    const int64_t step_x = static_cast<int32_t>(reg(scaled_dsdx)), step_y = static_cast<int32_t>(reg(scaled_dtdy));
    const int64_t origin_x = static_cast<int64_t>(reg(scaled_in) & 0xffff) << 16, origin_y = static_cast<int64_t>(reg(scaled_in) >> 16) << 16;
    const bool smooth = reg(scaled_in_format) >> 24 & 1 && in_bytes == 4 && out_bytes == 4
        && (step_x != 1 << 20 || step_y != 1 << 20);
    const uint64_t written = swizzle ? (uint64_t{1} << std::min(log_w + log_h, 24u)) * out_bytes
                                     : static_cast<uint64_t>(std::max(y1, 0)) * out_pitch;
    /* in: the source, where guest memory doesn't have it. The registers may have changed by then. */
    const auto run = [=, this](const uint8_t *in) {
        const auto texel = [&](int64_t x, int64_t y) {
            x = std::clamp<int64_t>(x, 0, in_width - 1);
            y = std::clamp<int64_t>(y, 0, in_height - 1);
            const uint64_t at = static_cast<uint64_t>(y) * in_pitch + static_cast<uint64_t>(x) * in_bytes;
            return in ? in + at : guest_span_shared(mem_, from + at, in_bytes, false);
        };
        for (int y = std::max(y0, 0); y < y1; ++y)
            for (int x = std::max(x0, 0); x < x1; ++x) {
                int64_t u = origin_x + (x - left) * step_x, v = origin_y + (y - top) * step_y;
                uint32_t value;
                if (smooth) {
                    u += step_x / 2 - (1 << 19);
                    v += step_y / 2 - (1 << 19);
                    const uint32_t au = static_cast<uint32_t>(u >> 12 & 255), av = static_cast<uint32_t>(v >> 12 & 255);
                    const uint8_t *t[4] = {texel(u >> 20, v >> 20), texel((u >> 20) + 1, v >> 20),
                                           texel(u >> 20, (v >> 20) + 1), texel((u >> 20) + 1, (v >> 20) + 1)};
                    if (!t[0] || !t[1] || !t[2] || !t[3])
                        return;
                    value = 0;
                    for (int c = 0; c < 4; ++c)
                        value = value << 8 | ((t[0][c] * (256 - au) + t[1][c] * au) * (256 - av)
                                              + (t[2][c] * (256 - au) + t[3][c] * au) * av) >> 16;
                } else {
                    const uint8_t *t = texel(u >> 20, v >> 20);
                    if (!t)
                        return;
                    value = in_bytes == 4 ? be32(t) : in_bytes == 2 ? be16(t) : *t;
                }
                if (in_bytes == 4 && format == 4)
                    value |= 0xff000000;
                if (in_bytes == 2 && out_bytes == 4)
                    value = 0xff000000 | (value >> 11) * 255 / 31 << 16 | (value >> 5 & 63) * 255 / 63 << 8 | (value & 31) * 255 / 31;
                else if (in_bytes == 4 && out_bytes == 2)
                    value = (value >> 8 & 0xf800) | (value >> 5 & 0x07e0) | (value >> 3 & 0x001f);
                uint64_t position = static_cast<uint64_t>(y) * out_pitch + static_cast<uint64_t>(x) * out_bytes;
                if (swizzle) {
                    uint32_t index = 0, shift = 0;
                    const uint32_t shared = std::min(log_w, log_h);
                    for (uint32_t i = 0; i < shared; ++i) {
                        index |= (static_cast<uint32_t>(x) >> i & 1) << shift++;
                        index |= (static_cast<uint32_t>(y) >> i & 1) << shift++;
                    }
                    index |= static_cast<uint32_t>(log_w > shared ? x >> shared : y >> shared) << shift;
                    position = static_cast<uint64_t>(index) * out_bytes;
                }
                uint8_t *p = guest_span_shared(mem_, to + position, out_bytes, true);
                if (!p)
                    return;
                if (out_bytes == 4) put32(p, value);
                else if (out_bytes == 2) put16(p, value);
                else *p = static_cast<uint8_t>(value);
            }
        after_write(to, written);
    };
    /* VSH copies small results this way and reads them with the CPU, so they have to reach guest memory. It waits for
     * a label before it does, as the RSX works at its own pace. */
    const uint64_t size = static_cast<uint64_t>(in_height - 1) * in_pitch + static_cast<uint64_t>(in_width) * in_bytes;
    before_access(to, written);
    if (vulkan_ && vulkan_->read_later(mem_, from, size, to, written, run))
        return;
    before_access(from, size);
    run(nullptr);
}

void VshRsx::settle(bool wait)
{
    if (vulkan_)
        vulkan_->settle(wait);
}

void VshRsx::method(guest_image *mem, const lv2_boot *lv2, uint32_t m, uint32_t arg)
{
    mem_ = mem;
    lv2_ = lv2;
    if (m >= sizeof regs_)
        return;
    if (capture_)
        capture_->before(*this, m, arg);
    run_method(m, arg);
    if (capture_)
        capture_->after(*this, m, arg);
}

void VshRsx::run_method(uint32_t m, uint32_t arg)
{
    if (m == begin_end && !arg)
        end_primitive(); /* needs the primitive type that is about to be overwritten */
    regs_[m / 4] = arg;

    if (m >= transform_constant && m < transform_constant + 0x80) {
        const uint32_t word = constant_load_ * 4 + constant_words_++;
        if (word < rsx::vertex_constant_count * 4)
            vertex_.constants[word / 4][word % 4] = std::bit_cast<float>(arg);
        return;
    }
    if (m >= transform_program && m < transform_program + 0x80) {
        if (program_load_ < rsx::vertex_instruction_count * 4)
            vertex_.program[program_load_++] = arg;
        return;
    }
    if (m >= data4f && m < data4f + 0x100) {
        immediate_[(m - data4f) / 16][m / 4 % 4] = std::bit_cast<float>(arg);
        return;
    }
    if (m >= data4ub && m < data4ub + 0x40) {
        for (int c = 0; c < 4; ++c)
            immediate_[(m - data4ub) / 4][c] = static_cast<float>(arg >> (8 * c) & 255) / 255;
        return;
    }
    if (m >= data2f && m < data2f + 0x80) {
        float *v = immediate_[(m - data2f) / 8];
        v[m / 4 % 2] = std::bit_cast<float>(arg);
        v[2] = 0;
        v[3] = 1;
        return;
    }
    if (m >= cpu_image_color && m < cpu_image_color + 0x1c00) {
        image_from_cpu((m - cpu_image_color) / 4, arg);
        return;
    }
    switch (m) {
    case begin_end:
        elements_.clear();
        inline_data_.clear();
        break;
    case draw_arrays:
        for (uint32_t i = 0; i <= arg >> 24; ++i)
            elements_.push_back((arg & 0xffffff) + i);
        break;
    case draw_index_array: {
        const bool wide = !(reg(index_dma) >> 4 & 1);
        const uint32_t size = wide ? 4 : 2, count = (arg >> 24) + 1;
        const uint32_t base = resolve(reg(index_dma) & 1, reg(index_address));
        const uint8_t *p = base ? guest_span_shared(mem_, static_cast<uint64_t>(base) + static_cast<uint64_t>(arg & 0xffffff) * size,
                                             static_cast<size_t>(count) * size, false) : nullptr;
        for (uint32_t i = 0; p && i < count; ++i)
            elements_.push_back(wide ? be32(p + i * 4) : be16(p + i * 2));
        break;
    }
    case element16:
        elements_.push_back(arg & 0xffff);
        elements_.push_back(arg >> 16);
        break;
    case element32: elements_.push_back(arg); break;
    case inline_array: inline_data_.push_back(arg); break;
    case clear_surface: clear(arg); break;
    case program_load: program_load_ = arg * 4; break;
    case program_start: vertex_.start = arg & 511; break;
    case branch_bits: vertex_.branch_bits = arg; break;
    case constant_load: constant_load_ = arg; constant_words_ = 0; break;
    case copy_notify: copy_buffer(); break;
    case scaled_in: scaled_image(); break;
    default: break;
    }
}

void VshRsx::load(const rsx::Capture::Header &header)
{
    std::memcpy(regs_, header.regs, sizeof regs_);
    vertex_ = header.vertex;
    std::memcpy(immediate_, header.immediate, sizeof immediate_);
    program_load_ = header.program_load;
    constant_load_ = header.constant_load;
    constant_words_ = header.constant_words;
}

void VshRsx::on_flip(guest_image *mem, const lv2_boot *lv2, uint32_t buffer)
{
    /* PS3_VSH_RSX_CAPTURE=N records frame N. */
    static const char *wanted = std::getenv("PS3_VSH_RSX_CAPTURE");
    if (capture_) {
        capture_->end(buffer);
        capture_.reset();
    } else if (wanted && frame_index + 2 == static_cast<uint32_t>(std::atoi(wanted)) && mem_) {
        char path[64];
        std::snprintf(path, sizeof path, "work/capture-%s.rsxcap", wanted);
        const uint32_t load[3] = {program_load_, constant_load_, constant_words_};
        capture_ = rsx::Capture::open(path, *this, load);
        std::printf("[RSX] Capturing frame %s to %s\n", wanted, path);
    }
    ++frame_index;
    settle(true);
    /* PS3_VSH_FPS=1 logs the frame rate every two seconds. */
    static const bool log_rate = std::getenv("PS3_VSH_FPS") != nullptr;
    if (log_rate) {
        static auto since = std::chrono::steady_clock::now();
        static uint32_t counted = 0;
        ++counted;
        const std::chrono::duration<double> passed = std::chrono::steady_clock::now() - since;
        if (passed.count() >= 2) {
            std::printf("[RSX] %.1f frames per second (frame %u)\n", counted / passed.count(), frame_index);
            std::printf("[USE] %s\n", processor_use::report(passed.count()).c_str());
            std::fflush(stdout);
            since = std::chrono::steady_clock::now();
            counted = 0;
        }
    }
    const uint32_t draws = draws_;
    draws_ = 0;
    textures_.begin_frame();
    if (mem_)
        guest_watch_tick(mem_);
    /* VSH names the buffer by its offset in local memory, libgcm by its index. */
    const uint32_t *const offsets = lv2->rsx_display_offset;
    const uint32_t *const named = buffer ? std::find(offsets, offsets + 8, buffer) : offsets + 8;
    buffer = named != offsets + 8 ? static_cast<uint32_t>(named - offsets) : buffer & 7;
    if (!lv2->rsx_display_w || !lv2->rsx_display_h || !frame_wanted(frame_index - 1))
        return;
    fb_w = std::min(lv2->rsx_display_w, MAX_FB_W);
    fb_h = std::min(lv2->rsx_display_h, MAX_FB_H);
    const uint32_t pitch = lv2->rsx_display_pitch[buffer] ? lv2->rsx_display_pitch[buffer] : fb_w * 4;
    static const char *from = std::getenv("PS3_VSH_DUMP_FROM_FRAME");
    const uint32_t address = UINT32_C(0xc0000000) + lv2->rsx_display_offset[buffer];
    if (vulkan_) {
        mem_ = mem;
        lv2_ = lv2;
        vulkan_->flip(*this, address, pitch, fb_w, fb_h, wants_pixels || from || !chosen_frames().empty() ? fb.data() : nullptr);
    } else {
        const uint8_t *data = guest_span_shared(mem, address, static_cast<size_t>(fb_h - 1) * pitch + fb_w * 4, false);
        if (!data)
            return;
        for (uint32_t y = 0; y < fb_h; ++y)
            for (uint32_t x = 0; x < fb_w; ++x)
                fb[y * fb_w + x] = be32(data + static_cast<size_t>(y) * pitch + x * 4) | 0xff000000;
    }

    static const char *stop = std::getenv("PS3_VSH_EXIT_AFTER_FRAME");
    const bool chosen = std::find(chosen_frames().begin(), chosen_frames().end(), frame_index) != chosen_frames().end();
    if (draws && (chosen || (from && frame_index >= static_cast<uint32_t>(std::atoi(from)) && frame_index % 10 == 0))) {
        char path[64];
        std::snprintf(path, sizeof path, "work/rsx_frame_%u.ppm", frame_index);
        if (FILE *file = std::fopen(path, "wb")) {
            std::fprintf(file, "P6\n%u %u\n255\n", fb_w, fb_h);
            std::vector<uint8_t> row(fb_w * 3);
            for (uint32_t y = 0; y < fb_h; ++y) {
                for (uint32_t x = 0; x < fb_w; ++x)
                    for (uint32_t c = 0; c < 3; ++c)
                        row[x * 3 + c] = static_cast<uint8_t>(fb[y * fb_w + x] >> (16 - 8 * c));
                std::fwrite(row.data(), 1, row.size(), file);
            }
            std::fclose(file);
            std::printf("[RSX] Dumped %ux%u frame #%u (%u draws) -> %s\n", fb_w, fb_h, frame_index, draws, path);
            std::fflush(stdout);
        }
    }
    if (stop && frame_index >= static_cast<uint32_t>(std::atoi(stop)))
        std::_Exit(0);
}

#include "rsx_vulkan.h"

#include <cstdio>

#ifdef PS3_VSH_VULKAN

#include "rsx_registers.h"
#include "rsx_shader.h"
#include "rsx_spirv.h"
#include "rsx_texture.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace rsx {

using namespace registers;

namespace {

#define INSTANCE_FUNCTIONS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceFeatures2) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceFormatProperties) X(EnumerateDeviceExtensionProperties) X(CreateDevice) X(GetDeviceProcAddr)
#define SURFACE_FUNCTIONS(X) \
    X(GetPhysicalDeviceSurfaceSupportKHR) X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(GetPhysicalDeviceSurfaceFormatsKHR) X(GetPhysicalDeviceSurfacePresentModesKHR) X(DestroySurfaceKHR)
#define SWAPCHAIN_FUNCTIONS(X) \
    X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) X(AcquireNextImageKHR) X(QueuePresentKHR)
#define DEVICE_FUNCTIONS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueWaitIdle) X(QueueSubmit) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) \
    X(BindBufferMemory) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler) X(CreateShaderModule) \
    X(DestroyShaderModule) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(ResetDescriptorPool) \
    X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateGraphicsPipelines) X(DestroyPipeline) \
    X(CreatePipelineCache) X(DestroyPipelineCache) X(CreateCommandPool) X(DestroyCommandPool) X(ResetCommandPool) \
    X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CreateFence) X(DestroyFence) \
    X(WaitForFences) X(ResetFences) X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) \
    X(CmdResetQueryPool) X(CmdWriteTimestamp) X(CreateSemaphore) X(DestroySemaphore) X(CmdPipelineBarrier) \
    X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CmdCopyImage) X(CmdBlitImage) X(CmdClearColorImage) \
    X(CmdBeginRendering) X(CmdEndRendering) X(CmdClearAttachments) X(CmdBindPipeline) X(CmdBindDescriptorSets) \
    X(CmdBindVertexBuffers2) X(CmdBindIndexBuffer) X(CmdDrawIndexed) X(CmdSetViewport) X(CmdSetScissor) \
    X(CmdSetBlendConstants) X(CmdSetCullMode) X(CmdSetFrontFace) X(CmdSetDepthTestEnable) X(CmdSetDepthWriteEnable) \
    X(CmdSetDepthCompareOp) X(CmdSetStencilTestEnable) X(CmdSetStencilOp) X(CmdSetStencilCompareMask) \
    X(CmdSetStencilWriteMask) X(CmdSetStencilReference)

struct Functions {
#define DECLARE(name) PFN_vk##name name{};
    INSTANCE_FUNCTIONS(DECLARE) SURFACE_FUNCTIONS(DECLARE) SWAPCHAIN_FUNCTIONS(DECLARE) DEVICE_FUNCTIONS(DECLARE)
#undef DECLARE
};

PFN_vkGetInstanceProcAddr system_loader()
{
#ifdef _WIN32
    static const HMODULE library = LoadLibraryA("vulkan-1.dll");
    return library ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        reinterpret_cast<void *>(GetProcAddress(library, "vkGetInstanceProcAddr"))) : nullptr;
#else
#ifdef __APPLE__
    static void *const library = dlopen("libvulkan.1.dylib", RTLD_NOW);
#else
    static void *const library = dlopen("libvulkan.so.1", RTLD_NOW);
#endif
    return library ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr")) : nullptr;
#endif
}

struct Failure : std::runtime_error {
    Failure(const char *what, VkResult result)
        : std::runtime_error(std::string("Vulkan: ") + what + " (" + std::to_string(result) + ")") {}
};

void check(VkResult result, const char *what)
{
    if (result != VK_SUCCESS)
        throw Failure(what, result);
}

constexpr uint32_t page_size = 4096;
/* Large ranges are sampled: 64 bytes of every page. */
uint64_t page_hash(const uint8_t *page, size_t bytes, bool all)
{
    uint64_t h = bytes;
    const size_t from = all || bytes < 128 ? 0 : 1984 % (bytes - 64) & ~size_t{7}, to = all || bytes < 128 ? bytes : from + 64;
    size_t i = from;
    for (; i + 8 <= to; i += 8) {
        uint64_t v;
        std::memcpy(&v, page + i, 8);
        h = (h ^ v) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    for (; i < to; ++i)
        h = (h ^ page[i]) * 0x100000001b3ull;
    return h;
}

struct Memory {
    VkDeviceMemory block{};
    VkDeviceSize offset{}, size{};
    uint32_t type{};
};

struct Image {
    VkImage handle{};
    Memory memory;
    VkFormat format{};
    VkImageAspectFlags aspect{};
    uint32_t width{}, height{}, levels{1};
    VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
    std::map<uint32_t, VkImageView> views; /* by component mapping, or 0 for rendering */
};

struct Slice {
    VkBuffer buffer{};
    VkDeviceSize offset{};
    uint8_t *data{};
};

/* A render target: one rectangle of guest memory. */
struct Target {
    uint32_t address{}, pitch{};
    ColorFormat format{};
    bool depth{};
    uint32_t width{}, height{};
    Image image;
    bool newer{};       /* guest memory is out of date */
    uint64_t version{}; /* changes with the contents */
    std::vector<uint64_t> pages; /* guest memory as of the last sync */
    uint64_t watch{}; /* what guest_watch said then */
    uint32_t checked_frame{}, checked_epoch{}, used{};

    uint64_t size() const { return static_cast<uint64_t>(height - 1) * pitch + width * format.bytes; }
    bool overlaps(uint32_t from, uint64_t bytes) const
    {
        return address < from + bytes && from < address + size();
    }
};

/* Guest pixels to image pixels and back. The conversions are their own inverses except for ARGB. */
void convert(const Target &t, uint8_t *out, const uint8_t *in, uint32_t count, bool to_guest)
{
    const auto words = [&](auto function) {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t v;
            std::memcpy(&v, in + i * 4, 4);
            v = function(v);
            std::memcpy(out + i * 4, &v, 4);
        }
    };
    const auto swap16 = [&](uint32_t halves) {
        for (uint32_t i = 0; i < halves; ++i) {
            uint16_t v;
            std::memcpy(&v, in + i * 2, 2);
            v = static_cast<uint16_t>(v << 8 | v >> 8);
            std::memcpy(out + i * 2, &v, 2);
        }
    };
    switch (t.format.layout) {
    case ColorFormat::argb8:
        if (to_guest)
            words([](uint32_t v) { return std::rotl(v, 8); });
        else
            words([](uint32_t v) { return std::rotr(v, 8); });
        break;
    case ColorFormat::abgr8: words([](uint32_t v) { return __builtin_bswap32(v); }); break;
    case ColorFormat::rgb565: case ColorFormat::xrgb1555: swap16(count); break;
    case ColorFormat::half4: swap16(count * 4); break;
    case ColorFormat::float4: case ColorFormat::float1:
        count *= t.format.bytes / 4;
        words([](uint32_t v) { return __builtin_bswap32(v); });
        break;
    default: std::memcpy(out, in, static_cast<size_t>(count) * t.format.bytes); break;
    }
}

VkFormat native_format(ColorFormat format)
{
    switch (format.layout) {
    case ColorFormat::argb8: case ColorFormat::abgr8: return VK_FORMAT_R8G8B8A8_UNORM;
    case ColorFormat::rgb565: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case ColorFormat::xrgb1555: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case ColorFormat::b8: return VK_FORMAT_R8_UNORM;
    case ColorFormat::g8b8: return VK_FORMAT_R8G8_UNORM;
    case ColorFormat::half4: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case ColorFormat::float4: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case ColorFormat::float1: return VK_FORMAT_R32_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

VkBlendFactor blend_factor(uint32_t code)
{
    switch (code) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp blend_operation(uint32_t code)
{
    switch (code) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800a: return VK_BLEND_OP_SUBTRACT;
    case 0x800b: case 0xf005: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
    }
}

VkStencilOp stencil_operation(uint32_t code)
{
    switch (code) {
    case 0: return VK_STENCIL_OP_ZERO;
    case 0x1e01: return VK_STENCIL_OP_REPLACE;
    case 0x1e02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1e03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150a: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

VkSamplerAddressMode address_mode(uint8_t mode)
{
    switch (mode) {
    case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 6: case 7: case 8: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

struct Vertex {
    float out[16][4];
};

typedef std::array<float, 4> Vector;

struct VertexModule {
    VkShaderModule module{};
    uint32_t inputs{};
};

struct PipelineKey {
    VkShaderModule vertex, fragment;
    uint32_t inputs;
    VkFormat color[4], depth;
    uint32_t blend_enable, source, destination, equation;
    uint32_t masks; /* four bits per target */

    bool operator<(const PipelineKey &other) const { return std::memcmp(this, &other, sizeof *this) < 0; }
};

/* Where the time goes, reported every two seconds with PS3_VSH_FPS=1. */
struct Profile {
    enum Part { targets, textures, vertices, shaders, commands, stalled, waiting, display, parts };
    static constexpr const char *names[parts] = {"targets", "textures", "vertices", "new shaders", "commands", "stalls",
                                                 "waiting for the GPU", "display"};
    static constexpr uint32_t queries = 2048;
    struct Pass {
        uint32_t width, height, samples, draws;
        VkFormat format;
        double pixels;
    };
    struct Sum {
        double time{}, pixels{};
        uint32_t passes{}, draws{};
    };
    typedef std::chrono::steady_clock Clock;

    bool on{};
    double tick{}; /* milliseconds of one GPU timestamp step */
    std::array<double, parts> cpu{};
    std::map<std::tuple<uint32_t, uint32_t, uint32_t, VkFormat>, Sum> gpu;
    double gpu_total{};
    uint32_t frames{}, copies{}, stalls{};
    Clock::time_point since{Clock::now()};

    /* Time inside a scope counts for the innermost one only. */
    struct Scope {
        Profile &profile;
        Part part;
        Scope *outer;
        Clock::time_point start;

        Scope(Profile &p, Part what) : profile(p), part(what), outer(p.scope)
        {
            if (!p.on)
                return;
            start = Clock::now();
            if (outer)
                p.cpu[outer->part] += milliseconds(outer->start, start);
            p.scope = this;
        }
        ~Scope()
        {
            if (!profile.on)
                return;
            const Clock::time_point end = Clock::now();
            profile.cpu[part] += milliseconds(start, end);
            profile.scope = outer;
            if (outer)
                outer->start = end;
        }
        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;
    };
    Scope *scope{};

    static double milliseconds(Clock::time_point from, Clock::time_point to)
    {
        return std::chrono::duration<double, std::milli>(to - from).count();
    }

    void report()
    {
        ++frames;
        if (!on || milliseconds(since, Clock::now()) < 2000)
            return;
        const double each = 1.0 / frames;
        std::printf("[CPU] per frame:");
        for (int i = 0; i < parts; ++i)
            std::printf(" %s %.2f%s", names[i], cpu[i] * each, i + 1 < parts ? "," : " ms");
        std::printf("; %.1f stalls, %.1f copies\n[GPU] %.2f ms per frame", stalls * each, copies * each, gpu_total * each);
        std::vector<std::pair<double, std::string>> lines;
        for (const auto &[key, sum] : gpu) {
            char text[160];
            std::snprintf(text, sizeof text, "%ux%u x%u format %d: %.2f ms, %.1f passes, %.0f draws, %.1f Mpx",
                          std::get<0>(key), std::get<1>(key), std::get<2>(key), static_cast<int>(std::get<3>(key)),
                          sum.time * each, sum.passes * each, sum.draws * each, sum.pixels * each / 1e6);
            lines.emplace_back(sum.time, text);
        }
        std::sort(lines.rbegin(), lines.rend());
        for (size_t i = 0; i < std::min<size_t>(lines.size(), 6); ++i)
            std::printf("%s%s", i ? "; " : ": ", lines[i].second.c_str());
        std::printf("\n");
        std::fflush(stdout);
        cpu = {};
        gpu.clear();
        gpu_total = 0;
        frames = copies = stalls = 0;
        since = Clock::now();
    }
};

class Renderer final : public VulkanRenderer {
public:
    explicit Renderer(const VulkanWindow *window);
    ~Renderer() override;

    void draw(const State &state, const std::vector<uint32_t> &elements) override;
    void clear(const State &state, uint32_t mask) override;
    void before_access(guest_image *memory, uint32_t address, uint64_t size) override;
    bool read_later(guest_image *memory, uint32_t address, uint64_t size, uint32_t written, uint64_t written_size,
                    Then then) override;
    void settle(bool wait) override;
    void after_write(guest_image *memory, uint32_t address, uint64_t size) override;
    void flip(const State &state, uint32_t address, uint32_t pitch, uint32_t width, uint32_t height,
              uint32_t *pixels) override;
    void sync(guest_image *memory) override;
    uint32_t errors() const override { return errors_; }
    void set_vsync(bool enabled) override
    {
        if (vsync_ == enabled)
            return;
        vsync_ = enabled;
        if (swapchain_)
            destroy_swapchain();
    }
    void set_aspect_mode(AspectMode mode) override { aspect_mode_ = mode; }

private:
    typedef std::shared_ptr<Target> TargetPointer;

    struct Block {
        VkDeviceMemory memory{};
        VkDeviceSize size{};
        std::map<VkDeviceSize, VkDeviceSize> free; /* offset to size */
    };
    struct Chunk {
        VkBuffer buffer{};
        Memory memory;
        uint8_t *data{};
        VkDeviceSize size{};
    };
    struct Frame {
        VkCommandPool pool{};
        std::vector<VkCommandBuffer> commands;
        size_t next_command{};
        VkFence fence{};
        VkSemaphore acquired{};
        std::vector<Chunk> chunks;
        size_t chunk{};
        VkDeviceSize used{};
        std::vector<VkDescriptorPool> sets;
        size_t set_pool{};
        std::vector<Image> garbage;
        VkQueryPool times{};
        std::vector<Profile::Pass> passes;
    };
    struct Bound {
        TargetPointer color[4], depth;
        uint32_t masks{};
        int left{}, top{}, right{}, bottom{};
        uint32_t across{1}, down{1};
        uint32_t width{}, height{};
    };
    struct Upload {
        Image image;
        uint64_t hash{};
        uint32_t used{};
    };
    struct Copy {
        Image image;
        std::weak_ptr<Target> source;
        uint64_t version{};
        uint64_t hash{}; /* of the levels outside the target */
        uint32_t used{};
    };
    struct Mesh {
        uint32_t inputs{};
        VkBuffer buffers[16]{};
        VkDeviceSize offsets[16]{}, strides[16]{};
        std::vector<uint32_t> indices;
        bool faceless{}; /* lines and points */
    };

    void create_instance(const VulkanWindow *window);
    void create_device();
    void create_layouts();
    void create_swapchain();
    void destroy_swapchain();

    uint32_t memory_type(uint32_t allowed, VkMemoryPropertyFlags wanted) const;
    Memory allocate(const VkMemoryRequirements &needs, VkMemoryPropertyFlags wanted, bool alone);
    void release(const Memory &memory);
    Image create_image(VkFormat format, uint32_t width, uint32_t height, uint32_t levels, VkImageUsageFlags usage);
    void destroy_image(Image &image);
    void retire(Image &image);
    VkImageView view(Image &image, uint32_t mapping);
    Slice stream(VkDeviceSize size);

    Frame &frame() { return frames_[current_]; }
    void begin_commands();
    void submit(VkSemaphore wait, VkSemaphore signal, VkFence fence);
    void begin_frame();
    void read_times(Frame &f);
    void finish_now();
    void barrier(VkImage image, VkImageAspectFlags aspect, uint32_t levels, VkImageLayout from, VkImageLayout to);
    void move(Image &image, VkImageLayout layout);
    void end_pass();
    void begin_pass(const Bound &bound);

    TargetPointer target(guest_image *memory, uint32_t address, uint32_t pitch, ColorFormat format, bool depth,
                         uint32_t width, uint32_t height);
    void create_target_image(Target &t);
    void load_rows(guest_image *memory, Target &t, uint32_t first, uint32_t rows);
    void write_back(guest_image *memory, Target &t);
    void settle_range(uint32_t address, uint64_t size);
    void remember_pages(guest_image *memory, Target &t);
    void check_guest(guest_image *memory, Target &t, bool force);
    void remove_overlaps(guest_image *memory, uint32_t address, uint64_t size, const Target *keep);
    bool bind(const State &state, Bound &bound);

    VkImageView texture(const State &state, uint32_t unit, const Bound &bound, Texture &info);
    Image *from_target(guest_image *memory, uint32_t address, const TextureLayout &layout, const uint32_t regs[8],
                       uint32_t control3, const Bound &bound);
    VkSampler sampler(const Texture &info);

    VertexModule vertex_shader(const VertexState &state, uint32_t outputs, bool passthrough);
    VkShaderModule fragment_shader(const FragmentProgram &program, const spirv::FragmentVariant &variant);
    VkShaderModule module(const std::vector<uint32_t> &code);
    VkPipeline pipeline(const PipelineKey &key);

    void add_array(Mesh &mesh, uint32_t location, const float *values, size_t count);
    bool build_mesh(const State &state, const std::vector<uint32_t> &elements, uint32_t inputs, bool flat, Mesh &mesh);
    bool expand_lines(const State &state, const std::vector<uint32_t> &elements, uint32_t outputs, Mesh &mesh);
    static std::vector<uint32_t> positions(const State &state, const std::vector<uint32_t> &elements,
                                           uint32_t &first, std::vector<uint32_t> &list, size_t &count);
    void finish_arrays(const State &state, uint32_t inputs, uint32_t first, const std::vector<uint32_t> &list, size_t count);
    void submit_draw(const State &state, Bound &bound, const FragmentProgram &program, spirv::FragmentVariant variant,
                     VertexModule vertex, const Mesh &mesh, bool plain, uint32_t channels);
    void touched(const Bound &bound);
    void present(Image *source, uint32_t width, uint32_t height);
    void collect(guest_image *memory);

    static VKAPI_ATTR VkBool32 VKAPI_CALL report(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                 VkDebugUtilsMessageTypeFlagsEXT,
                                                 const VkDebugUtilsMessengerCallbackDataEXT *data, void *self)
    {
        if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
            ++static_cast<Renderer *>(self)->errors_;
        std::fprintf(stderr, "[VULKAN] %s\n", data->pMessage);
        return VK_FALSE;
    }

    Functions vk;
    PFN_vkGetInstanceProcAddr load_{};
    VkInstance instance_{};
    VkDebugUtilsMessengerEXT messenger_{};
    VkSurfaceKHR surface_{};
    VkPhysicalDevice physical_{};
    VkPhysicalDeviceMemoryProperties memory_{};
    VkDevice device_{};
    VkQueue queue_{};
    uint32_t family_{};
    VkFormat depth_format_{};
    bool depth_clamp_{}, border_color_{}, mirror_clamp_{};
    std::function<void(uint32_t &, uint32_t &)> window_size_;

    VkSwapchainKHR swapchain_{};
    VkExtent2D extent_{};
    std::vector<VkImage> swap_images_;
    std::vector<VkSemaphore> swap_ready_;

    VkDescriptorSetLayout set_layout_{};
    VkPipelineLayout layout_{};
    VkPipelineCache pipeline_cache_{};
    std::map<uint32_t, std::vector<Block>> blocks_;
    Frame frames_[2];
    size_t current_{};
    VkCommandBuffer command_{};
    uint32_t frame_number_{1}, epoch_{};
    uint64_t versions_{};

    std::vector<TargetPointer> targets_;
    bool in_pass_{}, timed_{};
    Bound pass_;
    TextureCache textures_;
    std::unordered_map<uint64_t, Upload> uploads_;
    std::map<std::vector<uint32_t>, Copy> copies_;
    std::map<std::vector<uint32_t>, VkSampler> samplers_;
    Image blank_;
    std::map<std::vector<uint32_t>, VertexModule> vertex_shaders_;
    std::map<std::vector<uint32_t>, VkShaderModule> fragment_shaders_;
    std::map<PipelineKey, VkPipeline> pipelines_;
    VkPipeline bound_pipeline_{};
    uint32_t errors_{};
    uint32_t stalls_{};
    bool trace_{};
    bool vsync_{true};
    AspectMode aspect_mode_{AspectMode::fit};

    /* Copies that read_later began, in order. */
    struct Later {
        VkFence fence;
        Slice data;
        ColorFormat format;
        uint32_t width, height, pitch, offset;
        uint32_t written;
        uint64_t written_size;
        Then then;
    };
    std::vector<Later> later_;
    std::vector<VkFence> spare_fences_;
    Profile profile_;
};

/* ---- Setup ---- */

Renderer::Renderer(const VulkanWindow *window)
{
    trace_ = std::getenv("PS3_VSH_VULKAN_TRACE") != nullptr;
    vsync_ = true;
    if (const char *v = std::getenv("PS3_VSH_VSYNC"); v && v[0] == '0')
        vsync_ = false;
    if (const char *r = std::getenv("PS3_VSH_REFRESH");
        r && (std::strcmp(r, "0") == 0 || std::strcmp(r, "uncapped") == 0 || std::strcmp(r, "unlimited") == 0))
        vsync_ = false;
    if (const char *a = std::getenv("PS3_VSH_ASPECT"); a && a[0]) {
        if (std::strcmp(a, "fill") == 0)
            aspect_mode_ = AspectMode::fill;
        else if (std::strcmp(a, "stretch") == 0)
            aspect_mode_ = AspectMode::stretch;
    }
    create_instance(window);
    create_device();
    create_layouts();
    for (Frame &f : frames_) {
        const VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, family_};
        check(vk.CreateCommandPool(device_, &pool, nullptr, &f.pool), "vkCreateCommandPool");
        const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        check(vk.CreateFence(device_, &fence, nullptr, &f.fence), "vkCreateFence");
        const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        check(vk.CreateSemaphore(device_, &semaphore, nullptr, &f.acquired), "vkCreateSemaphore");
        if (profile_.on) {
            const VkQueryPoolCreateInfo times{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP,
                                              Profile::queries, 0};
            check(vk.CreateQueryPool(device_, &times, nullptr, &f.times), "vkCreateQueryPool");
        }
    }
    begin_frame();
    blank_ = create_image(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    move(blank_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkClearColorValue black{{0, 0, 0, 1}};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk.CmdClearColorImage(command_, blank_.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    if (surface_)
        create_swapchain();
}

void Renderer::create_instance(const VulkanWindow *window)
{
    load_ = window && window->get_instance_proc_addr
        ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(window->get_instance_proc_addr) : system_loader();
    if (!load_)
        throw Failure("no Vulkan loader", VK_ERROR_INITIALIZATION_FAILED);
    const auto version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(load_(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t available = VK_API_VERSION_1_0;
    if (version)
        version(&available);
    if (available < VK_API_VERSION_1_3)
        throw Failure("the Vulkan loader is older than 1.3", VK_ERROR_INCOMPATIBLE_DRIVER);

    std::vector<const char *> extensions, layers;
    if (window)
        extensions = window->extensions;
    const char *validate = std::getenv("PS3_VSH_VULKAN_VALIDATE");
    const bool validating = validate && *validate && *validate != '0';
    if (validating) {
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        layers.push_back("VK_LAYER_KHRONOS_validation");
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "ps3-vsh-boot", 1, nullptr, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app,
                              static_cast<uint32_t>(layers.size()), layers.data(),
                              static_cast<uint32_t>(extensions.size()), extensions.data()};
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(load_(nullptr, "vkCreateInstance"));
    check(create(&info, nullptr, &instance_), "vkCreateInstance");
#define LOAD(name) \
    if (!(vk.name = reinterpret_cast<PFN_vk##name>(load_(instance_, "vk" #name)))) \
        throw Failure("vk" #name, VK_ERROR_INITIALIZATION_FAILED);
    INSTANCE_FUNCTIONS(LOAD)
    if (validating) {
        const auto messenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            load_(instance_, "vkCreateDebugUtilsMessengerEXT"));
        const VkDebugUtilsMessengerCreateInfoEXT wanted{
            VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, nullptr, 0,
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT, report, this};
        if (messenger)
            messenger(instance_, &wanted, nullptr, &messenger_);
    }
    if (window && window->create_surface) {
        SURFACE_FUNCTIONS(LOAD)
        uint64_t handle = 0;
        if (!window->create_surface(instance_, handle))
            throw Failure("cannot create a window surface", VK_ERROR_INITIALIZATION_FAILED);
        std::memcpy(&surface_, &handle, sizeof surface_);
        window_size_ = window->size;
    }
#undef LOAD
}

void Renderer::create_device()
{
    uint32_t count = 0;
    vk.EnumeratePhysicalDevices(instance_, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vk.EnumeratePhysicalDevices(instance_, &count, devices.data());
    int best = -1;
    VkPhysicalDeviceProperties chosen{};
    for (const VkPhysicalDevice device : devices) {
        VkPhysicalDeviceProperties properties;
        vk.GetPhysicalDeviceProperties(device, &properties);
        if (properties.apiVersion < VK_API_VERSION_1_3)
            continue;
        uint32_t families = 0;
        vk.GetPhysicalDeviceQueueFamilyProperties(device, &families, nullptr);
        std::vector<VkQueueFamilyProperties> queues(families);
        vk.GetPhysicalDeviceQueueFamilyProperties(device, &families, queues.data());
        for (uint32_t i = 0; i < families; ++i) {
            VkBool32 presents = VK_TRUE;
            if (surface_)
                vk.GetPhysicalDeviceSurfaceSupportKHR(device, i, surface_, &presents);
            if (!(queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !presents)
                continue;
            const int score = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4
                            : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 3
                            : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? 2 : 1;
            if (score > best) {
                best = score;
                physical_ = device;
                family_ = i;
                chosen = properties;
            }
            break;
        }
    }
    if (!physical_)
        throw Failure("no Vulkan 1.3 device", VK_ERROR_INCOMPATIBLE_DRIVER);
    if (chosen.limits.maxUniformBufferRange < (spirv::fragment_uniform::constants + 1024) * 16)
        throw Failure("uniform buffers are too small", VK_ERROR_FEATURE_NOT_PRESENT);
    vk.GetPhysicalDeviceMemoryProperties(physical_, &memory_);

    uint32_t extension_count = 0;
    vk.EnumerateDeviceExtensionProperties(physical_, nullptr, &extension_count, nullptr);
    std::vector<VkExtensionProperties> available(extension_count);
    vk.EnumerateDeviceExtensionProperties(physical_, nullptr, &extension_count, available.data());
    const auto has = [&](const char *name) {
        return std::any_of(available.begin(), available.end(),
                           [&](const auto &e) { return !std::strcmp(e.extensionName, name); });
    };

    VkPhysicalDeviceCustomBorderColorFeaturesEXT border{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, nullptr, VK_FALSE, VK_FALSE};
    const bool border_extension = has(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    VkPhysicalDeviceVulkan13Features v13{};
    v13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    v13.pNext = border_extension ? &border : nullptr;
    VkPhysicalDeviceVulkan12Features v12{};
    v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    v12.pNext = &v13;
    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12, {}};
    vk.GetPhysicalDeviceFeatures2(physical_, &supported);
    if (!v13.dynamicRendering)
        throw Failure("no dynamic rendering", VK_ERROR_FEATURE_NOT_PRESENT);
    depth_clamp_ = supported.features.depthClamp;
    mirror_clamp_ = v12.samplerMirrorClampToEdge;
    border_color_ = border_extension && border.customBorderColors && border.customBorderColorWithoutFormat;

    border.pNext = nullptr;
    VkPhysicalDeviceVulkan13Features use13{};
    use13.sType = v13.sType;
    use13.pNext = border_color_ ? &border : nullptr;
    use13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceVulkan12Features use12{};
    use12.sType = v12.sType;
    use12.pNext = &use13;
    use12.samplerMirrorClampToEdge = mirror_clamp_;
    VkPhysicalDeviceFeatures2 enabled{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &use12, {}};
    enabled.features.depthClamp = depth_clamp_;
    enabled.features.independentBlend = supported.features.independentBlend;

    std::vector<const char *> extensions;
    if (surface_)
        extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (border_color_)
        extensions.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family_, 1, &priority};
    const VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &enabled, 0, 1, &queue, 0, nullptr,
                                  static_cast<uint32_t>(extensions.size()), extensions.data(), nullptr};
    check(vk.CreateDevice(physical_, &info, nullptr, &device_), "vkCreateDevice");
#define LOAD(name) \
    if (!(vk.name = reinterpret_cast<PFN_vk##name>(vk.GetDeviceProcAddr(device_, "vk" #name)))) \
        throw Failure("vk" #name, VK_ERROR_INITIALIZATION_FAILED);
    DEVICE_FUNCTIONS(LOAD)
    if (surface_) {
        SWAPCHAIN_FUNCTIONS(LOAD)
    }
#undef LOAD
    vk.GetDeviceQueue(device_, family_, 0, &queue_);

    VkFormatProperties depth;
    vk.GetPhysicalDeviceFormatProperties(physical_, VK_FORMAT_D24_UNORM_S8_UINT, &depth);
    depth_format_ = depth.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
        ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
    std::printf("[VULKAN] Rendering on %s\n", chosen.deviceName);
    profile_.on = std::getenv("PS3_VSH_FPS") && chosen.limits.timestampComputeAndGraphics;
    profile_.tick = chosen.limits.timestampPeriod / 1e6;
}

void Renderer::create_layouts()
{
    std::vector<VkDescriptorSetLayoutBinding> bindings{
        {spirv::vertex_binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
        {spirv::fragment_binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
    for (uint32_t i = 0; i < 16; ++i)
        bindings.push_back({spirv::texture_binding + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                            VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    const VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
                                              static_cast<uint32_t>(bindings.size()), bindings.data()};
    check(vk.CreateDescriptorSetLayout(device_, &set, nullptr, &set_layout_), "vkCreateDescriptorSetLayout");
    const VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set_layout_, 0, nullptr};
    check(vk.CreatePipelineLayout(device_, &layout, nullptr, &layout_), "vkCreatePipelineLayout");
    const VkPipelineCacheCreateInfo cache{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0, 0, nullptr};
    check(vk.CreatePipelineCache(device_, &cache, nullptr, &pipeline_cache_), "vkCreatePipelineCache");
}

Renderer::~Renderer()
{
    if (device_ && vk.DeviceWaitIdle) {
        vk.DeviceWaitIdle(device_);
        for (const Later &l : later_)
            vk.DestroyFence(device_, l.fence, nullptr);
        for (const VkFence fence : spare_fences_)
            vk.DestroyFence(device_, fence, nullptr);
        for (auto &t : targets_)
            destroy_image(t->image);
        for (auto &[key, upload] : uploads_)
            destroy_image(upload.image);
        for (auto &[key, copy] : copies_)
            destroy_image(copy.image);
        destroy_image(blank_);
        for (auto &[key, p] : pipelines_)
            vk.DestroyPipeline(device_, p, nullptr);
        for (auto &[key, s] : vertex_shaders_)
            vk.DestroyShaderModule(device_, s.module, nullptr);
        for (auto &[key, s] : fragment_shaders_)
            vk.DestroyShaderModule(device_, s, nullptr);
        for (auto &[key, s] : samplers_)
            vk.DestroySampler(device_, s, nullptr);
        for (Frame &f : frames_) {
            for (Image &image : f.garbage)
                destroy_image(image);
            for (const Chunk &chunk : f.chunks) {
                vk.DestroyBuffer(device_, chunk.buffer, nullptr);
                vk.FreeMemory(device_, chunk.memory.block, nullptr);
            }
            for (const VkDescriptorPool pool : f.sets)
                vk.DestroyDescriptorPool(device_, pool, nullptr);
            vk.DestroyCommandPool(device_, f.pool, nullptr);
            vk.DestroyFence(device_, f.fence, nullptr);
            vk.DestroyQueryPool(device_, f.times, nullptr);
            vk.DestroySemaphore(device_, f.acquired, nullptr);
        }
        if (swapchain_)
            destroy_swapchain();
        for (auto &[type, blocks] : blocks_)
            for (const Block &block : blocks)
                vk.FreeMemory(device_, block.memory, nullptr);
        vk.DestroyPipelineCache(device_, pipeline_cache_, nullptr);
        vk.DestroyPipelineLayout(device_, layout_, nullptr);
        vk.DestroyDescriptorSetLayout(device_, set_layout_, nullptr);
        vk.DestroyDevice(device_, nullptr);
    }
    if (instance_) {
        if (surface_ && vk.DestroySurfaceKHR)
            vk.DestroySurfaceKHR(instance_, surface_, nullptr);
        if (messenger_)
            reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                load_(instance_, "vkDestroyDebugUtilsMessengerEXT"))(instance_, messenger_, nullptr);
        if (vk.DestroyInstance)
            vk.DestroyInstance(instance_, nullptr);
    }
}

/* ---- Memory, images, and streaming ---- */

uint32_t Renderer::memory_type(uint32_t allowed, VkMemoryPropertyFlags wanted) const
{
    for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i)
        if (allowed >> i & 1 && (memory_.memoryTypes[i].propertyFlags & wanted) == wanted)
            return i;
    for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i)
        if (allowed >> i & 1)
            return i;
    throw Failure("no usable memory type", VK_ERROR_OUT_OF_DEVICE_MEMORY);
}

Memory Renderer::allocate(const VkMemoryRequirements &needs, VkMemoryPropertyFlags wanted, bool alone)
{
    constexpr VkDeviceSize block_size = VkDeviceSize{64} << 20;
    Memory result;
    result.type = memory_type(needs.memoryTypeBits, wanted);
    const auto fresh = [&](VkDeviceSize size) {
        const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, size, result.type};
        VkDeviceMemory memory;
        check(vk.AllocateMemory(device_, &info, nullptr, &memory), "vkAllocateMemory");
        return memory;
    };
    if (alone || needs.size > block_size / 4) {
        result.block = fresh(needs.size);
        return result; /* size 0 marks a dedicated block */
    }
    auto &blocks = blocks_[result.type];
    for (int attempt = 0;; ++attempt) {
        for (Block &block : blocks)
            for (auto it = block.free.begin(); it != block.free.end(); ++it) {
                const VkDeviceSize start = (it->first + needs.alignment - 1) / needs.alignment * needs.alignment;
                const VkDeviceSize end = it->first + it->second;
                if (start + needs.size > end)
                    continue;
                const VkDeviceSize before = it->first;
                block.free.erase(it);
                if (start > before)
                    block.free[before] = start - before;
                if (start + needs.size < end)
                    block.free[start + needs.size] = end - start - needs.size;
                result.block = block.memory;
                result.offset = start;
                result.size = needs.size;
                return result;
            }
        if (attempt)
            throw Failure("image allocation", VK_ERROR_OUT_OF_DEVICE_MEMORY);
        blocks.push_back({fresh(block_size), block_size, {{0, block_size}}});
    }
}

void Renderer::release(const Memory &memory)
{
    if (!memory.size) {
        vk.FreeMemory(device_, memory.block, nullptr);
        return;
    }
    for (Block &block : blocks_[memory.type]) {
        if (block.memory != memory.block)
            continue;
        auto it = block.free.emplace(memory.offset, memory.size).first;
        const auto after = std::next(it);
        if (after != block.free.end() && it->first + it->second == after->first) {
            it->second += after->second;
            block.free.erase(after);
        }
        if (it != block.free.begin()) {
            const auto before = std::prev(it);
            if (before->first + before->second == it->first) {
                before->second += it->second;
                block.free.erase(it);
            }
        }
        return;
    }
}

Image Renderer::create_image(VkFormat format, uint32_t width, uint32_t height, uint32_t levels, VkImageUsageFlags usage)
{
    Image image;
    image.format = format;
    image.width = width;
    image.height = height;
    image.levels = levels;
    image.aspect = format == VK_FORMAT_D16_UNORM ? VK_IMAGE_ASPECT_DEPTH_BIT
        : format == depth_format_ ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, format,
                                 {width, height, 1}, levels, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, usage,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
    check(vk.CreateImage(device_, &info, nullptr, &image.handle), "vkCreateImage");
    VkMemoryRequirements needs;
    vk.GetImageMemoryRequirements(device_, image.handle, &needs);
    image.memory = allocate(needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false);
    check(vk.BindImageMemory(device_, image.handle, image.memory.block, image.memory.offset), "vkBindImageMemory");
    return image;
}

void Renderer::destroy_image(Image &image)
{
    if (!image.handle)
        return;
    for (const auto &[mapping, handle] : image.views)
        vk.DestroyImageView(device_, handle, nullptr);
    vk.DestroyImage(device_, image.handle, nullptr);
    release(image.memory);
    image = {};
}

/* Commands already recorded may use the image, so it goes when this frame has finished. */
void Renderer::retire(Image &image)
{
    if (image.handle)
        frame().garbage.push_back(std::move(image));
    image = {};
}

VkImageView Renderer::view(Image &image, uint32_t mapping)
{
    VkImageView &known = image.views[mapping];
    if (!known) {
        const auto swizzle = [&](int shift) { return static_cast<VkComponentSwizzle>(mapping >> shift & 7); };
        const VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, image.handle,
                                         VK_IMAGE_VIEW_TYPE_2D, image.format, {swizzle(0), swizzle(3), swizzle(6), swizzle(9)},
                                         {image.aspect, 0, image.levels, 0, 1}};
        check(vk.CreateImageView(device_, &info, nullptr, &known), "vkCreateImageView");
    }
    return known;
}

/* Memory that both sides see, valid until this frame comes round again. */
Slice Renderer::stream(VkDeviceSize size)
{
    constexpr VkDeviceSize alignment = 256, chunk_size = VkDeviceSize{16} << 20;
    Frame &f = frame();
    size = (size + alignment - 1) & ~(alignment - 1);
    while (f.chunk < f.chunks.size() && f.used + size > f.chunks[f.chunk].size) {
        ++f.chunk;
        f.used = 0;
    }
    if (f.chunk == f.chunks.size()) {
        Chunk chunk;
        chunk.size = std::max(size, chunk_size);
        const VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, chunk.size,
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                                          | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
                                          | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                      VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        check(vk.CreateBuffer(device_, &info, nullptr, &chunk.buffer), "vkCreateBuffer");
        VkMemoryRequirements needs;
        vk.GetBufferMemoryRequirements(device_, chunk.buffer, &needs);
        chunk.memory = allocate(needs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);
        check(vk.BindBufferMemory(device_, chunk.buffer, chunk.memory.block, 0), "vkBindBufferMemory");
        void *data;
        check(vk.MapMemory(device_, chunk.memory.block, 0, VK_WHOLE_SIZE, 0, &data), "vkMapMemory");
        chunk.data = static_cast<uint8_t *>(data);
        f.chunks.push_back(chunk);
        f.used = 0;
    }
    const Chunk &chunk = f.chunks[f.chunk];
    const Slice slice{chunk.buffer, f.used, chunk.data + f.used};
    f.used += size;
    return slice;
}

/* ---- Commands ---- */

void Renderer::begin_commands()
{
    Frame &f = frame();
    if (f.next_command == f.commands.size()) {
        const VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, f.pool,
                                               VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkCommandBuffer command;
        check(vk.AllocateCommandBuffers(device_, &info, &command), "vkAllocateCommandBuffers");
        f.commands.push_back(command);
    }
    command_ = f.commands[f.next_command++];
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    check(vk.BeginCommandBuffer(command_, &begin), "vkBeginCommandBuffer");
    bound_pipeline_ = {};
}

void Renderer::submit(VkSemaphore wait, VkSemaphore signal, VkFence fence)
{
    end_pass();
    check(vk.EndCommandBuffer(command_), "vkEndCommandBuffer");
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, wait ? 1u : 0u, &wait, &stage, 1, &command_,
                            signal ? 1u : 0u, &signal};
    check(vk.QueueSubmit(queue_, 1, &info, fence), "vkQueueSubmit");
}

void Renderer::begin_frame()
{
    Frame &f = frame();
    {
        const Profile::Scope waits(profile_, Profile::waiting);
        check(vk.WaitForFences(device_, 1, &f.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    }
    if (profile_.on)
        read_times(f);
    check(vk.ResetFences(device_, 1, &f.fence), "vkResetFences");
    check(vk.ResetCommandPool(device_, f.pool, 0), "vkResetCommandPool");
    for (const VkDescriptorPool pool : f.sets)
        check(vk.ResetDescriptorPool(device_, pool, 0), "vkResetDescriptorPool");
    for (Image &image : f.garbage)
        destroy_image(image);
    f.garbage.clear();
    f.next_command = f.chunk = f.set_pool = 0;
    f.used = 0;
    begin_commands();
    if (profile_.on)
        vk.CmdResetQueryPool(command_, f.times, 0, Profile::queries);
}

/* What the passes of a finished frame took. */
void Renderer::read_times(Frame &f)
{
    const uint32_t count = static_cast<uint32_t>(f.passes.size()) * 2;
    std::vector<uint64_t> times(count);
    if (count && vk.GetQueryPoolResults(device_, f.times, 0, count, count * 8, times.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; i += 2) {
            const Profile::Pass &pass = f.passes[i / 2];
            Profile::Sum &sum = profile_.gpu[{pass.width, pass.height, pass.samples, pass.format}];
            sum.time += static_cast<double>(times[i + 1] - times[i]) * profile_.tick;
            sum.pixels += pass.pixels;
            sum.draws += pass.draws;
            ++sum.passes;
        }
        profile_.gpu_total += static_cast<double>(times[count - 1] - times[0]) * profile_.tick;
    }
    f.passes.clear();
}

/* Run everything recorded so far, and wait for it. */
void Renderer::finish_now()
{
    const Profile::Scope waits(profile_, Profile::stalled);
    ++profile_.stalls;
    submit({}, {}, {});
    check(vk.QueueWaitIdle(queue_), "vkQueueWaitIdle");
    begin_commands();
    ++stalls_;
}

void Renderer::barrier(VkImage image, VkImageAspectFlags aspect, uint32_t levels, VkImageLayout from, VkImageLayout to)
{
    end_pass();
    const VkImageMemoryBarrier change{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                                      VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to,
                                      VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, {aspect, 0, levels, 0, 1}};
    vk.CmdPipelineBarrier(command_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                          0, nullptr, 0, nullptr, 1, &change);
}

void Renderer::move(Image &image, VkImageLayout layout)
{
    /* Writes in the same layout still have to be ordered. */
    if (image.layout == layout && layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
        return;
    barrier(image.handle, image.aspect, image.levels, image.layout, layout);
    image.layout = layout;
}

void Renderer::end_pass()
{
    if (!in_pass_)
        return;
    vk.CmdEndRendering(command_);
    if (timed_)
        vk.CmdWriteTimestamp(command_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, frame().times,
                             static_cast<uint32_t>(frame().passes.size()) * 2 - 1);
    in_pass_ = false;
    pass_ = {};
}

void Renderer::begin_pass(const Bound &bound)
{
    if (in_pass_ && pass_.depth == bound.depth && std::equal(bound.color, bound.color + 4, pass_.color)
        && pass_.width == bound.width && pass_.height == bound.height)
        return;
    end_pass();
    VkRenderingAttachmentInfo colors[4]{}, depth{};
    const auto attach = [&](VkRenderingAttachmentInfo &info, Target *t, VkImageLayout layout) {
        info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        if (!t)
            return;
        move(t->image, layout);
        info.imageView = view(t->image, 0);
        info.imageLayout = layout;
        info.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        info.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    };
    for (int i = 0; i < 4; ++i)
        attach(colors[i], bound.color[i].get(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    attach(depth, bound.depth.get(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    const bool stencil = bound.depth && bound.depth->image.aspect & VK_IMAGE_ASPECT_STENCIL_BIT;
    const VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {bound.width, bound.height}}, 1, 0,
                               4, colors, bound.depth ? &depth : nullptr, stencil ? &depth : nullptr};
    timed_ = profile_.on && frame().passes.size() < Profile::queries / 2;
    if (timed_) {
        const Target *const t = bound.color[0] ? bound.color[0].get() : bound.depth.get();
        frame().passes.push_back({bound.width, bound.height, bound.across * bound.down, 0, t ? t->image.format : VK_FORMAT_UNDEFINED, 0});
        vk.CmdWriteTimestamp(command_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, frame().times,
                             static_cast<uint32_t>(frame().passes.size()) * 2 - 2);
    }
    vk.CmdBeginRendering(command_, &info);
    in_pass_ = true;
    pass_ = bound;
    bound_pipeline_ = {};
}

/* ---- Render targets ---- */

void Renderer::create_target_image(Target &t)
{
    const VkFormat format = t.depth ? t.format.bytes == 2 ? VK_FORMAT_D16_UNORM : depth_format_ : native_format(t.format);
    t.image = create_image(format, t.width, t.height, 1,
                           (t.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                    : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
                               | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
}

/* Copy rows of guest memory into the image. */
void Renderer::load_rows(guest_image *memory, Target &t, uint32_t first, uint32_t rows)
{
    const size_t row = static_cast<size_t>(t.width) * t.format.bytes;
    const uint8_t *in = guest_span_shared(memory, static_cast<uint64_t>(t.address) + static_cast<uint64_t>(first) * t.pitch,
                                   static_cast<size_t>(rows - 1) * t.pitch + row, false);
    if (!in)
        return;
    move(t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const auto copy = [&](const Slice &data, VkImageAspectFlags aspect) {
        const VkBufferImageCopy region{data.offset, 0, 0, {aspect, 0, 0, 1}, {0, static_cast<int32_t>(first), 0},
                                       {t.width, rows, 1}};
        vk.CmdCopyBufferToImage(command_, data.buffer, t.image.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    };
    if (t.depth && t.format.bytes == 4) {
        const size_t count = static_cast<size_t>(t.width) * rows;
        const Slice depth = stream(count * 4), stencil = stream(count);
        for (uint32_t y = 0; y < rows; ++y)
            for (uint32_t x = 0; x < t.width; ++x) {
                const uint32_t v = be32(in + static_cast<size_t>(y) * t.pitch + x * 4);
                const uint32_t raw = depth_format_ == VK_FORMAT_D24_UNORM_S8_UINT
                    ? v >> 8 : std::bit_cast<uint32_t>(static_cast<float>(v >> 8) / 0xffffff);
                const size_t at = static_cast<size_t>(y) * t.width + x;
                std::memcpy(depth.data + at * 4, &raw, 4);
                stencil.data[at] = static_cast<uint8_t>(v);
            }
        copy(depth, VK_IMAGE_ASPECT_DEPTH_BIT);
        copy(stencil, VK_IMAGE_ASPECT_STENCIL_BIT);
    } else {
        const Slice data = stream(row * rows);
        for (uint32_t y = 0; y < rows; ++y) {
            const uint8_t *from = in + static_cast<size_t>(y) * t.pitch;
            uint8_t *to = data.data + y * row;
            if (t.depth)
                for (uint32_t x = 0; x < t.width; ++x) {
                    const uint16_t v = be16(from + x * 2);
                    std::memcpy(to + x * 2, &v, 2);
                }
            else
                convert(t, to, from, t.width, false);
        }
        copy(data, t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
    }
    t.version = ++versions_;
}

/* Bring guest memory up to date. This waits for the GPU. */
void Renderer::write_back(guest_image *memory, Target &t)
{
    if (!t.newer)
        return;
    if (trace_)
        std::printf("[VULKAN] frame %u: writing back target 0x%08x, %ux%u\n", frame_number_, t.address, t.width, t.height);
    const size_t row = static_cast<size_t>(t.width) * t.format.bytes, count = static_cast<size_t>(t.width) * t.height;
    move(t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const auto fetch = [&](size_t bytes, VkImageAspectFlags aspect) {
        const Slice data = stream(bytes);
        const VkBufferImageCopy region{data.offset, 0, 0, {aspect, 0, 0, 1}, {0, 0, 0}, {t.width, t.height, 1}};
        vk.CmdCopyImageToBuffer(command_, t.image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, data.buffer, 1, &region);
        return data;
    };
    const bool packed = t.depth && t.format.bytes == 4;
    const Slice data = fetch(row * t.height, t.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
    const Slice stencil = packed ? fetch(count, VK_IMAGE_ASPECT_STENCIL_BIT) : Slice{};
    finish_now();
    t.newer = false;
    uint8_t *out = guest_span_shared(memory, t.address, t.size(), true);
    if (!out)
        return;
    for (uint32_t y = 0; y < t.height; ++y) {
        uint8_t *to = out + static_cast<size_t>(y) * t.pitch;
        const uint8_t *from = data.data + y * row;
        if (!t.depth) {
            convert(t, to, from, t.width, true);
            continue;
        }
        for (uint32_t x = 0; x < t.width; ++x) {
            if (!packed) {
                uint16_t v;
                std::memcpy(&v, from + x * 2, 2);
                put16(to + x * 2, v);
                continue;
            }
            uint32_t v;
            std::memcpy(&v, from + x * 4, 4);
            if (depth_format_ != VK_FORMAT_D24_UNORM_S8_UINT)
                v = static_cast<uint32_t>(static_cast<double>(std::bit_cast<float>(v)) * 0xffffff + 0.5);
            put32(to + x * 4, v << 8 | stencil.data[static_cast<size_t>(y) * t.width + x]);
        }
    }
    remember_pages(memory, t);
    textures_.written();
}

void Renderer::remember_pages(guest_image *memory, Target &t)
{
    t.watch = guest_watch(memory, t.address, t.size());
    t.pages.clear();
    t.checked_frame = frame_number_;
    t.checked_epoch = epoch_;
    const uint8_t *data = guest_span_shared(memory, t.address, t.size(), false);
    for (uint64_t at = 0; data && at < t.size(); at += page_size)
        t.pages.push_back(page_hash(data + at, static_cast<size_t>(std::min<uint64_t>(page_size, t.size() - at)),
                                    t.size() <= 262144));
}

/* The CPU and SPUs can write to a target too. Take over the rows that changed. */
void Renderer::check_guest(guest_image *memory, Target &t, bool force)
{
    if (!force && t.checked_frame == frame_number_ && t.checked_epoch == epoch_)
        return;
    if (guest_watch(memory, t.address, t.size()) == t.watch)
        return;
    const std::vector<uint64_t> before = std::move(t.pages);
    remember_pages(memory, t);
    for (size_t i = 0; i < t.pages.size() && i < before.size();) {
        size_t end = i;
        while (end < t.pages.size() && t.pages[end] != before[end])
            ++end;
        if (end > i) {
            const uint32_t first = static_cast<uint32_t>(i * page_size / t.pitch);
            const uint32_t last = std::min(static_cast<uint32_t>((end * page_size - 1) / t.pitch), t.height - 1);
            load_rows(memory, t, first, last - first + 1);
        }
        i = end + 1;
    }
}

void Renderer::remove_overlaps(guest_image *memory, uint32_t address, uint64_t size, const Target *keep)
{
    for (size_t i = 0; i < targets_.size();) {
        const TargetPointer t = targets_[i];
        if (t.get() == keep || !t->overlaps(address, size)) {
            ++i;
            continue;
        }
        check_guest(memory, *t, true);
        write_back(memory, *t);
        retire(t->image);
        targets_.erase(targets_.begin() + static_cast<ptrdiff_t>(i));
    }
}

Renderer::TargetPointer Renderer::target(guest_image *memory, uint32_t address, uint32_t pitch, ColorFormat format,
                                         bool depth, uint32_t width, uint32_t height)
{
    TargetPointer found;
    for (const TargetPointer &t : targets_)
        if (t->address == address && t->pitch == pitch && t->depth == depth && t->format.layout == format.layout
            && t->format.bytes == format.bytes)
            found = t;
    if (found)
        check_guest(memory, *found, false);
    if (!found || found->width < width || found->height < height) {
        const auto t = std::make_shared<Target>();
        t->address = address;
        t->pitch = pitch;
        t->format = format;
        t->depth = depth;
        t->width = std::max(width, found ? found->width : 0);
        t->height = std::max(height, found ? found->height : 0);
        if (!guest_span_shared(memory, address, t->size(), true))
            return nullptr;
        remove_overlaps(memory, address, t->size(), found.get());
        create_target_image(*t);
        remember_pages(memory, *t);
        load_rows(memory, *t, 0, t->height);
        if (found) {
            if (found->newer) {
                move(found->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                move(t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                const VkImageSubresourceLayers layers{t->image.aspect, 0, 0, 1};
                const VkImageCopy region{layers, {}, layers, {}, {found->width, found->height, 1}};
                vk.CmdCopyImage(command_, found->image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->image.handle,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                t->newer = true;
            }
            retire(found->image);
            std::erase(targets_, found);
        }
        targets_.push_back(t);
        found = t;
    }
    found->used = frame_number_;
    return found;
}

bool Renderer::bind(const State &state, Bound &b)
{
    const Profile::Scope timer(profile_, Profile::targets);
    const uint32_t format = state.reg(surface_format), antialias = format >> 12 & 15;
    const ColorFormat color = color_format(format);
    /* Multisampled targets hold every sample as a pixel, so they are drawn at that size. */
    b.across = antialias >= 3 && antialias <= 5 ? 2 : 1;
    b.down = antialias == 4 || antialias == 5 ? 2 : 1;
    const uint32_t width = state.reg(clip_horizontal) >> 16, height = state.reg(clip_vertical) >> 16;
    b.left = static_cast<int>(state.reg(clip_horizontal) & 0xffff);
    b.top = static_cast<int>(state.reg(clip_vertical) & 0xffff);
    b.right = b.left + static_cast<int>(width);
    b.bottom = b.top + static_cast<int>(height);
    if (!width || !height)
        return false;
    const uint32_t columns = static_cast<uint32_t>(b.right) * b.across, rows = static_cast<uint32_t>(b.bottom) * b.down;
    static constexpr struct { uint32_t offset, pitch, dma; } table[4] = {
        {offset_a, pitch_a, dma_color_a}, {offset_b, pitch_b, dma_color_b},
        {offset_c, pitch_c, dma_color_c}, {offset_d, pitch_d, dma_color_d}};
    b.width = b.height = UINT32_MAX;
    const auto add = [&](TargetPointer &slot, uint32_t address, uint32_t pitch, ColorFormat how, bool depth) {
        if (address)
            slot = target(state.mem_, address, pitch, how, depth, columns, rows);
        if (slot) {
            b.width = std::min(b.width, slot->width);
            b.height = std::min(b.height, slot->height);
        }
    };
    for (uint32_t i = 0; i < 4; ++i) {
        if (!(state.reg(color_target) >> i & 1) || !color.bytes)
            continue;
        const uint32_t row = columns * color.bytes;
        add(b.color[i], state.resolve(state.reg(table[i].dma) & 1, state.reg(table[i].offset)),
            (format >> 8 & 15) == 2 ? row : std::max(state.reg(table[i].pitch), row), color, false);
        const uint32_t extra = state.reg(color_mask_mrt) >> (i * 4);
        const uint32_t mask = i ? (extra >> 3 & 1) | (extra >> 1 & 2) | (extra << 1 & 4) | (extra << 3 & 8)
                                : channel_mask(state.reg(color_mask));
        b.masks |= mask << (i * 4);
    }
    const uint32_t depth_bytes = (format >> 5 & 7) == 1 ? 2 : (format >> 5 & 7) == 2 ? 4 : 0;
    const bool tested = state.reg(depth_test) & 1 || state.reg(stencil_enable) & 1;
    if (depth_bytes && state.reg(pitch_zeta) && tested)
        add(b.depth, state.resolve(state.reg(dma_zeta) & 1, state.reg(offset_zeta)),
            std::max(state.reg(pitch_zeta), columns * depth_bytes),
            {ColorFormat::none, static_cast<uint8_t>(depth_bytes), false}, true);
    const auto limit = [](uint32_t value, int &low, int &high) {
        low = std::max(low, static_cast<int>(value & 0xffff));
        high = std::min(high, static_cast<int>((value & 0xffff) + (value >> 16)));
    };
    limit(state.reg(scissor_horizontal), b.left, b.right);
    limit(state.reg(scissor_vertical), b.top, b.bottom);
    return b.width != UINT32_MAX && b.left < b.right && b.top < b.bottom;
}

void Renderer::touched(const Bound &bound)
{
    for (const TargetPointer &t : bound.color)
        if (t) {
            t->newer = true;
            t->version = ++versions_;
        }
    if (bound.depth) {
        bound.depth->newer = true;
        bound.depth->version = ++versions_;
    }
}

/* ---- Textures ---- */

/* A texture that lies in a render target the GPU has drawn. Null means to read guest memory,
 * which is then up to date. */
Image *Renderer::from_target(guest_image *memory, uint32_t address, const TextureLayout &layout, const uint32_t regs[8],
                             uint32_t control3, const Bound &bound)
{
    using namespace texture_format;
    TargetPointer source;
    size_t matches = 0;
    for (const TargetPointer &t : targets_)
        if (t->newer && t->overlaps(address, layout.span)) {
            check_guest(memory, *t, false);
            source = t;
            ++matches;
        }
    if (!matches)
        return nullptr;

    const Target &t = *source;
    const ColorFormat::Layout wanted = layout.format == a8r8g8b8 || layout.format == d8r8g8b8 ? ColorFormat::argb8
        : layout.format == half4 ? ColorFormat::half4 : layout.format == float4 ? ColorFormat::float4 : ColorFormat::none;
    bool fits = matches == 1 && layout.linear && !t.depth && wanted != ColorFormat::none && t.format.layout == wanted
        && address >= t.address;
    std::vector<VkImageCopy> regions;
    std::vector<uint32_t> outside; /* levels that only guest memory has */
    uint64_t hash = 0;
    for (uint32_t i = 0; fits && i < layout.levels.size(); ++i) {
        const auto &level = layout.levels[i];
        const uint64_t from = address - t.address + level.offset;
        if (from >= t.size()) {
            const size_t bytes = static_cast<size_t>(level.rows - 1) * level.pitch + level.columns * t.format.bytes;
            const uint8_t *data = guest_span_shared(memory, static_cast<uint64_t>(address) + level.offset, bytes, false);
            fits = data != nullptr;
            hash = hash * 31 + (data ? page_hash(data, bytes, true) : 0);
            outside.push_back(i);
            continue;
        }
        const uint32_t y = static_cast<uint32_t>(from / t.pitch), column = static_cast<uint32_t>(from % t.pitch);
        const uint32_t x = column / t.format.bytes;
        fits = column % t.format.bytes == 0 && (level.pitch == t.pitch || level.rows == 1)
            && x + level.width <= t.width && y + level.height <= t.height;
        const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        regions.push_back({{aspect, 0, 0, 1}, {static_cast<int32_t>(x), static_cast<int32_t>(y), 0},
                           {aspect, i, 0, 1}, {0, 0, 0}, {level.width, level.height, 1}});
    }
    fits &= !regions.empty();
    if (!fits) {
        if (trace_)
            std::printf("[VULKAN] frame %u: texture 0x%08x format 0x%02x %ux%u does not match target 0x%08x %ux%u\n",
                        frame_number_, address, layout.format, layout.levels[0].width, layout.levels[0].height,
                        t.address, t.width, t.height);
        for (const TargetPointer &other : std::vector<TargetPointer>(targets_))
            if (other->newer && other->overlaps(address, layout.span)) {
                check_guest(memory, *other, true);
                write_back(memory, *other);
            }
        return nullptr;
    }
    source->used = frame_number_;
    const bool drawing = std::find(bound.color, bound.color + 4, source) != bound.color + 4;
    if (!drawing && layout.levels.size() == 1 && !regions[0].srcOffset.x && !regions[0].srcOffset.y
        && layout.levels[0].width == t.width && layout.levels[0].height == t.height) {
        move(source->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return &source->image;
    }

    /* Part of a target, a mip chain, or the target being drawn to. */
    Copy &copy = copies_[{address, regs[1], regs[6], control3}];
    if (!copy.image.handle || copy.image.format != t.image.format || copy.image.levels != layout.levels.size()) {
        retire(copy.image);
        copy.image = create_image(t.image.format, layout.levels[0].width, layout.levels[0].height,
                                  static_cast<uint32_t>(layout.levels.size()),
                                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        copy.version = 0;
    }
    copy.used = frame_number_;
    if (copy.version != t.version || copy.source.lock() != source || copy.hash != hash) {
        copy.version = t.version;
        copy.hash = hash;
        copy.source = source;
        move(source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        move(copy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        ++profile_.copies;
        vk.CmdCopyImage(command_, source->image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy.image.handle,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(regions.size()), regions.data());
        for (const uint32_t i : outside) {
            const auto &level = layout.levels[i];
            const size_t row = static_cast<size_t>(level.width) * t.format.bytes;
            const uint8_t *in = guest_span_shared(memory, static_cast<uint64_t>(address) + level.offset,
                                           static_cast<size_t>(level.rows - 1) * level.pitch + row, false);
            const Slice data = stream(row * level.height);
            for (uint32_t y = 0; y < level.height; ++y)
                convert(t, data.data + y * row, in + static_cast<size_t>(y) * level.pitch, level.width, false);
            const VkBufferImageCopy region{data.offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1}, {0, 0, 0},
                                           {level.width, level.height, 1}};
            vk.CmdCopyBufferToImage(command_, data.buffer, copy.image.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    1, &region);
        }
    }
    move(copy.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return &copy.image;
}

VkImageView Renderer::texture(const State &state, uint32_t unit, const Bound &bound, Texture &info)
{
    const Profile::Scope timer(profile_, Profile::textures);
    const uint32_t *regs = &state.regs_[(texture_base + unit * 32) / 4];
    const uint32_t control3 = state.reg(texture_control3 + unit * 4);
    const uint32_t address = state.resolve((regs[1] & 3) == 2, regs[0] & 0x7fffffff);
    const TextureLayout layout = texture_layout(regs, control3);
    const auto nothing = [&] {
        info.kind = Texture::Kind::none;
        move(blank_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return view(blank_, 0);
    };
    if (!layout.span || !address)
        return nothing();
    settle_range(address, layout.span);
    Image *image = from_target(state.mem_, address, layout, regs, control3, bound);
    /* Guest memory does not matter for a picture that the GPU has: XMB reads the screen behind it for every icon. */
    textures_.bind(state.mem_, address, regs, control3, info, true, !image);
    if (info.kind == Texture::Kind::none)
        return nothing();

    typedef Texture::Decode Decode;
    const bool bytes = info.kind == Texture::Kind::argb8 || info.kind == Texture::Kind::decoded;
    bool plain = true;
    uint32_t mapping = 0, signature = 0;
    static constexpr VkComponentSwizzle channels[4] = {VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_R,
                                                       VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B};
    if (bytes)
        for (int c = 0; c < 4; ++c) {
            const Decode decode = info.decode[c];
            plain &= decode == Decode::zero || decode == Decode::one || decode == Decode::unorm;
            const bool no_alpha = layout.format == texture_format::d8r8g8b8 && !info.source[c];
            mapping |= static_cast<uint32_t>(decode == Decode::zero ? VK_COMPONENT_SWIZZLE_ZERO
                : decode == Decode::one || no_alpha ? VK_COMPONENT_SWIZZLE_ONE : channels[info.source[c]]) << (c * 3);
            signature |= (static_cast<uint32_t>(decode) << 2 | info.source[c]) << (c * 5);
        }
    if (image && !plain) {
        /* Gamma and signed channels are decoded before filtering, which needs the texels here. */
        for (const TargetPointer &t : std::vector<TargetPointer>(targets_))
            if (t->overlaps(address, layout.span))
                write_back(state.mem_, *t);
        textures_.bind(state.mem_, address, regs, control3, info, true);
        image = nullptr;
    }
    if (image)
        return view(*image, mapping);
    if (plain)
        signature = 0;

    Upload &upload = uploads_[info.key ^ signature * 0x9e3779b97f4a7c15ull];
    upload.used = frame_number_;
    const uint32_t width = info.levels[0].width, height = info.levels[0].height;
    const uint32_t levels = static_cast<uint32_t>(info.levels.size());
    const VkFormat format = info.kind == Texture::Kind::half4 ? VK_FORMAT_R16G16B16A16_SFLOAT
        : bytes && plain ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R32G32B32A32_SFLOAT;
    if (upload.image.handle && (upload.image.width != width || upload.image.height != height
                                || upload.image.levels != levels || upload.image.format != format))
        retire(upload.image);
    if (!upload.image.handle || upload.hash != info.hash) {
        if (!upload.image.handle)
            upload.image = create_image(format, width, height, levels,
                                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        upload.hash = info.hash;
        move(upload.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const size_t texel = format == VK_FORMAT_R8G8B8A8_UNORM ? 4 : format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 16;
        Target converter;
        converter.format.layout = texel == 4 ? ColorFormat::argb8 : texel == 8 ? ColorFormat::half4 : ColorFormat::float4;
        converter.format.bytes = static_cast<uint8_t>(texel);
        for (uint32_t i = 0; i < levels; ++i) {
            const Texture::Level &level = info.levels[i];
            const Slice data = stream(static_cast<VkDeviceSize>(level.width) * level.height * texel);
            for (uint32_t y = 0; y < level.height; ++y) {
                uint8_t *to = data.data + static_cast<size_t>(y) * level.width * texel;
                if (bytes && !plain)
                    for (uint32_t x = 0; x < level.width; ++x) {
                        const Texel value = info.fetch(level, x, y);
                        std::memcpy(to + x * 16, &value, 16);
                    }
                else
                    convert(converter, to, level.data + static_cast<size_t>(y) * level.pitch, level.width, false);
            }
            const VkBufferImageCopy region{data.offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1}, {0, 0, 0},
                                           {level.width, level.height, 1}};
            vk.CmdCopyBufferToImage(command_, data.buffer, upload.image.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    1, &region);
        }
    }
    move(upload.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return view(upload.image, plain ? mapping : 0);
}

VkSampler Renderer::sampler(const Texture &info)
{
    const uint8_t minify = info.min_filter;
    const bool mipmapped = minify >= 3 && minify <= 6 && info.levels.size() > 1;
    /* Without mipmaps a limit of 0.25 still tells minifying from magnifying. */
    const float limit = std::min(info.max_lod, mipmapped ? static_cast<float>(info.levels.size() - 1) : 0.25f);
    const float low = std::min(info.min_lod, limit);
    const bool bordered = info.wrap_s == 4 || info.wrap_t == 4;
    std::vector<uint32_t> key{static_cast<uint32_t>(info.wrap_s) | static_cast<uint32_t>(info.wrap_t) << 8
                                  | static_cast<uint32_t>(minify) << 16 | static_cast<uint32_t>(info.mag_filter) << 24,
                              std::bit_cast<uint32_t>(info.lod_bias), std::bit_cast<uint32_t>(low),
                              std::bit_cast<uint32_t>(limit)};
    for (int c = 0; bordered && c < 4; ++c)
        key.push_back(std::bit_cast<uint32_t>(static_cast<float>(info.border[c])));
    VkSampler &known = samplers_[key];
    if (known)
        return known;
    const auto nearest = [](uint8_t filter) { return filter == 1 || filter == 3 || filter == 5; };
    const auto mode = [&](uint8_t wrap) {
        const VkSamplerAddressMode m = address_mode(wrap);
        return m == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE && !mirror_clamp_ ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT : m;
    };
    VkSamplerCustomBorderColorCreateInfoEXT border{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT,
                                                   nullptr, {{info.border[0], info.border[1], info.border[2], info.border[3]}},
                                                   VK_FORMAT_UNDEFINED};
    const bool custom = bordered && border_color_;
    VkSamplerCreateInfo wanted{};
    wanted.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    wanted.pNext = custom ? &border : nullptr;
    wanted.magFilter = info.mag_filter == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    wanted.minFilter = nearest(minify) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    wanted.mipmapMode = minify == 5 || minify == 6 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    wanted.addressModeU = mode(info.wrap_s);
    wanted.addressModeV = mode(info.wrap_t);
    wanted.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    wanted.mipLodBias = info.lod_bias;
    wanted.minLod = low;
    wanted.maxLod = limit;
    wanted.borderColor = custom ? VK_BORDER_COLOR_FLOAT_CUSTOM_EXT
        : info.border[3] < 0.5f ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
        : info.border[0] < 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    check(vk.CreateSampler(device_, &wanted, nullptr, &known), "vkCreateSampler");
    return known;
}

/* ---- Shaders and pipelines ---- */

VkShaderModule Renderer::module(const std::vector<uint32_t> &code)
{
    /* PS3_VSH_SPIRV_DUMP=DIRECTORY keeps every shader, for spirv-val and spirv-dis. */
    static const char *dump = std::getenv("PS3_VSH_SPIRV_DUMP");
    if (dump) {
        static uint32_t index = 0;
        char path[512];
        std::snprintf(path, sizeof path, "%s/%04u.spv", dump, index++);
        if (std::FILE *file = std::fopen(path, "wb")) {
            std::fwrite(code.data(), 4, code.size(), file);
            std::fclose(file);
        }
    }
    const VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, code.size() * 4, code.data()};
    VkShaderModule result;
    check(vk.CreateShaderModule(device_, &info, nullptr, &result), "vkCreateShaderModule");
    return result;
}

VertexModule Renderer::vertex_shader(const VertexState &state, uint32_t outputs, bool passthrough)
{
    std::vector<uint32_t> key;
    if (!passthrough)
        key = spirv::vertex_key(state);
    key.push_back(outputs);
    VertexModule &known = vertex_shaders_[key];
    if (!known.module) {
        const spirv::VertexShader shader = passthrough ? spirv::passthrough_vertex(outputs)
                                                       : spirv::translate_vertex(state, outputs);
        known = {module(shader.code), shader.inputs};
    }
    return known;
}

VkShaderModule Renderer::fragment_shader(const FragmentProgram &program, const spirv::FragmentVariant &v)
{
    std::vector<uint32_t> key = program.code;
    key.push_back(v.targets | static_cast<uint32_t>(v.target) << 4 | static_cast<uint32_t>(v.swizzle) << 6
                  | static_cast<uint32_t>(v.full_registers) << 8 | static_cast<uint32_t>(v.depth) << 9
                  | static_cast<uint32_t>(v.srgb) << 10 | static_cast<uint32_t>(v.flat) << 11
                  | static_cast<uint32_t>(v.two_sided) << 12 | static_cast<uint32_t>(v.two_components) << 16);
    VkShaderModule &known = fragment_shaders_[key];
    if (!known)
        known = module(spirv::translate_fragment(program, v));
    return known;
}

VkPipeline Renderer::pipeline(const PipelineKey &key)
{
    VkPipeline &known = pipelines_[key];
    if (known)
        return known;
    const VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, key.vertex, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, key.fragment, "main", nullptr}};
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attributes;
    for (uint32_t i = 0; i < 16; ++i)
        if (key.inputs >> i & 1) {
            bindings.push_back({i, 16, VK_VERTEX_INPUT_RATE_VERTEX});
            attributes.push_back({i, i, VK_FORMAT_R32G32B32A32_SFLOAT, 0});
        }
    const VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0,
        static_cast<uint32_t>(bindings.size()), bindings.data(), static_cast<uint32_t>(attributes.size()), attributes.data()};
    const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                          nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    const VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0,
                                                     1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.depthClampEnable = depth_clamp_;
    raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo samples{};
    samples.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{};
    depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    VkPipelineColorBlendAttachmentState blend[4]{};
    for (uint32_t i = 0; i < 4; ++i)
        blend[i] = {key.blend_enable >> i & 1, blend_factor(key.source & 0xffff), blend_factor(key.destination & 0xffff),
                    blend_operation(key.equation & 0xffff), blend_factor(key.source >> 16),
                    blend_factor(key.destination >> 16), blend_operation(key.equation >> 16), key.masks >> (i * 4) & 15};
    const VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0,
                                                       VK_FALSE, VK_LOGIC_OP_COPY, 4, blend, {}};
    static constexpr VkDynamicState dynamic[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
    const VkPipelineDynamicStateCreateInfo changes{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0,
                                                   static_cast<uint32_t>(std::size(dynamic)), dynamic};
    const VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 4, key.color,
                                                  key.depth, key.depth == VK_FORMAT_D16_UNORM ? VK_FORMAT_UNDEFINED : key.depth};
    VkGraphicsPipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.pNext = &rendering;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &depth;
    info.pColorBlendState = &blending;
    info.pDynamicState = &changes;
    info.layout = layout_;
    const Profile::Scope timer(profile_, Profile::shaders);
    check(vk.CreateGraphicsPipelines(device_, pipeline_cache_, 1, &info, nullptr, &known), "vkCreateGraphicsPipelines");
    return known;
}

/* ---- Drawing ---- */

void Renderer::add_array(Mesh &mesh, uint32_t location, const float *values, size_t count)
{
    const Slice data = stream(count * 16);
    std::memcpy(data.data, values, count * 16);
    mesh.inputs |= 1u << location;
    mesh.buffers[location] = data.buffer;
    mesh.offsets[location] = data.offset;
    mesh.strides[location] = count > 1 ? 16 : 0;
}

constexpr uint32_t cut = UINT32_MAX;

/* Which vertices a draw needs: count from first, or those in list. Returns each element's place
 * among them, with cut for a restart. */
std::vector<uint32_t> Renderer::positions(const State &state, const std::vector<uint32_t> &elements, uint32_t &first,
                                          std::vector<uint32_t> &list, size_t &count)
{
    const bool restart = state.reg(restart_enable) & 1;
    const uint32_t restart_value = state.reg(restart_index), base = state.reg(base_index);
    uint32_t low = UINT32_MAX, high = 0;
    for (const uint32_t element : elements)
        if (!restart || element != restart_value) {
            low = std::min(low, element);
            high = std::max(high, element);
        }
    std::vector<uint32_t> order;
    count = 0;
    if (low > high)
        return order;
    order.reserve(elements.size());
    first = low + base;
    const uint64_t range = static_cast<uint64_t>(high) - low + 1;
    std::unordered_map<uint32_t, uint32_t> seen;
    const bool sparse = range > elements.size() * 2 + 64;
    for (const uint32_t element : elements) {
        if (restart && element == restart_value) {
            order.push_back(cut);
        } else if (sparse) {
            const auto [entry, added] = seen.try_emplace(element, static_cast<uint32_t>(list.size()));
            if (added)
                list.push_back(element + base);
            order.push_back(entry->second);
        } else {
            order.push_back(element - low);
        }
    }
    count = sparse ? list.size() : static_cast<size_t>(range);
    return order;
}

/* A target can hold vertices. Bring the arrays a draw reads up to date in guest memory. */
void Renderer::finish_arrays(const State &state, uint32_t inputs, uint32_t first, const std::vector<uint32_t> &list,
                             size_t count)
{
    if (!count)
        return;
    uint32_t last = first + static_cast<uint32_t>(count) - 1;
    if (!list.empty()) {
        first = *std::min_element(list.begin(), list.end());
        last = *std::max_element(list.begin(), list.end());
    }
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t format = state.reg(array_format + i * 4), array = state.reg(array_offset + i * 4);
        if (!(inputs >> i & 1) || !(format >> 4 & 15))
            continue;
        const uint32_t base = state.resolve(array >> 31, (array & 0x7fffffff) + state.reg(base_offset));
        const uint32_t stride = format >> 8 & 255;
        if (base)
            before_access(state.mem_, base + first * stride, static_cast<uint64_t>(last - first) * stride + 16);
    }
}

/* Calls function(run, count) for each stretch between restarts. */
template <typename Function>
void each_run(const std::vector<uint32_t> &order, Function function)
{
    for (size_t start = 0; start < order.size();) {
        const size_t end = static_cast<size_t>(
            std::find(order.begin() + static_cast<ptrdiff_t>(start), order.end(), cut) - order.begin());
        function(order.data() + start, end - start);
        start = end + 1;
    }
}

bool Renderer::build_mesh(const State &state, const std::vector<uint32_t> &elements, uint32_t inputs, bool flat, Mesh &mesh)
{
    std::vector<uint32_t> order, list;
    uint32_t first = 0;
    size_t count = 0;
    if (!state.inline_data_.empty()) {
        const size_t stride = state.inline_stride();
        count = stride ? state.inline_data_.size() * 4 / stride : 0;
        std::vector<Vertex> vertices(count);
        for (uint32_t i = 0; i < count; ++i) {
            state.fetch_inline(i, vertices[i].out);
            order.push_back(i);
        }
        std::vector<Vector> values(count);
        for (uint32_t i = 0; count && i < 16; ++i)
            if (inputs >> i & 1) {
                for (size_t v = 0; v < count; ++v)
                    std::copy_n(vertices[v].out[i], 4, values[v].begin());
                add_array(mesh, i, values.data()->data(), count);
            }
    } else {
        order = positions(state, elements, first, list, count);
        finish_arrays(state, inputs, first, list, count);
        for (uint32_t i = 0; count && i < 16; ++i) {
            if (!(inputs >> i & 1))
                continue;
            if (!(state.reg(array_format + i * 4) >> 4 & 15)) {
                add_array(mesh, i, state.immediate_[i], 1);
                continue;
            }
            const Slice data = stream(count * 16);
            state.fetch_attributes(static_cast<int>(i), first, count, list.empty() ? nullptr : list.data(),
                                   reinterpret_cast<float (*)[4]>(data.data));
            mesh.inputs |= 1u << i;
            mesh.buffers[i] = data.buffer;
            mesh.offsets[i] = data.offset;
            mesh.strides[i] = 16;
        }
    }
    mesh.indices.reserve(order.size() * 3);
    /* Vulkan takes flat values from the first vertex, the RSX from the last. */
    each_run(order, [&](const uint32_t *run, size_t length) {
        each_primitive(state.reg(begin_end), length, [&](size_t a, size_t b, size_t c) {
            if (flat)
                mesh.indices.insert(mesh.indices.end(), {run[c], run[a], run[b]});
            else
                mesh.indices.insert(mesh.indices.end(), {run[a], run[b], run[c]});
        }, [](size_t, size_t) {}, [](size_t) {});
    });
    return !mesh.indices.empty();
}

/* Lines and points become quads, so their width does not depend on the driver. */
bool Renderer::expand_lines(const State &state, const std::vector<uint32_t> &elements, uint32_t outputs, Mesh &mesh)
{
    std::vector<uint32_t> order, list;
    uint32_t first = 0;
    size_t count = 0;
    if (state.inline_data_.empty()) {
        order = positions(state, elements, first, list, count);
        finish_arrays(state, 0xffff, first, list, count);
    } else if (const size_t stride = state.inline_stride()) {
        count = state.inline_data_.size() * 4 / stride;
        for (uint32_t i = 0; i < count; ++i)
            order.push_back(i);
    }
    std::vector<Vertex> vertices(count), corners;
    for (uint32_t i = 0; i < count; ++i) {
        float in[16][4];
        if (!state.inline_data_.empty())
            state.fetch_inline(i, in);
        else
            for (int a = 0; a < 16; ++a)
                state.fetch_attribute(a, list.empty() ? first + i : list[i], in[a]);
        run_vertex(state.vertex_, in, vertices[i].out);
    }
    const float scale_x = std::max(std::fabs(state.regf(viewport_scale)), 1e-6f);
    const float scale_y = std::max(std::fabs(state.regf(viewport_scale + 4)), 1e-6f);
    const auto corner = [&](const Vertex &v, float dx, float dy) {
        corners.push_back(v);
        float *position = corners.back().out[0];
        position[0] += dx / scale_x * position[3];
        position[1] += dy / scale_y * position[3];
    };
    const auto quad = [&] {
        const uint32_t base = static_cast<uint32_t>(corners.size() - 4);
        mesh.indices.insert(mesh.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    };
    each_run(order, [&](const uint32_t *run, size_t length) {
        each_primitive(state.reg(begin_end), length, [](size_t, size_t, size_t) {}, [&](size_t ia, size_t ib) {
            const Vertex &a = vertices[run[ia]], &b = vertices[run[ib]];
            const float *p = a.out[0], *q = b.out[0];
            if (!(p[3] > 0) || !(q[3] > 0))
                return;
            const float dx = (q[0] / q[3] - p[0] / p[3]) * scale_x, dy = (q[1] / q[3] - p[1] / p[3]) * scale_y;
            const float size = std::hypot(dx, dy);
            if (!(size > 0))
                return;
            const float half = std::max(static_cast<float>(state.reg(line_width)) / 8, 1.0f) / 2;
            const float nx = -dy / size * half, ny = dx / size * half;
            corner(a, nx, ny);
            corner(b, nx, ny);
            corner(b, -nx, -ny);
            corner(a, -nx, -ny);
            quad();
        }, [&](size_t i) {
            const float half = state.regf(point_size) / 2;
            corner(vertices[run[i]], -half, -half);
            corner(vertices[run[i]], half, -half);
            corner(vertices[run[i]], half, half);
            corner(vertices[run[i]], -half, half);
            quad();
        });
    });
    if (mesh.indices.empty())
        return false;
    std::vector<Vector> values(corners.size());
    for (uint32_t i = 0; i < 16; ++i)
        if ((outputs | 1) >> i & 1) {
            for (size_t v = 0; v < corners.size(); ++v)
                std::copy_n(corners[v].out[i], 4, values[v].begin());
            add_array(mesh, i, values.data()->data(), values.size());
        }
    mesh.faceless = true;
    return true;
}

/* plain draws take no part in blending, tests, or the alpha function: clears. */
void Renderer::submit_draw(const State &state, Bound &bound, const FragmentProgram &program, spirv::FragmentVariant variant,
                           VertexModule vertex, const Mesh &mesh, bool plain, uint32_t channels)
{
    const ColorFormat format = color_format(state.reg(surface_format));
    const bool has_depth = bound.depth != nullptr;

    /* Textures come first: they may copy, which cannot happen while rendering. */
    VkDescriptorImageInfo images[16];
    VkWriteDescriptorSet writes[18];
    uint32_t write_count = 2;
    float header[spirv::fragment_uniform::constants][4]{};
    for (uint32_t i = 0; i < 16; ++i) {
        if (!(program.textures >> i & 1))
            continue;
        Texture info;
        images[i].imageView = texture(state, i, bound, info);
        images[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        images[i].sampler = sampler(info);
        float *coord = header[spirv::fragment_uniform::coord + i], *border = header[spirv::fragment_uniform::border + i];
        border[3] = 1;
        if (info.kind != Texture::Kind::none) {
            const float width = static_cast<float>(info.levels[0].width), height = static_cast<float>(info.levels[0].height);
            coord[0] = info.unnormalized ? 1 / width : 1;
            coord[1] = info.unnormalized ? 1 / height : 1;
            coord[2] = info.unnormalized ? 1 : width;
            coord[3] = info.unnormalized ? 1 : height;
            for (int c = 0; c < 4; ++c)
                border[c] = info.border[c];
        }
        writes[write_count++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, {}, spirv::texture_binding + i, 0, 1,
                                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[i], nullptr, nullptr};
    }

    /* Uniforms */
    const uint32_t window = state.reg(shader_window);
    float *w = header[spirv::fragment_uniform::window], *alpha = header[spirv::fragment_uniform::alpha];
    w[0] = 1.0f / static_cast<float>(bound.across);
    w[1] = 1.0f / static_cast<float>(bound.down);
    w[2] = window >> 12 & 1 ? static_cast<float>(window & 0xfff) : 0;
    w[3] = window >> 12 & 1 ? -1.0f : 1.0f;
    alpha[0] = format.layout == ColorFormat::half4 ? half_to_float(static_cast<uint16_t>(state.reg(alpha_ref)))
                                                   : static_cast<float>(state.reg(alpha_ref) & 255) / 255;
    const uint32_t function = !plain && state.reg(alpha_test_enable) & 1 ? state.reg(alpha_func) & 7 : 7;
    alpha[1] = std::bit_cast<float>(function == 7 ? 8u : function);
    size_t constants = 0;
    for (const FragmentOp &op : program.ops)
        constants += op.has_constant;
    const size_t fragment_size = sizeof header + std::max<size_t>(constants, 1) * 16;
    const Slice fragment_data = stream(fragment_size);
    std::memcpy(fragment_data.data, header, sizeof header);
    uint8_t *at = fragment_data.data + sizeof header;
    for (const FragmentOp &op : program.ops)
        if (op.has_constant) {
            std::memcpy(at, op.constant, 16);
            at += 16;
        }

    const size_t vertex_size = spirv::vertex_uniform::count * 16;
    const Slice vertex_data = stream(vertex_size);
    float place[spirv::vertex_uniform::constants][4]{};
    const float fit_x = 2.0f * static_cast<float>(bound.across) / static_cast<float>(bound.width);
    const float fit_y = 2.0f * static_cast<float>(bound.down) / static_cast<float>(bound.height);
    if (plain) {
        place[0][0] = place[0][1] = place[0][2] = 1;
    } else {
        place[0][0] = state.regf(viewport_scale) * fit_x;
        place[0][1] = state.regf(viewport_scale + 4) * fit_y;
        place[0][2] = state.regf(viewport_scale + 8);
        place[1][0] = (state.regf(viewport_offset) + static_cast<float>(state.reg(window_offset) & 0xffff)) * fit_x - 1;
        place[1][1] = (state.regf(viewport_offset + 4) + static_cast<float>(state.reg(window_offset) >> 16)) * fit_y - 1;
        place[1][2] = state.regf(viewport_offset + 8);
    }
    place[1][3] = 1;
    place[2][0] = std::bit_cast<float>(state.vertex_.branch_bits);
    std::memcpy(vertex_data.data, place, sizeof place);
    std::memcpy(vertex_data.data + sizeof place, state.vertex_.constants, sizeof state.vertex_.constants);

    /* Pipeline */
    PipelineKey key;
    std::memset(static_cast<void *>(&key), 0, sizeof key);
    variant.targets = 0;
    for (uint32_t i = 0; i < 4; ++i)
        if (bound.color[i]) {
            variant.targets |= static_cast<uint8_t>(1u << i);
            key.color[i] = bound.color[i]->image.format;
            uint32_t mask = bound.masks >> (i * 4) & 15 & channels;
            if (format.opaque)
                mask &= 7;
            if (format.layout == ColorFormat::b8)
                mask = mask >> 2 & 1;
            else if (format.layout == ColorFormat::g8b8)
                mask = mask >> 1 & 3;
            key.masks |= mask << (i * 4);
            const bool blended = i ? state.reg(blend_enable_mrt) >> i & 1 : state.reg(blend_enable) & 1;
            key.blend_enable |= static_cast<uint32_t>(blended && !plain) << i;
        }
    variant.target = format.layout == ColorFormat::half4 ? spirv::FragmentVariant::half
        : format.layout == ColorFormat::float4 || format.layout == ColorFormat::float1 ? spirv::FragmentVariant::full
        : spirv::FragmentVariant::unorm;
    variant.swizzle = format.layout == ColorFormat::b8 ? 1 : format.layout == ColorFormat::g8b8 ? 2 : 0;
    variant.depth &= has_depth;
    key.vertex = vertex.module;
    key.fragment = fragment_shader(program, variant);
    key.inputs = mesh.inputs;
    key.depth = has_depth ? bound.depth->image.format : VK_FORMAT_UNDEFINED;
    if (key.blend_enable) {
        key.source = state.reg(blend_sfactor);
        key.destination = state.reg(blend_dfactor);
        key.equation = state.reg(blend_equation);
    }
    const VkPipeline pipe = pipeline(key);

    /* Descriptors */
    Frame &f = frame();
    VkDescriptorSet set{};
    while (!set) {
        if (f.set_pool == f.sets.size()) {
            constexpr uint32_t sets = 512;
            const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, sets * 2},
                                                   {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets * 16}};
            const VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, sets, 2, sizes};
            VkDescriptorPool pool;
            check(vk.CreateDescriptorPool(device_, &info, nullptr, &pool), "vkCreateDescriptorPool");
            f.sets.push_back(pool);
        }
        const VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, f.sets[f.set_pool],
                                               1, &set_layout_};
        const VkResult result = vk.AllocateDescriptorSets(device_, &info, &set);
        if (result == VK_ERROR_OUT_OF_POOL_MEMORY || result == VK_ERROR_FRAGMENTED_POOL) {
            ++f.set_pool;
            set = {};
        } else {
            check(result, "vkAllocateDescriptorSets");
        }
    }
    const VkDescriptorBufferInfo buffers[2] = {{vertex_data.buffer, 0, vertex_size}, {fragment_data.buffer, 0, fragment_size}};
    for (uint32_t i = 0; i < 2; ++i)
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, {}, i, 0, 1,
                     VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &buffers[i], nullptr};
    for (uint32_t i = 0; i < write_count; ++i)
        writes[i].dstSet = set;
    vk.UpdateDescriptorSets(device_, write_count, writes, 0, nullptr);
    const Slice indices = stream(mesh.indices.size() * 4);
    std::memcpy(indices.data, mesh.indices.data(), mesh.indices.size() * 4);

    /* Commands */
    begin_pass(bound);
    if (bound_pipeline_ != pipe) {
        vk.CmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        bound_pipeline_ = pipe;
    }
    const uint32_t offsets[2] = {static_cast<uint32_t>(vertex_data.offset), static_cast<uint32_t>(fragment_data.offset)};
    vk.CmdBindDescriptorSets(command_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 2, offsets);
    const VkViewport viewport{0, 0, static_cast<float>(bound.width), static_cast<float>(bound.height), 0, 1};
    vk.CmdSetViewport(command_, 0, 1, &viewport);
    const VkRect2D scissor{{bound.left * static_cast<int>(bound.across), bound.top * static_cast<int>(bound.down)},
                           {static_cast<uint32_t>(bound.right - bound.left) * bound.across,
                            static_cast<uint32_t>(bound.bottom - bound.top) * bound.down}};
    vk.CmdSetScissor(command_, 0, 1, &scissor);
    float constant[4];
    for (int c = 0; c < 4; ++c)
        constant[c] = static_cast<float>(state.reg(blend_color) >> (c == 3 ? 24 : 16 - 8 * c) & 255) / 255;
    /* These formats keep blue, or green and blue, in the first components. */
    if (format.layout == ColorFormat::b8)
        constant[0] = constant[2];
    else if (format.layout == ColorFormat::g8b8)
        constant[0] = std::exchange(constant[1], constant[2]);
    vk.CmdSetBlendConstants(command_, constant);
    const uint32_t face = state.reg(cull_face);
    const bool culls = state.reg(cull_enable) & 1 && !mesh.faceless && !plain;
    vk.CmdSetCullMode(command_, !culls ? VK_CULL_MODE_NONE : face == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK
                                : face == 0x404 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT);
    vk.CmdSetFrontFace(command_, state.reg(front_face) == 0x900 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
    const bool tests_depth = has_depth && !plain && state.reg(depth_test) & 1;
    vk.CmdSetDepthTestEnable(command_, tests_depth);
    vk.CmdSetDepthWriteEnable(command_, tests_depth && state.reg(depth_write) & 1);
    vk.CmdSetDepthCompareOp(command_, static_cast<VkCompareOp>(state.reg(depth_func) & 7));
    const bool stencils = has_depth && !plain && bound.depth->format.bytes == 4 && state.reg(stencil_enable) & 1;
    vk.CmdSetStencilTestEnable(command_, stencils);
    for (uint32_t side = 0; side < 2; ++side) {
        const VkStencilFaceFlags which = side ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
        const uint32_t from = side && state.reg(two_sided_stencil) & 1 ? back_stencil_write_mask : stencil_write_mask;
        const auto field = [&](uint32_t i) { return state.reg(from + i * 4); };
        vk.CmdSetStencilOp(command_, which, stencil_operation(field(4)), stencil_operation(field(6)),
                           stencil_operation(field(5)), static_cast<VkCompareOp>(field(1) & 7));
        vk.CmdSetStencilWriteMask(command_, which, field(0) & 255);
        vk.CmdSetStencilReference(command_, which, field(2) & 255);
        vk.CmdSetStencilCompareMask(command_, which, field(3) & 255);
    }
    for (uint32_t i = 0; i < 16; ++i)
        if (mesh.inputs >> i & 1)
            vk.CmdBindVertexBuffers2(command_, i, 1, &mesh.buffers[i], &mesh.offsets[i], nullptr, &mesh.strides[i]);
    vk.CmdBindIndexBuffer(command_, indices.buffer, indices.offset, VK_INDEX_TYPE_UINT32);
    vk.CmdDrawIndexed(command_, static_cast<uint32_t>(mesh.indices.size()), 1, 0, 0, 0);
    if (timed_) {
        ++frame().passes.back().draws;
        frame().passes.back().pixels += static_cast<double>(scissor.extent.width) * scissor.extent.height;
    }
    touched(bound);
}

void Renderer::draw(const State &state, const std::vector<uint32_t> &elements)
{
    const Profile::Scope timer(profile_, Profile::commands);
    const uint32_t address = state.reg(shader_program);
    const uint32_t code = state.resolve((address & 3) == 2, address & ~3u);
    size_t available = 0;
    const uint8_t *text = nullptr;
    for (size_t size = 16384; code && size >= 256 && !text; size /= 2)
        if ((text = guest_span_shared(state.mem_, code, size, false)))
            available = size;
    if (!text)
        return;
    const FragmentProgram program = decode_fragment(text, available);
    if (!program.valid)
        return;
    Bound bound;
    if (!bind(state, bound))
        return;

    const uint32_t control = state.reg(shader_control);
    spirv::FragmentVariant variant;
    variant.full_registers = control & 0x40;
    variant.depth = control & 0xe;
    variant.srgb = state.reg(shader_packer) & 1 && color_format(state.reg(surface_format)).bytes == 4;
    variant.flat = state.reg(shade_mode) == 0x1d00;
    variant.two_sided = state.reg(two_side_light) & 1;
    for (uint32_t i = 0; i < 10; ++i)
        variant.two_components |= static_cast<uint16_t>((state.reg(texcoord_control + i * 4) & 1) << i);

    const uint32_t outputs = spirv::fragment_outputs(program, variant.two_sided);
    const uint32_t primitive = state.reg(begin_end);
    const bool lines = primitive >= 1 && primitive <= 4;
    const VertexModule vertex = vertex_shader(state.vertex_, outputs, lines);
    Mesh mesh;
    bool built;
    {
        const Profile::Scope builds(profile_, Profile::vertices);
        built = lines ? expand_lines(state, elements, outputs, mesh) : build_mesh(state, elements, vertex.inputs, variant.flat, mesh);
    }
    if (built)
        submit_draw(state, bound, program, variant, vertex, mesh, false, 15);
}

void Renderer::clear(const State &state, uint32_t mask)
{
    Bound bound;
    if (!bind(state, bound))
        return;
    const ColorFormat format = color_format(state.reg(surface_format));
    const uint32_t value = state.reg(clear_color), channels = mask >> 4 & 15;
    const float color[4] = {static_cast<float>(value >> 16 & 255) / 255, static_cast<float>(value >> 8 & 255) / 255,
                            static_cast<float>(value & 255) / 255, static_cast<float>(value >> 24) / 255};
    const VkClearRect rect{{{bound.left * static_cast<int>(bound.across), bound.top * static_cast<int>(bound.down)},
                            {static_cast<uint32_t>(bound.right - bound.left) * bound.across,
                             static_cast<uint32_t>(bound.bottom - bound.top) * bound.down}}, 0, 1};
    const uint32_t all = format.opaque ? 7 : 15;
    std::vector<VkClearAttachment> clears;
    if (mask & 3) {
        /* bind() leaves the depth buffer out unless a test needs it. */
        const uint32_t kind = state.reg(surface_format) >> 5 & 7, bytes = kind == 1 ? 2 : kind == 2 ? 4 : 0;
        const uint32_t columns = (state.reg(clip_horizontal) >> 16) + (state.reg(clip_horizontal) & 0xffff);
        const uint32_t rows = (state.reg(clip_vertical) >> 16) + (state.reg(clip_vertical) & 0xffff);
        const uint32_t address = state.resolve(state.reg(dma_zeta) & 1, state.reg(offset_zeta));
        if (!bound.depth && bytes && state.reg(pitch_zeta) && address)
            bound.depth = target(state.mem_, address, std::max(state.reg(pitch_zeta), columns * bound.across * bytes),
                                 {ColorFormat::none, static_cast<uint8_t>(bytes), false}, true, columns * bound.across,
                                 rows * bound.down);
        if (bound.depth) {
            const uint32_t depth = state.reg(clear_depth);
            VkClearAttachment c{};
            if (mask & 1)
                c.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
            if (mask & 2 && bytes == 4)
                c.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            c.clearValue.depthStencil = {bytes == 4 ? static_cast<float>(static_cast<double>(depth >> 8) / 0xffffff)
                                                    : static_cast<float>(depth & 0xffff) / 65535, depth & 255};
            if (c.aspectMask)
                clears.push_back(c);
            bound.width = std::min(bound.width, bound.depth->width);
            bound.height = std::min(bound.height, bound.depth->height);
        }
    }
    const bool whole = (channels & all) == all && format.layout != ColorFormat::b8 && format.layout != ColorFormat::g8b8;
    for (uint32_t i = 0; whole && i < 4; ++i)
        if (bound.color[i])
            clears.push_back({VK_IMAGE_ASPECT_COLOR_BIT, i, {{{color[0], color[1], color[2], format.opaque ? 1 : color[3]}}}});
    if (!clears.empty()) {
        begin_pass(bound);
        vk.CmdClearAttachments(command_, static_cast<uint32_t>(clears.size()), clears.data(), 1, &rect);
        touched(bound);
    }
    if (whole || !channels)
        return;
    /* Some channels only, so draw the color through a mask. */
    FragmentProgram program;
    FragmentOp op;
    op.opcode = op_mov;
    op.mask = 15;
    op.half = op.has_constant = true;
    op.src[0].kind = FragmentSource::constant;
    std::copy_n(color, 4, op.constant);
    program.ops.push_back(op);
    program.code = {0xffffffff};
    program.valid = true;
    static constexpr float corners[3][4] = {{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}};
    Mesh mesh;
    add_array(mesh, 0, corners[0], 3);
    mesh.indices = {0, 1, 2};
    bound.masks = 0xffff;
    /* The passthrough shader applies no viewport here: scale 1 and offset 0. */
    submit_draw(state, bound, program, {}, vertex_shader(state.vertex_, 0, true), mesh, true, channels);
}

/* ---- Sharing with guest memory ---- */

bool Renderer::read_later(guest_image *memory, uint32_t address, uint64_t size, uint32_t written, uint64_t written_size,
                          Then then)
{
    TargetPointer source;
    for (const TargetPointer &t : targets_)
        if (t->overlaps(address, size) && std::exchange(source, t))
            return false;
    if (!source || !source->newer || source->depth || address < source->address
        || address + size > source->address + source->size())
        return false;
    settle_range(address, size);
    check_guest(memory, *source, false);
    Target &t = *source;
    t.used = frame_number_;
    const Slice data = stream(static_cast<VkDeviceSize>(t.width) * t.format.bytes * t.height);
    move(t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkBufferImageCopy region{data.offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {t.width, t.height, 1}};
    vk.CmdCopyImageToBuffer(command_, t.image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, data.buffer, 1, &region);
    VkFence fence{};
    if (!spare_fences_.empty()) {
        fence = spare_fences_.back();
        spare_fences_.pop_back();
        check(vk.ResetFences(device_, 1, &fence), "vkResetFences");
    } else {
        const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
        check(vk.CreateFence(device_, &info, nullptr, &fence), "vkCreateFence");
    }
    submit({}, {}, fence);
    begin_commands();
    later_.push_back({fence, data, t.format, t.width, t.height, t.pitch, address - t.address, written, written_size, std::move(then)});
    return true;
}

void Renderer::settle(bool wait)
{
    while (!later_.empty()) {
        if (vk.WaitForFences(device_, 1, &later_.front().fence, VK_TRUE, 0) != VK_SUCCESS) {
            if (!wait)
                return;
            const Profile::Scope waits(profile_, Profile::stalled);
            ++profile_.stalls;
            check(vk.WaitForFences(device_, 1, &later_.front().fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
        }
        const Later done = std::move(later_.front());
        later_.erase(later_.begin());
        spare_fences_.push_back(done.fence);
        const size_t row = static_cast<size_t>(done.width) * done.format.bytes;
        Target shape;
        shape.format = done.format;
        std::vector<uint8_t> bytes(static_cast<size_t>(done.height - 1) * done.pitch + row);
        for (uint32_t y = 0; y < done.height; ++y)
            convert(shape, bytes.data() + static_cast<size_t>(y) * done.pitch, done.data.data + y * row, done.width, true);
        done.then(bytes.data() + done.offset);
    }
}

/* Before the RSX itself uses what a copy will write. */
void Renderer::settle_range(uint32_t address, uint64_t size)
{
    if (std::any_of(later_.begin(), later_.end(), [&](const Later &l) {
            return address < l.written + l.written_size && l.written < address + size;
        }))
        settle(true);
}

void Renderer::before_access(guest_image *memory, uint32_t address, uint64_t size)
{
    settle_range(address, size);
    if (std::none_of(targets_.begin(), targets_.end(),
                     [&](const TargetPointer &t) { return t->newer && t->overlaps(address, size); }))
        return;
    for (const TargetPointer &t : std::vector<TargetPointer>(targets_))
        if (t->newer && t->overlaps(address, size)) {
            check_guest(memory, *t, false);
            write_back(memory, *t);
        }
}

void Renderer::after_write(guest_image *memory, uint32_t address, uint64_t size)
{
    ++epoch_;
    textures_.written();
    for (const TargetPointer &t : targets_)
        if (t->overlaps(address, size)) {
            const uint64_t from = address > t->address ? address - t->address : 0;
            const uint64_t to = std::min(address + size - t->address, t->size());
            const uint32_t first = static_cast<uint32_t>(from / t->pitch);
            const uint32_t last = std::min(static_cast<uint32_t>((to - 1) / t->pitch), t->height - 1);
            load_rows(memory, *t, first, last - first + 1);
            remember_pages(memory, *t);
        }
}

void Renderer::sync(guest_image *memory)
{
    settle(true);
    for (const TargetPointer &t : targets_) {
        write_back(memory, *t);
        retire(t->image);
    }
    targets_.clear();
    textures_.written();
    ++epoch_;
}

/* Drop what has not been used for a while. */
void Renderer::collect(guest_image *memory)
{
    if (frame_number_ % 64)
        return;
    std::erase_if(uploads_, [&](auto &entry) {
        const bool old = frame_number_ - entry.second.used > 300;
        if (old)
            retire(entry.second.image);
        return old;
    });
    std::erase_if(copies_, [&](auto &entry) {
        const bool old = frame_number_ - entry.second.used > 300;
        if (old)
            retire(entry.second.image);
        return old;
    });
    for (size_t i = 0; i < targets_.size();) {
        const TargetPointer t = targets_[i];
        if (frame_number_ - t->used <= 600) {
            ++i;
            continue;
        }
        check_guest(memory, *t, true);
        write_back(memory, *t);
        retire(t->image);
        targets_.erase(targets_.begin() + static_cast<ptrdiff_t>(i));
    }
}

/* ---- Showing frames ---- */

void Renderer::create_swapchain()
{
    VkSurfaceCapabilitiesKHR limits;
    check(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &limits), "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    extent_ = limits.currentExtent;
    if (extent_.width == UINT32_MAX) {
        window_size_(extent_.width, extent_.height);
        extent_.width = std::clamp(extent_.width, limits.minImageExtent.width, limits.maxImageExtent.width);
        extent_.height = std::clamp(extent_.height, limits.minImageExtent.height, limits.maxImageExtent.height);
    }
    if (!extent_.width || !extent_.height)
        return; /* minimized */
    uint32_t count = 0;
    vk.GetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(count);
    vk.GetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &count, formats.data());
    if (formats.empty())
        throw Failure("the window has no surface format", VK_ERROR_FORMAT_NOT_SUPPORTED);
    VkSurfaceFormatKHR format = formats[0];
    for (const VkSurfaceFormatKHR &f : formats)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) {
            format = f;
            break;
        }
    uint32_t images = limits.minImageCount + 1;
    if (limits.maxImageCount)
        images = std::min(images, limits.maxImageCount);
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    if (vk.GetPhysicalDeviceSurfacePresentModesKHR) {
        uint32_t mode_count = 0;
        vk.GetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &mode_count, nullptr);
        std::vector<VkPresentModeKHR> modes(mode_count);
        if (mode_count)
            vk.GetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &mode_count, modes.data());
        const auto has_mode = [&](VkPresentModeKHR m) {
            return std::find(modes.begin(), modes.end(), m) != modes.end();
        };
        if (!vsync_) {
            if (has_mode(VK_PRESENT_MODE_IMMEDIATE_KHR))
                present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
            else if (has_mode(VK_PRESENT_MODE_MAILBOX_KHR))
                present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
        } else if (has_mode(VK_PRESENT_MODE_MAILBOX_KHR)) {
            present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
        }
    }
    const VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, nullptr, 0, surface_, images,
                                        format.format, format.colorSpace, extent_, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                        VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, limits.currentTransform,
                                        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, present_mode, VK_TRUE, {}};
    check(vk.CreateSwapchainKHR(device_, &info, nullptr, &swapchain_), "vkCreateSwapchainKHR");
    vk.GetSwapchainImagesKHR(device_, swapchain_, &count, nullptr);
    swap_images_.resize(count);
    vk.GetSwapchainImagesKHR(device_, swapchain_, &count, swap_images_.data());
    swap_ready_.resize(count);
    for (VkSemaphore &ready : swap_ready_) {
        const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        check(vk.CreateSemaphore(device_, &semaphore, nullptr, &ready), "vkCreateSemaphore");
    }
}

void Renderer::destroy_swapchain()
{
    vk.DeviceWaitIdle(device_);
    for (const VkSemaphore ready : swap_ready_)
        vk.DestroySemaphore(device_, ready, nullptr);
    swap_ready_.clear();
    vk.DestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = {};
}

/* Ends the frame, with the picture in the window if there is one. */
void Renderer::present(Image *source, uint32_t width, uint32_t height)
{
    uint32_t index = 0;
    bool shown = false;
    if (surface_ && !swapchain_)
        create_swapchain();
    if (swapchain_ && source) {
        const VkResult result = vk.AcquireNextImageKHR(device_, swapchain_, UINT64_MAX, frame().acquired, {}, &index);
        shown = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
        if (result == VK_ERROR_OUT_OF_DATE_KHR)
            destroy_swapchain();
        else if (!shown)
            check(result, "vkAcquireNextImageKHR");
    }
    if (shown) {
        const VkImage screen = swap_images_[index];
        move(*source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(screen, VK_IMAGE_ASPECT_COLOR_BIT, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue black{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.CmdClearColorImage(command_, screen, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        barrier(screen, VK_IMAGE_ASPECT_COLOR_BIT, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        /* 480p pixels are not square: every mode targets a 16:9 picture in fit/fill modes. */
        int32_t sx0 = 0, sy0 = 0, sx1 = static_cast<int32_t>(width), sy1 = static_cast<int32_t>(height);
        int32_t dx0 = 0, dy0 = 0, dx1 = static_cast<int32_t>(extent_.width), dy1 = static_cast<int32_t>(extent_.height);
        if (aspect_mode_ == AspectMode::fit) {
            const uint32_t wide = std::min(extent_.width, extent_.height * 16 / 9);
            const uint32_t tall = std::min(extent_.height, extent_.width * 9 / 16);
            dx0 = static_cast<int32_t>((extent_.width - wide) / 2);
            dy0 = static_cast<int32_t>((extent_.height - tall) / 2);
            dx1 = dx0 + static_cast<int32_t>(wide);
            dy1 = dy0 + static_cast<int32_t>(tall);
        } else if (aspect_mode_ == AspectMode::fill && extent_.width && extent_.height) {
            /* Center-crop source to fill ultrawide/16:10/4:3 displays without black bars. */
            if (static_cast<uint64_t>(extent_.width) * 9 > static_cast<uint64_t>(extent_.height) * 16) {
                const uint32_t crop_h = std::max<uint32_t>(1, static_cast<uint32_t>(
                    static_cast<uint64_t>(height) * extent_.height * 16 / (static_cast<uint64_t>(extent_.width) * 9)));
                sy0 = static_cast<int32_t>((height - crop_h) / 2);
                sy1 = sy0 + static_cast<int32_t>(crop_h);
            } else if (static_cast<uint64_t>(extent_.width) * 9 < static_cast<uint64_t>(extent_.height) * 16) {
                const uint32_t crop_w = std::max<uint32_t>(1, static_cast<uint32_t>(
                    static_cast<uint64_t>(width) * extent_.width * 9 / (static_cast<uint64_t>(extent_.height) * 16)));
                sx0 = static_cast<int32_t>((width - crop_w) / 2);
                sx1 = sx0 + static_cast<int32_t>(crop_w);
            }
        }
        const VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        const VkImageBlit blit{layers, {{sx0, sy0, 0}, {sx1, sy1, 1}}, layers, {{dx0, dy0, 0}, {dx1, dy1, 1}}};
        vk.CmdBlitImage(command_, source->handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, screen,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        barrier(screen, VK_IMAGE_ASPECT_COLOR_BIT, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    submit(shown ? frame().acquired : VkSemaphore{}, shown ? swap_ready_[index] : VkSemaphore{}, frame().fence);
    if (shown) {
        const VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &swap_ready_[index], 1, &swapchain_,
                                    &index, nullptr};
        const VkResult result = vk.QueuePresentKHR(queue_, &info);
        if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR)
            destroy_swapchain();
        else
            check(result, "vkQueuePresentKHR");
    }
}

void Renderer::flip(const State &state, uint32_t address, uint32_t pitch, uint32_t width, uint32_t height, uint32_t *pixels)
{
    /* The display buffer is normally a render target already. Its alpha does not matter here. */
    TargetPointer shown;
    for (const TargetPointer &t : targets_)
        if (t->address == address && t->pitch == pitch && t->format.layout == ColorFormat::argb8
            && t->width >= width && t->height >= height)
            shown = t;
    if (shown) {
        check_guest(state.mem_, *shown, false);
        shown->used = frame_number_;
    } else {
        shown = target(state.mem_, address, pitch, {ColorFormat::argb8, 4, false}, false, width, height);
    }
    Slice copy{};
    if (shown && pixels) {
        copy = stream(static_cast<VkDeviceSize>(width) * height * 4);
        move(shown->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const VkBufferImageCopy region{copy.offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {width, height, 1}};
        vk.CmdCopyImageToBuffer(command_, shown->image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy.buffer, 1, &region);
    }
    {
        const Profile::Scope timer(profile_, Profile::display);
        present(shown ? &shown->image : nullptr, width, height);
    }
    profile_.report();
    if (copy.data) {
        check(vk.WaitForFences(device_, 1, &frame().fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
        for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
            const uint8_t *p = copy.data + i * 4;
            pixels[i] = 0xff000000u | static_cast<uint32_t>(p[0]) << 16 | static_cast<uint32_t>(p[1]) << 8 | p[2];
        }
    }
    if (trace_ && stalls_)
        std::printf("[VULKAN] frame %u: waited for the GPU %u times\n", frame_number_, stalls_);
    stalls_ = 0;
    current_ = (current_ + 1) % std::size(frames_);
    begin_frame();
    ++frame_number_;
    textures_.begin_frame();
    collect(state.mem_);
}

}

std::unique_ptr<VulkanRenderer> VulkanRenderer::create(const VulkanWindow *window)
{
    try {
        return std::make_unique<Renderer>(window);
    } catch (const Failure &failure) {
        std::fprintf(stderr, "[VULKAN] Not available. %s\n", failure.what());
        return nullptr;
    }
}

}

#else

namespace rsx {

std::unique_ptr<VulkanRenderer> VulkanRenderer::create(const VulkanWindow *)
{
    std::fprintf(stderr, "[VULKAN] This build has no Vulkan support\n");
    return nullptr;
}

}

#endif

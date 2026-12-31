#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/com.h"
#include "scarborough/mods.h"
#include "shader_sm3.h"

#include <vulkan/vulkan.h>
#include <shaderc/shaderc.hpp>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace scarborough {

// From user32.cpp
extern SDL_Window* g_main_sdl_window;

uint32_t d3d9_helper_create_texture(CpuCtx* ctx, uint32_t dev_va, uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool);
uint32_t d3d9_helper_create_cube_texture(CpuCtx* ctx, uint32_t dev_va, uint32_t edge, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool);
void d3d9_helper_upload_dds_2d(CpuCtx* ctx, uint32_t tex_va, const uint8_t* dds, size_t dds_size);
void d3d9_helper_upload_dds_cube(CpuCtx* ctx, uint32_t tex_va, const uint8_t* dds, size_t dds_size);
void d3d9_helper_upload_raw_2d(CpuCtx* ctx, uint32_t tex_va, const uint8_t* pixels, size_t size);
void d3d9_helper_set_const_f(CpuCtx* ctx, uint32_t dev_va, bool is_ps, uint32_t start_reg, const float* data, uint32_t vec4_cnt);

namespace {

// Last PresentationInterval the game passed to CreateDevice/Reset (native Graphics > VSync row)
constexpr uint32_t kD3DPresentIntervalImmediate = 0x80000000u;
uint32_t g_native_present_interval = 0;

// ---------------- Constants & Utilities ----------------

static constexpr uint32_t MAX_FRAMES = 2;
static constexpr VkDeviceSize UBO_CHUNK_BYTES   = 24u * 1024u * 1024u; // 24 MB / chunk, grows on demand
static constexpr VkDeviceSize UPLOAD_RING_BYTES = 32u * 1024u * 1024u; // 32 MB / frame

static inline VkDeviceSize align_up(VkDeviceSize v, VkDeviceSize a) {
    return (a <= 1) ? v : ((v + a - 1) & ~(a - 1));
}

static inline uint64_t hash_combine(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

static std::filesystem::path get_pipeline_cache_path() {
    return platform_cache_dir() / "pipeline_cache.bin";
}

// ---------------- D3D9 -> Vulkan Format & State Conversions ----------------

enum class UploadExpand : uint8_t {
    None = 0,
    BGR24_to_BGRA32,
    A4R4G4B4_to_BGRA32,
    A1R5G5B5_to_BGRA32,
    R5G6B5_to_BGRA32,
};

struct VkFormatInfo {
    VkFormat vk_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkComponentMapping swizzle = {
        VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY
    };
    bool compressed = false;
    bool is_depth = false;
    UploadExpand expand = UploadExpand::None;
};

static uint32_t bytes_per_pixel(uint32_t fmt) {
    switch (fmt) {
        case 28: case 50: return 1;
        case 23: case 25: case 26: case 51: case 60: case 80: case 111: return 2;
        case 20: return 3;
        case 36: case 113: case 115: return 8;
        case 116: return 16;
        default: return 4;
    }
}

static uint32_t calc_surface_pitch(uint32_t w, uint32_t fmt) {
    if (fmt == 0x31545844u) return std::max(1u, (w + 3) / 4) * 8;
    if (fmt == 0x33545844u || fmt == 0x35545844u) return std::max(1u, (w + 3) / 4) * 16;
    return std::max(1u, w) * bytes_per_pixel(fmt);
}

static uint32_t calc_surface_bytes(uint32_t w, uint32_t h, uint32_t fmt) {
    if (fmt == 0x31545844u) return std::max(1u, (w + 3) / 4) * std::max(1u, (h + 3) / 4) * 8;
    if (fmt == 0x33545844u || fmt == 0x35545844u) return std::max(1u, (w + 3) / 4) * std::max(1u, (h + 3) / 4) * 16;
    return std::max(1u, w) * std::max(1u, h) * bytes_per_pixel(fmt);
}

static bool is_d3d_depth_fmt(uint32_t fmt) {
    switch (fmt) {
        case 75: case 77: case 80:
        case 0x5A544E49u: // INTZ
        case 0x34324644u: // DF24
        case 0x36314644u: // DF16
            return true;
        default:
            return false;
    }
}

static VkFormatInfo d3dfmt_to_vk(uint32_t fmt, VkFormat depth_stencil_fmt) {
    constexpr VkComponentMapping ID = {
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY
    };
    constexpr VkComponentMapping ONE_A = {
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ONE
    };
    constexpr VkComponentMapping SW_A8 = {
        VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
        VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R
    };
    constexpr VkComponentMapping SW_L8 = {
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE
    };
    constexpr VkComponentMapping SW_A8L8 = {
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G
    };
    constexpr VkComponentMapping SW_DEPTH = {
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE
    };

    switch (fmt) {
        case 0x31545844u: return { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, ID, true, false, UploadExpand::None }; // DXT1
        case 0x33545844u: return { VK_FORMAT_BC2_UNORM_BLOCK, ID, true, false, UploadExpand::None };      // DXT3
        case 0x35545844u: return { VK_FORMAT_BC3_UNORM_BLOCK, ID, true, false, UploadExpand::None };      // DXT5
        case 20:  return { VK_FORMAT_B8G8R8A8_UNORM, ONE_A, false, false, UploadExpand::BGR24_to_BGRA32 }; // R8G8B8
        case 21:  return { VK_FORMAT_B8G8R8A8_UNORM, ID, false, false, UploadExpand::None };              // A8R8G8B8
        case 22:  return { VK_FORMAT_B8G8R8A8_UNORM, ONE_A, false, false, UploadExpand::None };           // X8R8G8B8
        case 23:  return { VK_FORMAT_B8G8R8A8_UNORM, ONE_A, false, false, UploadExpand::R5G6B5_to_BGRA32 };   // R5G6B5
        case 25:  return { VK_FORMAT_B8G8R8A8_UNORM, ID, false, false, UploadExpand::A1R5G5B5_to_BGRA32 };    // A1R5G5B5
        case 26:  return { VK_FORMAT_B8G8R8A8_UNORM, ID, false, false, UploadExpand::A4R4G4B4_to_BGRA32 };    // A4R4G4B4
        case 28:  return { VK_FORMAT_R8_UNORM, SW_A8, false, false, UploadExpand::None };                 // A8
        case 31:  return { VK_FORMAT_A2B10G10R10_UNORM_PACK32, ID, false, false, UploadExpand::None };    // A2B10G10R10
        case 32:  return { VK_FORMAT_R8G8B8A8_UNORM, ID, false, false, UploadExpand::None };              // A8B8G8R8
        case 33:  return { VK_FORMAT_R8G8B8A8_UNORM, ONE_A, false, false, UploadExpand::None };           // X8B8G8R8
        case 34:  return { VK_FORMAT_R16G16_UNORM, ID, false, false, UploadExpand::None };                // G16R16
        case 35:  return { VK_FORMAT_A2R10G10B10_UNORM_PACK32, ID, false, false, UploadExpand::None };    // A2R10G10B10
        case 36:  return { VK_FORMAT_R16G16B16A16_UNORM, ID, false, false, UploadExpand::None };          // A16B16G16R16
        case 50:  return { VK_FORMAT_R8_UNORM, SW_L8, false, false, UploadExpand::None };                 // L8
        case 51:  return { VK_FORMAT_R8G8_UNORM, SW_A8L8, false, false, UploadExpand::None };             // A8L8
        case 60:  return { VK_FORMAT_R8G8_SNORM, ID, false, false, UploadExpand::None };                  // V8U8
        case 63:  return { VK_FORMAT_R8G8B8A8_SNORM, ID, false, false, UploadExpand::None };              // Q8W8V8U8
        case 111: return { VK_FORMAT_R16_SFLOAT, ID, false, false, UploadExpand::None };                  // R16F
        case 112: return { VK_FORMAT_R16G16_SFLOAT, ID, false, false, UploadExpand::None };               // G16R16F
        case 113: return { VK_FORMAT_R16G16B16A16_SFLOAT, ID, false, false, UploadExpand::None };         // A16B16G16R16F
        case 114: return { VK_FORMAT_R32_SFLOAT, ID, false, false, UploadExpand::None };                  // R32F
        case 115: return { VK_FORMAT_R32G32_SFLOAT, ID, false, false, UploadExpand::None };               // G32R32F
        case 116: return { VK_FORMAT_R32G32B32A32_SFLOAT, ID, false, false, UploadExpand::None };         // A32B32G32R32F
        case 75: case 77: case 80:
        case 0x5A544E49u: case 0x34324644u: case 0x36314644u:
            return { depth_stencil_fmt, SW_DEPTH, false, true, UploadExpand::None };
        default:
            return { VK_FORMAT_B8G8R8A8_UNORM, ID, false, false, UploadExpand::None };
    }
}

static VkCompareOp d3dcmp_to_vk(uint32_t f) {
    switch (f) {
        case 1: return VK_COMPARE_OP_NEVER;
        case 2: return VK_COMPARE_OP_LESS;
        case 3: return VK_COMPARE_OP_EQUAL;
        case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case 5: return VK_COMPARE_OP_GREATER;
        case 6: return VK_COMPARE_OP_NOT_EQUAL;
        case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case 8: return VK_COMPARE_OP_ALWAYS;
        default: return VK_COMPARE_OP_LESS_OR_EQUAL;
    }
}

static VkBlendFactor d3dblend_to_vk(uint32_t b) {
    switch (b) {
        case 1:  return VK_BLEND_FACTOR_ZERO;
        case 2:  return VK_BLEND_FACTOR_ONE;
        case 3:  return VK_BLEND_FACTOR_SRC_COLOR;
        case 4:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 5:  return VK_BLEND_FACTOR_SRC_ALPHA;
        case 6:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 7:  return VK_BLEND_FACTOR_DST_ALPHA;
        case 8:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9:  return VK_BLEND_FACTOR_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 14: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        default: return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp d3dblendop_to_vk(uint32_t op) {
    switch (op) {
        case 1: return VK_BLEND_OP_ADD;
        case 2: return VK_BLEND_OP_SUBTRACT;
        case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 4: return VK_BLEND_OP_MIN;
        case 5: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}

static VkStencilOp d3dstencilop_to_vk(uint32_t op) {
    switch (op) {
        case 1: return VK_STENCIL_OP_KEEP;
        case 2: return VK_STENCIL_OP_ZERO;
        case 3: return VK_STENCIL_OP_REPLACE;
        case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 6: return VK_STENCIL_OP_INVERT;
        case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
    }
}

static VkSamplerAddressMode d3daddr_to_vk(uint32_t a, bool has_mirror_clamp) {
    switch (a) {
        case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case 5: return has_mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static VkFormat d3d_decltype_to_vk(uint8_t type) {
    switch (type) {
        case 0:  return VK_FORMAT_R32_SFLOAT;
        case 1:  return VK_FORMAT_R32G32_SFLOAT;
        case 2:  return VK_FORMAT_R32G32B32_SFLOAT;
        case 3:  return VK_FORMAT_R32G32B32A32_SFLOAT;
        case 4:  return VK_FORMAT_B8G8R8A8_UNORM;           // D3DCOLOR
        case 5:  return VK_FORMAT_R8G8B8A8_USCALED;         // UBYTE4
        case 6:  return VK_FORMAT_R16G16_SSCALED;           // SHORT2
        case 7:  return VK_FORMAT_R16G16B16A16_SSCALED;     // SHORT4
        case 8:  return VK_FORMAT_R8G8B8A8_UNORM;           // UBYTE4N
        case 9:  return VK_FORMAT_R16G16_SNORM;             // SHORT2N
        case 10: return VK_FORMAT_R16G16B16A16_SNORM;       // SHORT4N
        case 11: return VK_FORMAT_R16G16_UNORM;             // USHORT2N
        case 12: return VK_FORMAT_R16G16B16A16_UNORM;       // USHORT4N
        case 13: return VK_FORMAT_A2B10G10R10_USCALED_PACK32; // UDEC3
        case 14: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;   // DEC3N
        case 15: return VK_FORMAT_R16G16_SFLOAT;            // FLOAT16_2
        case 16: return VK_FORMAT_R16G16B16A16_SFLOAT;      // FLOAT16_4
        default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkPrimitiveTopology prim_to_vk(uint32_t pt, uint32_t pcnt, uint32_t& vcnt, uint8_t& topo_class) {
    switch (pt) {
        case 1: vcnt = pcnt;     topo_class = 0; return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case 2: vcnt = pcnt * 2; topo_class = 1; return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case 3: vcnt = pcnt + 1; topo_class = 1; return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case 4: vcnt = pcnt * 3; topo_class = 2; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case 5: vcnt = pcnt + 2; topo_class = 2; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        case 6: vcnt = pcnt + 2; topo_class = 2; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        default: vcnt = pcnt * 3; topo_class = 2; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

static void layout_stage_access(VkImageLayout layout, VkPipelineStageFlags2& stage, VkAccessFlags2& access) {
    switch (layout) {
        case VK_IMAGE_LAYOUT_UNDEFINED:
            stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
            access = VK_ACCESS_2_NONE;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            access = VK_ACCESS_2_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_GENERAL:
            stage = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
            stage = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
            access = VK_ACCESS_2_NONE;
            break;
        default:
            stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            break;
    }
}

// 16-bit Colour Depth: render targets the game made as 8-bit BGRA hold 16-bit RGBA, the CPU side stays 8-bit
static void rgba16_to_bgra8(const uint8_t* src, uint8_t* dst, size_t n) {
    const uint16_t* p = reinterpret_cast<const uint16_t*>(src);
    for (size_t i = 0; i < n; ++i)
        for (int c = 0; c < 4; ++c)
            dst[i * 4 + (c < 3 ? 2 - c : 3)] = static_cast<uint8_t>((p[i * 4 + c] + 128u) / 257u);
}

static void bgra8_to_rgba16(const uint8_t* src, uint8_t* dst, size_t n) {
    uint16_t* p = reinterpret_cast<uint16_t*>(dst);
    for (size_t i = 0; i < n; ++i)
        for (int c = 0; c < 4; ++c)
            p[i * 4 + c] = static_cast<uint16_t>(src[i * 4 + (c < 3 ? 2 - c : 3)] * 257u);
}

// ---------------- Sub-Allocating Vulkan Memory Slab Allocator ----------------

struct SlabAlloc {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize   offset = 0;
    VkDeviceSize   size   = 0;
    uint8_t*       mapped = nullptr;
    uint32_t       slab_idx = UINT32_MAX;
    bool valid() const { return memory != VK_NULL_HANDLE; }
};

struct VkSlabAllocator {
    struct FreeBlock {
        VkDeviceSize offset;
        VkDeviceSize size;
    };
    struct Slab {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize   total_size = 0;
        uint32_t       mem_type_idx = 0;
        bool           host_visible = false;
        bool           images = false;
        uint8_t*       mapped = nullptr;
        std::vector<FreeBlock> free_list;
    };

    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem_props{};
    std::vector<Slab> slabs;
    std::mutex mtx;

    void init(VkPhysicalDevice phys, VkDevice dev) {
        device = dev;
        vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);
    }

    uint32_t find_mem_type(uint32_t type_bits, VkMemoryPropertyFlags req) const {
        for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
            if ((type_bits & (1u << i)) && ((mem_props.memoryTypes[i].propertyFlags & req) == req)) {
                return i;
            }
        }
        return UINT32_MAX;
    }

    // Images & buffers get separate slabs: sharing one would need bufferImageGranularity spacing (1024 bytes on some GPUs).
    SlabAlloc alloc(const VkMemoryRequirements& req, VkMemoryPropertyFlags props, bool image) {
        std::lock_guard<std::mutex> lk(mtx);
        uint32_t mtype = find_mem_type(req.memoryTypeBits, props);
        if (mtype == UINT32_MAX && (props & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            mtype = find_mem_type(req.memoryTypeBits, 0);
        }
        if (mtype == UINT32_MAX && (props & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
            mtype = find_mem_type(req.memoryTypeBits, props & ~VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        }
        if (mtype == UINT32_MAX) return {};

        bool host_vis = (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        VkDeviceSize align = std::max<VkDeviceSize>(req.alignment, 256);
        VkDeviceSize need = align_up(req.size, 64);

        // First-fit in existing slabs of the same memory type
        for (uint32_t si = 0; si < slabs.size(); ++si) {
            auto& sl = slabs[si];
            if (sl.mem_type_idx != mtype || sl.host_visible != host_vis || sl.images != image) continue;
            for (size_t fi = 0; fi < sl.free_list.size(); ++fi) {
                auto fb = sl.free_list[fi];
                VkDeviceSize aligned_off = align_up(fb.offset, align);
                VkDeviceSize pad = aligned_off - fb.offset;
                if (fb.size >= pad + need) {
                    VkDeviceSize end = fb.offset + fb.size;
                    sl.free_list.erase(sl.free_list.begin() + static_cast<ptrdiff_t>(fi));
                    if (pad > 0) sl.free_list.push_back({ fb.offset, pad });
                    if (aligned_off + need < end) sl.free_list.push_back({ aligned_off + need, end - (aligned_off + need) });
                    return { sl.memory, aligned_off, need, sl.mapped ? (sl.mapped + aligned_off) : nullptr, si };
                }
            }
        }

        // Allocate a new slab
        VkDeviceSize default_slab = host_vis ? (32ull * 1024ull * 1024ull) : (64ull * 1024ull * 1024ull);
        VkDeviceSize slab_sz = std::max(default_slab, align_up(need, 4096));
        VkMemoryAllocateInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = slab_sz;
        ai.memoryTypeIndex = mtype;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (vkAllocateMemory(device, &ai, nullptr, &mem) != VK_SUCCESS) {
            // Retry with exact size if default slab failed
            ai.allocationSize = align_up(need, 4096);
            slab_sz = ai.allocationSize;
            if (vkAllocateMemory(device, &ai, nullptr, &mem) != VK_SUCCESS) {
                std::fprintf(stderr, "[scarborough VK] vkAllocateMemory failed (size=%llu)\n", static_cast<unsigned long long>(slab_sz));
                return {};
            }
        }

        uint8_t* mapped = nullptr;
        if (host_vis) {
            void* p = nullptr;
            if (vkMapMemory(device, mem, 0, slab_sz, 0, &p) == VK_SUCCESS) {
                mapped = static_cast<uint8_t*>(p);
            }
        }

        Slab sl{};
        sl.memory = mem;
        sl.total_size = slab_sz;
        sl.mem_type_idx = mtype;
        sl.host_visible = host_vis;
        sl.images = image;
        sl.mapped = mapped;
        if (need < slab_sz) sl.free_list.push_back({ need, slab_sz - need });
        uint32_t si = static_cast<uint32_t>(slabs.size());
        slabs.push_back(std::move(sl));
        return { mem, 0, need, mapped, si };
    }

    void free(const SlabAlloc& a) {
        if (!a.valid() || a.slab_idx >= slabs.size()) return;
        std::lock_guard<std::mutex> lk(mtx);
        auto& fl = slabs[a.slab_idx].free_list;
        fl.push_back({ a.offset, a.size });
        std::sort(fl.begin(), fl.end(), [](const FreeBlock& x, const FreeBlock& y) { return x.offset < y.offset; });
        size_t w = 0;
        for (size_t r = 0; r < fl.size(); ++r) {
            if (w > 0 && fl[w - 1].offset + fl[w - 1].size == fl[r].offset) {
                fl[w - 1].size += fl[r].size;
            } else {
                fl[w++] = fl[r];
            }
        }
        fl.resize(w);
    }

    void shutdown() {
        std::lock_guard<std::mutex> lk(mtx);
        for (auto& sl : slabs) {
            if (sl.mapped) vkUnmapMemory(device, sl.memory);
            if (sl.memory) vkFreeMemory(device, sl.memory, nullptr);
        }
        slabs.clear();
    }
};

// ---------------- Native Vulkan Resource Structs ----------------

struct D3D9Device;
struct D3D9Texture;

struct VkImageRec {
    VkImage       image = VK_NULL_HANDLE;
    SlabAlloc     alloc{};
    VkImageView   sample_view = VK_NULL_HANDLE; // swizzled (and depth-only for depth formats)
    VkFormat      vk_fmt = VK_FORMAT_UNDEFINED;
    VkImageLayout cur_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    uint32_t      width = 1;
    uint32_t      height = 1;
    uint32_t      mip_levels = 1;
    uint32_t      array_layers = 1;
    bool          is_depth = false;
    bool          is_cube = false;
    bool          can_color_attach = false;
    bool          can_blit = false;
    bool          can_filter_linear = true;
    // Per-(face * mip_levels + level) identity-swizzle attachment view
    std::vector<VkImageView> attach_views;

    VkImageAspectFlags barrier_aspect() const {
        return is_depth ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_COLOR_BIT;
    }
};

struct MipUpload {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bytes;
    bool dirty = false;
};

struct D3D9Surface {
    D3D9Device*  dev = nullptr;
    D3D9Texture* parent_tex = nullptr;
    uint32_t self_va = 0;
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t orig_width = 1280;
    uint32_t orig_height = 720;
    uint32_t rt_scale = 1;
    uint32_t samples = 1; // D3DMULTISAMPLE_TYPE asked for at creation (the game's Anti-Aliasing setting)
    bool     is_dof_rt = false;
    bool     is_shadow_filter_rt = false;
    uint32_t format = 21; // A8R8G8B8
    uint32_t usage = 0;
    uint32_t level = 0;
    uint32_t face  = 0;
    uint32_t parent_tex_va = 0;
    VkImageRec own_img{}; // used only when parent_tex == nullptr
    bool     is_backbuffer = false;
    bool     is_depth = false;
    uint32_t sysmem_va = 0;
    uint32_t pitch = 0;
    std::atomic<uint32_t> refcount{1};
};

struct D3D9Texture {
    D3D9Device* dev = nullptr;
    uint32_t self_va = 0;
    uint32_t width = 64;
    uint32_t height = 64;
    uint32_t orig_width = 64;
    uint32_t orig_height = 64;
    uint32_t rt_scale = 1;
    bool     is_dof_rt = false;
    bool     is_shadow_filter_rt = false;
    uint32_t levels = 1;
    uint32_t usage = 0;
    uint32_t format = 21;
    uint32_t pool = 0;
    bool     is_cube = false;
    VkImageRec img{};
    bool     dirty = false;
    std::mutex mtx;
    std::vector<MipUpload> mips[6];
    std::vector<uint32_t> level_surfaces;    // for 2D: [level]
    std::vector<uint32_t> cube_surfaces[6];  // for Cube: [face][level]
    std::atomic<uint32_t> refcount{1};
};

struct D3D9Buffer {
    D3D9Device* dev = nullptr;
    uint32_t self_va = 0;
    bool     is_index = false;
    uint32_t length = 0;
    uint32_t usage = 0;
    uint32_t format = 101; // D3DFMT_INDEX16
    uint32_t guest_mem_va = 0;
    VkBuffer vk_buf = VK_NULL_HANDLE;
    SlabAlloc alloc{};
    bool     dirty = true;
    uint32_t dirty_lo = 0;
    uint32_t dirty_hi = 0;
    std::atomic<uint32_t> refcount{1};
};

struct VertElem {
    uint16_t stream;
    uint16_t offset;
    uint8_t  type;
    uint8_t  method;
    uint8_t  usage;
    uint8_t  usage_index;
};

struct D3D9VertexDecl {
    uint32_t self_va = 0;
    std::vector<VertElem> elems;
    std::atomic<uint32_t> refcount{1};
};

// One shader compiled ahead of its first draw (VK_EXT_graphics_pipeline_library). Pixel shaders have a second
// variant with the point sprite spec constant set. Guarded by D3D9Device::job_mtx until done.
struct StageLib {
    VkPipeline pipe[2] = {};
    bool done = false;
};

struct D3D9Shader {
    D3D9Device* dev = nullptr;
    uint32_t self_va = 0;
    uint32_t unique_id = 0;
    bool is_pixel = false;
    std::vector<uint32_t> bytecode;
    TranslatedShader translated;
    StageLib* lib = nullptr; // owned by D3D9Device::stage_libs, null without pipeline library support
    VkShaderModule vk_module = VK_NULL_HANDLE;
    bool compile_attempted = false;
    std::atomic<uint32_t> refcount{1};
};

struct D3D9Query {
    uint32_t self_va = 0;
    uint32_t type = 0;
    std::atomic<uint32_t> refcount{1};
};

struct D3D9StateBlock {
    uint32_t self_va = 0;
    std::atomic<uint32_t> refcount{1};
};

struct alignas(16) ShaderConstBlock {
    float    c[256 * 4];
    int32_t  ci[16 * 4];
    int32_t  cb[16 * 4]; // std140 int array stride = 16 bytes
    float    alpha_test[4]; // PS: alpha test params; VS: half-pixel offset (+1/vp_w, -1/vp_h), point size scale, 0
    float    clip_plane[4]; // VS: user clip plane 0 in clip space, all zero when D3DRS_CLIPPLANEENABLE bit 0 is off; PS: cut-out edge samples, 0, 0, 0
};

// ---------------- Cache Keys ----------------

struct SamplerKey {
    uint8_t addr_u = 1, addr_v = 1, addr_w = 1;
    uint8_t mag = 2, minf = 2, mipf = 2;
    uint8_t aniso = 1;
    uint8_t border_kind = 0; // 0=trans_black, 1=opaque_black, 2=opaque_white
    float   lod_bias = 0.0f; // D3DSAMP_MIPMAPLODBIAS (native Graphics > Texture Quality)
    bool operator==(const SamplerKey& o) const {
        return std::memcmp(this, &o, sizeof(SamplerKey)) == 0;
    }
};
struct SamplerKeyHash {
    size_t operator()(const SamplerKey& k) const {
        uint64_t v = 0;
        std::memcpy(&v, &k, sizeof(uint64_t));
        return static_cast<size_t>(hash_combine(0, v));
    }
};

// Slots 0..15: pixel samplers (bindings 2..17). Slots 16..19: vertex samplers 0..3 (bindings 18..21).
constexpr int kDescImageSlots = 20;
constexpr int kVtxSlot0 = 16;

struct DescSetKey {
    VkBuffer    vs_ubo_buf = VK_NULL_HANDLE;
    VkBuffer    ps_ubo_buf = VK_NULL_HANDLE;
    VkImageView views[kDescImageSlots] = {};
    VkSampler   samplers[kDescImageSlots] = {};
    bool operator==(const DescSetKey& o) const {
        return std::memcmp(this, &o, sizeof(DescSetKey)) == 0;
    }
};
struct DescSetKeyHash {
    size_t operator()(const DescSetKey& k) const {
        uint64_t h = 0x517cc1b727220a95ull;
        h = hash_combine(h, reinterpret_cast<uint64_t>(k.vs_ubo_buf));
        h = hash_combine(h, reinterpret_cast<uint64_t>(k.ps_ubo_buf));
        for (int i = 0; i < kDescImageSlots; ++i) {
            h = hash_combine(h, reinterpret_cast<uint64_t>(k.views[i]));
            h = hash_combine(h, reinterpret_cast<uint64_t>(k.samplers[i]));
        }
        return static_cast<size_t>(h);
    }
};

struct VertexBindDescKey {
    uint8_t  binding = 0;
    uint16_t stride  = 0;
    uint8_t  pad     = 0;
};
struct VertexAttrDescKey {
    uint8_t  location = 0;
    uint8_t  binding  = 0;
    uint16_t offset   = 0;
    VkFormat format   = VK_FORMAT_UNDEFINED;
};

struct PipelineKey {
    uint32_t vs_id = 0;
    uint32_t ps_id = 0;
    VkFormat color_fmts[4] = { VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED };
    uint8_t  color_count = 0;
    uint8_t  samples = 1;
    VkFormat ds_fmt = VK_FORMAT_UNDEFINED;
    uint8_t  topo_class = 2; // 0=POINT, 1=LINE, 2=TRIANGLE
    uint8_t  point_sprite = 0; // point list drawn with D3DRS_POINTSPRITEENABLE: PS spec constant 0
    uint8_t  blend_en = 0;
    uint8_t  src_c = 2, dst_c = 1, op_c = 1;
    uint8_t  src_a = 2, dst_a = 1, op_a = 1;
    uint8_t  cmask[4] = { 0xF, 0xF, 0xF, 0xF };
    uint8_t  num_bindings = 0;
    uint8_t  num_attribs = 0;
    VertexBindDescKey bindings[17] = {};
    VertexAttrDescKey attribs[16] = {};

    bool operator==(const PipelineKey& o) const {
        return std::memcmp(this, &o, sizeof(PipelineKey)) == 0;
    }
};
struct PipelineKeyHash {
    size_t operator()(const PipelineKey& k) const {
        const uint64_t* p = reinterpret_cast<const uint64_t*>(&k);
        size_t n = sizeof(PipelineKey) / 8;
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < n; ++i) h = hash_combine(h, p[i]);
        return static_cast<size_t>(h);
    }
};

struct FrameData {
    VkCommandPool   cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence         in_flight = VK_NULL_HANDLE;
    VkSemaphore     image_available = VK_NULL_HANDLE;
    bool            recording = false;
    uint64_t        submitted_serial = 0;

    struct UboChunk {
        VkBuffer  buf = VK_NULL_HANDLE;
        SlabAlloc alloc{};
    };

    // Persistently-mapped per-frame UBO chunks (grows on demand so a heavy frame never wraps and stomps earlier draws)
    std::vector<UboChunk> ubo_chunks;
    uint32_t              cur_ubo_chunk = 0;
    VkDeviceSize          ubo_pos = 0;
    VkBuffer              cur_vs_ubo_buf = VK_NULL_HANDLE;
    VkBuffer              cur_ps_ubo_buf = VK_NULL_HANDLE;
    uint32_t              cur_vs_ubo_off = 0;
    uint32_t              cur_ps_ubo_off = 0;
    bool                  ubo_vs_pushed = false;
    bool                  ubo_ps_pushed = false;

    // Persistently-mapped per-frame staging / UP ring
    VkBuffer        upload_buf = VK_NULL_HANDLE;
    SlabAlloc       upload_alloc{};
    VkDeviceSize    upload_pos = 0;

    // Last GetRenderTargetData copy of each source recorded in this slot, readable once the slot is reused
    struct Readback {
        VkImage   src = VK_NULL_HANDLE;
        uint32_t  level = 0, w = 0, h = 0;
        VkBuffer  buf = VK_NULL_HANDLE;
        SlabAlloc alloc{};
    };
    std::vector<Readback> readbacks;

    // Per-frame descriptor pool(s) + descriptor set cache
    std::vector<VkDescriptorPool> desc_pools;
    uint32_t                      cur_pool_idx = 0;
    std::unordered_map<DescSetKey, VkDescriptorSet, DescSetKeyHash> desc_cache;
};

// ---------------- Global Vulkan Validation Callback ----------------

static VKAPI_ATTR VkBool32 VKAPI_CALL vk_debug_callback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* /*user*/) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        static std::atomic<int> msg_cnt{0};
        int n = ++msg_cnt;
        if (n <= 80) {
            const char* tag = (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ? "ERROR" : "WARN";
            std::fprintf(stderr, "[scarborough VK %s #%d] %s\n", tag, n, data->pMessage ? data->pMessage : "");
        }
    }
    return VK_FALSE;
}

// ---------------- D3D9Device (Vulkan 1.3 Backend) ----------------

static std::atomic<uint32_t> g_next_shader_id{1};

struct D3D9Device {
    // COM / lifecycle metadata
    uint32_t                 self_va = 0;
    uint32_t                 parent_d3d9_va = 0;
    bool                     is_probe_device = false;
    uint64_t                 vram_bytes = 1024ull * 1024ull * 1024ull;

    // Vulkan core handles
    VkInstance               instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
    VkSurfaceKHR             surface = VK_NULL_HANDLE;
    VkPhysicalDevice         phys_dev = VK_NULL_HANDLE;
    VkDevice                 device = VK_NULL_HANDLE;
    VkQueue                  gfx_queue = VK_NULL_HANDLE;
    uint32_t                 gfx_family = UINT32_MAX;
    VkPipelineCache          pipeline_cache = VK_NULL_HANDLE;
    VkSlabAllocator          allocator{};

    VkPhysicalDeviceProperties phys_props{};
    bool has_anisotropy = false;
    bool has_mirror_clamp = false;
    bool has_independent_blend = false;
    VkFormat depth_stencil_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    uint32_t ubo_slot_stride = 4608;
    std::string gpu_name = "Scarborough Native Linux Vulkan GPU";

    // Swapchain
    VkSwapchainKHR           swapchain = VK_NULL_HANDLE;
    VkFormat                 swapchain_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    std::vector<VkImageView> swapchain_views;
    bool                     color16 = false; // Colour Depth setting, read once at start
    VkExtent2D               swapchain_extent{ 1280, 720 };
    std::vector<VkImage>     swapchain_images;
    std::vector<VkSemaphore> swapchain_render_finished;

    // Shared pipeline & descriptor layouts
    VkDescriptorSetLayout    desc_layout = VK_NULL_HANDLE;
    VkPipelineLayout         pipe_layout = VK_NULL_HANDLE;

    // Fallbacks
    VkImageRec               fallback_2d{};
    VkImageRec               fallback_cube{};
    VkBuffer                 dummy_vb = VK_NULL_HANDLE;
    SlabAlloc                dummy_vb_alloc{};

    // Frame resources
    FrameData                frames[MAX_FRAMES]{};
    uint32_t                 frame_idx = 0;

    // Caches
    std::unordered_map<SamplerKey, VkSampler, SamplerKeyHash> sampler_cache;
    std::unordered_map<PipelineKey, VkPipeline, PipelineKeyHash> pipeline_cache_map;

    // Background shader compiles (job_mtx guards everything here except has_pipeline_library)
    bool                                               has_pipeline_library = false;
    std::mutex                                         job_mtx;
    std::condition_variable                            job_cv;  // a job was queued
    std::condition_variable                            done_cv; // a job finished
    std::deque<std::function<void()>>                  jobs;
    uint32_t                                           jobs_running = 0;
    std::atomic<uint32_t>                              pipelines_made{0}; // all of them end up in the pipeline cache
    std::map<std::vector<uint32_t>, StageLib>          stage_libs; // by SPIR-V: the game creates many shaders twice
    std::vector<std::pair<PipelineKey, VkPipeline>>    optimized_pipelines; // waiting to replace fast-linked ones

    // Tracked resolution-scaled post-processing RTs (720p DoF/Bloom & Shadow Filter fix)
    std::mutex                scaled_rt_mtx;
    std::vector<D3D9Texture*> scaled_rt_textures;

    // Native Vulkan 1.3 2D UI Pass (Embedded Scarborough Options Tab)
    bool                        ui_vk_init = false;
    VkImageRec                  ui_font_img{};
    VkSampler                   ui_font_sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout       ui_desc_layout = VK_NULL_HANDLE;
    VkDescriptorPool            ui_desc_pool = VK_NULL_HANDLE;
    VkDescriptorSet             ui_desc_set = VK_NULL_HANDLE;
    VkDescriptorSet             ui_picture_sets[MAX_FRAMES]{}; // the finished picture, for draw_dithered_picture
    VkPipelineLayout            ui_pipe_layout = VK_NULL_HANDLE;
    VkShaderModule              ui_vs_mod = VK_NULL_HANDLE;
    VkShaderModule              ui_fs_mod = VK_NULL_HANDLE;
    VkPipeline                  ui_pipeline = VK_NULL_HANDLE;
    VkFormat                    ui_pipeline_fmt = VK_FORMAT_UNDEFINED;
    std::vector<NativeUiVertex> ui_verts_scratch;

    // Single mutex serializing command recording across main thread (tid=1) & render thread (tid=12)
    std::mutex               cmd_mtx;
    std::mutex               delete_mtx;
    std::atomic<uint64_t>    submit_serial{0};
    uint64_t                 completed_serial = 0;
    struct DeferredDel {
        uint64_t after_serial;
        std::function<void()> fn;
    };
    std::vector<DeferredDel> deferred_deletes;
    bool                     vk_ready = false;

    // Active dynamic rendering state (protected by cmd_mtx)
    bool                     in_render_pass = false;
    D3D9Surface*             active_rt[4] = {};
    D3D9Surface*             active_ds = nullptr;
    uint32_t                 active_rt_w = 1280;
    uint32_t                 active_rt_h = 720;
    VkPipeline               bound_pipeline = VK_NULL_HANDLE;
    VkDescriptorSet          bound_desc_set = VK_NULL_HANDLE;
    uint32_t                 bound_vs_off = UINT32_MAX;
    uint32_t                 bound_ps_off = UINT32_MAX;

    // D3D9 device state
    uint32_t width = 1280;
    uint32_t height = 720;

    uint32_t backbuffer_va = 0;
    uint32_t depthbuffer_va = 0;
    uint32_t cur_rt[4] = {};
    uint32_t cur_ds = 0;

    uint32_t cur_vs_va = 0;
    uint32_t cur_ps_va = 0;
    uint32_t cur_vdecl_va = 0;
    uint32_t cur_ib_va = 0;
    uint32_t stream_vb_va[16] = {};
    uint32_t stream_off[16] = {};
    uint32_t stream_stride[16] = {};
    uint32_t cur_tex_va[16] = {};
    uint32_t cur_vtex_va[4] = {};

    ShaderConstBlock vs_consts{};
    float clip_plane0[4] = {}; // SetClipPlane(0), used while D3DRS_CLIPPLANEENABLE (152) bit 0 is set
    ShaderConstBlock ps_consts{};
    bool vs_consts_dirty = true;
    bool ps_consts_dirty = true;
    float    vs_ui_scale = 1.0f; // horizontal scale of the last pushed 2D sprite projection (ui_sprite_scale)
    uint64_t vs_quad_hp_vp = 0; // viewport the last pushed fullscreen quad half-pixel offset was scaled for, 0 if not scaled
    bool ps_taps_fixed = false; // whether the pixel shader constants last pushed carry the 720p-equivalent c194
    bool ps_bloom_fixed = false; // whether they carry the 1280x720 c194 of the bloom blur
    bool ps_tint_fixed = false; // whether they carry the weakened tint of the Colour Filter setting

    uint32_t render_states[256] = {};
    uint32_t sampler_states[16][16] = {};
    uint32_t vtx_sampler_states[4][16] = {}; // D3DVERTEXTEXTURESAMPLER0..3 (stages 257..260)
    int32_t  vp_x = 0, vp_y = 0, vp_w = 1280, vp_h = 720;
    float    vp_minz = 0.0f, vp_maxz = 1.0f;
    int32_t  scissor[4] = { 0, 0, 1280, 720 };

    uint32_t frame_count = 0;
    uint32_t draw_calls = 0;

    // GPU time of every 300th frame, split by render pass, for the log (issue #56). Results are read back a
    // few frames later without waiting, so the sampled frame costs a handful of timestamp writes.
    static constexpr uint32_t kGpuProfQueries = 256;
    struct GpuProfPass { uint32_t w, h, draws; };
    VkQueryPool gpu_prof_pool = VK_NULL_HANDLE;
    std::vector<GpuProfPass> gpu_prof_passes;
    uint32_t gpu_prof_n = 0;          // timestamps written in the sampled frame
    uint32_t gpu_prof_frame = 0;      // number of the sampled frame
    uint32_t gpu_prof_last_draws = 0;
    bool gpu_prof_active = false;     // the frame being recorded is sampled
    bool gpu_prof_pending = false;    // results not read back yet
    bool gpu_prof_off = false;        // no timestamp support

    void gpu_prof_begin(VkCommandBuffer cmd) {
        if (gpu_prof_off || gpu_prof_pending || gpu_prof_active || (frame_count + 1) % 300 != 0) return;
        if (!gpu_prof_pool) {
            VkPhysicalDeviceProperties pp{};
            vkGetPhysicalDeviceProperties(phys_dev, &pp);
            VkQueryPoolCreateInfo qi{}; qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = kGpuProfQueries;
            if (!pp.limits.timestampComputeAndGraphics ||
                vkCreateQueryPool(device, &qi, nullptr, &gpu_prof_pool) != VK_SUCCESS) {
                gpu_prof_off = true;
                return;
            }
        }
        vkCmdResetQueryPool(cmd, gpu_prof_pool, 0, kGpuProfQueries);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpu_prof_pool, 0);
        gpu_prof_n = 1;
        gpu_prof_passes.clear();
        gpu_prof_last_draws = draw_calls;
        gpu_prof_active = true;
    }

    // Call after a render pass ends: one timestamp per pass, the last query is kept for the end of the frame
    void gpu_prof_mark_pass(VkCommandBuffer cmd) {
        if (!gpu_prof_active || gpu_prof_n >= kGpuProfQueries - 1) return;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpu_prof_pool, gpu_prof_n++);
        gpu_prof_passes.push_back({ active_rt_w, active_rt_h, draw_calls - gpu_prof_last_draws });
        gpu_prof_last_draws = draw_calls;
    }

    void gpu_prof_end(VkCommandBuffer cmd) {
        if (!gpu_prof_active) return;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpu_prof_pool, gpu_prof_n++);
        gpu_prof_frame = frame_count;
        gpu_prof_active = false;
        gpu_prof_pending = true;
    }

    void gpu_prof_report() {
        if (!gpu_prof_pending || frame_count < gpu_prof_frame + MAX_FRAMES) return;
        std::vector<uint64_t> ts(gpu_prof_n);
        if (vkGetQueryPoolResults(device, gpu_prof_pool, 0, gpu_prof_n, ts.size() * sizeof(uint64_t), ts.data(),
                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return; // not ready yet
        gpu_prof_pending = false;
        VkPhysicalDeviceProperties pp{};
        vkGetPhysicalDeviceProperties(phys_dev, &pp);
        const double ms = static_cast<double>(pp.limits.timestampPeriod) / 1e6;
        std::vector<uint32_t> order(gpu_prof_passes.size());
        for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
        auto pass_ticks = [&](uint32_t i) { return ts[i + 1] - ts[i]; };
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return pass_ticks(a) > pass_ticks(b); });
        std::string top;
        for (uint32_t k = 0; k < order.size() && k < 4; ++k) {
            const GpuProfPass& q = gpu_prof_passes[order[k]];
            char buf[96];
            std::snprintf(buf, sizeof(buf), "%s%.2f ms %ux%u %u draws", k ? ", " : "",
                          static_cast<double>(pass_ticks(order[k])) * ms, q.w, q.h, q.draws);
            top += buf;
        }
        std::fprintf(stderr, "[scarborough VK] GPU time frame #%u: %.2f ms in %zu passes (heaviest: %s)\n",
                     gpu_prof_frame, static_cast<double>(ts[gpu_prof_n - 1] - ts[0]) * ms, gpu_prof_passes.size(), top.c_str());
    }
    std::atomic<uint32_t> refcount{1};

    D3D9Device() {
        // Default D3D9 render states
        render_states[7]   = 1;          // ZENABLE
        render_states[14]  = 1;          // ZWRITEENABLE
        render_states[15]  = 0;          // ALPHATESTENABLE
        render_states[19]  = 2;          // SRCBLEND = ONE
        render_states[20]  = 1;          // DESTBLEND = ZERO
        render_states[22]  = 3;          // CULLMODE = CCW
        render_states[23]  = 4;          // ZFUNC = LESSEQUAL
        render_states[24]  = 0;          // ALPHAREF
        render_states[25]  = 8;          // ALPHAFUNC = ALWAYS
        render_states[27]  = 0;          // ALPHABLENDENABLE
        render_states[52]  = 0;          // STENCILENABLE
        render_states[53]  = 1;          // STENCILFAIL = KEEP
        render_states[54]  = 1;          // STENCILZFAIL = KEEP
        render_states[55]  = 1;          // STENCILPASS = KEEP
        render_states[56]  = 8;          // STENCILFUNC = ALWAYS
        render_states[57]  = 0;          // STENCILREF
        render_states[58]  = 0xFFFFFFFFu;// STENCILMASK
        render_states[59]  = 0xFFFFFFFFu;// STENCILWRITEMASK
        render_states[168] = 0xFu;       // COLORWRITEENABLE
        render_states[171] = 1;          // BLENDOP = ADD
        render_states[174] = 0;          // SCISSORTESTENABLE
        render_states[185] = 0;          // TWOSIDEDSTENCILMODE
        render_states[186] = 1;          // CCW_STENCILFAIL
        render_states[187] = 1;          // CCW_STENCILZFAIL
        render_states[188] = 1;          // CCW_STENCILPASS
        render_states[189] = 8;          // CCW_STENCILFUNC
        render_states[190] = 0xFu;       // COLORWRITEENABLE1
        render_states[191] = 0xFu;       // COLORWRITEENABLE2
        render_states[192] = 0xFu;       // COLORWRITEENABLE3
        render_states[193] = 0xFFFFFFFFu;// BLENDFACTOR
        render_states[206] = 0;          // SEPARATEALPHABLENDENABLE
        render_states[207] = 2;          // SRCBLENDALPHA = ONE
        render_states[208] = 1;          // DESTBLENDALPHA = ZERO
        render_states[209] = 1;          // BLENDOPALPHA = ADD
        for (int s = 0; s < 16; ++s) {
            sampler_states[s][1] = 1;  // ADDRESSU = WRAP
            sampler_states[s][2] = 1;  // ADDRESSV = WRAP
            sampler_states[s][3] = 1;  // ADDRESSW = WRAP
            sampler_states[s][5] = 2;  // MAGFILTER = LINEAR
            sampler_states[s][6] = 2;  // MINFILTER = LINEAR
            sampler_states[s][7] = 2;  // MIPFILTER = LINEAR
            sampler_states[s][10] = 1; // MAXANISOTROPY
        }
        for (int s = 0; s < 4; ++s) { // D3D9 defaults: WRAP, POINT/POINT, no mips
            vtx_sampler_states[s][1] = vtx_sampler_states[s][2] = vtx_sampler_states[s][3] = 1;
            vtx_sampler_states[s][5] = vtx_sampler_states[s][6] = 1;
            vtx_sampler_states[s][7] = 0;
            vtx_sampler_states[s][10] = 1;
        }
    }

    // ---- Deferred deletion ----

    void enqueue_delete(std::function<void()> fn) {
        if (!vk_ready) { fn(); return; }
        std::lock_guard<std::mutex> lk(delete_mtx);
        // Wait until BOTH any in-flight submit AND the currently recording submit have completed on GPU
        uint64_t tag = submit_serial.load(std::memory_order_acquire) + 1;
        deferred_deletes.push_back({ tag, std::move(fn) });
    }

    void destroy_image_rec_now(VkImageRec rec) {
        if (!device) return;
        for (auto v : rec.attach_views) {
            if (v) vkDestroyImageView(device, v, nullptr);
        }
        if (rec.sample_view) vkDestroyImageView(device, rec.sample_view, nullptr);
        if (rec.image) vkDestroyImage(device, rec.image, nullptr);
        if (rec.alloc.valid()) allocator.free(rec.alloc);
    }

    void enqueue_destroy_image(VkImageRec&& rec) {
        if (!rec.image && !rec.sample_view && rec.attach_views.empty() && !rec.alloc.valid()) return;
        VkImageRec moved = std::move(rec);
        rec = VkImageRec{};
        enqueue_delete([this, r = std::move(moved)]() mutable {
            destroy_image_rec_now(std::move(r));
        });
    }

    void enqueue_destroy_buffer(VkBuffer buf, SlabAlloc a) {
        if (!buf && !a.valid()) return;
        enqueue_delete([this, buf, a]() {
            if (buf) vkDestroyBuffer(device, buf, nullptr);
            if (a.valid()) allocator.free(a);
        });
    }

    void drain_deferred_deletes(uint64_t done_serial) {
        if (done_serial > completed_serial) completed_serial = done_serial;
        std::vector<std::function<void()>> ready;
        {
            std::lock_guard<std::mutex> lk(delete_mtx);
            size_t keep = 0;
            for (size_t i = 0; i < deferred_deletes.size(); ++i) {
                if (deferred_deletes[i].after_serial <= completed_serial) {
                    ready.push_back(std::move(deferred_deletes[i].fn));
                } else {
                    if (keep != i) deferred_deletes[keep] = std::move(deferred_deletes[i]);
                    ++keep;
                }
            }
            deferred_deletes.resize(keep);
        }
        for (auto& fn : ready) fn();
    }

    // ---- Pipeline Cache Persistence ----

    void load_pipeline_cache() {
        std::vector<uint8_t> data;
        auto path = get_pipeline_cache_path();
        if (std::ifstream ifs(path, std::ios::binary | std::ios::ate); ifs) {
            auto sz = ifs.tellg();
            if (sz > 0) {
                data.resize(static_cast<size_t>(sz));
                ifs.seekg(0);
                ifs.read(reinterpret_cast<char*>(data.data()), sz);
            }
        }
        VkPipelineCacheCreateInfo ci{}; ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        ci.initialDataSize = data.size();
        ci.pInitialData = data.empty() ? nullptr : data.data();
        vkCreatePipelineCache(device, &ci, nullptr, &pipeline_cache);
    }

    void save_pipeline_cache() {
        if (!device || !pipeline_cache) return;
        static std::mutex mtx;
        std::lock_guard<std::mutex> lk(mtx);
        size_t sz = 0;
        if (vkGetPipelineCacheData(device, pipeline_cache, &sz, nullptr) != VK_SUCCESS || sz == 0) return;
        std::vector<uint8_t> data(sz);
        if (vkGetPipelineCacheData(device, pipeline_cache, &sz, data.data()) != VK_SUCCESS) return;
        auto path = get_pipeline_cache_path();
        auto tmp = path;
        tmp += ".tmp";
        if (std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc); ofs) {
            ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(sz));
            ofs.close();
            std::error_code ec;
            std::filesystem::rename(tmp, path, ec);
        }
    }

    // ---- Background Shader Compiles ----

    bool supports_pipeline_library() {
        uint32_t n = 0;
        vkEnumerateDeviceExtensionProperties(phys_dev, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> exts(n);
        vkEnumerateDeviceExtensionProperties(phys_dev, nullptr, &n, exts.data());
        auto has = [&](const char* name) {
            return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return !std::strcmp(e.extensionName, name); });
        };
        if (!has(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) || !has(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) return false;

        VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT feat{};
        feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 f2{}; f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        f2.pNext = &feat;
        vkGetPhysicalDeviceFeatures2(phys_dev, &f2);
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT props{};
        props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 p2{}; p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &props;
        vkGetPhysicalDeviceProperties2(phys_dev, &p2);
        return feat.graphicsPipelineLibrary && props.graphicsPipelineLibraryFastLinking;
    }

    void start_compile_workers() {
        const uint32_t n = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
        for (uint32_t i = 0; i < n; ++i) {
            std::thread([this]() {
                std::unique_lock<std::mutex> lk(job_mtx);
                while (true) {
                    job_cv.wait(lk, [this]() { return !jobs.empty(); });
                    auto job = std::move(jobs.front());
                    jobs.pop_front();
                    ++jobs_running;
                    lk.unlock();
                    job();
                    lk.lock();
                    --jobs_running;
                    done_cv.notify_all();
                }
            }).detach();
        }
        // The driver must not be unloaded under a compile when the game quits
        static D3D9Device* s_dev;
        s_dev = this;
        std::atexit([]() {
            std::unique_lock<std::mutex> lk(s_dev->job_mtx);
            s_dev->jobs.clear();
            s_dev->done_cv.wait(lk, []() { return s_dev->jobs_running == 0; });
        });
    }

    // The game creates every shader while it boots, so compiling here has them all ready before the first level
    void precompile_shader(D3D9Shader* sh) {
        if (!has_pipeline_library || sh->translated.spirv.empty()) return;
        std::lock_guard<std::mutex> lk(job_mtx);
        auto [it, is_new] = stage_libs.try_emplace(sh->translated.spirv);
        sh->lib = &it->second;
        if (!is_new) return;
        jobs.push_back([this, spirv = &it->first, lib = &it->second, is_ps = sh->is_pixel]() {
            VkPipeline pipe[2] = {};
            if (VkShaderModule mod = create_shader_module(*spirv)) {
                PipelineKey key;
                for (int v = 0; v < (is_ps ? 2 : 1); ++v) {
                    key.point_sprite = static_cast<uint8_t>(v);
                    pipe[v] = is_ps ? create_pipeline(key, VK_NULL_HANDLE, mod, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)
                                    : create_pipeline(key, mod, VK_NULL_HANDLE, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
                }
                vkDestroyShaderModule(device, mod, nullptr);
            }
            std::lock_guard<std::mutex> done_lk(job_mtx);
            std::copy(pipe, pipe + 2, lib->pipe);
            lib->done = true;
        });
        job_cv.notify_one();
    }

    VkPipeline link_pipeline(const VkPipeline (&libs)[4], VkPipelineCreateFlags flags) {
        VkPipelineLibraryCreateInfoKHR li{}; li.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
        li.libraryCount = 4;
        li.pLibraries = libs;
        VkGraphicsPipelineCreateInfo ci{}; ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        ci.pNext = &li;
        ci.flags = flags;
        ci.layout = pipe_layout;
        VkPipeline pipe = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(device, pipeline_cache, 1, &ci, nullptr, &pipe) != VK_SUCCESS) return VK_NULL_HANDLE;
        ++pipelines_made;
        return pipe;
    }

    // Links precompiled shaders at once and queues an optimised link of the same pipeline to replace it
    VkPipeline fast_link_pipeline(const PipelineKey& key, StageLib* vs, StageLib* ps) {
        if (!vs || !ps) return VK_NULL_HANDLE;
        {
            std::unique_lock<std::mutex> lk(job_mtx);
            done_cv.wait(lk, [&]() { return vs->done && ps->done; });
        }
        // Never destroyed: a library has to outlive the pipelines linked from it
        const VkPipeline libs[4] = {
            create_pipeline(key, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT),
            vs->pipe[0],
            ps->pipe[key.point_sprite],
            create_pipeline(key, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT),
        };
        VkPipeline pipe = (libs[0] && libs[1] && libs[2] && libs[3]) ? link_pipeline(libs, 0) : VK_NULL_HANDLE;
        if (!pipe) return VK_NULL_HANDLE;
        std::lock_guard<std::mutex> lk(job_mtx);
        jobs.push_back([this, key, libs]() {
            VkPipeline opt = link_pipeline(libs, VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT);
            if (!opt) return;
            std::lock_guard<std::mutex> opt_lk(job_mtx);
            optimized_pipelines.emplace_back(key, opt);
        });
        job_cv.notify_one();
        return pipe;
    }

    // Caller holds cmd_mtx
    void swap_in_optimized_pipelines() {
        std::lock_guard<std::mutex> lk(job_mtx);
        for (auto& [key, opt] : optimized_pipelines) {
            VkPipeline& slot = pipeline_cache_map[key];
            enqueue_delete([this, old = slot]() { vkDestroyPipeline(device, old, nullptr); });
            slot = opt;
        }
        optimized_pipelines.clear();
    }

    // ---- Descriptor Pool Creation ----

    VkDescriptorPool create_desc_pool() {
        VkDescriptorPoolSize sizes[2]{};
        sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        sizes[0].descriptorCount = 8192;
        sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sizes[1].descriptorCount = 4096u * kDescImageSlots;
        VkDescriptorPoolCreateInfo ci{}; ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        ci.maxSets = 4096;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        vkCreateDescriptorPool(device, &ci, nullptr, &pool);
        return pool;
    }

    // ---- Swapchain Creation / Recreation ----

    bool create_swapchain() {
        VkSurfaceCapabilitiesKHR caps{};
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys_dev, surface, &caps) != VK_SUCCESS) return false;

        int win_w = static_cast<int>(width), win_h = static_cast<int>(height);
        if (g_main_sdl_window) SDL_GetWindowSizeInPixels(g_main_sdl_window, &win_w, &win_h);
        if (win_w <= 0 || win_h <= 0) return false;

        VkExtent2D ext{};
        if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.width > 0 && caps.currentExtent.height > 0) {
            ext = caps.currentExtent;
        } else {
            ext.width  = std::clamp(static_cast<uint32_t>(win_w), caps.minImageExtent.width,  caps.maxImageExtent.width);
            ext.height = std::clamp(static_cast<uint32_t>(win_h), caps.minImageExtent.height, caps.maxImageExtent.height);
        }

        uint32_t fmt_cnt = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(phys_dev, surface, &fmt_cnt, nullptr);
        std::vector<VkSurfaceFormatKHR> fmts(fmt_cnt);
        vkGetPhysicalDeviceSurfaceFormatsKHR(phys_dev, surface, &fmt_cnt, fmts.data());
        VkSurfaceFormatKHR chosen = fmts.empty() ? VkSurfaceFormatKHR{ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } : fmts[0];
        for (const auto& f : fmts) {
            if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { chosen = f; break; }
            if (f.format == VK_FORMAT_R8G8B8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { chosen = f; }
        }

        uint32_t pm_cnt = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(phys_dev, surface, &pm_cnt, nullptr);
        std::vector<VkPresentModeKHR> pms(pm_cnt);
        vkGetPhysicalDeviceSurfacePresentModesKHR(phys_dev, surface, &pm_cnt, pms.data());
        // Select Vulkan PresentMode: native Graphics > VSync Off wins, otherwise the Scarborough setting
        // picks how V-Sync is done (with optional env override)
        VkPresentModeKHR want_pm = VK_PRESENT_MODE_MAILBOX_KHR;
        switch (mods_get_settings().vsync_mode) {
            case VSyncMode::Mailbox:   want_pm = VK_PRESENT_MODE_MAILBOX_KHR; break;
            case VSyncMode::Fifo:      want_pm = VK_PRESENT_MODE_FIFO_KHR; break;
            case VSyncMode::Immediate: want_pm = VK_PRESENT_MODE_IMMEDIATE_KHR; break;
        }
        if (g_native_present_interval == kD3DPresentIntervalImmediate) want_pm = VK_PRESENT_MODE_IMMEDIATE_KHR;
        if (std::getenv("SCARBOROUGH_VSYNC_FIFO") != nullptr) want_pm = VK_PRESENT_MODE_FIFO_KHR;
        else if (std::getenv("SCARBOROUGH_NO_VSYNC") != nullptr) want_pm = VK_PRESENT_MODE_IMMEDIATE_KHR;

        VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
        for (auto pm : pms) {
            if (pm == want_pm) { present_mode = pm; break; }
        }
        if (present_mode != want_pm && want_pm == VK_PRESENT_MODE_MAILBOX_KHR) {
            for (auto pm : pms) {
                if (pm == VK_PRESENT_MODE_FIFO_RELAXED_KHR) { present_mode = pm; break; }
            }
        }

        uint32_t img_cnt = std::max(caps.minImageCount + 1, 3u);
        if (caps.maxImageCount > 0 && img_cnt > caps.maxImageCount) img_cnt = caps.maxImageCount;

        VkSwapchainKHR old_sc = swapchain;
        VkSwapchainCreateInfoKHR ci{}; ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        ci.surface = surface;
        ci.minImageCount = img_cnt;
        ci.imageFormat = chosen.format;
        ci.imageColorSpace = chosen.colorSpace;
        ci.imageExtent = ext;
        ci.imageArrayLayers = 1;
        ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                          ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
        ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
            if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
                ci.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
            else
                ci.compositeAlpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
        }
        ci.presentMode = present_mode;
        ci.clipped = VK_TRUE;
        ci.oldSwapchain = old_sc;

        VkSwapchainKHR new_sc = VK_NULL_HANDLE;
        if (vkCreateSwapchainKHR(device, &ci, nullptr, &new_sc) != VK_SUCCESS) {
            std::fprintf(stderr, "[scarborough VK] vkCreateSwapchainKHR failed!\n");
            return false;
        }
        for (auto view : swapchain_views) vkDestroyImageView(device, view, nullptr);
        if (old_sc) vkDestroySwapchainKHR(device, old_sc, nullptr);
        swapchain = new_sc;
        swapchain_fmt = chosen.format;
        swapchain_extent = ext;

        const SDL_DisplayMode* dm = (present_mode == VK_PRESENT_MODE_FIFO_KHR && g_main_sdl_window)
                                    ? SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_main_sdl_window)) : nullptr;
        mods_set_display_refresh(dm && dm->refresh_rate_denominator > 0
                                 ? static_cast<double>(dm->refresh_rate_numerator) / dm->refresh_rate_denominator : 0.0);

        uint32_t sc_cnt = 0;
        vkGetSwapchainImagesKHR(device, swapchain, &sc_cnt, nullptr);
        swapchain_images.resize(sc_cnt);
        vkGetSwapchainImagesKHR(device, swapchain, &sc_cnt, swapchain_images.data());

        swapchain_views.assign(sc_cnt, VK_NULL_HANDLE);
        for (uint32_t i = 0; i < sc_cnt; ++i) {
            VkImageViewCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            vi.image = swapchain_images[i];
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = swapchain_fmt;
            vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCreateImageView(device, &vi, nullptr, &swapchain_views[i]);
        }

        for (auto sem : swapchain_render_finished) vkDestroySemaphore(device, sem, nullptr);
        swapchain_render_finished.resize(sc_cnt);
        VkSemaphoreCreateInfo sci{}; sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        for (uint32_t i = 0; i < sc_cnt; ++i) {
            vkCreateSemaphore(device, &sci, nullptr, &swapchain_render_finished[i]);
        }
        return true;
    }

    // ---- Buffer Creation Helper ----

    bool create_buffer(VkDeviceSize sz, VkBufferUsageFlags usage, VkMemoryPropertyFlags props, VkBuffer& out_buf, SlabAlloc& out_alloc) {
        VkBufferCreateInfo ci{}; ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size = std::max<VkDeviceSize>(sz, 16);
        ci.usage = usage;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device, &ci, nullptr, &out_buf) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, out_buf, &req);
        out_alloc = allocator.alloc(req, props, false);
        if (!out_alloc.valid()) {
            vkDestroyBuffer(device, out_buf, nullptr);
            out_buf = VK_NULL_HANDLE;
            return false;
        }
        if (vkBindBufferMemory(device, out_buf, out_alloc.memory, out_alloc.offset) != VK_SUCCESS) {
            allocator.free(out_alloc);
            out_alloc = {};
            vkDestroyBuffer(device, out_buf, nullptr);
            out_buf = VK_NULL_HANDLE;
            return false;
        }
        return true;
    }

    // ---- Image Creation Helper ----

    bool create_image_rec(VkImageRec& rec, uint32_t w, uint32_t h, uint32_t levels, bool is_cube, uint32_t d3d_fmt, bool want_rt, bool want_ds,
                          uint32_t want_samples = 1) {
        VkFormatInfo fi = d3dfmt_to_vk(d3d_fmt, depth_stencil_fmt);
        bool is_depth = want_ds || fi.is_depth;
        VkFormat vk_fmt = is_depth ? depth_stencil_fmt : fi.vk_fmt;
        if (color16 && want_rt && !is_depth && (d3d_fmt == 21 || d3d_fmt == 22)) vk_fmt = VK_FORMAT_R16G16B16A16_UNORM;

        uint32_t max_mips = 1;
        uint32_t dim = std::max(w, h);
        while (dim > 1) { dim >>= 1; ++max_mips; }
        uint32_t mip_levels = std::clamp(levels ? levels : 1u, 1u, max_mips);
        uint32_t layers = is_cube ? 6u : 1u;

        VkFormatProperties fprops{};
        vkGetPhysicalDeviceFormatProperties(phys_dev, vk_fmt, &fprops);
        VkFormatFeatureFlags opt = fprops.optimalTilingFeatures;

        VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        bool can_color = false;
        if (is_depth) {
            usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        } else if (!fi.compressed && (opt & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            if (want_rt || !fi.compressed) {
                usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                can_color = true;
            }
        }
        if (!(opt & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)) usage &= ~VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

        VkImageCreateInfo ici{}; ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.flags = is_cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = vk_fmt;
        ici.extent = { std::max(1u, w), std::max(1u, h), 1u };
        ici.mipLevels = mip_levels;
        ici.arrayLayers = layers;
        // The highest count at or below the one asked for that this GPU does for colour, depth and stencil alike
        const auto& lim = phys_props.limits;
        VkSampleCountFlags sc_ok = lim.framebufferColorSampleCounts & lim.framebufferDepthSampleCounts & lim.framebufferStencilSampleCounts;
        uint32_t samples = 1;
        while (samples * 2 <= want_samples && (sc_ok & (samples * 2))) samples *= 2;
        ici.samples = static_cast<VkSampleCountFlagBits>(samples);
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = usage;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (vkCreateImage(device, &ici, nullptr, &rec.image) != VK_SUCCESS) {
            std::fprintf(stderr, "[scarborough VK] vkCreateImage failed (fmt=%u vk=%d %ux%u mips=%u)\n",
                         d3d_fmt, static_cast<int>(vk_fmt), w, h, mip_levels);
            return false;
        }

        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, rec.image, &req);
        rec.alloc = allocator.alloc(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
        if (!rec.alloc.valid() || vkBindImageMemory(device, rec.image, rec.alloc.memory, rec.alloc.offset) != VK_SUCCESS) {
            if (rec.alloc.valid()) allocator.free(rec.alloc);
            vkDestroyImage(device, rec.image, nullptr);
            rec = VkImageRec{};
            return false;
        }

        rec.vk_fmt = vk_fmt;
        rec.cur_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        rec.samples = ici.samples;
        rec.width = std::max(1u, w);
        rec.height = std::max(1u, h);
        rec.mip_levels = mip_levels;
        rec.array_layers = layers;
        rec.is_depth = is_depth;
        rec.is_cube = is_cube;
        rec.can_color_attach = can_color;
        rec.can_blit = (opt & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) != 0;
        rec.can_filter_linear = !is_depth && ((opt & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0);

        // Sampled image view (swizzled; depth-only aspect for depth-stencil textures)
        VkImageViewCreateInfo svi{}; svi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        svi.image = rec.image;
        svi.viewType = is_cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
        svi.format = vk_fmt;
        svi.components = is_depth ? VkComponentMapping{
            VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE
        } : fi.swizzle;
        svi.subresourceRange.aspectMask = is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        svi.subresourceRange.baseMipLevel = 0;
        svi.subresourceRange.levelCount = mip_levels;
        svi.subresourceRange.baseArrayLayer = 0;
        svi.subresourceRange.layerCount = layers;
        vkCreateImageView(device, &svi, nullptr, &rec.sample_view);

        return true;
    }

    VkImageView get_attach_view(VkImageRec& rec, uint32_t face, uint32_t level) {
        if (!rec.image) return VK_NULL_HANDLE;
        uint32_t f = std::min(face, rec.array_layers - 1);
        uint32_t l = std::min(level, rec.mip_levels - 1);
        size_t idx = static_cast<size_t>(f) * rec.mip_levels + l;
        if (rec.attach_views.size() <= idx) rec.attach_views.resize(static_cast<size_t>(rec.array_layers) * rec.mip_levels, VK_NULL_HANDLE);
        if (!rec.attach_views[idx]) {
            VkImageViewCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            vi.image = rec.image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = rec.vk_fmt;
            vi.components = {
                VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY
            };
            vi.subresourceRange.aspectMask = rec.is_depth
                ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                : VK_IMAGE_ASPECT_COLOR_BIT;
            vi.subresourceRange.baseMipLevel = l;
            vi.subresourceRange.levelCount = 1;
            vi.subresourceRange.baseArrayLayer = f;
            vi.subresourceRange.layerCount = 1;
            vkCreateImageView(device, &vi, nullptr, &rec.attach_views[idx]);
        }
        return rec.attach_views[idx];
    }

    // ---- Image Layout Transition (must be called OUTSIDE render pass) ----

    void transition_image(VkCommandBuffer cmd, VkImageRec& rec, VkImageLayout new_layout, bool force_barrier = false) {
        if (!rec.image) return;
        if (rec.cur_layout == new_layout && !force_barrier) return;
        VkPipelineStageFlags2 src_stage = 0, dst_stage = 0;
        VkAccessFlags2 src_access = 0, dst_access = 0;
        layout_stage_access(rec.cur_layout, src_stage, src_access);
        layout_stage_access(new_layout, dst_stage, dst_access);

        VkImageMemoryBarrier2 b{}; b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = src_stage;
        b.srcAccessMask = src_access;
        b.dstStageMask = dst_stage;
        b.dstAccessMask = dst_access;
        b.oldLayout = rec.cur_layout;
        b.newLayout = new_layout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = rec.image;
        b.subresourceRange.aspectMask = rec.barrier_aspect();
        b.subresourceRange.baseMipLevel = 0;
        b.subresourceRange.levelCount = rec.mip_levels;
        b.subresourceRange.baseArrayLayer = 0;
        b.subresourceRange.layerCount = rec.array_layers;

        VkDependencyInfo dep{}; dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &dep);
        rec.cur_layout = new_layout;
    }

    void transition_raw_image(VkCommandBuffer cmd, VkImage image, VkImageLayout old_l, VkImageLayout new_l) {
        VkPipelineStageFlags2 ss = 0, ds = 0;
        VkAccessFlags2 sa = 0, da = 0;
        layout_stage_access(old_l, ss, sa);
        layout_stage_access(new_l, ds, da);
        if (old_l == VK_IMAGE_LAYOUT_UNDEFINED) ss = ds; // a just acquired swapchain image: wait for its semaphore
        VkImageMemoryBarrier2 b{}; b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = ss; b.srcAccessMask = sa;
        b.dstStageMask = ds; b.dstAccessMask = da;
        b.oldLayout = old_l; b.newLayout = new_l;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkDependencyInfo dep{}; dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &dep);
    }

    // ---- Command Buffer Lifecycle (caller holds cmd_mtx) ----

    VkCommandBuffer ensure_recording() {
        FrameData& f = frames[frame_idx];
        if (!f.recording) {
            vkWaitForFences(device, 1, &f.in_flight, VK_TRUE, UINT64_MAX);
            vkResetFences(device, 1, &f.in_flight);
            drain_deferred_deletes(f.submitted_serial);

            vkResetCommandPool(device, f.cmd_pool, 0);
            for (auto pool : f.desc_pools) vkResetDescriptorPool(device, pool, 0);
            f.cur_pool_idx = 0;
            f.desc_cache.clear();
            f.cur_ubo_chunk = 0;
            f.ubo_pos = 0;
            f.upload_pos = 0;
            f.cur_vs_ubo_buf = VK_NULL_HANDLE;
            f.cur_ps_ubo_buf = VK_NULL_HANDLE;
            f.ubo_vs_pushed = false;
            f.ubo_ps_pushed = false;
            vs_consts_dirty = true;
            ps_consts_dirty = true;
            bound_pipeline = VK_NULL_HANDLE;
            bound_desc_set = VK_NULL_HANDLE;
            bound_vs_off = UINT32_MAX;
            bound_ps_off = UINT32_MAX;

            VkCommandBufferBeginInfo bi{}; bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(f.cmd, &bi);
            f.recording = true;
            gpu_prof_begin(f.cmd);
        }
        return f.cmd;
    }

    void end_render_pass() {
        if (!in_render_pass) return;
        FrameData& f = frames[frame_idx];
        if (f.recording) {
            vkCmdEndRendering(f.cmd);
            gpu_prof_mark_pass(f.cmd);
        }
        in_render_pass = false;
        for (int i = 0; i < 4; ++i) active_rt[i] = nullptr;
        active_ds = nullptr;
    }

    // ---- Staging Ring Allocator ----

    struct StagingSlice {
        VkBuffer     buf = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
        uint8_t*     ptr = nullptr;
    };

    StagingSlice alloc_staging(VkDeviceSize sz, VkDeviceSize align = 16) {
        FrameData& f = frames[frame_idx];
        VkDeviceSize off = align_up(f.upload_pos, align);
        if (off + sz <= UPLOAD_RING_BYTES) {
            f.upload_pos = off + sz;
            return { f.upload_buf, off, f.upload_alloc.mapped + off };
        }
        // Overflow: create one-shot host-visible staging buffer and defer-destroy it after this frame
        VkBuffer tmp = VK_NULL_HANDLE;
        SlabAlloc ta{};
        if (!create_buffer(sz,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           tmp, ta)) {
            return {};
        }
        enqueue_destroy_buffer(tmp, ta);
        return { tmp, 0, ta.mapped };
    }

    // ---- Vulkan Initialization ----

    void init_vk() {
        if (vk_ready || !g_main_sdl_window || get_config().headless) return;

        const bool want_val = (std::getenv("SCARBOROUGH_VK_VALIDATION") != nullptr);

        uint32_t sdl_ext_cnt = 0;
        const char* const* sdl_exts = SDL_Vulkan_GetInstanceExtensions(&sdl_ext_cnt);
        if (!sdl_exts || sdl_ext_cnt == 0) {
            std::fprintf(stderr, "[scarborough VK] SDL_Vulkan_GetInstanceExtensions failed: %s\n", SDL_GetError());
            return;
        }
        std::vector<const char*> inst_exts(sdl_exts, sdl_exts + sdl_ext_cnt);
        std::vector<const char*> inst_layers;

        bool enable_debug_utils = false;
        if (want_val) {
            uint32_t lcnt = 0;
            vkEnumerateInstanceLayerProperties(&lcnt, nullptr);
            std::vector<VkLayerProperties> lprops(lcnt);
            vkEnumerateInstanceLayerProperties(&lcnt, lprops.data());
            for (const auto& lp : lprops) {
                if (std::strcmp(lp.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                    inst_layers.push_back("VK_LAYER_KHRONOS_validation");
                    break;
                }
            }
            uint32_t ecnt = 0;
            vkEnumerateInstanceExtensionProperties(nullptr, &ecnt, nullptr);
            std::vector<VkExtensionProperties> eprops(ecnt);
            vkEnumerateInstanceExtensionProperties(nullptr, &ecnt, eprops.data());
            for (const auto& ep : eprops) {
                if (std::strcmp(ep.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
                    inst_exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                    enable_debug_utils = true;
                    break;
                }
            }
        }

        VkApplicationInfo app{}; app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "Scarborough";
        app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
        app.pEngineName = "Scarborough";
        app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
        app.apiVersion = VK_API_VERSION_1_3;

        VkInstanceCreateInfo ici{}; ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app;
        ici.enabledExtensionCount = static_cast<uint32_t>(inst_exts.size());
        ici.ppEnabledExtensionNames = inst_exts.data();
        ici.enabledLayerCount = static_cast<uint32_t>(inst_layers.size());
        ici.ppEnabledLayerNames = inst_layers.data();

        if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
            std::fprintf(stderr, "[scarborough VK] vkCreateInstance failed!\n");
            return;
        }

        if (enable_debug_utils) {
            auto pfn_create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
            if (pfn_create) {
                VkDebugUtilsMessengerCreateInfoEXT dci{}; dci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
                dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                      VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
                dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                                  VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                  VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
                dci.pfnUserCallback = vk_debug_callback;
                pfn_create(instance, &dci, nullptr, &debug_messenger);
            }
        }

        if (!SDL_Vulkan_CreateSurface(g_main_sdl_window, instance, nullptr, &surface)) {
            std::fprintf(stderr, "[scarborough VK] SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
            return;
        }

        // Pick best Vulkan 1.3 physical device
        uint32_t pd_cnt = 0;
        vkEnumeratePhysicalDevices(instance, &pd_cnt, nullptr);
        std::vector<VkPhysicalDevice> pds(pd_cnt);
        vkEnumeratePhysicalDevices(instance, &pd_cnt, pds.data());

        int best_score = -1;
        for (auto pd : pds) {
            VkPhysicalDeviceProperties p{};
            vkGetPhysicalDeviceProperties(pd, &p);
            if (p.apiVersion < VK_API_VERSION_1_3) continue;

            uint32_t qcnt = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcnt, nullptr);
            std::vector<VkQueueFamilyProperties> qprops(qcnt);
            vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcnt, qprops.data());

            uint32_t fam = UINT32_MAX;
            for (uint32_t i = 0; i < qcnt; ++i) {
                VkBool32 pres = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &pres);
                if ((qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && pres) {
                    fam = i;
                    break;
                }
            }
            if (fam == UINT32_MAX) continue;

            int score = 10;
            if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score = 1000;
            else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score = 100;
            if (score > best_score) {
                best_score = score;
                phys_dev = pd;
                gfx_family = fam;
                phys_props = p;
            }
        }
        if (!phys_dev) {
            std::fprintf(stderr, "[scarborough VK] No suitable Vulkan 1.3 GPU found!\n");
            return;
        }
        gpu_name = phys_props.deviceName;
        {
            VkPhysicalDeviceMemoryProperties mp{};
            vkGetPhysicalDeviceMemoryProperties(phys_dev, &mp);
            uint64_t local_vram = 0;
            for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) {
                if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                    local_vram += mp.memoryHeaps[i].size;
                }
            }
            if (local_vram > 0) vram_bytes = local_vram;
        }

        // Probe features & extensions
        VkPhysicalDeviceFeatures avail_f{};
        vkGetPhysicalDeviceFeatures(phys_dev, &avail_f);
        VkPhysicalDeviceVulkan12Features avail_12{}; avail_12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        VkPhysicalDeviceVulkan13Features avail_13{}; avail_13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        avail_12.pNext = &avail_13;
        VkPhysicalDeviceFeatures2 f2{}; f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        f2.pNext = &avail_12;
        vkGetPhysicalDeviceFeatures2(phys_dev, &f2);

        VkPhysicalDeviceFeatures en_f{};
        if (avail_f.samplerAnisotropy) { en_f.samplerAnisotropy = VK_TRUE; has_anisotropy = true; }
        if (avail_f.independentBlend)  { en_f.independentBlend = VK_TRUE; has_independent_blend = true; }
        if (avail_f.depthBiasClamp)    { en_f.depthBiasClamp = VK_TRUE; }
        if (avail_f.fillModeNonSolid)  { en_f.fillModeNonSolid = VK_TRUE; }
        if (avail_f.largePoints)       { en_f.largePoints = VK_TRUE; }
        if (avail_f.shaderClipDistance) { en_f.shaderClipDistance = VK_TRUE; }
        else std::fprintf(stderr, "[scarborough VK] WARNING: no shaderClipDistance, vertex shaders may fail\n");

        VkPhysicalDeviceVulkan12Features en_12{}; en_12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        if (avail_12.samplerMirrorClampToEdge) { en_12.samplerMirrorClampToEdge = VK_TRUE; has_mirror_clamp = true; }

        VkPhysicalDeviceVulkan13Features en_13{}; en_13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        en_13.dynamicRendering = VK_TRUE;
        en_13.synchronization2 = VK_TRUE;
        if (avail_13.shaderDemoteToHelperInvocation) en_13.shaderDemoteToHelperInvocation = VK_TRUE;
        en_12.pNext = &en_13;

        float qprio = 1.0f;
        VkDeviceQueueCreateInfo qci{}; qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = gfx_family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &qprio;

        std::vector<const char*> dev_exts = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_f{};
        gpl_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
        if (supports_pipeline_library()) {
            has_pipeline_library = true;
            dev_exts.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
            dev_exts.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
            gpl_f.graphicsPipelineLibrary = VK_TRUE;
            en_13.pNext = &gpl_f;
        }
        VkDeviceCreateInfo dci{}; dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.pNext = &en_12;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = static_cast<uint32_t>(dev_exts.size());
        dci.ppEnabledExtensionNames = dev_exts.data();
        dci.pEnabledFeatures = &en_f;

        if (vkCreateDevice(phys_dev, &dci, nullptr, &device) != VK_SUCCESS) {
            std::fprintf(stderr, "[scarborough VK] vkCreateDevice failed!\n");
            return;
        }
        vkGetDeviceQueue(device, gfx_family, 0, &gfx_queue);
        allocator.init(phys_dev, device);
        load_pipeline_cache();

        // Probe depth-stencil format (RADV does NOT support D24_UNORM_S8_UINT -> uses D32_SFLOAT_S8_UINT!)
        {
            VkFormat candidates[2] = { VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT };
            VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
            depth_stencil_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
            for (VkFormat cand : candidates) {
                VkFormatProperties fp{};
                vkGetPhysicalDeviceFormatProperties(phys_dev, cand, &fp);
                if ((fp.optimalTilingFeatures & need) == need) {
                    depth_stencil_fmt = cand;
                    break;
                }
            }
        }

        if (mods_get_settings().color_16bit) {
            VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
            VkFormatProperties fp{};
            vkGetPhysicalDeviceFormatProperties(phys_dev, VK_FORMAT_R16G16B16A16_UNORM, &fp);
            color16 = (fp.optimalTilingFeatures & need) == need;
            std::fprintf(stderr, "[scarborough VK] Colour depth: %s\n", color16 ? "16-bit" : "8-bit (this GPU cannot do 16-bit)");
        }

        uint32_t ubo_align = static_cast<uint32_t>(std::max<VkDeviceSize>(phys_props.limits.minUniformBufferOffsetAlignment, 256));
        ubo_slot_stride = static_cast<uint32_t>(align_up(sizeof(ShaderConstBlock), ubo_align));

        // Descriptor set layout (Set 0: bindings 0,1 dynamic UBOs; 2..17 pixel samplers; 18..21 vertex samplers)
        VkDescriptorSetLayoutBinding bindings[2 + kDescImageSlots]{};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        for (uint32_t s = 0; s < kDescImageSlots; ++s) {
            bindings[2 + s].binding = 2 + s;
            bindings[2 + s].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            bindings[2 + s].descriptorCount = 1;
            bindings[2 + s].stageFlags = s < kVtxSlot0 ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        }
        VkDescriptorSetLayoutCreateInfo dsl{}; dsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dsl.bindingCount = 2 + kDescImageSlots;
        dsl.pBindings = bindings;
        vkCreateDescriptorSetLayout(device, &dsl, nullptr, &desc_layout);

        VkPipelineLayoutCreateInfo plci{}; plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &desc_layout;
        vkCreatePipelineLayout(device, &plci, nullptr, &pipe_layout);
        start_compile_workers();

        // Per-frame resources
        for (uint32_t i = 0; i < MAX_FRAMES; ++i) {
            auto& f = frames[i];
            VkCommandPoolCreateInfo cpci{}; cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            cpci.queueFamilyIndex = gfx_family;
            vkCreateCommandPool(device, &cpci, nullptr, &f.cmd_pool);

            VkCommandBufferAllocateInfo cbai{}; cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            cbai.commandPool = f.cmd_pool;
            cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cbai.commandBufferCount = 1;
            vkAllocateCommandBuffers(device, &cbai, &f.cmd);

            VkFenceCreateInfo fci{}; fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            vkCreateFence(device, &fci, nullptr, &f.in_flight);

            VkSemaphoreCreateInfo sci{}; sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            vkCreateSemaphore(device, &sci, nullptr, &f.image_available);

            // Heavy frames need a second one, and making it in the middle of a cutscene could freeze it for 160 ms (#147)
            for (int c = 0; c < 2; ++c) {
                FrameData::UboChunk ubo_chunk{};
                if (create_buffer(UBO_CHUNK_BYTES,
                                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  ubo_chunk.buf, ubo_chunk.alloc)) {
                    f.ubo_chunks.push_back(ubo_chunk);
                }
            }
            create_buffer(UPLOAD_RING_BYTES,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          f.upload_buf, f.upload_alloc);

            f.desc_pools.push_back(create_desc_pool());
        }

        // Create swapchain
        create_swapchain();

        // Create fallback 1x1 white 2D/Cube images & dummy (0,0,0,1) VB
        create_image_rec(fallback_2d, 1, 1, 1, false, 32 /*A8B8G8R8*/, false, false);
        create_image_rec(fallback_cube, 1, 1, 1, true, 32 /*A8B8G8R8*/, false, false);
        create_buffer(64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      dummy_vb, dummy_vb_alloc);
        if (dummy_vb_alloc.mapped) {
            float v[16] = { 0,0,0,1, 0,0,0,1, 0,0,0,1, 0,0,0,1 };
            std::memcpy(dummy_vb_alloc.mapped, v, sizeof(v));
        }

        // Upload white pixels into fallback 2D & Cube in frame 0 init command buffer
        vk_ready = true;
        {
            std::lock_guard<std::mutex> lk(cmd_mtx);
            VkCommandBuffer cmd = ensure_recording();
            uint32_t white[6] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
            auto sl = alloc_staging(sizeof(white), 16);
            std::memcpy(sl.ptr, white, sizeof(white));

            transition_image(cmd, fallback_2d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy r2d{};
            r2d.bufferOffset = sl.offset;
            r2d.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            r2d.imageExtent = { 1, 1, 1 };
            vkCmdCopyBufferToImage(cmd, sl.buf, fallback_2d.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r2d);
            transition_image(cmd, fallback_2d, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            transition_image(cmd, fallback_cube, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy rcube{};
            rcube.bufferOffset = sl.offset;
            rcube.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 6 };
            rcube.imageExtent = { 1, 1, 1 };
            vkCmdCopyBufferToImage(cmd, sl.buf, fallback_cube.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rcube);
            transition_image(cmd, fallback_cube, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }

        std::fprintf(stderr, "[scarborough] Vulkan 1.3 ready (%s, depth=%s, validation=%s, shader precompile=%s)\n",
                     gpu_name.c_str(),
                     depth_stencil_fmt == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8",
                     !inst_layers.empty() ? "ON" : "OFF",
                     has_pipeline_library ? "ON" : "OFF (no graphics pipeline library)");
    }

    // ---- Resource Upload / Preparation (caller holds cmd_mtx, outside render pass when dirty) ----

    void expand_upload_pixels(UploadExpand exp, const uint8_t* src, uint8_t* dst, uint32_t w, uint32_t h) {
        size_t n = static_cast<size_t>(w) * h;
        if (exp == UploadExpand::BGR24_to_BGRA32) {
            for (size_t i = 0; i < n; ++i) {
                dst[i * 4 + 0] = src[i * 3 + 0];
                dst[i * 4 + 1] = src[i * 3 + 1];
                dst[i * 4 + 2] = src[i * 3 + 2];
                dst[i * 4 + 3] = 255;
            }
        } else if (exp == UploadExpand::A4R4G4B4_to_BGRA32) {
            const uint16_t* p = reinterpret_cast<const uint16_t*>(src);
            for (size_t i = 0; i < n; ++i) {
                uint16_t v = p[i];
                dst[i * 4 + 0] = static_cast<uint8_t>(((v >> 0) & 0xF) * 17);
                dst[i * 4 + 1] = static_cast<uint8_t>(((v >> 4) & 0xF) * 17);
                dst[i * 4 + 2] = static_cast<uint8_t>(((v >> 8) & 0xF) * 17);
                dst[i * 4 + 3] = static_cast<uint8_t>(((v >> 12) & 0xF) * 17);
            }
        } else if (exp == UploadExpand::A1R5G5B5_to_BGRA32) {
            const uint16_t* p = reinterpret_cast<const uint16_t*>(src);
            for (size_t i = 0; i < n; ++i) {
                uint16_t v = p[i];
                uint8_t b = (v >> 0) & 0x1F;
                uint8_t g = (v >> 5) & 0x1F;
                uint8_t r = (v >> 10) & 0x1F;
                uint8_t a = (v >> 15) & 1;
                dst[i * 4 + 0] = static_cast<uint8_t>((b << 3) | (b >> 2));
                dst[i * 4 + 1] = static_cast<uint8_t>((g << 3) | (g >> 2));
                dst[i * 4 + 2] = static_cast<uint8_t>((r << 3) | (r >> 2));
                dst[i * 4 + 3] = a ? 255 : 0;
            }
        } else if (exp == UploadExpand::R5G6B5_to_BGRA32) {
            const uint16_t* p = reinterpret_cast<const uint16_t*>(src);
            for (size_t i = 0; i < n; ++i) {
                uint16_t v = p[i];
                uint8_t b = (v >> 0) & 0x1F;
                uint8_t g = (v >> 5) & 0x3F;
                uint8_t r = (v >> 11) & 0x1F;
                dst[i * 4 + 0] = static_cast<uint8_t>((b << 3) | (b >> 2));
                dst[i * 4 + 1] = static_cast<uint8_t>((g << 2) | (g >> 4));
                dst[i * 4 + 2] = static_cast<uint8_t>((r << 3) | (r >> 2));
                dst[i * 4 + 3] = 255;
            }
        }
    }

    void ensure_vk_texture(D3D9Texture* t) {
        if (!t || !vk_ready) return;
        std::lock_guard<std::mutex> lk(t->mtx);
        VkFormatInfo fi = d3dfmt_to_vk(t->format, depth_stencil_fmt);
        bool just_created = false;
        if (!t->img.image) {
            bool want_rt = (t->usage & 1u) != 0;
            bool want_ds = (t->usage & 2u) != 0 || fi.is_depth;
            if (!create_image_rec(t->img, t->width, t->height, t->levels, t->is_cube, t->format, want_rt, want_ds)) {
                return;
            }
            just_created = true;
        }
        if (t->dirty && !t->img.is_depth) {
            end_render_pass();
            VkCommandBuffer cmd = ensure_recording();
            transition_image(cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            int faces = t->is_cube ? 6 : 1;
            for (int f = 0; f < faces; ++f) {
                for (uint32_t lvl = 0; lvl < t->mips[f].size() && lvl < t->img.mip_levels; ++lvl) {
                    auto& m = t->mips[f][lvl];
                    if (!m.dirty || m.bytes.empty()) continue;
                    uint32_t lw = std::max(1u, t->img.width >> lvl);
                    uint32_t lh = std::max(1u, t->img.height >> lvl);
                    bool to16 = t->img.vk_fmt == VK_FORMAT_R16G16B16A16_UNORM && fi.vk_fmt != t->img.vk_fmt;
                    size_t texels = std::min<size_t>(static_cast<size_t>(lw) * lh, m.bytes.size() / 4u);
                    VkDeviceSize dst_bytes = to16 ? static_cast<VkDeviceSize>(lw) * lh * 8u
                                             : (fi.expand != UploadExpand::None)
                                             ? static_cast<VkDeviceSize>(lw) * lh * 4u
                                             : static_cast<VkDeviceSize>(m.bytes.size());
                    auto sl = alloc_staging(dst_bytes, 16);
                    if (sl.ptr) {
                        if (to16) {
                            bgra8_to_rgba16(m.bytes.data(), sl.ptr, texels);
                        } else if (fi.expand != UploadExpand::None) {
                            expand_upload_pixels(fi.expand, m.bytes.data(), sl.ptr, lw, lh);
                        } else {
                            std::memcpy(sl.ptr, m.bytes.data(), m.bytes.size());
                        }
                        VkBufferImageCopy region{};
                        region.bufferOffset = sl.offset;
                        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                        region.imageSubresource.mipLevel = lvl;
                        region.imageSubresource.baseArrayLayer = static_cast<uint32_t>(f);
                        region.imageSubresource.layerCount = 1;
                        region.imageExtent = { lw, lh, 1 };
                        vkCmdCopyBufferToImage(cmd, sl.buf, t->img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                    }
                    m.dirty = false;
                }
            }
            transition_image(cmd, t->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            t->dirty = false;
        } else if (just_created && t->img.cur_layout == VK_IMAGE_LAYOUT_UNDEFINED) {
            // Ensure newly created non-dirty textures are initialized out of UNDEFINED if sampled before being drawn to
            // (Leave RT/DS in UNDEFINED until first RT bind unless needed; sampled transition handles UNDEFINED -> READ_ONLY)
        }
    }

    VkImageRec* get_surface_image(D3D9Surface* s) {
        if (!s || !vk_ready) return nullptr;
        if (s->parent_tex) {
            ensure_vk_texture(s->parent_tex);
            return s->parent_tex->img.image ? &s->parent_tex->img : nullptr;
        }
        if (!s->own_img.image) {
            bool is_ds = s->is_depth || is_d3d_depth_fmt(s->format);
            create_image_rec(s->own_img, s->width, s->height, 1, false, s->format, !is_ds, is_ds, s->samples);
            if (s->samples > 1 && !is_ds)
                std::fprintf(stderr, "[scarborough VK] Anti-aliasing: %ux MSAA render target %ux%u (asked for %ux)\n",
                             static_cast<unsigned>(s->own_img.samples), s->width, s->height, s->samples);
        }
        return s->own_img.image ? &s->own_img : nullptr;
    }

    void ensure_vk_buffer(CpuCtx* ctx, D3D9Buffer* b) {
        if (!b || !vk_ready) return;
        bool just_created = false;
        if (!b->vk_buf) {
            VkBufferUsageFlags u = (b->is_index ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)
                                   | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (!create_buffer(b->length, u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, b->vk_buf, b->alloc)) return;
            just_created = true;
            b->dirty = true;
            b->dirty_lo = 0;
            b->dirty_hi = b->length;
        }
        if (b->dirty) {
            end_render_pass();
            VkCommandBuffer cmd = ensure_recording();
            uint32_t lo = just_created ? 0u : std::min(b->dirty_lo, b->length);
            uint32_t hi = just_created ? b->length : std::min(b->dirty_hi, b->length);
            if (hi <= lo) { lo = 0; hi = b->length; }
            uint32_t sz = hi - lo;
            if (sz > 0) {
                auto sl = alloc_staging(sz, 16);
                if (sl.ptr) {
                    std::memcpy(sl.ptr, ctx->mem + b->guest_mem_va + lo, sz);
                    VkBufferCopy cp{ sl.offset, lo, sz };
                    vkCmdCopyBuffer(cmd, sl.buf, b->vk_buf, 1, &cp);

                    VkBufferMemoryBarrier2 bb{}; bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
                    bb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                    bb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                    bb.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
                    bb.dstAccessMask = b->is_index ? VK_ACCESS_2_INDEX_READ_BIT : VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT;
                    bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    bb.buffer = b->vk_buf;
                    bb.offset = lo;
                    bb.size = sz;
                    VkDependencyInfo dep{}; dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                    dep.bufferMemoryBarrierCount = 1;
                    dep.pBufferMemoryBarriers = &bb;
                    vkCmdPipelineBarrier2(cmd, &dep);
                }
            }
            b->dirty = false;
            b->dirty_lo = b->length;
            b->dirty_hi = 0;
        }
    }

    void ensure_vk_shader(D3D9Shader* sh) {
        if (!sh || sh->compile_attempted || !vk_ready) return;
        sh->compile_attempted = true;
        if (sh->translated.spirv.empty()) return;
        sh->vk_module = create_shader_module(sh->translated.spirv);
        if (!sh->vk_module) std::fprintf(stderr, "[scarborough VK] vkCreateShaderModule failed (%s)\n", sh->is_pixel ? "PS" : "VS");
    }

    VkShaderModule create_shader_module(const std::vector<uint32_t>& spirv) {
        VkShaderModuleCreateInfo ci{}; ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.codeSize = spirv.size() * sizeof(uint32_t);
        ci.pCode = spirv.data();
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(device, &ci, nullptr, &mod) != VK_SUCCESS) return VK_NULL_HANDLE;
        return mod;
    }

    // ---- Sampler Cache ----

    VkSampler get_sampler(int s, bool force_nearest = false) {
        return get_sampler_for(s < kVtxSlot0 ? sampler_states[s] : vtx_sampler_states[s - kVtxSlot0], force_nearest);
    }

    VkSampler get_sampler_for(const uint32_t (&st)[16], bool force_nearest) {
        SamplerKey k;
        std::memset(&k, 0, sizeof(k));
        k.addr_u = static_cast<uint8_t>(st[1]);
        k.addr_v = static_cast<uint8_t>(st[2]);
        k.addr_w = static_cast<uint8_t>(st[3]);
        k.mag    = force_nearest ? 1u : static_cast<uint8_t>(st[5]);
        k.minf   = force_nearest ? 1u : static_cast<uint8_t>(st[6]);
        k.mipf   = force_nearest ? ((st[7] == 0) ? 0u : 1u) : static_cast<uint8_t>(st[7]);
        k.aniso  = force_nearest ? 1u : static_cast<uint8_t>(std::clamp(st[10], 1u, 16u));
        uint32_t bc = st[4];
        if (bc == 0) k.border_kind = 0;
        else if ((bc & 0x00FFFFFFu) == 0) k.border_kind = 1;
        else k.border_kind = 2;
        float bias = std::bit_cast<float>(st[8]);
        k.lod_bias = (std::fabs(bias) <= 16.0f) ? bias : 0.0f; // also rejects NaN

        auto it = sampler_cache.find(k);
        if (it != sampler_cache.end()) return it->second;

        VkSamplerCreateInfo ci{}; ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        ci.magFilter = (k.mag == 1) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        ci.minFilter = (k.minf == 1) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        ci.mipmapMode = (k.mipf == 1 || k.mipf == 0) ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
        ci.addressModeU = d3daddr_to_vk(k.addr_u, has_mirror_clamp);
        ci.addressModeV = d3daddr_to_vk(k.addr_v, has_mirror_clamp);
        ci.addressModeW = d3daddr_to_vk(k.addr_w, has_mirror_clamp);
        ci.minLod = 0.0f;
        ci.maxLod = (k.mipf == 0) ? 0.25f : VK_LOD_CLAMP_NONE;
        ci.mipLodBias = std::clamp(k.lod_bias, -phys_props.limits.maxSamplerLodBias, phys_props.limits.maxSamplerLodBias);
        if (has_anisotropy && k.aniso > 1) {
            ci.anisotropyEnable = VK_TRUE;
            ci.maxAnisotropy = std::min(static_cast<float>(k.aniso), phys_props.limits.maxSamplerAnisotropy);
        }
        ci.borderColor = (k.border_kind == 0) ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK :
                         (k.border_kind == 1) ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK :
                                                VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        VkSampler smp = VK_NULL_HANDLE;
        vkCreateSampler(device, &ci, nullptr, &smp);
        sampler_cache[k] = smp;
        return smp;
    }

    // ---- Descriptor Set Cache (per-frame) ----

    VkDescriptorSet get_or_alloc_desc_set(const DescSetKey& key, const VkImageLayout layouts[kDescImageSlots]) {
        FrameData& f = frames[frame_idx];
        auto it = f.desc_cache.find(key);
        if (it != f.desc_cache.end()) return it->second;

        VkDescriptorSet ds = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &desc_layout;

        while (true) {
            if (f.cur_pool_idx >= f.desc_pools.size()) {
                f.desc_pools.push_back(create_desc_pool());
            }
            ai.descriptorPool = f.desc_pools[f.cur_pool_idx];
            VkResult res = vkAllocateDescriptorSets(device, &ai, &ds);
            if (res == VK_SUCCESS) break;
            if (res == VK_ERROR_OUT_OF_POOL_MEMORY || res == VK_ERROR_FRAGMENTED_POOL) {
                ++f.cur_pool_idx;
                continue;
            }
            return VK_NULL_HANDLE;
        }

        VkDescriptorBufferInfo buf_info[2]{};
        buf_info[0] = { key.vs_ubo_buf, 0, sizeof(ShaderConstBlock) };
        buf_info[1] = { key.ps_ubo_buf, 0, sizeof(ShaderConstBlock) };

        VkDescriptorImageInfo img_info[kDescImageSlots]{};
        VkWriteDescriptorSet writes[2 + kDescImageSlots]{};
        for (int b = 0; b < 2; ++b) {
            writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[b].dstSet = ds;
            writes[b].dstBinding = static_cast<uint32_t>(b);
            writes[b].descriptorCount = 1;
            writes[b].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            writes[b].pBufferInfo = &buf_info[b];
        }
        for (int s = 0; s < kDescImageSlots; ++s) {
            img_info[s].sampler = key.samplers[s];
            img_info[s].imageView = key.views[s];
            img_info[s].imageLayout = layouts[s];
            writes[2 + s].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[2 + s].dstSet = ds;
            writes[2 + s].dstBinding = static_cast<uint32_t>(2 + s);
            writes[2 + s].descriptorCount = 1;
            writes[2 + s].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[2 + s].pImageInfo = &img_info[s];
        }
        vkUpdateDescriptorSets(device, 2 + kDescImageSlots, writes, 0, nullptr);
        f.desc_cache[key] = ds;
        return ds;
    }

    // ---- Pipeline Cache ----

    VkPipeline get_or_create_pipeline(const PipelineKey& key, D3D9Shader* vs, D3D9Shader* ps) {
        auto it = pipeline_cache_map.find(key);
        if (it != pipeline_cache_map.end()) return it->second;

        VkPipeline pipe = fast_link_pipeline(key, vs->lib, ps->lib);
        if (!pipe) pipe = create_pipeline(key, vs->vk_module, ps->vk_module);
        if (!pipe) std::fprintf(stderr, "[scarborough VK] vkCreateGraphicsPipelines failed (vs=%u ps=%u)\n", key.vs_id, key.ps_id);
        pipeline_cache_map[key] = pipe;
        return pipe;
    }

    // A whole pipeline, or with lib_part set just that part of one as a library (the driver ignores the other state)
    VkPipeline create_pipeline(const PipelineKey& key, VkShaderModule vs, VkShaderModule ps,
                               VkGraphicsPipelineLibraryFlagsEXT lib_part = 0) {
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = ps;
        stages[1].pName = "main";
        const VkBool32 point_sprite = key.point_sprite ? VK_TRUE : VK_FALSE;
        const VkSpecializationMapEntry ps_spec_entry{ 0, 0, sizeof(VkBool32) };
        const VkSpecializationInfo ps_spec{ 1, &ps_spec_entry, sizeof(point_sprite), &point_sprite };
        stages[1].pSpecializationInfo = &ps_spec;

        VkVertexInputBindingDescription vbinds[17]{};
        for (uint8_t i = 0; i < key.num_bindings; ++i) {
            vbinds[i].binding = key.bindings[i].binding;
            vbinds[i].stride = key.bindings[i].stride;
            vbinds[i].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        }
        VkVertexInputAttributeDescription vattrs[16]{};
        for (uint8_t i = 0; i < key.num_attribs; ++i) {
            vattrs[i].location = key.attribs[i].location;
            vattrs[i].binding  = key.attribs[i].binding;
            vattrs[i].format   = key.attribs[i].format;
            vattrs[i].offset   = key.attribs[i].offset;
        }
        VkPipelineVertexInputStateCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vi.vertexBindingDescriptionCount = key.num_bindings;
        vi.pVertexBindingDescriptions = vbinds;
        vi.vertexAttributeDescriptionCount = key.num_attribs;
        vi.pVertexAttributeDescriptions = vattrs;

        VkPipelineInputAssemblyStateCreateInfo ia{}; ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = (key.topo_class == 0) ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST :
                      (key.topo_class == 1) ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST :
                                              VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        ia.primitiveRestartEnable = VK_FALSE;

        VkPipelineViewportStateCreateInfo vp{}; vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1;
        vp.scissorCount = 1;

        VkPipelineRasterizationStateCreateInfo rs{}; rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo ms{}; ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(key.samples);

        VkPipelineDepthStencilStateCreateInfo ds{}; ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        // Depth/stencil state is driven dynamically!

        VkPipelineColorBlendAttachmentState cba[4]{};
        for (uint8_t i = 0; i < key.color_count; ++i) {
            uint8_t m = has_independent_blend ? key.cmask[i] : key.cmask[0];
            cba[i].colorWriteMask =
                ((m & 1) ? VK_COLOR_COMPONENT_R_BIT : 0) |
                ((m & 2) ? VK_COLOR_COMPONENT_G_BIT : 0) |
                ((m & 4) ? VK_COLOR_COMPONENT_B_BIT : 0) |
                ((m & 8) ? VK_COLOR_COMPONENT_A_BIT : 0);
            if (key.blend_en) {
                cba[i].blendEnable = VK_TRUE;
                cba[i].srcColorBlendFactor = d3dblend_to_vk(key.src_c);
                cba[i].dstColorBlendFactor = d3dblend_to_vk(key.dst_c);
                cba[i].colorBlendOp        = d3dblendop_to_vk(key.op_c);
                cba[i].srcAlphaBlendFactor = d3dblend_to_vk(key.src_a);
                cba[i].dstAlphaBlendFactor = d3dblend_to_vk(key.dst_a);
                cba[i].alphaBlendOp        = d3dblendop_to_vk(key.op_a);
            }
        }
        VkPipelineColorBlendStateCreateInfo cb{}; cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = key.color_count;
        cb.pAttachments = cba;

        static const VkDynamicState dyn_states[] = {
            VK_DYNAMIC_STATE_VIEWPORT,
            VK_DYNAMIC_STATE_SCISSOR,
            VK_DYNAMIC_STATE_CULL_MODE,
            VK_DYNAMIC_STATE_FRONT_FACE,
            VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
            VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
            VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
            VK_DYNAMIC_STATE_DEPTH_BIAS,
            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
            VK_DYNAMIC_STATE_STENCIL_OP,
            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
            VK_DYNAMIC_STATE_STENCIL_REFERENCE,
            VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        };
        VkPipelineDynamicStateCreateInfo dyn{}; dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dyn.dynamicStateCount = static_cast<uint32_t>(sizeof(dyn_states) / sizeof(dyn_states[0]));
        dyn.pDynamicStates = dyn_states;

        VkPipelineRenderingCreateInfo rend{}; rend.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        rend.colorAttachmentCount = key.color_count;
        rend.pColorAttachmentFormats = key.color_fmts;
        rend.depthAttachmentFormat = key.ds_fmt;
        rend.stencilAttachmentFormat = key.ds_fmt;

        VkGraphicsPipelineCreateInfo gpci{}; gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gpci.pNext = &rend;
        VkGraphicsPipelineLibraryCreateInfoEXT gpl{}; gpl.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
        if (lib_part) {
            gpl.flags = lib_part;
            rend.pNext = &gpl;
            gpci.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
        }
        gpci.stageCount = (vs ? 1u : 0u) + (ps ? 1u : 0u);
        gpci.pStages = vs ? stages : stages + 1;
        gpci.pVertexInputState = &vi;
        gpci.pInputAssemblyState = &ia;
        gpci.pViewportState = &vp;
        gpci.pRasterizationState = &rs;
        // A fragment shader library must leave it out: the sample count is only known when drawing
        gpci.pMultisampleState = (lib_part & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) ? nullptr : &ms;
        gpci.pDepthStencilState = &ds;
        gpci.pColorBlendState = &cb;
        gpci.pDynamicState = &dyn;
        gpci.layout = pipe_layout;

        VkPipeline pipe = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(device, pipeline_cache, 1, &gpci, nullptr, &pipe) != VK_SUCCESS) return VK_NULL_HANDLE;
        ++pipelines_made;
        return pipe;
    }

    // ---- Dynamic Rendering Begin (caller holds cmd_mtx) ----

    bool ensure_render_pass(CpuCtx* ctx, bool clear_color = false, const VkClearColorValue* cv = nullptr,
                            bool clear_depth = false, bool clear_stencil = false, float cz = 1.0f, uint32_t cs = 0) {
        D3D9Surface* rts[4] = {};
        uint32_t num_rt = 0;
        for (int i = 0; i < 4; ++i) {
            rts[i] = cur_rt[i] ? com_get<D3D9Surface>(ctx, cur_rt[i]) : nullptr;
            if (rts[i]) num_rt = static_cast<uint32_t>(i + 1);
        }
        D3D9Surface* ds = cur_ds ? com_get<D3D9Surface>(ctx, cur_ds) : nullptr;
        if (num_rt == 0 && !ds) return false;

        bool same_targets = in_render_pass && (active_ds == ds);
        if (same_targets) {
            for (int i = 0; i < 4; ++i) {
                if (active_rt[i] != rts[i]) { same_targets = false; break; }
            }
        }

        // If already in matching render pass and not clearing, keep going!
        if (same_targets && !clear_color && !clear_depth && !clear_stencil) {
            return true;
        }

        // If already in matching render pass and clearing, use vkCmdClearAttachments directly!
        if (same_targets && (clear_color || clear_depth || clear_stencil)) {
            VkCommandBuffer cmd = ensure_recording();
            VkClearAttachment atts[5]{};
            uint32_t acnt = 0;
            if (clear_color && cv) {
                for (uint32_t i = 0; i < num_rt; ++i) {
                    if (!rts[i]) continue;
                    atts[acnt].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    atts[acnt].colorAttachment = i;
                    atts[acnt].clearValue.color = *cv;
                    ++acnt;
                }
            }
            if ((clear_depth || clear_stencil) && ds) {
                atts[acnt].aspectMask = (clear_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) |
                                        (clear_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
                atts[acnt].clearValue.depthStencil = { cz, cs };
                ++acnt;
            }
            if (acnt > 0 && active_rt_w > 0 && active_rt_h > 0) {
                VkClearRect rect{};
                rect.rect = { { 0, 0 }, { active_rt_w, active_rt_h } };
                rect.baseArrayLayer = 0;
                rect.layerCount = 1;
                vkCmdClearAttachments(cmd, acnt, atts, 1, &rect);
            }
            return true;
        }

        // Otherwise, close any previous render pass, ensure & transition images, and begin dynamic rendering
        end_render_pass();
        VkCommandBuffer cmd = ensure_recording();

        VkRenderingAttachmentInfo color_atts[4]{};
        uint32_t min_w = UINT32_MAX, min_h = UINT32_MAX;
        VkSampleCountFlagBits color_samples = VK_SAMPLE_COUNT_1_BIT;
        for (uint32_t i = 0; i < num_rt; ++i) {
            color_atts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            if (!rts[i]) {
                color_atts[i].imageView = VK_NULL_HANDLE;
                continue;
            }
            VkImageRec* rec = get_surface_image(rts[i]);
            if (!rec || !rec->can_color_attach) {
                color_atts[i].imageView = VK_NULL_HANDLE;
                continue;
            }
            bool was_undef = (rec->cur_layout == VK_IMAGE_LAYOUT_UNDEFINED);
            transition_image(cmd, *rec, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            color_atts[i].imageView = get_attach_view(*rec, rts[i]->face, rts[i]->level);
            color_atts[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            if (clear_color && cv) {
                color_atts[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                color_atts[i].clearValue.color = *cv;
            } else if (was_undef) {
                color_atts[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                color_atts[i].clearValue.color = {{ 0.0f, 0.0f, 0.0f, 0.0f }};
            } else {
                color_atts[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            }
            color_atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            color_samples = rec->samples;
            uint32_t lw = std::max(1u, rec->width >> rts[i]->level);
            uint32_t lh = std::max(1u, rec->height >> rts[i]->level);
            min_w = std::min(min_w, lw);
            min_h = std::min(min_h, lh);
        }

        VkRenderingAttachmentInfo depth_att{}; depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        VkRenderingAttachmentInfo stencil_att{}; stencil_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        bool has_ds = false;
        if (ds) {
            VkImageRec* rec = get_surface_image(ds);
            bool skip_smaller_ds = (rts[0] && rts[0]->rt_scale > 1 && !render_states[7] && !clear_depth && !clear_stencil &&
                                    rec && (rec->width < min_w || rec->height < min_h));
            // A depth buffer whose sample count differs from the colour targets cannot be attached (D3D9 refuses it too)
            bool samples_differ = rec && min_w != UINT32_MAX && rec->samples != color_samples;
            if (rec && rec->is_depth && !skip_smaller_ds && !samples_differ) {
                bool was_undef = (rec->cur_layout == VK_IMAGE_LAYOUT_UNDEFINED);
                transition_image(cmd, *rec, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                VkImageView dv = get_attach_view(*rec, ds->face, ds->level);
                depth_att.imageView = dv;
                depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                depth_att.loadOp = clear_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                               : (was_undef ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD);
                depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                depth_att.clearValue.depthStencil = { cz, cs };

                stencil_att.imageView = dv;
                stencil_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                stencil_att.loadOp = clear_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                   : (was_undef ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD);
                stencil_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                stencil_att.clearValue.depthStencil = { cz, cs };

                uint32_t lw = std::max(1u, rec->width >> ds->level);
                uint32_t lh = std::max(1u, rec->height >> ds->level);
                min_w = std::min(min_w, lw);
                min_h = std::min(min_h, lh);
                has_ds = true;
            }
        }

        if (min_w == UINT32_MAX || min_h == UINT32_MAX) return false;

        VkRenderingInfo ri{}; ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = { { 0, 0 }, { min_w, min_h } };
        ri.layerCount = 1;
        ri.colorAttachmentCount = num_rt;
        ri.pColorAttachments = num_rt ? color_atts : nullptr;
        ri.pDepthAttachment = has_ds ? &depth_att : nullptr;
        ri.pStencilAttachment = has_ds ? &stencil_att : nullptr;

        vkCmdBeginRendering(cmd, &ri);
        in_render_pass = true;
        for (int i = 0; i < 4; ++i) active_rt[i] = rts[i];
        active_ds = has_ds ? ds : nullptr;
        active_rt_w = min_w;
        active_rt_h = min_h;
        return true;
    }

    // ---- Push UBO Constants ----

    void push_ubo_slot(const ShaderConstBlock& blk, VkBuffer& out_buf, uint32_t& out_off) {
        FrameData& f = frames[frame_idx];
        if (f.ubo_chunks.empty()) {
            out_buf = VK_NULL_HANDLE;
            out_off = 0;
            return;
        }
        if (f.ubo_pos + ubo_slot_stride > UBO_CHUNK_BYTES) {
            uint32_t next_chunk = f.cur_ubo_chunk + 1;
            if (next_chunk >= f.ubo_chunks.size()) {
                FrameData::UboChunk chunk{};
                if (create_buffer(UBO_CHUNK_BYTES,
                                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  chunk.buf, chunk.alloc)) {
                    f.ubo_chunks.push_back(chunk);
                }
            }
            if (next_chunk < f.ubo_chunks.size()) {
                f.cur_ubo_chunk = next_chunk;
                f.ubo_pos = 0;
            } else {
                // OOM fallback: reuse current chunk start rather than writing out of bounds
                f.ubo_pos = 0;
            }
        }
        auto& chunk = f.ubo_chunks[f.cur_ubo_chunk];
        uint32_t off = static_cast<uint32_t>(f.ubo_pos);
        if (chunk.alloc.mapped) {
            std::memcpy(chunk.alloc.mapped + off, &blk, sizeof(ShaderConstBlock));
        }
        f.ubo_pos += ubo_slot_stride;
        out_buf = chunk.buf;
        out_off = off;
    }

    // ---- Draw Preparation & State Sync (caller holds cmd_mtx) ----

    // Horizontal scale about the screen centre for a draw of the game's 2D sprite list, so the UI keeps its 16:9 shape on
    // a wider picture. A single quad that covers the 1280 units (a fade, a menu background) shrinks no further than to
    // the screen's edges.
    float ui_sprite_scale(CpuCtx* ctx, uint32_t pcnt) {
        const float* vp = &vs_consts.c[8 * 4]; // clip x = x / 640 - 1
        if (!mods_is_drawing_ui_sprite() || vp_w != static_cast<int32_t>(width) || vp_h != static_cast<int32_t>(height) ||
            std::fabs(vp[0] - 1.0f / 640.0f) > 1e-5f || std::fabs(vp[3] + 1.0f) > 1e-5f) return 1.0f;
        const float squeeze = mods_ui_squeeze();
        auto* vb = stream_vb_va[0] ? com_get<D3D9Buffer>(ctx, stream_vb_va[0]) : nullptr;
        if (squeeze == 1.0f || pcnt != 2 || !vb || !vb->guest_mem_va || stream_off[0] + 3u * stream_stride[0] + 4u > vb->length) return squeeze;
        float lo = 640.0f, hi = 640.0f;
        for (uint32_t i = 0; i < 4; ++i) {
            float x;
            std::memcpy(&x, ctx->mem + vb->guest_mem_va + stream_off[0] + i * stream_stride[0], 4);
            lo = std::min(lo, x);
            hi = std::max(hi, x);
        }
        if (lo > 0.5f || hi < 1279.5f) return squeeze;
        return std::clamp(640.0f / std::min(640.0f - lo, hi - 640.0f), squeeze, 1.0f);
    }

    bool prepare_draw(CpuCtx* ctx, uint32_t pt, uint32_t pcnt, uint32_t& out_vcnt,
                      VkBuffer up_vb = VK_NULL_HANDLE, VkDeviceSize up_vb_off = 0, uint32_t up_stride = 0,
                      D3D9Buffer* ib_to_ensure = nullptr) {
        if (!vk_ready || pcnt == 0) return false;

        auto* vs = cur_vs_va ? com_get<D3D9Shader>(ctx, cur_vs_va) : nullptr;
        auto* ps = cur_ps_va ? com_get<D3D9Shader>(ctx, cur_ps_va) : nullptr;
        auto* vd = cur_vdecl_va ? com_get<D3D9VertexDecl>(ctx, cur_vdecl_va) : nullptr;
        if (!vs || !ps || !vd) return false;
        ensure_vk_shader(vs);
        ensure_vk_shader(ps);
        if (!vs->vk_module || !ps->vk_module) return false;

        uint8_t topo_class = 2;
        VkPrimitiveTopology vk_topo = prim_to_vk(pt, pcnt, out_vcnt, topo_class);
        if (out_vcnt == 0) return false;

        // 1) Collect current RT/DS textures to detect feedback hazards
        D3D9Texture* rt_texs[4] = {};
        for (int i = 0; i < 4; ++i) {
            if (auto* s = cur_rt[i] ? com_get<D3D9Surface>(ctx, cur_rt[i]) : nullptr) rt_texs[i] = s->parent_tex;
        }
        D3D9Texture* ds_tex = nullptr;
        if (auto* ds = cur_ds ? com_get<D3D9Surface>(ctx, cur_ds) : nullptr) ds_tex = ds->parent_tex;

        // 2) Ensure dirty IB, VBs, and sampled textures OUTSIDE render pass!
        if (ib_to_ensure) ensure_vk_buffer(ctx, ib_to_ensure);

        // Identify which streams are needed by this draw
        uint32_t used_streams_mask = 0;
        for (const auto& e : vd->elems) {
            if (e.stream < 16) used_streams_mask |= (1u << e.stream);
        }
        for (uint32_t s = 0; s < 16; ++s) {
            if (!(used_streams_mask & (1u << s))) continue;
            if (up_vb && s == 0) continue;
            if (auto* vb = stream_vb_va[s] ? com_get<D3D9Buffer>(ctx, stream_vb_va[s]) : nullptr) {
                ensure_vk_buffer(ctx, vb);
            }
        }

        // Prepare the 16 pixel and 4 vertex sampler slots (ensure textures + transition layouts outside render pass).
        // Vertex samplers read only the vertex stages: a texture on the pixel stage of the same number is not theirs.
        DescSetKey dkey;
        std::memset(&dkey, 0, sizeof(dkey));
        VkImageLayout dlayouts[kDescImageSlots]{};
        for (int s = 0; s < kDescImageSlots; ++s) {
            bool vtx = s >= kVtxSlot0;
            int unit = vtx ? s - kVtxSlot0 : s;
            const TranslatedShader& sh = vtx ? vs->translated : ps->translated;
            bool used = (sh.sampler_mask & (1u << unit)) != 0;
            SamplerDim dim = used ? sh.sampler_dim[unit] : SamplerDim::Tex2D;
            dlayouts[s] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            if (!used) {
                dkey.samplers[s] = get_sampler(s);
                dkey.views[s] = (dim == SamplerDim::Cube) ? fallback_cube.sample_view : fallback_2d.sample_view;
                continue;
            }

            uint32_t tva = vtx ? cur_vtex_va[unit] : cur_tex_va[unit];
            auto* t = tva ? com_get<D3D9Texture>(ctx, tva) : nullptr;
            if (t) ensure_vk_texture(t);

            bool dim_ok = t && t->img.image && t->img.sample_view &&
                          ((dim == SamplerDim::Cube) ? t->is_cube : !t->is_cube);

            // Prevent RT/DS feedback loop validation error
            bool is_bound_rt = false;
            if (dim_ok) {
                for (int r = 0; r < 4; ++r) if (rt_texs[r] == t) is_bound_rt = true;
                if (ds_tex == t) is_bound_rt = true;
            }

            bool force_nearest = false;
            if (dim_ok && !is_bound_rt) {
                VkImageLayout want_l = t->img.is_depth
                    ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                if (t->img.cur_layout != want_l) {
                    end_render_pass();
                    VkCommandBuffer cmd = ensure_recording();
                    transition_image(cmd, t->img, want_l);
                }
                dkey.views[s] = t->img.sample_view;
                dlayouts[s] = want_l;
                force_nearest = !t->img.can_filter_linear;
            } else {
                dkey.views[s] = (dim == SamplerDim::Cube) ? fallback_cube.sample_view : fallback_2d.sample_view;
            }
            dkey.samplers[s] = get_sampler(s, force_nearest);
        }

        // 3) Begin (or reuse) dynamic rendering pass
        if (!ensure_render_pass(ctx)) return false;
        if (active_rt[0] && active_rt[0]->is_dof_rt && mods_is_dof_disabled()) {
            return false;
        }
        VkCommandBuffer cmd = ensure_recording();

        // 4a) Sync D3D9 half-pixel center offset into VS UBO (vs_half_pixel.xy = (+1/vp_w, -1/vp_h))
        float hp_x =  1.0f / static_cast<float>(std::max(1, vp_w));
        float hp_y = -1.0f / static_cast<float>(std::max(1, vp_h));
        const float pt_scale = std::max(1.0f, static_cast<float>(vp_h) / 720.0f); // point sizes are in 720p pixels
        if (vs_consts.alpha_test[0] != hp_x || vs_consts.alpha_test[1] != hp_y || vs_consts.alpha_test[2] != pt_scale) {
            vs_consts.alpha_test[0] = hp_x;
            vs_consts.alpha_test[1] = hp_y;
            vs_consts.alpha_test[2] = pt_scale;
            vs_consts_dirty = true;
        }
        static const float no_clip[4] = {};
        const float* clip = (render_states[152] & 1u) ? clip_plane0 : no_clip;
        if (std::memcmp(vs_consts.clip_plane, clip, sizeof(no_clip)) != 0) {
            std::memcpy(vs_consts.clip_plane, clip, sizeof(no_clip));
            vs_consts_dirty = true;
        }

        // 4b) Sync alpha-test state into PS UBO
        float at_en  = render_states[15] ? 1.0f : 0.0f;
        float at_ref = static_cast<float>(render_states[24] & 0xFFu) / 255.0f;
        float at_fn  = static_cast<float>(render_states[25]);
        if (ps_consts.alpha_test[0] != at_en || ps_consts.alpha_test[1] != at_ref || ps_consts.alpha_test[2] != at_fn) {
            ps_consts.alpha_test[0] = at_en;
            ps_consts.alpha_test[1] = at_ref;
            ps_consts.alpha_test[2] = at_fn;
            ps_consts_dirty = true;
        }
        // Only solid things that write depth: glows and smoke already fade out through their alpha
        const VkImageRec* rt0 = active_rt[0] ? get_surface_image(active_rt[0]) : nullptr;
        const float cutout = (rt0 && rt0->samples > 1 && render_states[14]) ? static_cast<float>(rt0->samples) : 0.0f;
        if (ps_consts.clip_plane[0] != cutout) {
            ps_consts.clip_plane[0] = cutout;
            ps_consts_dirty = true;
        }

        FrameData& f = frames[frame_idx];
        // Fullscreen post-process passes (Filter08 / FilterShadow) project a 0..1 quad through a 1280x720 ortho
        // matrix (c8..11) with W = scale(1280, 720) * translate(-0.5, -0.5) (c16..19). They scale the quad size
        // into 720p ortho units but leave the -0.5 D3D9 half-pixel offset unscaled, shifting the quad left/up
        // by 0.5*(scale - 1) pixels above 720p (1 px at 4K) and stopping short of the last column/row. Scale
        // that translation into native half-pixels so the quad covers [0, vp_w] x [0, vp_h] at every resolution.
        float* vs_vp = &vs_consts.c[8 * 4];
        float* vs_w  = &vs_consts.c[16 * 4];
        const bool fix_quad_hp = (vp_w != 1280 || vp_h != 720) &&
            std::fabs(vs_vp[0] - (1.0f / 640.0f)) < 1e-5f && std::fabs(vs_vp[3] + 1.0f) < 1e-5f &&
            std::fabs(vs_vp[5] + (1.0f / 360.0f)) < 1e-5f && std::fabs(vs_vp[7] - 1.0f) < 1e-5f &&
            std::fabs(vs_w[0] - 1280.0f) < 1e-3f && std::fabs(vs_w[3] + 0.5f) < 1e-5f &&
            std::fabs(vs_w[5] - 720.0f)  < 1e-3f && std::fabs(vs_w[7] + 0.5f) < 1e-5f;
        const uint64_t quad_vp = fix_quad_hp ? (static_cast<uint64_t>(vp_w) << 32 | static_cast<uint32_t>(vp_h)) : 0;
        const float ui_scale = ui_sprite_scale(ctx, pcnt);
        if (vs_consts_dirty || !f.ubo_vs_pushed || quad_vp != vs_quad_hp_vp || ui_scale != vs_ui_scale) {
            vs_quad_hp_vp = quad_vp;
            vs_ui_scale = ui_scale;
            const float ux = vs_vp[0], uw = vs_vp[3];
            vs_vp[0] *= ui_scale;
            vs_vp[3] *= ui_scale;
            const float wx = vs_w[3], wy = vs_w[7];
            if (fix_quad_hp) {
                vs_w[3] = -0.5f * 1280.0f / static_cast<float>(std::max(1, vp_w));
                vs_w[7] = -0.5f * 720.0f  / static_cast<float>(std::max(1, vp_h));
            }
            push_ubo_slot(vs_consts, f.cur_vs_ubo_buf, f.cur_vs_ubo_off);
            if (fix_quad_hp) { vs_w[3] = wx; vs_w[7] = wy; }
            vs_vp[0] = ux; vs_vp[3] = uw;
            vs_consts_dirty = false;
            f.ubo_vs_pushed = true;
        }
        // The game gives its pixel shaders the size of the render target in c194 and steps blur taps by
        // N / c194, a fixed pixel count tuned for 720p, so depth of field fades as the resolution rises (the
        // Steam release does too). Report the 720p-equivalent size so the taps span the same part of the
        // picture at any resolution. The shaders that draw shadows also step by 1 / c194, but through the
        // shadow map (R32F, sampler 14), where a wider step reads texels the filter was not built for and
        // leaves stray lines and gaps along shadow edges, so those draws keep the size the game gave.
        // Single-tap alignment passes (filtershadow_0, motion blur, refraction) also keep the native size.
        float* ps_size = &ps_consts.c[194 * 4];
        const float sw = ps_size[0], sh = ps_size[1];
        bool fix_taps = ps->translated.c194_is_blur && sh > 720.0f && sw == static_cast<float>(width) && sh == static_cast<float>(height);
        if (fix_taps && (ps->translated.sampler_mask & (1u << 14)) && cur_tex_va[14]) {
            auto* t14 = com_get<D3D9Texture>(ctx, cur_tex_va[14]);
            if (t14 && t14->format == 114 /*R32F*/ && (t14->usage & 1u) && t14->orig_width != width) fix_taps = false;
        }
        // Soft particles use 0.5 / c194 as the half pixel offset of their lookup in the screen depth copy, so
        // the 720p size moves that lookup a pixel at 4K and leaves a bright line on edges against the sky.
        // Only passes that read a colour render target are blurs, the rest keep the size the game gave.
        if (fix_taps) {
            bool reads_color_rt = false;
            for (uint32_t m = ps->translated.sampler_mask & 0xFFFFu; m && !reads_color_rt; m &= m - 1) {
                const int u = std::countr_zero(m);
                auto* t = cur_tex_va[u] ? com_get<D3D9Texture>(ctx, cur_tex_va[u]) : nullptr;
                reads_color_rt = t && (t->usage & 1u) && t->format != 114 /*R32F*/;
            }
            fix_taps = reads_color_rt;
        }
        // The bloom blur steps its taps by 7.5 and 15 / c194.x, tuned for a 1280 wide picture, but it draws every
        // level in a 320x176 target and the game puts that size in c194. The taps then land four times too far
        // apart and the glow breaks up into faint copies. Report 1280x720, which gives the glow the consoles have.
        const bool fix_bloom = ps->translated.c194_is_blur && sw == 320.0f && sh == 176.0f && active_rt[0] && active_rt[0]->is_dof_rt;
        // The game tints the finished scene by multiplying it with c184. Colour Filter pulls that towards the grey
        // of the same brightness, so the picture doesn't get darker or lighter as the tint goes.
        const int tint_pct = mods_get_settings().colour_filter_pct;
        const bool fix_tint = ps->translated.is_tone_map && tint_pct < 100;
        if (ps_consts_dirty || !f.ubo_ps_pushed || fix_taps != ps_taps_fixed || fix_bloom != ps_bloom_fixed || fix_tint != ps_tint_fixed) {
            ps_taps_fixed = fix_taps;
            ps_bloom_fixed = fix_bloom;
            ps_tint_fixed = fix_tint;
            if (fix_taps) { ps_size[0] = sw * 720.0f / sh; ps_size[1] = 720.0f; }
            if (fix_bloom) { ps_size[0] = 1280.0f; ps_size[1] = 720.0f; }
            ps_consts.alpha_test[3] = fix_taps ? sh / 720.0f : 0.0f; // blur taps average over 720p-sized pixels (kBlurTapGlsl)
            float* tint = &ps_consts.c[184 * 4];
            const float tint_game[3] = { tint[0], tint[1], tint[2] };
            if (fix_tint) {
                const float grey = 0.299f * tint[0] + 0.587f * tint[1] + 0.114f * tint[2];
                for (int i = 0; i < 3; ++i) tint[i] = grey + (tint[i] - grey) * static_cast<float>(tint_pct) / 100.0f;
            }
            push_ubo_slot(ps_consts, f.cur_ps_ubo_buf, f.cur_ps_ubo_off);
            std::copy_n(tint_game, 3, tint);
            if (fix_taps || fix_bloom) { ps_size[0] = sw; ps_size[1] = sh; }
            ps_consts_dirty = false;
            f.ubo_ps_pushed = true;
        }
        dkey.vs_ubo_buf = f.cur_vs_ubo_buf;
        dkey.ps_ubo_buf = f.cur_ps_ubo_buf;
        if (!dkey.vs_ubo_buf || !dkey.ps_ubo_buf) return false;

        // 5) Build PipelineKey & Vertex Input Bindings
        PipelineKey pkey;
        std::memset(&pkey, 0, sizeof(pkey));
        pkey.vs_id = vs->unique_id;
        pkey.ps_id = ps->unique_id;
        for (int i = 0; i < 4; ++i) {
            if (active_rt[i]) {
                VkImageRec* rec = get_surface_image(active_rt[i]);
                if (rec && rec->can_color_attach) {
                    pkey.color_fmts[i] = rec->vk_fmt;
                    pkey.color_count = static_cast<uint8_t>(i + 1);
                    pkey.samples = static_cast<uint8_t>(rec->samples);
                }
            }
        }
        if (active_ds) {
            VkImageRec* rec = get_surface_image(active_ds);
            if (rec && rec->is_depth) { pkey.ds_fmt = rec->vk_fmt; pkey.samples = static_cast<uint8_t>(rec->samples); }
        }
        pkey.topo_class = topo_class;
        pkey.point_sprite = (topo_class == 0 && render_states[156] /*D3DRS_POINTSPRITEENABLE*/) ? 1 : 0;
        pkey.blend_en = render_states[27] ? 1 : 0;
        if (pkey.blend_en) {
            pkey.src_c = static_cast<uint8_t>(render_states[19]);
            pkey.dst_c = static_cast<uint8_t>(render_states[20]);
            pkey.op_c  = static_cast<uint8_t>(render_states[171]);
            if (render_states[206]) {
                pkey.src_a = static_cast<uint8_t>(render_states[207]);
                pkey.dst_a = static_cast<uint8_t>(render_states[208]);
                pkey.op_a  = static_cast<uint8_t>(render_states[209]);
            } else {
                pkey.src_a = pkey.src_c;
                pkey.dst_a = pkey.dst_c;
                pkey.op_a  = pkey.op_c;
            }
        }
        pkey.cmask[0] = static_cast<uint8_t>(render_states[168] & 0xFu);
        pkey.cmask[1] = static_cast<uint8_t>(render_states[190] & 0xFu);
        pkey.cmask[2] = static_cast<uint8_t>(render_states[191] & 0xFu);
        pkey.cmask[3] = static_cast<uint8_t>(render_states[192] & 0xFu);

        // Map VS inputs (bitmask vs->translated.input_mask) to VDECL elements + dummy fallback binding
        int8_t stream_to_bind[16];
        std::memset(stream_to_bind, -1, sizeof(stream_to_bind));
        VkBuffer bind_bufs[17]{};
        VkDeviceSize bind_offs[17]{};
        int8_t dummy_bind = -1;

        auto ensure_stream_binding = [&](uint8_t stream) -> int8_t {
            if (stream >= 16) return -1;
            if (stream_to_bind[stream] >= 0) return stream_to_bind[stream];
            VkBuffer vbuf = VK_NULL_HANDLE;
            VkDeviceSize voff = 0;
            uint32_t vstride = 0;
            if (up_vb && stream == 0) {
                vbuf = up_vb; voff = up_vb_off; vstride = up_stride;
            } else {
                auto* vb = stream_vb_va[stream] ? com_get<D3D9Buffer>(ctx, stream_vb_va[stream]) : nullptr;
                if (!vb || !vb->vk_buf) return -1;
                vbuf = vb->vk_buf;
                voff = std::min<uint32_t>(stream_off[stream], vb->length > 0 ? vb->length - 1 : 0);
                vstride = stream_stride[stream];
            }
            uint8_t bi = pkey.num_bindings++;
            pkey.bindings[bi] = { bi, static_cast<uint16_t>(vstride), 0 };
            bind_bufs[bi] = vbuf;
            bind_offs[bi] = voff;
            stream_to_bind[stream] = static_cast<int8_t>(bi);
            return static_cast<int8_t>(bi);
        };

        auto ensure_dummy_binding = [&]() -> int8_t {
            if (dummy_bind >= 0) return dummy_bind;
            uint8_t bi = pkey.num_bindings++;
            pkey.bindings[bi] = { bi, 0, 0 }; // stride=0 repeats (0,0,0,1) for every vertex!
            bind_bufs[bi] = dummy_vb;
            bind_offs[bi] = 0;
            dummy_bind = static_cast<int8_t>(bi);
            return dummy_bind;
        };

        uint32_t in_mask = vs->translated.input_mask;
        uint32_t bound_locs = 0;
        if (!vs->translated.inputs.empty()) {
            for (const auto& inp : vs->translated.inputs) {
                uint8_t loc = inp.reg;
                if (loc >= 16 || !(in_mask & (1u << loc)) || (bound_locs & (1u << loc))) continue;
                for (const auto& e : vd->elems) {
                    if (e.usage == inp.usage && e.usage_index == inp.usage_index) {
                        int8_t bi = ensure_stream_binding(static_cast<uint8_t>(e.stream));
                        if (bi >= 0) {
                            auto& a = pkey.attribs[pkey.num_attribs++];
                            a.location = loc;
                            a.binding  = static_cast<uint8_t>(bi);
                            a.offset   = e.offset;
                            a.format   = d3d_decltype_to_vk(e.type);
                            bound_locs |= (1u << loc);
                        }
                        break;
                    }
                }
            }
        } else {
            uint8_t loc = 0;
            for (const auto& e : vd->elems) {
                if (loc >= 16) break;
                if (in_mask & (1u << loc)) {
                    int8_t bi = ensure_stream_binding(static_cast<uint8_t>(e.stream));
                    if (bi >= 0) {
                        auto& a = pkey.attribs[pkey.num_attribs++];
                        a.location = loc;
                        a.binding  = static_cast<uint8_t>(bi);
                        a.offset   = e.offset;
                        a.format   = d3d_decltype_to_vk(e.type);
                        bound_locs |= (1u << loc);
                    }
                }
                ++loc;
            }
        }
        // Fill any remaining shader input locations with dummy (0,0,0,1) binding
        uint32_t missing = in_mask & ~bound_locs;
        while (missing) {
            uint8_t loc = static_cast<uint8_t>(std::countr_zero(missing));
            missing &= (missing - 1u);
            int8_t bi = ensure_dummy_binding();
            auto& a = pkey.attribs[pkey.num_attribs++];
            a.location = loc;
            a.binding  = static_cast<uint8_t>(bi);
            a.offset   = 0;
            a.format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        }

        // 6) Bind Pipeline, Descriptors, Vertex Buffers, and Dynamic States
        VkPipeline pipe = get_or_create_pipeline(pkey, vs, ps);
        if (!pipe) return false;
        if (pipe != bound_pipeline) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            bound_pipeline = pipe;
        }

        VkDescriptorSet ds_set = get_or_alloc_desc_set(dkey, dlayouts);
        if (!ds_set) return false;
        if (ds_set != bound_desc_set || f.cur_vs_ubo_off != bound_vs_off || f.cur_ps_ubo_off != bound_ps_off) {
            uint32_t dyn_offs[2] = { f.cur_vs_ubo_off, f.cur_ps_ubo_off };
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &ds_set, 2, dyn_offs);
            bound_desc_set = ds_set;
            bound_vs_off = f.cur_vs_ubo_off;
            bound_ps_off = f.cur_ps_ubo_off;
        }

        if (pkey.num_bindings > 0) {
            vkCmdBindVertexBuffers(cmd, 0, pkey.num_bindings, bind_bufs, bind_offs);
        }

        // Dynamic states (all cheap Vulkan 1.3 commands)
        uint32_t rt_sc = (active_rt[0] && active_rt[0]->rt_scale > 1) ? active_rt[0]->rt_scale : 1u;
        float rt_scf = static_cast<float>(rt_sc);
        float vpw = static_cast<float>(std::max(1, vp_w)) * rt_scf;
        float vph = static_cast<float>(std::max(1, vp_h)) * rt_scf;
        VkViewport viewport{};
        viewport.x = static_cast<float>(vp_x) * rt_scf;
        viewport.y = static_cast<float>(vp_y) * rt_scf + vph;
        viewport.width = vpw;
        viewport.height = -vph; // VK_KHR_maintenance1 negative height -> matches D3D9 NDC natively!
        viewport.minDepth = std::clamp(vp_minz, 0.0f, 1.0f);
        viewport.maxDepth = std::clamp(vp_maxz, 0.0f, 1.0f);
        vkCmdSetViewport(cmd, 0, 1, &viewport);

        VkRect2D sc{};
        if (render_states[174]) {
            int32_t sx = std::max(0, scissor[0]) * static_cast<int32_t>(rt_sc);
            int32_t sy = std::max(0, scissor[1]) * static_cast<int32_t>(rt_sc);
            int32_t sw = std::max(0, scissor[2] - std::max(0, scissor[0])) * static_cast<int32_t>(rt_sc);
            int32_t sh = std::max(0, scissor[3] - std::max(0, scissor[1])) * static_cast<int32_t>(rt_sc);
            sc = { { sx, sy }, { static_cast<uint32_t>(sw), static_cast<uint32_t>(sh) } };
        } else {
            sc = { { 0, 0 }, { active_rt_w, active_rt_h } };
        }
        vkCmdSetScissor(cmd, 0, 1, &sc);

        vkCmdSetPrimitiveTopology(cmd, vk_topo);
        vkCmdSetFrontFace(cmd, VK_FRONT_FACE_CLOCKWISE);
        uint32_t cull = render_states[22];
        VkCullModeFlags vk_cull = (cull == 1) ? VK_CULL_MODE_NONE :
                                  (cull == 2) ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
        vkCmdSetCullMode(cmd, vk_cull);

        vkCmdSetDepthTestEnable(cmd, render_states[7] ? VK_TRUE : VK_FALSE);
        vkCmdSetDepthWriteEnable(cmd, (render_states[7] && render_states[14]) ? VK_TRUE : VK_FALSE);
        vkCmdSetDepthCompareOp(cmd, d3dcmp_to_vk(render_states[23]));

        float slope_bias = 0.0f, depth_bias = 0.0f;
        std::memcpy(&slope_bias, &render_states[175], 4);
        std::memcpy(&depth_bias, &render_states[195], 4);
        if (slope_bias != 0.0f || depth_bias != 0.0f) {
            vkCmdSetDepthBiasEnable(cmd, VK_TRUE);
            // D3D9's D3DRS_DEPTHBIAS is a depth value, not a multiple of the
            // rasterizer's minimum resolvable difference r, so converting it
            // for Vulkan's constant factor means multiplying by 1/r. r depends
            // on the depth format, and NVIDIA halves it for UNORM formats
            // unless depthBiasExact is in force (see DXVK's
            // GetDepthBufferRValue, zlib).
            const float bias_scale =
                (depth_stencil_fmt == VK_FORMAT_D24_UNORM_S8_UINT && phys_props.vendorID != 0x10de)
                    ? 16777216.0f   // 2^24: D24S8 on non-NVIDIA
                    : 8388608.0f;   // 2^23: D32F anywhere, D24S8 on NVIDIA
            vkCmdSetDepthBias(cmd, depth_bias * bias_scale, 0.0f, slope_bias);
        } else {
            vkCmdSetDepthBiasEnable(cmd, VK_FALSE);
        }

        bool st_en = (render_states[52] != 0);
        vkCmdSetStencilTestEnable(cmd, st_en ? VK_TRUE : VK_FALSE);
        if (st_en) {
            vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, render_states[58]);
            vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, render_states[59]);
            vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, render_states[57]);
            if (render_states[185]) {
                vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT,
                                  d3dstencilop_to_vk(render_states[53]),
                                  d3dstencilop_to_vk(render_states[55]),
                                  d3dstencilop_to_vk(render_states[54]),
                                  d3dcmp_to_vk(render_states[56]));
                vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT,
                                  d3dstencilop_to_vk(render_states[186]),
                                  d3dstencilop_to_vk(render_states[188]),
                                  d3dstencilop_to_vk(render_states[187]),
                                  d3dcmp_to_vk(render_states[189]));
            } else {
                vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                  d3dstencilop_to_vk(render_states[53]),
                                  d3dstencilop_to_vk(render_states[55]),
                                  d3dstencilop_to_vk(render_states[54]),
                                  d3dcmp_to_vk(render_states[56]));
            }
        }

        uint32_t bf = render_states[193];
        float bconsts[4] = {
            ((bf >> 16) & 0xFF) / 255.0f,
            ((bf >> 8)  & 0xFF) / 255.0f,
            ((bf >> 0)  & 0xFF) / 255.0f,
            ((bf >> 24) & 0xFF) / 255.0f
        };
        vkCmdSetBlendConstants(cmd, bconsts);
        return true;
    }

    // ---- Present Frame ----

    void dump_backbuffer_ppm(VkImageRec* bb_rec) {
        if (!bb_rec || !bb_rec->image) return;
        uint32_t w = bb_rec->width, h = bb_rec->height;
        bool deep = bb_rec->vk_fmt == VK_FORMAT_R16G16B16A16_UNORM;
        VkDeviceSize sz = static_cast<VkDeviceSize>(w) * h * (deep ? 8u : 4u);
        VkBuffer read_buf = VK_NULL_HANDLE;
        SlabAlloc read_alloc{};
        if (!create_buffer(sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           read_buf, read_alloc)) return;

        // One-shot command buffer to copy backbuffer -> read_buf
        VkCommandPool tmp_pool = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo cpci{}; cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        cpci.queueFamilyIndex = gfx_family;
        vkCreateCommandPool(device, &cpci, nullptr, &tmp_pool);
        VkCommandBuffer tmp_cmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cbai{}; cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = tmp_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        vkAllocateCommandBuffers(device, &cbai, &tmp_cmd);

        VkCommandBufferBeginInfo bi{}; bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(tmp_cmd, &bi);
        transition_image(tmp_cmd, *bb_rec, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy cp{};
        cp.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        cp.imageExtent = { w, h, 1 };
        vkCmdCopyImageToBuffer(tmp_cmd, bb_rec->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read_buf, 1, &cp);
        vkEndCommandBuffer(tmp_cmd);

        VkSubmitInfo si{}; si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &tmp_cmd;
        vkQueueSubmit(gfx_queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(gfx_queue);

        if (read_alloc.mapped) {
            std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3u);
            std::vector<uint8_t> conv;
            if (deep) {
                conv.resize(static_cast<size_t>(w) * h * 4u);
                rgba16_to_bgra8(read_alloc.mapped, conv.data(), static_cast<size_t>(w) * h);
            }
            const uint8_t* bgra = deep ? conv.data() : read_alloc.mapped;
            for (size_t p = 0; p < static_cast<size_t>(w) * h; ++p) {
                rgb[p * 3 + 0] = bgra[p * 4 + 2]; // R
                rgb[p * 3 + 1] = bgra[p * 4 + 1]; // G
                rgb[p * 3 + 2] = bgra[p * 4 + 0]; // B
            }
            char path[128];
            std::snprintf(path, sizeof(path), "/tmp/scarborough_vk_f%u.ppm", frame_count);
            if (auto* fp = std::fopen(path, "wb")) {
                std::fprintf(fp, "P6\n%u %u\n255\n", w, h);
                std::fwrite(rgb.data(), 1, rgb.size(), fp);
                std::fclose(fp);
                std::fprintf(stderr, "[scarborough VK] Dumped %s\n", path);
            }
        }

        vkDestroyCommandPool(device, tmp_pool, nullptr);
        vkDestroyBuffer(device, read_buf, nullptr);
        allocator.free(read_alloc);
    }

    // ---- Live DoF/Bloom & Shadow Filter RT Scaling Rebuild (caller holds cmd_mtx) ----

    void rebuild_scaled_rts(CpuCtx* ctx, uint32_t fb_h) {
        uint32_t dof_sc = mods_get_effective_dof_scale(fb_h);
        uint32_t shb_sc = mods_get_effective_shadow_blur_scale();
        std::lock_guard<std::mutex> slk(scaled_rt_mtx);
        for (D3D9Texture* t : scaled_rt_textures) {
            if (!t) continue;
            uint32_t want_sc = t->is_dof_rt ? dof_sc : (t->is_shadow_filter_rt ? shb_sc : 1u);
            if (want_sc == t->rt_scale && t->img.image != VK_NULL_HANDLE) continue;
            std::lock_guard<std::mutex> tlk(t->mtx);
            t->rt_scale = want_sc;
            t->width = std::max(1u, t->orig_width * want_sc);
            t->height = std::max(1u, t->orig_height * want_sc);
            if (t->img.image) {
                enqueue_destroy_image(std::move(t->img));
            }
            for (uint32_t sva : t->level_surfaces) {
                if (!sva) continue;
                if (auto* s = com_get<D3D9Surface>(ctx, sva)) {
                    s->rt_scale = want_sc;
                    s->width = std::max(1u, t->width >> s->level);
                    s->height = std::max(1u, t->height >> s->level);
                    s->pitch = calc_surface_pitch(s->width, s->format);
                }
            }
        }
        std::fprintf(stderr, "[scarborough VK] Rebuilt %zu scaled post-process RTs (DoF=%ux, ShadowBlur=%ux)\n",
                     scaled_rt_textures.size(), dof_sc, shb_sc);
    }

    // ---- Native Vulkan 1.3 2D UI Overlay (Bayonetta Gothic-Gold Submenu, Zero ImGui) ----

    bool ensure_native_ui_vk(VkCommandBuffer cmd, VkFormat target_fmt) {
        if (!ui_vk_init) {
            ui_vk_init = true;

            // 1. Upload the menu atlas
            NativeFontAtlas atlas = mods_get_font_atlas();
            if (atlas.width == 0 || atlas.height == 0 || !atlas.pixels) return false;

            VkImageCreateInfo ici{}; ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = { atlas.width, atlas.height, 1 };
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(device, &ici, nullptr, &ui_font_img.image) != VK_SUCCESS) return false;

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, ui_font_img.image, &req);
            ui_font_img.alloc = allocator.alloc(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
            if (!ui_font_img.alloc.valid() ||
                vkBindImageMemory(device, ui_font_img.image, ui_font_img.alloc.memory, ui_font_img.alloc.offset) != VK_SUCCESS) {
                return false;
            }
            ui_font_img.vk_fmt = VK_FORMAT_R8G8B8A8_UNORM;
            ui_font_img.width = atlas.width;
            ui_font_img.height = atlas.height;
            ui_font_img.mip_levels = 1;
            ui_font_img.array_layers = 1;
            ui_font_img.cur_layout = VK_IMAGE_LAYOUT_UNDEFINED;

            VkImageViewCreateInfo ivci{}; ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            ivci.image = ui_font_img.image;
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
            ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            if (vkCreateImageView(device, &ivci, nullptr, &ui_font_img.sample_view) != VK_SUCCESS) return false;

            size_t px_bytes = static_cast<size_t>(atlas.width) * atlas.height * 4;
            auto sl = alloc_staging(px_bytes, 16);
            if (!sl.ptr) return false;
            std::memcpy(sl.ptr, atlas.pixels, px_bytes);
            transition_image(cmd, ui_font_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy bic{};
            bic.bufferOffset = sl.offset;
            bic.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            bic.imageExtent = { atlas.width, atlas.height, 1 };
            vkCmdCopyBufferToImage(cmd, sl.buf, ui_font_img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
            transition_image(cmd, ui_font_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

            // 2. Linear atlas sampler
            VkSamplerCreateInfo sci{}; sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
            sci.magFilter = VK_FILTER_LINEAR;
            sci.minFilter = VK_FILTER_LINEAR;
            sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            vkCreateSampler(device, &sci, nullptr, &ui_font_sampler);

            // 3. Descriptor set layout + pool + set (binding 0 = combined image sampler u_font)
            VkDescriptorSetLayoutBinding b0{};
            b0.binding = 0;
            b0.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            b0.descriptorCount = 1;
            b0.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            VkDescriptorSetLayoutCreateInfo dlci{}; dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            dlci.bindingCount = 1;
            dlci.pBindings = &b0;
            vkCreateDescriptorSetLayout(device, &dlci, nullptr, &ui_desc_layout);

            VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 + MAX_FRAMES };
            VkDescriptorPoolCreateInfo dpci{}; dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            dpci.maxSets = 1 + MAX_FRAMES;
            dpci.poolSizeCount = 1;
            dpci.pPoolSizes = &ps;
            vkCreateDescriptorPool(device, &dpci, nullptr, &ui_desc_pool);

            VkDescriptorSetAllocateInfo dsai{}; dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            dsai.descriptorPool = ui_desc_pool;
            dsai.descriptorSetCount = 1;
            dsai.pSetLayouts = &ui_desc_layout;
            vkAllocateDescriptorSets(device, &dsai, &ui_desc_set);
            for (auto& set : ui_picture_sets) vkAllocateDescriptorSets(device, &dsai, &set);

            VkDescriptorImageInfo dii{ ui_font_sampler, ui_font_img.sample_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkWriteDescriptorSet wds{}; wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds.dstSet = ui_desc_set;
            wds.dstBinding = 0;
            wds.descriptorCount = 1;
            wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wds.pImageInfo = &dii;
            vkUpdateDescriptorSets(device, 1, &wds, 0, nullptr);

            VkPipelineLayoutCreateInfo plci{}; plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            plci.setLayoutCount = 1;
            plci.pSetLayouts = &ui_desc_layout;
            vkCreatePipelineLayout(device, &plci, nullptr, &ui_pipe_layout);

            // 4. Compile tiny GLSL 450 shaders via shaderc
            static const char* kUiVsGlsl = R"GLSL(
#version 450
layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in vec4 in_col;
layout(location = 3) in uint in_tex;
layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_col;
layout(location = 2) flat out uint v_tex;
void main() {
    gl_Position = vec4(in_pos, 0.0, 1.0);
    v_uv = in_uv;
    v_col = in_col;
    v_tex = in_tex;
}
)GLSL";
            static const char* kUiFsGlsl = R"GLSL(
#version 450
layout(set = 0, binding = 0) uniform sampler2D u_font;
layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_col;
layout(location = 2) flat in uint v_tex;
layout(location = 0) out vec4 out_col;
void main() {
    // Premultiplied alpha: bit 0 = textured, bit 1 = additive, bit 2 = the finished 16-bit picture, dithered to 8 bits
    if ((v_tex & 4u) != 0u) {
        // Noise of half an 8-bit step either way, so exact 8-bit colours come out unchanged
        float n = fract(52.9829189 * fract(dot(floor(gl_FragCoord.xy), vec2(0.06711056, 0.00583715))));
        out_col = vec4(texture(u_font, v_uv).rgb + (n - 0.5) / 255.0, 1.0);
        return;
    }
    vec4 t = (v_tex & 1u) != 0u ? texture(u_font, v_uv) : vec4(1.0);
    out_col = vec4(t.rgb * v_col.rgb, (v_tex & 2u) != 0u ? 0.0 : t.a) * v_col.a;
}
)GLSL";
            shaderc::Compiler compiler;
            shaderc::CompileOptions opts;
            opts.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
            opts.SetOptimizationLevel(shaderc_optimization_level_performance);
            auto vs_res = compiler.CompileGlslToSpv(kUiVsGlsl, shaderc_glsl_vertex_shader, "native_ui.vert", opts);
            auto fs_res = compiler.CompileGlslToSpv(kUiFsGlsl, shaderc_glsl_fragment_shader, "native_ui.frag", opts);
            if (vs_res.GetCompilationStatus() != shaderc_compilation_status_success ||
                fs_res.GetCompilationStatus() != shaderc_compilation_status_success) {
                std::fprintf(stderr, "[scarborough VK] Native UI shader compile error: %s / %s\n",
                             vs_res.GetErrorMessage().c_str(), fs_res.GetErrorMessage().c_str());
                return false;
            }
            std::vector<uint32_t> vs_spv(vs_res.cbegin(), vs_res.cend());
            std::vector<uint32_t> fs_spv(fs_res.cbegin(), fs_res.cend());
            VkShaderModuleCreateInfo smci{}; smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            smci.codeSize = vs_spv.size() * sizeof(uint32_t);
            smci.pCode = vs_spv.data();
            vkCreateShaderModule(device, &smci, nullptr, &ui_vs_mod);
            smci.codeSize = fs_spv.size() * sizeof(uint32_t);
            smci.pCode = fs_spv.data();
            vkCreateShaderModule(device, &smci, nullptr, &ui_fs_mod);
        }

        if (!ui_vs_mod || !ui_fs_mod || !ui_desc_set || !ui_pipe_layout) return false;
        if (ui_pipeline && ui_pipeline_fmt == target_fmt) return true;

        if (ui_pipeline) {
            VkPipeline oldp = ui_pipeline;
            enqueue_delete([this, oldp]() { vkDestroyPipeline(device, oldp, nullptr); });
            ui_pipeline = VK_NULL_HANDLE;
        }

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = ui_vs_mod;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = ui_fs_mod;
        stages[1].pName = "main";

        VkVertexInputBindingDescription vbind{ 0, sizeof(NativeUiVertex), VK_VERTEX_INPUT_RATE_VERTEX };
        VkVertexInputAttributeDescription vattrs[4]{};
        vattrs[0] = { 0, 0, VK_FORMAT_R32G32_SFLOAT,    static_cast<uint32_t>(offsetof(NativeUiVertex, x)) };
        vattrs[1] = { 1, 0, VK_FORMAT_R32G32_SFLOAT,    static_cast<uint32_t>(offsetof(NativeUiVertex, u)) };
        vattrs[2] = { 2, 0, VK_FORMAT_R8G8B8A8_UNORM,   static_cast<uint32_t>(offsetof(NativeUiVertex, rgba)) };
        vattrs[3] = { 3, 0, VK_FORMAT_R32_UINT,         static_cast<uint32_t>(offsetof(NativeUiVertex, flags)) };

        VkPipelineVertexInputStateCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vi.vertexBindingDescriptionCount = 1;
        vi.pVertexBindingDescriptions = &vbind;
        vi.vertexAttributeDescriptionCount = 4;
        vi.pVertexAttributeDescriptions = vattrs;

        VkPipelineInputAssemblyStateCreateInfo ia{}; ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkPipelineViewportStateCreateInfo vp{}; vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1;
        vp.scissorCount = 1;

        VkPipelineRasterizationStateCreateInfo rs{}; rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
        rs.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo ms{}; ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        VkPipelineColorBlendAttachmentState cba{};
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cba.colorBlendOp = VK_BLEND_OP_ADD;
        cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

        VkPipelineColorBlendStateCreateInfo cb{}; cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1;
        cb.pAttachments = &cba;

        VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dyn{}; dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dyn.dynamicStateCount = 2;
        dyn.pDynamicStates = dyn_states;

        VkPipelineRenderingCreateInfo rci{}; rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &target_fmt;

        VkGraphicsPipelineCreateInfo gpci{}; gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gpci.pNext = &rci;
        gpci.stageCount = 2;
        gpci.pStages = stages;
        gpci.pVertexInputState = &vi;
        gpci.pInputAssemblyState = &ia;
        gpci.pViewportState = &vp;
        gpci.pRasterizationState = &rs;
        gpci.pMultisampleState = &ms;
        gpci.pColorBlendState = &cb;
        gpci.pDynamicState = &dyn;
        gpci.layout = ui_pipe_layout;

        if (vkCreateGraphicsPipelines(device, pipeline_cache, 1, &gpci, nullptr, &ui_pipeline) != VK_SUCCESS) {
            return false;
        }
        ui_pipeline_fmt = target_fmt;
        return true;
    }

    // Draws ui_verts_scratch: the first picture_verts with picture_set, the rest with the menu atlas.
    // The target must be in COLOR_ATTACHMENT_OPTIMAL and ensure_native_ui_vk done for its format.
    bool draw_ui_verts(VkCommandBuffer cmd, VkImageView view, uint32_t w, uint32_t h,
                       VkDescriptorSet picture_set = VK_NULL_HANDLE, uint32_t picture_verts = 0) {
        size_t bytes = ui_verts_scratch.size() * sizeof(NativeUiVertex);
        auto sl = alloc_staging(bytes, 16);
        if (!sl.ptr) return false;
        std::memcpy(sl.ptr, ui_verts_scratch.data(), bytes);

        VkRenderingAttachmentInfo att{}; att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        att.imageView = view;
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo ri{}; ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = { { 0, 0 }, { w, h } };
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &att;

        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipeline);
        vkCmdBindVertexBuffers(cmd, 0, 1, &sl.buf, &sl.offset);

        VkViewport vp{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f };
        VkRect2D sc{ { 0, 0 }, { w, h } };
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        const uint32_t total = static_cast<uint32_t>(ui_verts_scratch.size());
        if (picture_verts) {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipe_layout, 0, 1, &picture_set, 0, nullptr);
            vkCmdDraw(cmd, picture_verts, 1, 0, 0);
        }
        if (total > picture_verts) {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ui_pipe_layout, 0, 1, &ui_desc_set, 0, nullptr);
            vkCmdDraw(cmd, total - picture_verts, 1, picture_verts, 0);
        }
        vkCmdEndRendering(cmd);

        bound_pipeline = VK_NULL_HANDLE;
        bound_desc_set = VK_NULL_HANDLE;
        return true;
    }

    void render_native_ui_overlay(VkCommandBuffer cmd, VkImageRec& target) {
        if (ui_verts_scratch.empty() || !target.image || !target.can_color_attach) return;
        if (!ensure_native_ui_vk(cmd, target.vk_fmt)) return;
        transition_image(cmd, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        draw_ui_verts(cmd, get_attach_view(target, 0, 0), target.width, target.height);
    }

    // 16-bit Colour Depth: puts the picture and the menu over it on the swapchain image, dithered down to its 8 bits.
    // False when nothing was drawn, so the caller can blit instead.
    bool draw_dithered_picture(VkCommandBuffer cmd, VkImageRec& picture, uint32_t img_idx) {
        if (!swapchain_views[img_idx] || !ensure_native_ui_vk(cmd, swapchain_fmt)) return false;
        VkDescriptorSet set = ui_picture_sets[frame_idx]; // free: ensure_recording waited for this slot
        VkDescriptorImageInfo dii{ ui_font_sampler, picture.sample_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkWriteDescriptorSet wds{}; wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds.dstSet = set;
        wds.descriptorCount = 1;
        wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wds.pImageInfo = &dii;
        vkUpdateDescriptorSets(device, 1, &wds, 0, nullptr);

        // One triangle over the whole screen
        const NativeUiVertex full[3] = { { -1, -1, 0, 0, 0xffffffffu, kUiDither },
                                         {  3, -1, 2, 0, 0xffffffffu, kUiDither },
                                         { -1,  3, 0, 2, 0xffffffffu, kUiDither } };
        ui_verts_scratch.insert(ui_verts_scratch.begin(), std::begin(full), std::end(full));
        transition_image(cmd, picture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        transition_raw_image(cmd, swapchain_images[img_idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (!draw_ui_verts(cmd, swapchain_views[img_idx], swapchain_extent.width, swapchain_extent.height, set, 3)) {
            ui_verts_scratch.erase(ui_verts_scratch.begin(), ui_verts_scratch.begin() + 3);
            return false;
        }
        transition_raw_image(cmd, swapchain_images[img_idx], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        return true;
    }

    void present_frame(CpuCtx* ctx) {
        ++frame_count;
        if (frame_count == 1 || (frame_count % 300) == 0) {
            static uint64_t last_ns = 0;
            uint64_t now_ns = SDL_GetTicksNS();
            double fps = (last_ns && now_ns > last_ns) ? (300.0 * 1e9 / static_cast<double>(now_ns - last_ns)) : 0.0;
            last_ns = now_ns;
            std::fprintf(stderr, "[scarborough VK] Present frame #%u (draw_calls=%u, pipelines=%zu, %.1f fps)\n",
                         frame_count, draw_calls, pipeline_cache_map.size(), fps);
            // Saving can take longer than a frame, so doing it here every 1500 frames was a stutter every 25 seconds (#118)
            static uint32_t saved = 0;
            const uint32_t made = pipelines_made;
            if ((frame_count == 300 || (frame_count % 1500) == 0) && made != saved) {
                saved = made;
                std::lock_guard<std::mutex> lk(job_mtx);
                jobs.push_back([this]() { save_pipeline_cache(); });
                job_cv.notify_one();
            }
        }
        if (!vk_ready) { draw_calls = 0; return; }
        gpu_prof_report();

        // Run Scarborough per-frame mods BEFORE taking cmd_mtx
        // (so guest camera calls never risk re-entering cmd_mtx)
        mods_on_frame(ctx, width, height);

        std::lock_guard<std::mutex> lk(cmd_mtx);
        swap_in_optimized_pipelines();
        // Check if window resized
        int win_w = 0, win_h = 0;
        if (g_main_sdl_window) SDL_GetWindowSizeInPixels(g_main_sdl_window, &win_w, &win_h);
        if (win_w <= 0 || win_h <= 0) { draw_calls = 0; return; } // minimized

        FrameData& f = frames[frame_idx];
        VkCommandBuffer cmd = ensure_recording();
        end_render_pass();
        draw_calls = 0; // after the last pass, which the GPU time sample still counts

        if (mods_consume_dof_dirty()) {
            rebuild_scaled_rts(ctx, height);
        }

        bool vsync_changed = mods_consume_vsync_dirty();
        if (!swapchain || vsync_changed || static_cast<uint32_t>(win_w) != swapchain_extent.width || static_cast<uint32_t>(win_h) != swapchain_extent.height) {
            vkDeviceWaitIdle(device);
            if (!create_swapchain()) return;
        }

        uint32_t img_idx = 0;
        VkResult acq = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, f.image_available, VK_NULL_HANDLE, &img_idx);
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
            vkDeviceWaitIdle(device);
            if (!create_swapchain()) return;
            acq = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, f.image_available, VK_NULL_HANDLE, &img_idx);
        }
        if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
            // Abort empty frame cleanly
            gpu_prof_end(cmd);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si{}; si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            vkQueueSubmit(gfx_queue, 1, &si, f.in_flight);
            f.submitted_serial = submit_serial.fetch_add(1, std::memory_order_acq_rel) + 1;
            f.recording = false;
            frame_idx = (frame_idx + 1) % MAX_FRAMES;
            return;
        }

        VkImage sc_img = swapchain_images[img_idx];
        auto* bb = backbuffer_va ? com_get<D3D9Surface>(ctx, backbuffer_va) : nullptr;
        VkImageRec* bb_rec = bb ? get_surface_image(bb) : nullptr;

        if (bb_rec && bb_rec->image && bb_rec->cur_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            // Composite embedded Scarborough Options tab onto the backbuffer
            mods_build_ui_vertices(bb_rec->width, bb_rec->height, ui_verts_scratch);
            if (!color16 || !draw_dithered_picture(cmd, *bb_rec, img_idx)) {
                render_native_ui_overlay(cmd, *bb_rec);

                transition_image(cmd, *bb_rec, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                transition_raw_image(cmd, sc_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

                VkImageBlit blit{};
                blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                blit.srcOffsets[0] = { 0, 0, 0 };
                blit.srcOffsets[1] = { static_cast<int32_t>(bb_rec->width), static_cast<int32_t>(bb_rec->height), 1 };
                blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                blit.dstOffsets[0] = { 0, 0, 0 };
                blit.dstOffsets[1] = { static_cast<int32_t>(swapchain_extent.width), static_cast<int32_t>(swapchain_extent.height), 1 };
                vkCmdBlitImage(cmd, bb_rec->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
                transition_raw_image(cmd, sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            }
        } else {
            transition_raw_image(cmd, sc_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue black{};
            VkImageSubresourceRange rng{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(cmd, sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
            transition_raw_image(cmd, sc_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        }

        gpu_prof_end(cmd);
        vkEndCommandBuffer(cmd);
        f.recording = false;

        VkSemaphore render_done = swapchain_render_finished[img_idx];
        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si{}; si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &f.image_available;
        si.pWaitDstStageMask = &wait_stage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &render_done;
        vkQueueSubmit(gfx_queue, 1, &si, f.in_flight);
        f.submitted_serial = submit_serial.fetch_add(1, std::memory_order_acq_rel) + 1;

        static const bool g_dump_frames = (std::getenv("SCARBOROUGH_DUMP_FRAMES") != nullptr);
        bool want_dump = (frame_count == 2800 || frame_count == 3100 || frame_count == 3400 ||
                          frame_count == 3700 || frame_count == 4000 || frame_count == 4300);
        if (g_dump_frames && want_dump && bb_rec) {
            vkQueueWaitIdle(gfx_queue);
            dump_backbuffer_ppm(bb_rec);
        }

        VkPresentInfoKHR pi{}; pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &render_done;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swapchain;
        pi.pImageIndices = &img_idx;
        VkResult pres = vkQueuePresentKHR(gfx_queue, &pi);
        if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
            vkDeviceWaitIdle(device);
            create_swapchain();
        }

        frame_idx = (frame_idx + 1) % MAX_FRAMES;
    }
};

// ---------------- Global VTable Addresses ----------------

uint32_t g_vt_d3d9ex = 0;
uint32_t g_vt_dev9ex = 0;
uint32_t g_vt_tex = 0;
uint32_t g_vt_cubetex = 0;
uint32_t g_vt_surf = 0;
uint32_t g_vt_vb = 0;
uint32_t g_vt_ib = 0;
uint32_t g_vt_vdecl = 0;
uint32_t g_vt_vs = 0;
uint32_t g_vt_ps = 0;
uint32_t g_vt_query = 0;
uint32_t g_vt_stateblock = 0;

// Active device pointer for adapter info queries
D3D9Device* g_primary_dev = nullptr;

template <uint32_t ArgBytes, uint32_t RetVal = 0>
void d3d_ok(CpuCtx* ctx) { ret_stdcall(ctx, ArgBytes, RetVal); }

// ---------------- COM Reference Counting & Destruction ----------------

void destroy_surface_final(D3D9Surface* s) {
    if (!s) return;
    if (s->dev && !s->parent_tex) {
        s->dev->enqueue_destroy_image(std::move(s->own_img));
    }
    if (s->sysmem_va) get_memory().heap_free(s->sysmem_va);
    if (s->self_va) com_destroy_object(s->self_va);
    delete s;
}

uint32_t tex_addref_raw(D3D9Texture* t) {
    if (!t) return 1;
    return t->refcount.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t tex_release_raw(CpuCtx* ctx, D3D9Texture* t) {
    if (!t) return 0;
    uint32_t prev = t->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev > 1) return prev - 1;
    // Destroy child surfaces first
    for (uint32_t sva : t->level_surfaces) {
        if (!sva) continue;
        if (auto* s = com_get<D3D9Surface>(ctx, sva)) destroy_surface_final(s);
    }
    for (int f = 0; f < 6; ++f) {
        for (uint32_t sva : t->cube_surfaces[f]) {
            if (!sva) continue;
            if (auto* s = com_get<D3D9Surface>(ctx, sva)) destroy_surface_final(s);
        }
    }
    if (t->dev) {
        if (t->is_dof_rt || t->is_shadow_filter_rt) {
            std::lock_guard<std::mutex> slk(t->dev->scaled_rt_mtx);
            auto& v = t->dev->scaled_rt_textures;
            v.erase(std::remove(v.begin(), v.end(), t), v.end());
        }
        t->dev->enqueue_destroy_image(std::move(t->img));
    }
    if (t->self_va) com_destroy_object(t->self_va);
    delete t;
    return 0;
}

uint32_t surf_addref_raw(D3D9Surface* s) {
    if (!s) return 1;
    if (s->parent_tex) return tex_addref_raw(s->parent_tex);
    return s->refcount.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t surf_release_raw(CpuCtx* ctx, D3D9Surface* s) {
    if (!s) return 0;
    if (s->parent_tex) return tex_release_raw(ctx, s->parent_tex);
    uint32_t prev = s->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev > 1) return prev - 1;
    destroy_surface_final(s);
    return 0;
}

uint32_t buf_addref_raw(D3D9Buffer* b) {
    if (!b) return 1;
    return b->refcount.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t buf_release_raw(D3D9Buffer* b) {
    if (!b) return 0;
    uint32_t prev = b->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev > 1) return prev - 1;
    if (b->dev) b->dev->enqueue_destroy_buffer(b->vk_buf, b->alloc);
    if (b->guest_mem_va) get_memory().heap_free(b->guest_mem_va);
    if (b->self_va) com_destroy_object(b->self_va);
    delete b;
    return 0;
}

void surf_AddRef(CpuCtx* ctx)  { ret_stdcall(ctx, 4, surf_addref_raw(com_get<D3D9Surface>(ctx, arg32(ctx, 0)))); }
void surf_Release(CpuCtx* ctx) { ret_stdcall(ctx, 4, surf_release_raw(ctx, com_get<D3D9Surface>(ctx, arg32(ctx, 0)))); }
void tex_AddRef(CpuCtx* ctx)   { ret_stdcall(ctx, 4, tex_addref_raw(com_get<D3D9Texture>(ctx, arg32(ctx, 0)))); }
void tex_Release(CpuCtx* ctx)  { ret_stdcall(ctx, 4, tex_release_raw(ctx, com_get<D3D9Texture>(ctx, arg32(ctx, 0)))); }
void buf_AddRef(CpuCtx* ctx)   { ret_stdcall(ctx, 4, buf_addref_raw(com_get<D3D9Buffer>(ctx, arg32(ctx, 0)))); }
void buf_Release(CpuCtx* ctx)  { ret_stdcall(ctx, 4, buf_release_raw(com_get<D3D9Buffer>(ctx, arg32(ctx, 0)))); }

void vdecl_AddRef(CpuCtx* ctx) {
    auto* v = com_get<D3D9VertexDecl>(ctx, arg32(ctx, 0));
    ret_stdcall(ctx, 4, v ? (v->refcount.fetch_add(1, std::memory_order_relaxed) + 1) : 1u);
}
void vdecl_Release(CpuCtx* ctx) {
    auto* v = com_get<D3D9VertexDecl>(ctx, arg32(ctx, 0));
    if (!v) { ret_stdcall(ctx, 4, 0); return; }
    uint32_t prev = v->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1) {
        if (v->self_va) com_destroy_object(v->self_va);
        delete v;
        ret_stdcall(ctx, 4, 0);
    } else {
        ret_stdcall(ctx, 4, prev - 1);
    }
}

void shader_AddRef(CpuCtx* ctx) {
    auto* sh = com_get<D3D9Shader>(ctx, arg32(ctx, 0));
    ret_stdcall(ctx, 4, sh ? (sh->refcount.fetch_add(1, std::memory_order_relaxed) + 1) : 1u);
}
void shader_Release(CpuCtx* ctx) {
    auto* sh = com_get<D3D9Shader>(ctx, arg32(ctx, 0));
    if (!sh) { ret_stdcall(ctx, 4, 0); return; }
    uint32_t prev = sh->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1) {
        if (sh->dev && sh->vk_module) {
            VkDevice vkdev = sh->dev->device;
            VkShaderModule mod = sh->vk_module;
            sh->dev->enqueue_delete([vkdev, mod]() { vkDestroyShaderModule(vkdev, mod, nullptr); });
        }
        if (sh->self_va) com_destroy_object(sh->self_va);
        delete sh;
        ret_stdcall(ctx, 4, 0);
    } else {
        ret_stdcall(ctx, 4, prev - 1);
    }
}

void query_AddRef(CpuCtx* ctx) {
    auto* q = com_get<D3D9Query>(ctx, arg32(ctx, 0));
    ret_stdcall(ctx, 4, q ? (q->refcount.fetch_add(1, std::memory_order_relaxed) + 1) : 1u);
}
void query_Release(CpuCtx* ctx) {
    auto* q = com_get<D3D9Query>(ctx, arg32(ctx, 0));
    if (!q) { ret_stdcall(ctx, 4, 0); return; }
    uint32_t prev = q->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1) {
        if (q->self_va) com_destroy_object(q->self_va);
        delete q;
        ret_stdcall(ctx, 4, 0);
    } else {
        ret_stdcall(ctx, 4, prev - 1);
    }
}

void sb_AddRef(CpuCtx* ctx) {
    auto* sb = com_get<D3D9StateBlock>(ctx, arg32(ctx, 0));
    ret_stdcall(ctx, 4, sb ? (sb->refcount.fetch_add(1, std::memory_order_relaxed) + 1) : 1u);
}
void sb_Release(CpuCtx* ctx) {
    auto* sb = com_get<D3D9StateBlock>(ctx, arg32(ctx, 0));
    if (!sb) { ret_stdcall(ctx, 4, 0); return; }
    uint32_t prev = sb->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1) {
        if (sb->self_va) com_destroy_object(sb->self_va);
        delete sb;
        ret_stdcall(ctx, 4, 0);
    } else {
        ret_stdcall(ctx, 4, prev - 1);
    }
}

// Binding slot helpers (keep bound resources alive while bound on D3D9Device!)
void replace_surf_binding(CpuCtx* ctx, uint32_t& slot, uint32_t new_va) {
    if (slot == new_va) return;
    if (new_va) surf_addref_raw(com_get<D3D9Surface>(ctx, new_va));
    uint32_t old = slot;
    slot = new_va;
    if (old) surf_release_raw(ctx, com_get<D3D9Surface>(ctx, old));
}
void replace_tex_binding(CpuCtx* ctx, uint32_t& slot, uint32_t new_va) {
    if (slot == new_va) return;
    if (new_va) tex_addref_raw(com_get<D3D9Texture>(ctx, new_va));
    uint32_t old = slot;
    slot = new_va;
    if (old) tex_release_raw(ctx, com_get<D3D9Texture>(ctx, old));
}
void replace_buf_binding(CpuCtx* ctx, uint32_t& slot, uint32_t new_va) {
    if (slot == new_va) return;
    if (new_va) buf_addref_raw(com_get<D3D9Buffer>(ctx, new_va));
    uint32_t old = slot;
    slot = new_va;
    if (old) buf_release_raw(com_get<D3D9Buffer>(ctx, old));
}
void replace_shader_binding(CpuCtx* ctx, uint32_t& slot, uint32_t new_va) {
    if (slot == new_va) return;
    if (new_va) {
        if (auto* sh = com_get<D3D9Shader>(ctx, new_va)) sh->refcount.fetch_add(1, std::memory_order_relaxed);
    }
    uint32_t old = slot;
    slot = new_va;
    if (old) {
        if (auto* sh = com_get<D3D9Shader>(ctx, old)) {
            if (sh->refcount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                if (sh->dev && sh->vk_module) {
                    VkDevice vkdev = sh->dev->device;
                    VkShaderModule mod = sh->vk_module;
                    sh->dev->enqueue_delete([vkdev, mod]() { vkDestroyShaderModule(vkdev, mod, nullptr); });
                }
                if (sh->self_va) com_destroy_object(sh->self_va);
                delete sh;
            }
        }
    }
}
void replace_vdecl_binding(CpuCtx* ctx, uint32_t& slot, uint32_t new_va) {
    if (slot == new_va) return;
    if (new_va) {
        if (auto* v = com_get<D3D9VertexDecl>(ctx, new_va)) v->refcount.fetch_add(1, std::memory_order_relaxed);
    }
    uint32_t old = slot;
    slot = new_va;
    if (old) {
        if (auto* v = com_get<D3D9VertexDecl>(ctx, old)) {
            if (v->refcount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                if (v->self_va) com_destroy_object(v->self_va);
                delete v;
            }
        }
    }
}

// ---------------- Surface Helpers & Methods ----------------

uint32_t make_surface_obj(D3D9Device* dev, uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage,
                          bool is_bb, bool is_ds, D3D9Texture* parent_tex = nullptr, uint32_t parent_va = 0,
                          uint32_t level = 0, uint32_t face = 0, uint32_t samples = 1) {
    auto* s = new D3D9Surface();
    s->dev = dev;
    s->samples = samples;
    s->parent_tex = parent_tex;
    s->width = std::max(1u, w);
    s->height = std::max(1u, h);
    if (parent_tex) {
        s->orig_width = std::max(1u, parent_tex->orig_width >> level);
        s->orig_height = std::max(1u, parent_tex->orig_height >> level);
        s->rt_scale = parent_tex->rt_scale;
        s->is_dof_rt = parent_tex->is_dof_rt;
        s->is_shadow_filter_rt = parent_tex->is_shadow_filter_rt;
    } else {
        s->orig_width = s->width;
        s->orig_height = s->height;
        s->rt_scale = 1;
    }
    s->format = fmt;
    s->usage = usage;
    s->is_backbuffer = is_bb;
    s->is_depth = is_ds || is_d3d_depth_fmt(fmt);
    s->parent_tex_va = parent_va;
    s->level = level;
    s->face = face;
    s->pitch = calc_surface_pitch(s->width, fmt);
    s->self_va = com_create_object(g_vt_surf, s);
    return s->self_va;
}

void stage_surface_upload(CpuCtx* ctx, D3D9Surface* s) {
    if (!s || !s->sysmem_va || !s->parent_tex) return;
    auto* t = s->parent_tex;
    uint32_t sz = calc_surface_bytes(s->width, s->height, s->format);
    std::lock_guard<std::mutex> lk(t->mtx);
    uint32_t f = s->face < 6 ? s->face : 0;
    if (s->level >= t->mips[f].size()) t->mips[f].resize(s->level + 1);
    auto& m = t->mips[f][s->level];
    m.width = s->width;
    m.height = s->height;
    m.bytes.resize(sz);
    std::memcpy(m.bytes.data(), ctx->mem + s->sysmem_va, sz);
    m.dirty = true;
    t->dirty = true;
}

void surf_GetDesc(CpuCtx* ctx) {
    auto* s = com_get<D3D9Surface>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (s && out) {
        wr32(ctx->mem, out + 0,  s->format);
        wr32(ctx->mem, out + 4,  1); // D3DRTYPE_SURFACE
        wr32(ctx->mem, out + 8,  s->usage);
        wr32(ctx->mem, out + 12, 0);
        wr32(ctx->mem, out + 16, 0);
        wr32(ctx->mem, out + 20, 0);
        wr32(ctx->mem, out + 24, s->orig_width);
        wr32(ctx->mem, out + 28, s->orig_height);
    }
    ret_stdcall(ctx, 8, 0);
}

void ensure_surface_sysmem(CpuCtx* ctx, D3D9Surface* s) {
    if (!s || s->sysmem_va) return;
    uint32_t sz = calc_surface_bytes(s->width, s->height, s->format);
    s->sysmem_va = get_memory().heap_alloc(std::max(sz, 64u), 16, true);
    if (s->sysmem_va && s->parent_tex) {
        auto* t = s->parent_tex;
        std::lock_guard<std::mutex> lk(t->mtx);
        uint32_t f = s->face < 6 ? s->face : 0;
        if (s->level < t->mips[f].size() && !t->mips[f][s->level].bytes.empty()) {
            const auto& src = t->mips[f][s->level].bytes;
            std::memcpy(ctx->mem + s->sysmem_va, src.data(), std::min<size_t>(sz, src.size()));
        }
    }
}

void surf_LockRect(CpuCtx* ctx) {
    auto* s = com_get<D3D9Surface>(ctx, arg32(ctx, 0));
    uint32_t lr_va = arg32(ctx, 1);
    uint32_t rect_va = arg32(ctx, 2);
    if (s && lr_va) {
        ensure_surface_sysmem(ctx, s);
        uint32_t off = 0;
        if (rect_va) {
            uint32_t left = rd32(ctx->mem, rect_va + 0);
            uint32_t top  = rd32(ctx->mem, rect_va + 4);
            off = top * s->pitch + left * bytes_per_pixel(s->format);
        }
        wr32(ctx->mem, lr_va + 0, s->pitch);
        wr32(ctx->mem, lr_va + 4, s->sysmem_va + off);
    }
    ret_stdcall(ctx, 16, 0);
}

void surf_UnlockRect(CpuCtx* ctx) {
    auto* s = com_get<D3D9Surface>(ctx, arg32(ctx, 0));
    stage_surface_upload(ctx, s);
    ret_stdcall(ctx, 4, 0);
}

// ---------------- Texture Methods ----------------

void tex_GetLevelCount(CpuCtx* ctx) {
    auto* t = com_get<D3D9Texture>(ctx, arg32(ctx, 0));
    ret_stdcall(ctx, 4, t ? t->levels : 1u);
}

void tex_GetLevelDesc(CpuCtx* ctx) {
    auto* t = com_get<D3D9Texture>(ctx, arg32(ctx, 0));
    uint32_t lvl = arg32(ctx, 1), out = arg32(ctx, 2);
    if (t && out) {
        uint32_t w = std::max(1u, t->orig_width >> lvl);
        uint32_t h = std::max(1u, t->orig_height >> lvl);
        wr32(ctx->mem, out + 0, t->format);
        wr32(ctx->mem, out + 4, 1);
        wr32(ctx->mem, out + 8, t->usage);
        wr32(ctx->mem, out + 12, t->pool);
        wr32(ctx->mem, out + 16, 0);
        wr32(ctx->mem, out + 20, 0);
        wr32(ctx->mem, out + 24, w);
        wr32(ctx->mem, out + 28, h);
    }
    ret_stdcall(ctx, 12, 0);
}

uint32_t tex_ensure_surface(D3D9Texture* t, uint32_t self_va, uint32_t lvl) {
    if (lvl >= t->level_surfaces.size()) t->level_surfaces.resize(lvl + 1, 0);
    if (!t->level_surfaces[lvl]) {
        t->level_surfaces[lvl] = make_surface_obj(t->dev, std::max(1u, t->width >> lvl), std::max(1u, t->height >> lvl),
                                                  t->format, t->usage, false, is_d3d_depth_fmt(t->format), t, self_va, lvl, 0);
    }
    return t->level_surfaces[lvl];
}

uint32_t cubetex_ensure_surface(D3D9Texture* t, uint32_t self_va, uint32_t face, uint32_t lvl) {
    uint32_t f = face < 6 ? face : 0;
    if (lvl >= t->cube_surfaces[f].size()) t->cube_surfaces[f].resize(lvl + 1, 0);
    if (!t->cube_surfaces[f][lvl]) {
        uint32_t w = std::max(1u, t->width >> lvl);
        t->cube_surfaces[f][lvl] = make_surface_obj(t->dev, w, w, t->format, t->usage, false, false, t, self_va, lvl, f);
    }
    return t->cube_surfaces[f][lvl];
}

void tex_GetSurfaceLevel(CpuCtx* ctx) {
    uint32_t self = arg32(ctx, 0);
    auto* t = com_get<D3D9Texture>(ctx, self);
    uint32_t lvl = arg32(ctx, 1), out = arg32(ctx, 2);
    if (t && out) {
        uint32_t sva = tex_ensure_surface(t, self, lvl);
        tex_addref_raw(t); // COM getter adds a reference (released via surf->Release())
        wr32(ctx->mem, out, sva);
    }
    ret_stdcall(ctx, 12, 0);
}

void tex_LockRect(CpuCtx* ctx) {
    uint32_t self = arg32(ctx, 0);
    auto* t = com_get<D3D9Texture>(ctx, self);
    uint32_t lvl = arg32(ctx, 1), lr_va = arg32(ctx, 2), rect_va = arg32(ctx, 3);
    if (t && lr_va) {
        uint32_t sva = tex_ensure_surface(t, self, lvl);
        auto* s = com_get<D3D9Surface>(ctx, sva);
        ensure_surface_sysmem(ctx, s);
        uint32_t off = 0;
        if (rect_va) {
            uint32_t left = rd32(ctx->mem, rect_va + 0);
            uint32_t top  = rd32(ctx->mem, rect_va + 4);
            off = top * s->pitch + left * bytes_per_pixel(s->format);
        }
        wr32(ctx->mem, lr_va + 0, s->pitch);
        wr32(ctx->mem, lr_va + 4, s->sysmem_va + off);
    }
    ret_stdcall(ctx, 20, 0);
}

void tex_UnlockRect(CpuCtx* ctx) {
    auto* t = com_get<D3D9Texture>(ctx, arg32(ctx, 0));
    uint32_t lvl = arg32(ctx, 1);
    if (t && lvl < t->level_surfaces.size() && t->level_surfaces[lvl]) {
        stage_surface_upload(ctx, com_get<D3D9Surface>(ctx, t->level_surfaces[lvl]));
    }
    ret_stdcall(ctx, 8, 0);
}

void cubetex_GetCubeMapSurface(CpuCtx* ctx) {
    uint32_t self = arg32(ctx, 0);
    auto* t = com_get<D3D9Texture>(ctx, self);
    uint32_t face = arg32(ctx, 1), lvl = arg32(ctx, 2), out = arg32(ctx, 3);
    if (t && out) {
        uint32_t sva = cubetex_ensure_surface(t, self, face, lvl);
        tex_addref_raw(t);
        wr32(ctx->mem, out, sva);
    }
    ret_stdcall(ctx, 16, 0);
}

void cubetex_LockRect(CpuCtx* ctx) {
    uint32_t self = arg32(ctx, 0);
    auto* t = com_get<D3D9Texture>(ctx, self);
    uint32_t face = arg32(ctx, 1), lvl = arg32(ctx, 2), lr = arg32(ctx, 3);
    if (t && lr) {
        uint32_t sva = cubetex_ensure_surface(t, self, face, lvl);
        auto* s = com_get<D3D9Surface>(ctx, sva);
        ensure_surface_sysmem(ctx, s);
        wr32(ctx->mem, lr + 0, s->pitch);
        wr32(ctx->mem, lr + 4, s->sysmem_va);
    }
    ret_stdcall(ctx, 24, 0);
}

void cubetex_UnlockRect(CpuCtx* ctx) {
    auto* t = com_get<D3D9Texture>(ctx, arg32(ctx, 0));
    uint32_t face = arg32(ctx, 1), lvl = arg32(ctx, 2);
    uint32_t f = face < 6 ? face : 0;
    if (t && lvl < t->cube_surfaces[f].size() && t->cube_surfaces[f][lvl]) {
        stage_surface_upload(ctx, com_get<D3D9Surface>(ctx, t->cube_surfaces[f][lvl]));
    }
    ret_stdcall(ctx, 12, 0);
}

// ---------------- VertexBuffer & IndexBuffer ----------------

void buf_Lock(CpuCtx* ctx) {
    auto* b = com_get<D3D9Buffer>(ctx, arg32(ctx, 0));
    uint32_t off = arg32(ctx, 1), sz = arg32(ctx, 2), out_va = arg32(ctx, 3);
    if (b && out_va) {
        wr32(ctx->mem, out_va, b->guest_mem_va + off);
        uint32_t end = (sz == 0) ? b->length : std::min(b->length, off + sz);
        if (!b->dirty) { b->dirty_lo = off; b->dirty_hi = end; }
        else { b->dirty_lo = std::min(b->dirty_lo, off); b->dirty_hi = std::max(b->dirty_hi, end); }
        b->dirty = true;
    }
    ret_stdcall(ctx, 20, 0);
}

void buf_Unlock(CpuCtx* ctx) {
    auto* b = com_get<D3D9Buffer>(ctx, arg32(ctx, 0));
    if (b) b->dirty = true;
    ret_stdcall(ctx, 4, 0);
}

void buf_GetDesc(CpuCtx* ctx) {
    auto* b = com_get<D3D9Buffer>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (b && out) {
        wr32(ctx->mem, out + 0, b->format);
        wr32(ctx->mem, out + 4, b->is_index ? 7 : 6);
        wr32(ctx->mem, out + 8, b->usage);
        wr32(ctx->mem, out + 12, 0);
        wr32(ctx->mem, out + 16, b->length);
        wr32(ctx->mem, out + 20, 0);
    }
    ret_stdcall(ctx, 8, 0);
}

// ---------------- IDirect3DDevice9Ex Methods ----------------

void dev_reset_common(CpuCtx* ctx, uint32_t dev_va, uint32_t pp_va) {
    auto* dev = com_get<D3D9Device>(ctx, dev_va);
    if (!dev || !pp_va) return;
    if (!dev->is_probe_device) {
        uint32_t pi = rd32(ctx->mem, pp_va + 0x34); // PresentationInterval (native Graphics > VSync)
        if (pi != g_native_present_interval) {
            g_native_present_interval = pi;
            mods_mark_vsync_dirty();
        }
    }
    uint32_t w = rd32(ctx->mem, pp_va + 0);
    uint32_t h = rd32(ctx->mem, pp_va + 4);
    if (w > 0 && h > 0 && (w != dev->width || h != dev->height)) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        dev->end_render_pass();
        dev->width = w; dev->height = h;
        dev->vp_x = 0; dev->vp_y = 0;
        dev->vp_w = static_cast<int32_t>(w); dev->vp_h = static_cast<int32_t>(h);
        dev->scissor[0] = 0; dev->scissor[1] = 0;
        dev->scissor[2] = static_cast<int32_t>(w); dev->scissor[3] = static_cast<int32_t>(h);
        if (auto* bb = com_get<D3D9Surface>(ctx, dev->backbuffer_va)) {
            dev->enqueue_destroy_image(std::move(bb->own_img));
            bb->width = w; bb->height = h;
            bb->orig_width = w; bb->orig_height = h;
            bb->pitch = calc_surface_pitch(w, bb->format);
        }
        if (auto* ds = com_get<D3D9Surface>(ctx, dev->depthbuffer_va)) {
            dev->enqueue_destroy_image(std::move(ds->own_img));
            ds->width = w; ds->height = h;
            ds->orig_width = w; ds->orig_height = h;
        }
        dev->rebuild_scaled_rts(ctx, h);
        std::fprintf(stderr, "[scarborough VK] D3D9 Reset -> %ux%u\n", w, h);
    }
}

void dev_Reset(CpuCtx* ctx)      { dev_reset_common(ctx, arg32(ctx, 0), arg32(ctx, 1)); ret_stdcall(ctx, 8, 0); }
void dev_ResetEx(CpuCtx* ctx)    { dev_reset_common(ctx, arg32(ctx, 0), arg32(ctx, 1)); ret_stdcall(ctx, 12, 0); }
void dev_BeginScene(CpuCtx* ctx) { ret_stdcall(ctx, 4, 0); }
void dev_EndScene(CpuCtx* ctx)   { ret_stdcall(ctx, 4, 0); }
void dev_Present(CpuCtx* ctx) {
    if (auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0))) dev->present_frame(ctx);
    ret_stdcall(ctx, 20, 0);
}
void dev_PresentEx(CpuCtx* ctx) {
    if (auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0))) dev->present_frame(ctx);
    ret_stdcall(ctx, 24, 0);
}

void dev_GetBackBuffer(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 4);
    if (dev && out) {
        if (dev->backbuffer_va) surf_addref_raw(com_get<D3D9Surface>(ctx, dev->backbuffer_va));
        wr32(ctx->mem, out, dev->backbuffer_va);
    }
    ret_stdcall(ctx, 20, 0);
}

void dev_GetRenderTarget(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t idx = arg32(ctx, 1), out = arg32(ctx, 2);
    if (dev && out && idx < 4) {
        if (dev->cur_rt[idx]) surf_addref_raw(com_get<D3D9Surface>(ctx, dev->cur_rt[idx]));
        wr32(ctx->mem, out, dev->cur_rt[idx]);
    }
    ret_stdcall(ctx, 12, 0);
}

void dev_SetRenderTarget(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t idx = arg32(ctx, 1), surf_va = arg32(ctx, 2);
    if (dev && idx < 4) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        replace_surf_binding(ctx, dev->cur_rt[idx], surf_va);
        if (idx == 0 && surf_va) {
            if (auto* s = com_get<D3D9Surface>(ctx, surf_va)) {
                dev->vp_x = 0; dev->vp_y = 0;
                dev->vp_w = static_cast<int32_t>(s->orig_width);
                dev->vp_h = static_cast<int32_t>(s->orig_height);
            }
        }
    }
    ret_stdcall(ctx, 12, 0);
}

void dev_GetDepthStencilSurface(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (dev && out) {
        if (dev->cur_ds) surf_addref_raw(com_get<D3D9Surface>(ctx, dev->cur_ds));
        wr32(ctx->mem, out, dev->cur_ds);
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_SetDepthStencilSurface(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    if (dev) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        replace_surf_binding(ctx, dev->cur_ds, arg32(ctx, 1));
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_CreateTexture(CpuCtx* ctx) {
    uint32_t dev_va = arg32(ctx, 0);
    uint32_t w = arg32(ctx, 1), h = arg32(ctx, 2), lvl = arg32(ctx, 3);
    uint32_t usage = arg32(ctx, 4), fmt = arg32(ctx, 5), pool = arg32(ctx, 6), out = arg32(ctx, 7);
    uint32_t tex = d3d9_helper_create_texture(ctx, dev_va, w, h, lvl, usage, fmt, pool);
    if (out) wr32(ctx->mem, out, tex);
    ret_stdcall(ctx, 36, tex ? 0u : 0x8007000Eu);
}

void dev_CreateCubeTexture(CpuCtx* ctx) {
    uint32_t dev_va = arg32(ctx, 0);
    uint32_t edge = arg32(ctx, 1), lvl = arg32(ctx, 2);
    uint32_t usage = arg32(ctx, 3), fmt = arg32(ctx, 4), pool = arg32(ctx, 5), out = arg32(ctx, 6);
    uint32_t tex = d3d9_helper_create_cube_texture(ctx, dev_va, edge, lvl, usage, fmt, pool);
    if (out) wr32(ctx->mem, out, tex);
    ret_stdcall(ctx, 32, tex ? 0u : 0x8007000Eu);
}

void dev_CreateVertexBuffer(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t len = arg32(ctx, 1), usage = arg32(ctx, 2), out = arg32(ctx, 5);
    auto* b = new D3D9Buffer();
    b->dev = dev; b->is_index = false; b->length = std::max(len, 16u); b->usage = usage;
    b->guest_mem_va = get_memory().heap_alloc(b->length, 16, true);
    b->self_va = com_create_object(g_vt_vb, b);
    if (out) wr32(ctx->mem, out, b->self_va);
    ret_stdcall(ctx, 28, 0);
}

void dev_CreateIndexBuffer(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t len = arg32(ctx, 1), usage = arg32(ctx, 2), fmt = arg32(ctx, 3), out = arg32(ctx, 5);
    auto* b = new D3D9Buffer();
    b->dev = dev; b->is_index = true; b->length = std::max(len, 16u); b->usage = usage; b->format = fmt;
    b->guest_mem_va = get_memory().heap_alloc(b->length, 16, true);
    b->self_va = com_create_object(g_vt_ib, b);
    if (out) wr32(ctx->mem, out, b->self_va);
    ret_stdcall(ctx, 28, 0);
}

void dev_CreateRenderTarget(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t w = arg32(ctx, 1), h = arg32(ctx, 2), fmt = arg32(ctx, 3), out = arg32(ctx, 7);
    uint32_t obj = make_surface_obj(dev, w, h, fmt, 1, false, false, nullptr, 0, 0, 0, arg32(ctx, 4));
    if (out) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 36, 0);
}

void dev_CreateDepthStencilSurface(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t w = arg32(ctx, 1), h = arg32(ctx, 2), fmt = arg32(ctx, 3), out = arg32(ctx, 7);
    uint32_t obj = make_surface_obj(dev, w, h, fmt, 2, false, true, nullptr, 0, 0, 0, arg32(ctx, 4));
    if (out) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 36, 0);
}

void dev_CreateOffscreenPlainSurface(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t w = arg32(ctx, 1), h = arg32(ctx, 2), fmt = arg32(ctx, 3), out = arg32(ctx, 5);
    uint32_t obj = make_surface_obj(dev, w, h, fmt, 0, false, false);
    if (out) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 28, 0);
}

void dev_CreateRenderTargetEx(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t w = arg32(ctx, 1), h = arg32(ctx, 2), fmt = arg32(ctx, 3), out = arg32(ctx, 7);
    uint32_t obj = make_surface_obj(dev, w, h, fmt, 1, false, false, nullptr, 0, 0, 0, arg32(ctx, 4));
    if (out) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 40, 0);
}

void dev_CreateDepthStencilSurfaceEx(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t w = arg32(ctx, 1), h = arg32(ctx, 2), fmt = arg32(ctx, 3), out = arg32(ctx, 7);
    uint32_t obj = make_surface_obj(dev, w, h, fmt, 2, false, true, nullptr, 0, 0, 0, arg32(ctx, 4));
    if (out) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 40, 0);
}

void dev_CreateOffscreenPlainSurfaceEx(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t w = arg32(ctx, 1), h = arg32(ctx, 2), fmt = arg32(ctx, 3), out = arg32(ctx, 5);
    uint32_t obj = make_surface_obj(dev, w, h, fmt, 0, false, false);
    if (out) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 32, 0);
}

void dev_UpdateSurface(CpuCtx* ctx) {
    auto* src = com_get<D3D9Surface>(ctx, arg32(ctx, 1));
    uint32_t srect = arg32(ctx, 2);
    auto* dst = com_get<D3D9Surface>(ctx, arg32(ctx, 3));
    uint32_t dpt = arg32(ctx, 4);
    if (src && dst && src->sysmem_va) {
        uint32_t dst_sz = calc_surface_bytes(dst->width, dst->height, dst->format);
        uint32_t src_sz = calc_surface_bytes(src->width, src->height, src->format);
        if (!dst->sysmem_va) {
            dst->sysmem_va = get_memory().heap_alloc(std::max(dst_sz, 64u), 16, true);
        }
        uint32_t sx = 0, sy = 0, sw = src->width, sh = src->height;
        uint32_t dx = 0, dy = 0;
        if (srect) {
            sx = rd32(ctx->mem, srect + 0); sy = rd32(ctx->mem, srect + 4);
            sw = rd32(ctx->mem, srect + 8) - sx; sh = rd32(ctx->mem, srect + 12) - sy;
        }
        if (dpt) {
            dx = rd32(ctx->mem, dpt + 0); dy = rd32(ctx->mem, dpt + 4);
        }
        bool is_dxt1 = (dst->format == 0x31545844u);
        bool is_dxt35 = (dst->format == 0x33545844u || dst->format == 0x35545844u);
        if (is_dxt1 || is_dxt35) {
            uint32_t blk = is_dxt1 ? 8u : 16u;
            uint32_t sbx = sx / 4, sby = sy / 4;
            uint32_t dbx = dx / 4, dby = dy / 4;
            uint32_t sbw = std::max(1u, (sw + 3) / 4);
            uint32_t sbh = std::max(1u, (sh + 3) / 4);
            uint32_t dst_bw = std::max(1u, (dst->width + 3) / 4);
            uint32_t dst_bh = std::max(1u, (dst->height + 3) / 4);
            uint32_t copy_bw = (dbx < dst_bw) ? std::min(sbw, dst_bw - dbx) : 0u;
            uint32_t copy_bh = (dby < dst_bh) ? std::min(sbh, dst_bh - dby) : 0u;
            uint32_t row_bytes = copy_bw * blk;
            for (uint32_t by = 0; by < copy_bh; ++by) {
                uint32_t doff = (dby + by) * dst->pitch + dbx * blk;
                uint32_t soff = (sby + by) * src->pitch + sbx * blk;
                if (doff + row_bytes <= dst_sz && soff + row_bytes <= src_sz) {
                    std::memcpy(ctx->mem + dst->sysmem_va + doff, ctx->mem + src->sysmem_va + soff, row_bytes);
                }
            }
        } else {
            uint32_t bpp = bytes_per_pixel(dst->format);
            uint32_t copy_w = (dx < dst->width) ? std::min(sw, dst->width - dx) : 0u;
            uint32_t copy_h = (dy < dst->height) ? std::min(sh, dst->height - dy) : 0u;
            uint32_t row_bytes = copy_w * bpp;
            for (uint32_t y = 0; y < copy_h; ++y) {
                uint32_t doff = (dy + y) * dst->pitch + dx * bpp;
                uint32_t soff = (sy + y) * src->pitch + sx * bpp;
                if (doff + row_bytes <= dst_sz && soff + row_bytes <= src_sz) {
                    std::memcpy(ctx->mem + dst->sysmem_va + doff, ctx->mem + src->sysmem_va + soff, row_bytes);
                }
            }
        }
        stage_surface_upload(ctx, dst);
    }
    ret_stdcall(ctx, 20, 0);
}

void dev_UpdateTexture(CpuCtx* ctx) {
    auto* src = com_get<D3D9Texture>(ctx, arg32(ctx, 1));
    auto* dst = com_get<D3D9Texture>(ctx, arg32(ctx, 2));
    if (src && dst) {
        std::scoped_lock lk(src->mtx, dst->mtx);
        int faces = src->is_cube ? 6 : 1;
        for (int f = 0; f < faces; ++f) {
            dst->mips[f] = src->mips[f];
            for (auto& m : dst->mips[f]) m.dirty = true;
        }
        dst->dirty = true;
    }
    ret_stdcall(ctx, 12, 0);
}

// The game shrinks the scene to 8x8 and reads it back every frame to set its exposure, so a stub that
// leaves the destination black makes bright scenes far too bright. The copy is queued in this frame's
// commands and the caller gets what the same frame slot read MAX_FRAMES frames ago: waiting for the GPU
// here, as D3D9 does, stalls the game at a point where it is sensitive to time.
// Each source keeps its own copy: the sea of Chapter 13 reads its 256x256 wave height map back in the same
// frames as the 8x8 exposure read, to set the height of the player and the camera.
// shortcut: only same-size 32-bit BGRA surfaces, extend if a caller needs more.
void dev_GetRenderTargetData(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    auto* src = com_get<D3D9Surface>(ctx, arg32(ctx, 1));
    auto* dst = com_get<D3D9Surface>(ctx, arg32(ctx, 2));
    auto is_bgra32 = [](uint32_t fmt) { return fmt == 21 || fmt == 22; };
    if (dev && dev->vk_ready && src && dst && is_bgra32(src->format) && is_bgra32(dst->format)) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        VkImageRec* rec = dev->get_surface_image(src);
        uint32_t w = rec ? std::max(1u, rec->width >> src->level) : 0;
        uint32_t h = rec ? std::max(1u, rec->height >> src->level) : 0;
        const uint32_t bpp = rec && rec->vk_fmt == VK_FORMAT_R16G16B16A16_UNORM ? 8u : 4u;
        ensure_surface_sysmem(ctx, dst);
        if (rec && rec->image && !rec->is_depth && rec->samples == VK_SAMPLE_COUNT_1_BIT &&
            w == dst->width && h == dst->height && dst->sysmem_va) {
            VkCommandBuffer cmd = dev->ensure_recording(); // also waits for this slot's last commands
            auto& rbs = dev->frames[dev->frame_idx].readbacks;
            auto it = std::find_if(rbs.begin(), rbs.end(), [&](const FrameData::Readback& r) {
                return r.src == rec->image && r.level == src->level && r.w == w && r.h == h;
            });
            if (it != rbs.end() && it->alloc.mapped) {
                uint32_t pitch = dst->pitch ? dst->pitch : w * 4u;
                for (uint32_t y = 0; y < h; ++y) {
                    uint8_t* row = ctx->mem + dst->sysmem_va + y * pitch;
                    const uint8_t* from = it->alloc.mapped + static_cast<size_t>(y) * w * bpp;
                    if (bpp == 8u) rgba16_to_bgra8(from, row, w);
                    else std::memcpy(row, from, w * 4u);
                }
            } else if (it == rbs.end()) {
                if (rbs.size() >= 8) { // sources that are gone (a new room, a new resolution)
                    dev->enqueue_destroy_buffer(rbs.front().buf, rbs.front().alloc);
                    rbs.erase(rbs.begin());
                }
                FrameData::Readback rb{ rec->image, src->level, w, h };
                it = rbs.end();
                // Cached memory: reading the 256x256 map from write-combined memory took about 25 ms a frame (issue #126)
                if (dev->create_buffer(static_cast<VkDeviceSize>(w) * h * bpp, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                       rb.buf, rb.alloc)) {
                    rbs.push_back(rb);
                    it = rbs.end() - 1;
                }
            }
            if (it != rbs.end()) {
                dev->end_render_pass();
                dev->transition_image(cmd, *rec, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                VkBufferImageCopy cp{};
                cp.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, src->level, src->face, 1 };
                cp.imageExtent = { w, h, 1 };
                vkCmdCopyImageToBuffer(cmd, rec->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, it->buf, 1, &cp);
            }
        }
    }
    ret_stdcall(ctx, 12, 0);
}

void dev_StretchRect(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    auto* src = com_get<D3D9Surface>(ctx, arg32(ctx, 1));
    uint32_t srect = arg32(ctx, 2);
    auto* dst = com_get<D3D9Surface>(ctx, arg32(ctx, 3));
    uint32_t drect = arg32(ctx, 4);
    uint32_t filter = arg32(ctx, 5);
    if (dev && dev->vk_ready && src && dst) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        dev->end_render_pass();
        VkImageRec* srec = dev->get_surface_image(src);
        VkImageRec* drec = dev->get_surface_image(dst);
        if (srec && drec && srec->image && drec->image && !srec->is_depth && !drec->is_depth) {
            VkCommandBuffer cmd = dev->ensure_recording();
            int32_t sw = static_cast<int32_t>(std::max(1u, srec->width >> src->level));
            int32_t sh = static_cast<int32_t>(std::max(1u, srec->height >> src->level));
            int32_t dw = static_cast<int32_t>(std::max(1u, drec->width >> dst->level));
            int32_t dh = static_cast<int32_t>(std::max(1u, drec->height >> dst->level));
            int32_t sx0 = 0, sy0 = 0, sx1 = sw, sy1 = sh;
            int32_t dx0 = 0, dy0 = 0, dx1 = dw, dy1 = dh;
            int32_t ssc = static_cast<int32_t>(std::max(1u, src->rt_scale));
            int32_t dsc = static_cast<int32_t>(std::max(1u, dst->rt_scale));
            if (srect) {
                sx0 = std::clamp(static_cast<int32_t>(rd32(ctx->mem, srect + 0)) * ssc, 0, sw);
                sy0 = std::clamp(static_cast<int32_t>(rd32(ctx->mem, srect + 4)) * ssc, 0, sh);
                sx1 = std::clamp(static_cast<int32_t>(rd32(ctx->mem, srect + 8)) * ssc, 0, sw);
                sy1 = std::clamp(static_cast<int32_t>(rd32(ctx->mem, srect + 12)) * ssc, 0, sh);
            }
            if (drect) {
                dx0 = std::clamp(static_cast<int32_t>(rd32(ctx->mem, drect + 0)) * dsc, 0, dw);
                dy0 = std::clamp(static_cast<int32_t>(rd32(ctx->mem, drect + 4)) * dsc, 0, dh);
                dx1 = std::clamp(static_cast<int32_t>(rd32(ctx->mem, drect + 8)) * dsc, 0, dw);
                dy1 = std::clamp(static_cast<int32_t>(rd32(ctx->mem, drect + 12)) * dsc, 0, dh);
            }
            if (srec->samples != VK_SAMPLE_COUNT_1_BIT || drec->samples != VK_SAMPLE_COUNT_1_BIT) {
                // A multisampled source is resolved: one averaged pixel per group of samples, no scaling or conversion.
                if (drec->samples == VK_SAMPLE_COUNT_1_BIT && drec->can_color_attach && srec->vk_fmt == drec->vk_fmt &&
                    sx1 - sx0 == dx1 - dx0 && sy1 - sy0 == dy1 - dy0 && sx1 > sx0 && sy1 > sy0) {
                    dev->transition_image(cmd, *srec, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                    dev->transition_image(cmd, *drec, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    VkImageResolve rr{};
                    rr.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                    rr.srcOffset = { sx0, sy0, 0 };
                    rr.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, dst->level, dst->face, 1 };
                    rr.dstOffset = { dx0, dy0, 0 };
                    rr.extent = { static_cast<uint32_t>(sx1 - sx0), static_cast<uint32_t>(sy1 - sy0), 1 };
                    vkCmdResolveImage(cmd, srec->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      drec->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rr);
                } else {
                    static bool warned = false;
                    if (!warned) std::fprintf(stderr, "[scarborough VK] StretchRect: multisampled copy not supported (%ux%u -> %ux%u)\n",
                                              srec->width, srec->height, drec->width, drec->height);
                    warned = true;
                }
                ret_stdcall(ctx, 24, 0);
                return;
            }
            if (srec == drec) {
                dev->transition_image(cmd, *srec, VK_IMAGE_LAYOUT_GENERAL, true);
            } else {
                dev->transition_image(cmd, *srec, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                dev->transition_image(cmd, *drec, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            }
            VkImageBlit blit{};
            blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, src->level, src->face, 1 };
            blit.srcOffsets[0] = { sx0, sy0, 0 };
            blit.srcOffsets[1] = { sx1, sy1, 1 };
            blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, dst->level, dst->face, 1 };
            blit.dstOffsets[0] = { dx0, dy0, 0 };
            blit.dstOffsets[1] = { dx1, dy1, 1 };
            vkCmdBlitImage(cmd, srec->image, srec->cur_layout,
                           drec->image, drec->cur_layout, 1, &blit,
                           (filter == 1) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        }
    }
    ret_stdcall(ctx, 24, 0);
}

void dev_ColorFill(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    auto* surf = com_get<D3D9Surface>(ctx, arg32(ctx, 1));
    uint32_t color = arg32(ctx, 3);
    if (dev && dev->vk_ready && surf) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        dev->end_render_pass();
        VkImageRec* rec = dev->get_surface_image(surf);
        if (rec && rec->image && !rec->is_depth) {
            VkCommandBuffer cmd = dev->ensure_recording();
            dev->transition_image(cmd, *rec, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue cv{};
            cv.float32[0] = ((color >> 16) & 0xFF) / 255.0f;
            cv.float32[1] = ((color >> 8)  & 0xFF) / 255.0f;
            cv.float32[2] = ((color >> 0)  & 0xFF) / 255.0f;
            cv.float32[3] = ((color >> 24) & 0xFF) / 255.0f;
            VkImageSubresourceRange rng{ VK_IMAGE_ASPECT_COLOR_BIT, surf->level, 1, surf->face, 1 };
            vkCmdClearColorImage(cmd, rec->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rng);
        }
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_Clear(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t flags = arg32(ctx, 3), color = arg32(ctx, 4);
    float z = argf32(ctx, 5);
    int32_t stencil = argi32(ctx, 6);
    if (dev && dev->vk_ready && (flags & 7u)) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        VkClearColorValue cv{};
        cv.float32[0] = ((color >> 16) & 0xFF) / 255.0f;
        cv.float32[1] = ((color >> 8)  & 0xFF) / 255.0f;
        cv.float32[2] = ((color >> 0)  & 0xFF) / 255.0f;
        cv.float32[3] = ((color >> 24) & 0xFF) / 255.0f;
        dev->ensure_render_pass(ctx,
                                (flags & 1u) != 0, &cv,
                                (flags & 2u) != 0,
                                (flags & 4u) != 0,
                                z, static_cast<uint32_t>(stencil));
    }
    ret_stdcall(ctx, 28, 0);
}

void dev_SetViewport(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t vp = arg32(ctx, 1);
    if (dev && vp) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        dev->vp_x = static_cast<int32_t>(rd32(ctx->mem, vp + 0));
        dev->vp_y = static_cast<int32_t>(rd32(ctx->mem, vp + 4));
        dev->vp_w = static_cast<int32_t>(rd32(ctx->mem, vp + 8));
        dev->vp_h = static_cast<int32_t>(rd32(ctx->mem, vp + 12));
        dev->vp_minz = rdf32(ctx->mem, vp + 16);
        dev->vp_maxz = rdf32(ctx->mem, vp + 20);
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_GetViewport(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t vp = arg32(ctx, 1);
    if (dev && vp) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        wr32(ctx->mem, vp + 0, static_cast<uint32_t>(dev->vp_x));
        wr32(ctx->mem, vp + 4, static_cast<uint32_t>(dev->vp_y));
        wr32(ctx->mem, vp + 8, static_cast<uint32_t>(dev->vp_w));
        wr32(ctx->mem, vp + 12, static_cast<uint32_t>(dev->vp_h));
        wrf32(ctx->mem, vp + 16, dev->vp_minz);
        wrf32(ctx->mem, vp + 20, dev->vp_maxz);
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_SetRenderState(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t st = arg32(ctx, 1), val = arg32(ctx, 2);
    if (dev && st < 256) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        dev->render_states[st] = val;
    }
    ret_stdcall(ctx, 12, 0);
}

void dev_GetRenderState(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t st = arg32(ctx, 1), out = arg32(ctx, 2);
    if (dev && out && st < 256) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        wr32(ctx->mem, out, dev->render_states[st]);
    }
    ret_stdcall(ctx, 12, 0);
}

void dev_SetSamplerState(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t s = arg32(ctx, 1), ty = arg32(ctx, 2), val = arg32(ctx, 3);
    if (dev && s < 16 && ty < 16) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        dev->sampler_states[s][ty] = val;
    } else if (dev && s >= 257 && s <= 260 && ty < 16) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        dev->vtx_sampler_states[s - 257][ty] = val;
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_GetSamplerState(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t s = arg32(ctx, 1), ty = arg32(ctx, 2), out = arg32(ctx, 3);
    if (dev && out && s < 16 && ty < 16) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        wr32(ctx->mem, out, dev->sampler_states[s][ty]);
    } else if (dev && out && s >= 257 && s <= 260 && ty < 16) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        wr32(ctx->mem, out, dev->vtx_sampler_states[s - 257][ty]);
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_SetClipPlane(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t idx = arg32(ctx, 1), plane = arg32(ctx, 2);
    // The game only ever sets plane 0 (sub_00c5dcb0), the others are dropped as before.
    if (dev && plane && idx == 0) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        std::memcpy(dev->clip_plane0, ctx->mem + plane, sizeof(dev->clip_plane0));
    }
    ret_stdcall(ctx, 12, 0);
}

void dev_SetScissorRect(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t r = arg32(ctx, 1);
    if (dev && r) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        dev->scissor[0] = static_cast<int32_t>(rd32(ctx->mem, r + 0));
        dev->scissor[1] = static_cast<int32_t>(rd32(ctx->mem, r + 4));
        dev->scissor[2] = static_cast<int32_t>(rd32(ctx->mem, r + 8));
        dev->scissor[3] = static_cast<int32_t>(rd32(ctx->mem, r + 12));
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_GetScissorRect(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t r = arg32(ctx, 1);
    if (dev && r) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        for (int i = 0; i < 4; ++i) wr32(ctx->mem, r + i * 4, static_cast<uint32_t>(dev->scissor[i]));
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_SetTexture(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t stage = arg32(ctx, 1), tex = arg32(ctx, 2);
    if (dev) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        if (stage < 16) replace_tex_binding(ctx, dev->cur_tex_va[stage], tex);
        else if (stage >= 257 && stage <= 260) replace_tex_binding(ctx, dev->cur_vtex_va[stage - 257], tex);
    }
    ret_stdcall(ctx, 12, 0);
}

void dev_GetTexture(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t stage = arg32(ctx, 1), out = arg32(ctx, 2);
    if (dev && out) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        uint32_t tva = (stage < 16) ? dev->cur_tex_va[stage] :
                       (stage >= 257 && stage <= 260) ? dev->cur_vtex_va[stage - 257] : 0u;
        if (tva) tex_addref_raw(com_get<D3D9Texture>(ctx, tva));
        wr32(ctx->mem, out, tva);
    }
    ret_stdcall(ctx, 12, 0);
}

// ---------------- Draw Calls ----------------

void dev_DrawPrimitive(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t pt = arg32(ctx, 1), start = arg32(ctx, 2), pcnt = arg32(ctx, 3);
    if (dev && pcnt > 0) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        ++dev->draw_calls;
        uint32_t vcnt = 0;
        if (dev->prepare_draw(ctx, pt, pcnt, vcnt)) {
            vkCmdDraw(dev->frames[dev->frame_idx].cmd, vcnt, 1, start, 0);
        }
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_DrawIndexedPrimitive(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t pt = arg32(ctx, 1);
    int32_t base_v = argi32(ctx, 2);
    uint32_t start_i = arg32(ctx, 5), pcnt = arg32(ctx, 6);
    if (dev && pcnt > 0) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        ++dev->draw_calls;
        auto* ib = dev->cur_ib_va ? com_get<D3D9Buffer>(ctx, dev->cur_ib_va) : nullptr;
        uint32_t icnt = 0;
        if (ib && dev->prepare_draw(ctx, pt, pcnt, icnt, VK_NULL_HANDLE, 0, 0, ib) && ib->vk_buf) {
            VkCommandBuffer cmd = dev->frames[dev->frame_idx].cmd;
            VkIndexType itype = (ib->format == 102) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
            vkCmdBindIndexBuffer(cmd, ib->vk_buf, 0, itype);
            vkCmdDrawIndexed(cmd, icnt, 1, start_i, base_v, 0);
        }
    }
    ret_stdcall(ctx, 28, 0);
}

void dev_DrawPrimitiveUP(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t pt = arg32(ctx, 1), pcnt = arg32(ctx, 2), data_va = arg32(ctx, 3), stride = arg32(ctx, 4);
    if (dev && pcnt > 0 && data_va && stride > 0) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        ++dev->draw_calls;
        uint32_t vcnt = 0;
        uint8_t tc = 2;
        prim_to_vk(pt, pcnt, vcnt, tc);
        VkDeviceSize vbytes = static_cast<VkDeviceSize>(vcnt) * stride;
        auto sl = dev->alloc_staging(vbytes, 16);
        if (sl.ptr) {
            std::memcpy(sl.ptr, ctx->mem + data_va, static_cast<size_t>(vbytes));
            if (dev->prepare_draw(ctx, pt, pcnt, vcnt, sl.buf, sl.offset, stride)) {
                vkCmdDraw(dev->frames[dev->frame_idx].cmd, vcnt, 1, 0, 0);
            }
        }
    }
    ret_stdcall(ctx, 20, 0);
}

void dev_DrawIndexedPrimitiveUP(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t pt = arg32(ctx, 1), min_v = arg32(ctx, 2), num_v = arg32(ctx, 3), pcnt = arg32(ctx, 4);
    uint32_t idx_va = arg32(ctx, 5), idx_fmt = arg32(ctx, 6), vtx_va = arg32(ctx, 7), stride = arg32(ctx, 8);
    if (dev && pcnt > 0 && idx_va && vtx_va && stride > 0) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        ++dev->draw_calls;
        uint32_t icnt = 0;
        uint8_t tc = 2;
        prim_to_vk(pt, pcnt, icnt, tc);
        bool idx32 = (idx_fmt == 102);
        VkDeviceSize ibytes = static_cast<VkDeviceSize>(icnt) * (idx32 ? 4u : 2u);
        VkDeviceSize vbytes = static_cast<VkDeviceSize>(min_v + num_v) * stride;
        auto vsl = dev->alloc_staging(vbytes, 16);
        auto isl = dev->alloc_staging(ibytes, 16);
        if (vsl.ptr && isl.ptr) {
            std::memcpy(vsl.ptr, ctx->mem + vtx_va, static_cast<size_t>(vbytes));
            std::memcpy(isl.ptr, ctx->mem + idx_va, static_cast<size_t>(ibytes));
            if (dev->prepare_draw(ctx, pt, pcnt, icnt, vsl.buf, vsl.offset, stride)) {
                VkCommandBuffer cmd = dev->frames[dev->frame_idx].cmd;
                vkCmdBindIndexBuffer(cmd, isl.buf, isl.offset, idx32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
                vkCmdDrawIndexed(cmd, icnt, 1, 0, 0, 0);
            }
        }
    }
    ret_stdcall(ctx, 36, 0);
}

// ---------------- Vertex Declarations & Shaders ----------------

void dev_CreateVertexDeclaration(CpuCtx* ctx) {
    uint32_t elems_va = arg32(ctx, 1), out = arg32(ctx, 2);
    auto* vd = new D3D9VertexDecl();
    if (elems_va) {
        for (uint32_t i = 0; i < 64; ++i) {
            VertElem e{};
            std::memcpy(&e, ctx->mem + elems_va + i * 8, 8);
            if (e.stream == 0xFF) break;
            vd->elems.push_back(e);
        }
    }
    vd->self_va = com_create_object(g_vt_vdecl, vd);
    if (out) wr32(ctx->mem, out, vd->self_va);
    ret_stdcall(ctx, 12, 0);
}

void dev_SetVertexDeclaration(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    if (dev) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        replace_vdecl_binding(ctx, dev->cur_vdecl_va, arg32(ctx, 1));
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_GetVertexDeclaration(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (dev && out) {
        std::lock_guard<std::mutex> lk(dev->cmd_mtx);
        if (dev->cur_vdecl_va) {
            if (auto* v = com_get<D3D9VertexDecl>(ctx, dev->cur_vdecl_va))
                v->refcount.fetch_add(1, std::memory_order_relaxed);
        }
        wr32(ctx->mem, out, dev->cur_vdecl_va);
    }
    ret_stdcall(ctx, 8, 0);
}

uint32_t create_shader_common(CpuCtx* ctx, bool is_ps) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t tok_va = arg32(ctx, 1);
    auto* sh = new D3D9Shader();
    sh->dev = dev;
    sh->unique_id = g_next_shader_id.fetch_add(1, std::memory_order_relaxed);
    sh->is_pixel = is_ps;
    if (tok_va) {
        const uint32_t* toks = reinterpret_cast<const uint32_t*>(ctx->mem + tok_va);
        for (size_t i = 0; i < 65536; ++i) {
            uint32_t t = toks[i];
            sh->bytecode.push_back(t);
            if (i > 0 && t == 0x0000FFFFu) break;
            if (i > 0 && (t & 0xFFFFu) == 0xFFFEu) {
                uint32_t dwords = (t >> 16) & 0x7FFFu;
                for (uint32_t k = 1; k <= dwords && (i + k) < 65536; ++k) {
                    sh->bytecode.push_back(toks[i + k]);
                }
                i += dwords;
            }
        }
        sh->translated = translate_d3d9_shader_to_spirv(toks);
        if (dev) dev->precompile_shader(sh);
    }
    sh->self_va = com_create_object(is_ps ? g_vt_ps : g_vt_vs, sh);
    return sh->self_va;
}

void shader_GetFunction(CpuCtx* ctx) {
    auto* sh = com_get<D3D9Shader>(ctx, arg32(ctx, 0));
    uint32_t pdata = arg32(ctx, 1);
    uint32_t psize = arg32(ctx, 2);
    uint32_t bytes = sh ? static_cast<uint32_t>(sh->bytecode.size() * 4) : 0;
    if (psize) wr32(ctx->mem, psize, bytes);
    if (pdata && sh && bytes > 0) std::memcpy(ctx->mem + pdata, sh->bytecode.data(), bytes);
    ret_stdcall(ctx, 12, 0);
}

void dev_CreateVertexShader(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 2);
    uint32_t obj = create_shader_common(ctx, false);
    if (out) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 12, 0);
}

void dev_CreatePixelShader(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 2);
    uint32_t obj = create_shader_common(ctx, true);
    if (out) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 12, 0);
}

void dev_SetVertexShader(CpuCtx* ctx) {
    if (auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0))) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        replace_shader_binding(ctx, d->cur_vs_va, arg32(ctx, 1));
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_GetVertexShader(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (d && out) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        if (d->cur_vs_va) {
            if (auto* sh = com_get<D3D9Shader>(ctx, d->cur_vs_va))
                sh->refcount.fetch_add(1, std::memory_order_relaxed);
        }
        wr32(ctx->mem, out, d->cur_vs_va);
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_SetPixelShader(CpuCtx* ctx) {
    if (auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0))) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        replace_shader_binding(ctx, d->cur_ps_va, arg32(ctx, 1));
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_GetPixelShader(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (d && out) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        if (d->cur_ps_va) {
            if (auto* sh = com_get<D3D9Shader>(ctx, d->cur_ps_va))
                sh->refcount.fetch_add(1, std::memory_order_relaxed);
        }
        wr32(ctx->mem, out, d->cur_ps_va);
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_SetVertexShaderConstantF(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t start = arg32(ctx, 1), data = arg32(ctx, 2), cnt = arg32(ctx, 3);
    if (d && data && start < 256) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        uint32_t n = std::min(cnt, 256u - start);
        std::memcpy(&d->vs_consts.c[start * 4], ctx->mem + data, n * 16);
        d->vs_consts_dirty = true;
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_SetPixelShaderConstantF(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t start = arg32(ctx, 1), data = arg32(ctx, 2), cnt = arg32(ctx, 3);
    if (d && data && start < 256) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        uint32_t n = std::min(cnt, 256u - start);
        std::memcpy(&d->ps_consts.c[start * 4], ctx->mem + data, n * 16);
        d->ps_consts_dirty = true;
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_SetVertexShaderConstantI(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t start = arg32(ctx, 1), data = arg32(ctx, 2), cnt = arg32(ctx, 3);
    if (d && data && start < 16) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        uint32_t n = std::min(cnt, 16u - start);
        std::memcpy(&d->vs_consts.ci[start * 4], ctx->mem + data, n * 16);
        d->vs_consts_dirty = true;
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_SetPixelShaderConstantI(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t start = arg32(ctx, 1), data = arg32(ctx, 2), cnt = arg32(ctx, 3);
    if (d && data && start < 16) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        uint32_t n = std::min(cnt, 16u - start);
        std::memcpy(&d->ps_consts.ci[start * 4], ctx->mem + data, n * 16);
        d->ps_consts_dirty = true;
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_SetVertexShaderConstantB(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t start = arg32(ctx, 1), data = arg32(ctx, 2), cnt = arg32(ctx, 3);
    if (d && data && start < 16) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        uint32_t n = std::min(cnt, 16u - start);
        for (uint32_t k = 0; k < n; ++k) d->vs_consts.cb[(start + k) * 4] = rd32(ctx->mem, data + k * 4) ? 1 : 0;
        d->vs_consts_dirty = true;
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_SetPixelShaderConstantB(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t start = arg32(ctx, 1), data = arg32(ctx, 2), cnt = arg32(ctx, 3);
    if (d && data && start < 16) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        uint32_t n = std::min(cnt, 16u - start);
        for (uint32_t k = 0; k < n; ++k) d->ps_consts.cb[(start + k) * 4] = rd32(ctx->mem, data + k * 4) ? 1 : 0;
        d->ps_consts_dirty = true;
    }
    ret_stdcall(ctx, 16, 0);
}

void dev_SetStreamSource(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t s = arg32(ctx, 1);
    if (d && s < 16) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        replace_buf_binding(ctx, d->stream_vb_va[s], arg32(ctx, 2));
        d->stream_off[s]    = arg32(ctx, 3);
        d->stream_stride[s] = arg32(ctx, 4);
    }
    ret_stdcall(ctx, 20, 0);
}

void dev_GetStreamSource(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t s = arg32(ctx, 1), out_vb = arg32(ctx, 2), out_off = arg32(ctx, 3), out_str = arg32(ctx, 4);
    if (d && s < 16) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        if (out_vb) {
            if (d->stream_vb_va[s]) buf_addref_raw(com_get<D3D9Buffer>(ctx, d->stream_vb_va[s]));
            wr32(ctx->mem, out_vb, d->stream_vb_va[s]);
        }
        if (out_off) wr32(ctx->mem, out_off, d->stream_off[s]);
        if (out_str) wr32(ctx->mem, out_str, d->stream_stride[s]);
    }
    ret_stdcall(ctx, 20, 0);
}

void dev_SetIndices(CpuCtx* ctx) {
    if (auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0))) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        replace_buf_binding(ctx, d->cur_ib_va, arg32(ctx, 1));
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_GetIndices(CpuCtx* ctx) {
    auto* d = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (d && out) {
        std::lock_guard<std::mutex> lk(d->cmd_mtx);
        if (d->cur_ib_va) buf_addref_raw(com_get<D3D9Buffer>(ctx, d->cur_ib_va));
        wr32(ctx->mem, out, d->cur_ib_va);
    }
    ret_stdcall(ctx, 8, 0);
}

void dev_CreateQuery(CpuCtx* ctx) {
    uint32_t type = arg32(ctx, 1), out = arg32(ctx, 2);
    if (out) {
        auto* q = new D3D9Query();
        q->type = type;
        q->self_va = com_create_object(g_vt_query, q);
        wr32(ctx->mem, out, q->self_va);
    }
    ret_stdcall(ctx, 12, 0);
}

void dev_CreateStateBlock(CpuCtx* ctx) {
    if (uint32_t out = arg32(ctx, 2)) {
        auto* sb = new D3D9StateBlock();
        sb->self_va = com_create_object(g_vt_stateblock, sb);
        wr32(ctx->mem, out, sb->self_va);
    }
    ret_stdcall(ctx, 12, 0);
}

void fill_d3dcaps9(uint8_t* mem, uint32_t va) {
    std::memset(mem + va, 0, 304);
    wr32(mem, va + 0,   1);          // D3DDEVTYPE_HAL
    wr32(mem, va + 4,   0);
    wr32(mem, va + 8,   0x00020000u);
    wr32(mem, va + 12,  0x60020000u);
    wr32(mem, va + 16,  0x00000320u);
    wr32(mem, va + 20,  0x80000001u);
    wr32(mem, va + 28,  0x001BBEF0u);
    wr32(mem, va + 32,  0x001FFFFFu);
    wr32(mem, va + 36,  0x07732191u);
    wr32(mem, va + 40,  0x000000FFu);
    wr32(mem, va + 44,  0x00003FFFu);
    wr32(mem, va + 48,  0x00003FFFu);
    wr32(mem, va + 52,  0x000000FFu);
    wr32(mem, va + 60,  0x0001EC7Fu);
    wr32(mem, va + 64,  0x03030700u);
    wr32(mem, va + 68,  0x03030700u);
    wr32(mem, va + 76,  0x0000003Fu);
    wr32(mem, va + 96,  8192);
    wr32(mem, va + 100, 8192);
    wr32(mem, va + 104, 2048);
    wr32(mem, va + 108, 8192);
    wr32(mem, va + 112, 8192);
    wr32(mem, va + 116, 16);
    wr32(mem, va + 148, 8);
    wr32(mem, va + 152, 8);
    wr32(mem, va + 164, 8);
    wr32(mem, va + 168, 6);
    wr32(mem, va + 172, 4);
    wr32(mem, va + 176, 256);
    wr32(mem, va + 184, 0x00FFFFFFu);
    wr32(mem, va + 188, 0x00FFFFFFu);
    wr32(mem, va + 192, 16);
    wr32(mem, va + 196, 255);
    wr32(mem, va + 200, 0xFFFE0300u);
    wr32(mem, va + 204, 256);
    wr32(mem, va + 208, 0xFFFF0300u);
    wrf32(mem, va + 212, 65536.0f);
    wr32(mem, va + 216, 0x00000051u);
    wr32(mem, va + 236, 4);
    wr32(mem, va + 252, 0x0000001Fu);
    wr32(mem, va + 260, 0x0000001Fu);
    wr32(mem, va + 276, 4);
    wr32(mem, va + 280, 65535);
    wr32(mem, va + 284, 65535);
}

void dev_GetDeviceCaps(CpuCtx* ctx) {
    if (uint32_t out = arg32(ctx, 1)) fill_d3dcaps9(ctx->mem, out);
    ret_stdcall(ctx, 8, 0);
}

// ---------------- IDirect3D9Ex Methods ----------------

struct DisplayModeEntry { uint32_t w, h, hz; };

static const std::vector<DisplayModeEntry>& get_display_modes() {
    static std::vector<DisplayModeEntry> modes;
    if (modes.empty()) {
        modes.push_back({ 1280, 720,  60 });
        modes.push_back({ 1920, 1080, 60 });
        modes.push_back({ 2560, 1440, 60 });
        modes.push_back({ 3840, 2160, 60 });
        SDL_DisplayID disp = SDL_GetPrimaryDisplay();
        if (disp) {
            if (const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(disp)) {
                uint32_t dw = static_cast<uint32_t>(std::max(640, dm->w));
                uint32_t dh = static_cast<uint32_t>(std::max(480, dm->h));
                std::fprintf(stderr, "[scarborough] Desktop display mode %dx%d (pixel density %.2f)\n", dm->w, dm->h, dm->pixel_density);
                // A D3D9 adapter lists only the modes its display can show. With a fresh save the game resets
                // to the largest listed mode, so a mode above the desktop renders far beyond the screen.
                std::erase_if(modes, [dw, dh](const DisplayModeEntry& m) { return m.w > dw || m.h > dh; });
                bool found = false;
                for (const auto& m : modes) if (m.w == dw && m.h == dh) { found = true; break; }
                if (!found) modes.push_back({ dw, dh, 60 });
                std::sort(modes.begin(), modes.end(), [](const DisplayModeEntry& a, const DisplayModeEntry& b) {
                    return a.w * a.h < b.w * b.h;
                });
            }
        }
    }
    return modes;
}

void d3d9_GetAdapterIdentifier(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 3);
    if (out) {
        std::memset(ctx->mem + out, 0, 1084);
        std::strcpy(reinterpret_cast<char*>(ctx->mem + out + 0), "scarborough_vk.so");
        const char* desc = g_primary_dev ? g_primary_dev->gpu_name.c_str() : "Scarborough Native Linux Vulkan GPU";
        std::strncpy(reinterpret_cast<char*>(ctx->mem + out + 512), desc, 511);
        wr32(ctx->mem, out + 1044, g_primary_dev ? g_primary_dev->phys_props.vendorID : 0x1002u);
        wr32(ctx->mem, out + 1048, g_primary_dev ? g_primary_dev->phys_props.deviceID : 0x744Cu);
    }
    ret_stdcall(ctx, 16, 0);
}

void d3d9_GetAdapterModeCount(CpuCtx* ctx)   { ret_stdcall(ctx, 12, static_cast<uint32_t>(get_display_modes().size())); }
void d3d9_GetAdapterModeCountEx(CpuCtx* ctx) { ret_stdcall(ctx, 12, static_cast<uint32_t>(get_display_modes().size())); }

void fill_mode(uint8_t* mem, uint32_t va, uint32_t idx, bool is_ex) {
    const auto& modes = get_display_modes();
    const auto& m = modes[idx < modes.size() ? idx : 0];
    if (is_ex) {
        wr32(mem, va + 0, 24);
        wr32(mem, va + 4, m.w);
        wr32(mem, va + 8, m.h);
        wr32(mem, va + 12, m.hz);
        wr32(mem, va + 16, 22); // X8R8G8B8
        wr32(mem, va + 20, 1);  // PROGRESSIVE
    } else {
        wr32(mem, va + 0, m.w);
        wr32(mem, va + 4, m.h);
        wr32(mem, va + 8, m.hz);
        wr32(mem, va + 12, 22);
    }
}

void fill_desktop_mode(uint8_t* mem, uint32_t va, bool is_ex) {
    uint32_t dw = 1920, dh = 1080;
    SDL_DisplayID disp = SDL_GetPrimaryDisplay();
    if (disp) {
        if (const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(disp)) {
            if (dm->w > 0 && dm->h > 0) {
                dw = static_cast<uint32_t>(dm->w);
                dh = static_cast<uint32_t>(dm->h);
            }
        }
    }
    if (is_ex) {
        wr32(mem, va + 0, 24);
        wr32(mem, va + 4, dw);
        wr32(mem, va + 8, dh);
        wr32(mem, va + 12, 60);
        wr32(mem, va + 16, 22);
        wr32(mem, va + 20, 1);
    } else {
        wr32(mem, va + 0, dw);
        wr32(mem, va + 4, dh);
        wr32(mem, va + 8, 60);
        wr32(mem, va + 12, 22);
    }
}

void d3d9_EnumAdapterModes(CpuCtx* ctx) {
    if (uint32_t p = arg32(ctx, 4)) fill_mode(ctx->mem, p, arg32(ctx, 3), false);
    ret_stdcall(ctx, 20, 0);
}
void d3d9_EnumAdapterModesEx(CpuCtx* ctx) {
    if (uint32_t p = arg32(ctx, 4)) fill_mode(ctx->mem, p, arg32(ctx, 3), true);
    ret_stdcall(ctx, 20, 0);
}
void d3d9_GetAdapterDisplayMode(CpuCtx* ctx) {
    if (uint32_t p = arg32(ctx, 2)) fill_desktop_mode(ctx->mem, p, false);
    ret_stdcall(ctx, 12, 0);
}
void d3d9_GetAdapterDisplayModeEx(CpuCtx* ctx) {
    if (uint32_t p = arg32(ctx, 2)) fill_desktop_mode(ctx->mem, p, true);
    if (uint32_t r = arg32(ctx, 3)) wr32(ctx->mem, r, 1);
    ret_stdcall(ctx, 16, 0);
}
void d3d9_GetDeviceCaps(CpuCtx* ctx) {
    if (uint32_t p = arg32(ctx, 3)) fill_d3dcaps9(ctx->mem, p);
    ret_stdcall(ctx, 16, 0);
}

struct D3D9Root {
    std::atomic<uint32_t> refcount{1};
    uint32_t              self_va = 0;
};

uint32_t d3d9_root_addref_raw(D3D9Root* r) {
    if (!r) return 1;
    return r->refcount.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t d3d9_root_release_raw(D3D9Root* r) {
    if (!r) return 0;
    uint32_t prev = r->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev > 1) return prev - 1;
    if (r->self_va) com_destroy_object(r->self_va);
    delete r;
    return 0;
}

void d3d9_AddRef(CpuCtx* ctx) {
    ret_stdcall(ctx, 4, d3d9_root_addref_raw(com_get<D3D9Root>(ctx, arg32(ctx, 0))));
}

void d3d9_Release(CpuCtx* ctx) {
    ret_stdcall(ctx, 4, d3d9_root_release_raw(com_get<D3D9Root>(ctx, arg32(ctx, 0))));
}

void dev_AddRef(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    ret_stdcall(ctx, 4, dev ? (dev->refcount.fetch_add(1, std::memory_order_relaxed) + 1) : 1u);
}

void dev_Release(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    if (!dev) { ret_stdcall(ctx, 4, 0); return; }
    uint32_t prev = dev->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev > 1) { ret_stdcall(ctx, 4, prev - 1); return; }
    if (dev->is_probe_device) {
        replace_surf_binding(ctx, dev->cur_rt[0], 0);
        replace_surf_binding(ctx, dev->cur_ds, 0);
        if (dev->backbuffer_va) {
            surf_release_raw(ctx, com_get<D3D9Surface>(ctx, dev->backbuffer_va));
            dev->backbuffer_va = 0;
        }
        if (dev->depthbuffer_va) {
            surf_release_raw(ctx, com_get<D3D9Surface>(ctx, dev->depthbuffer_va));
            dev->depthbuffer_va = 0;
        }
        if (dev->parent_d3d9_va) {
            d3d9_root_release_raw(com_get<D3D9Root>(ctx, dev->parent_d3d9_va));
            dev->parent_d3d9_va = 0;
        }
        if (dev->self_va) com_destroy_object(dev->self_va);
        delete dev;
        ret_stdcall(ctx, 4, 0);
        return;
    }
    dev->refcount.store(1, std::memory_order_relaxed);
    ret_stdcall(ctx, 4, 1);
}

void dev_GetAvailableTextureMem(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint64_t bytes = dev ? dev->vram_bytes : (1024ull * 1024ull * 1024ull);
    // Clamp below 4 GiB so 32-bit UINT (and >> 20 MB conversion) never wraps on >=4 GiB GPUs
    uint32_t clamped = static_cast<uint32_t>(std::min<uint64_t>(bytes, 0xFFF00000ull));
    ret_stdcall(ctx, 4, clamped);
}

void dev_GetDirect3D(CpuCtx* ctx) {
    auto* dev = com_get<D3D9Device>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (!dev || !out || !dev->parent_d3d9_va) {
        if (out) wr32(ctx->mem, out, 0);
        ret_stdcall(ctx, 8, 0x8876086Cu); // D3DERR_INVALIDCALL
        return;
    }
    d3d9_root_addref_raw(com_get<D3D9Root>(ctx, dev->parent_d3d9_va));
    wr32(ctx->mem, out, dev->parent_d3d9_va);
    ret_stdcall(ctx, 8, 0);
}

uint32_t create_device_common(CpuCtx* ctx, uint32_t d3d9_va, uint32_t pp_va) {
    auto* dev = new D3D9Device();
    if (pp_va) {
        uint32_t w = rd32(ctx->mem, pp_va + 0);
        uint32_t h = rd32(ctx->mem, pp_va + 4);
        if (w > 0 && h > 0) {
            dev->width = w; dev->height = h;
            dev->vp_w = static_cast<int32_t>(w); dev->vp_h = static_cast<int32_t>(h);
            dev->scissor[2] = static_cast<int32_t>(w); dev->scissor[3] = static_cast<int32_t>(h);
        }
    }
    const bool is_probe = (g_primary_dev != nullptr);
    if (is_probe) {
        // Secondary / capability-probe device (e.g. Bayonetta's GetVideoMemoryViaD3D9
        // when opening Graphics Settings). Never create a duplicate Vulkan instance,
        // surface, or swapchain on the live SDL window, and never clobber g_primary_dev.
        dev->is_probe_device = true;
        dev->gpu_name = g_primary_dev->gpu_name;
        dev->phys_props = g_primary_dev->phys_props;
        dev->vram_bytes = g_primary_dev->vram_bytes;
    } else {
        if (pp_va) g_native_present_interval = rd32(ctx->mem, pp_va + 0x34);
        dev->init_vk();
        g_primary_dev = dev;
    }
    if (d3d9_va) {
        d3d9_root_addref_raw(com_get<D3D9Root>(ctx, d3d9_va));
        dev->parent_d3d9_va = d3d9_va;
    }
    dev->backbuffer_va  = make_surface_obj(dev, dev->width, dev->height, 21, 1, true, false);
    dev->depthbuffer_va = make_surface_obj(dev, dev->width, dev->height, 75, 2, false, true);
    replace_surf_binding(ctx, dev->cur_rt[0], dev->backbuffer_va);
    replace_surf_binding(ctx, dev->cur_ds,    dev->depthbuffer_va);
    uint32_t obj = com_create_object(g_vt_dev9ex, dev);
    dev->self_va = obj;
    std::fprintf(stderr, "[scarborough] Created IDirect3DDevice9Ex (%s) %ux%u -> 0x%08x\n",
                 is_probe ? "probe" : "Vulkan 1.3", dev->width, dev->height, obj);
    return obj;
}

void d3d9_CreateDevice(CpuCtx* ctx) {
    uint32_t obj = create_device_common(ctx, arg32(ctx, 0), arg32(ctx, 5));
    if (uint32_t out = arg32(ctx, 6)) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 28, 0);
}
void d3d9_CreateDeviceEx(CpuCtx* ctx) {
    uint32_t obj = create_device_common(ctx, arg32(ctx, 0), arg32(ctx, 5));
    if (uint32_t out = arg32(ctx, 7)) wr32(ctx->mem, out, obj);
    ret_stdcall(ctx, 32, 0);
}

void init_d3d9_vtables() {
    if (g_vt_d3d9ex) return;

    g_vt_surf = com_create_vtable("IDirect3DSurface9", {
        { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        { "AddRef",  &surf_AddRef },
        { "Release", &surf_Release },
        { "GetDevice", &d3d_ok<8, 0> },
        { "SetPrivateData", &d3d_ok<20, 0> },
        { "GetPrivateData", &d3d_ok<16, 0x8876086Cu> },
        { "FreePrivateData", &d3d_ok<8, 0> },
        { "SetPriority", &d3d_ok<8, 0> },
        { "GetPriority", &d3d_ok<4, 0> },
        { "PreLoad", &d3d_ok<4, 0> },
        { "GetType", &d3d_ok<4, 1> },
        { "GetContainer", &d3d_ok<12, 0x80004002u> },
        { "GetDesc", &surf_GetDesc },
        { "LockRect", &surf_LockRect },
        { "UnlockRect", &surf_UnlockRect },
        { "GetDC", &d3d_ok<8, 0> },
        { "ReleaseDC", &d3d_ok<8, 0> },
    });

    g_vt_tex = com_create_vtable("IDirect3DTexture9", {
        { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        { "AddRef",  &tex_AddRef },
        { "Release", &tex_Release },
        { "GetDevice", &d3d_ok<8, 0> },
        { "SetPrivateData", &d3d_ok<20, 0> },
        { "GetPrivateData", &d3d_ok<16, 0x8876086Cu> },
        { "FreePrivateData", &d3d_ok<8, 0> },
        { "SetPriority", &d3d_ok<8, 0> },
        { "GetPriority", &d3d_ok<4, 0> },
        { "PreLoad", &d3d_ok<4, 0> },
        { "GetType", &d3d_ok<4, 3> },
        { "SetLOD", &d3d_ok<8, 0> },
        { "GetLOD", &d3d_ok<4, 0> },
        { "GetLevelCount", &tex_GetLevelCount },
        { "SetAutoGenFilterType", &d3d_ok<8, 0> },
        { "GetAutoGenFilterType", &d3d_ok<4, 2> },
        { "GenerateMipSubLevels", &d3d_ok<4, 0> },
        { "GetLevelDesc", &tex_GetLevelDesc },
        { "GetSurfaceLevel", &tex_GetSurfaceLevel },
        { "LockRect", &tex_LockRect },
        { "UnlockRect", &tex_UnlockRect },
        { "AddDirtyRect", &d3d_ok<8, 0> },
    });

    g_vt_cubetex = com_create_vtable("IDirect3DCubeTexture9", {
        { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        { "AddRef",  &tex_AddRef },
        { "Release", &tex_Release },
        { "GetDevice", &d3d_ok<8, 0> },
        { "SetPrivateData", &d3d_ok<20, 0> },
        { "GetPrivateData", &d3d_ok<16, 0x8876086Cu> },
        { "FreePrivateData", &d3d_ok<8, 0> },
        { "SetPriority", &d3d_ok<8, 0> },
        { "GetPriority", &d3d_ok<4, 0> },
        { "PreLoad", &d3d_ok<4, 0> },
        { "GetType", &d3d_ok<4, 5> },
        { "SetLOD", &d3d_ok<8, 0> },
        { "GetLOD", &d3d_ok<4, 0> },
        { "GetLevelCount", &tex_GetLevelCount },
        { "SetAutoGenFilterType", &d3d_ok<8, 0> },
        { "GetAutoGenFilterType", &d3d_ok<4, 2> },
        { "GenerateMipSubLevels", &d3d_ok<4, 0> },
        { "GetLevelDesc", &tex_GetLevelDesc },
        { "GetCubeMapSurface", &cubetex_GetCubeMapSurface },
        { "LockRect", &cubetex_LockRect },
        { "UnlockRect", &cubetex_UnlockRect },
        { "AddDirtyRect", &d3d_ok<12, 0> },
    });

    std::vector<ComMethodDef> buf_m = {
        { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        { "AddRef",  &buf_AddRef },
        { "Release", &buf_Release },
        { "GetDevice", &d3d_ok<8, 0> },
        { "SetPrivateData", &d3d_ok<20, 0> },
        { "GetPrivateData", &d3d_ok<16, 0x8876086Cu> },
        { "FreePrivateData", &d3d_ok<8, 0> },
        { "SetPriority", &d3d_ok<8, 0> },
        { "GetPriority", &d3d_ok<4, 0> },
        { "PreLoad", &d3d_ok<4, 0> },
        { "GetType", &d3d_ok<4, 6> },
        { "Lock",    &buf_Lock },
        { "Unlock",  &buf_Unlock },
        { "GetDesc", &buf_GetDesc },
    };
    g_vt_vb = com_create_vtable("IDirect3DVertexBuffer9", buf_m);
    g_vt_ib = com_create_vtable("IDirect3DIndexBuffer9", buf_m);

    std::vector<ComMethodDef> vdecl_m = {
        { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        { "AddRef",  &vdecl_AddRef },
        { "Release", &vdecl_Release },
        { "GetDevice", &d3d_ok<8, 0> },
        { "GetDeclaration", &d3d_ok<12, 0> },
    };
    std::vector<ComMethodDef> sh_m = {
        { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        { "AddRef",  &shader_AddRef },
        { "Release", &shader_Release },
        { "GetDevice", &d3d_ok<8, 0> },
        { "GetFunction", &shader_GetFunction },
    };
    g_vt_vdecl = com_create_vtable("IDirect3DVertexDeclaration9", vdecl_m);
    g_vt_vs    = com_create_vtable("IDirect3DVertexShader9", sh_m);
    g_vt_ps    = com_create_vtable("IDirect3DPixelShader9", sh_m);

    g_vt_query = com_create_vtable("IDirect3DQuery9", {
        { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        { "AddRef",  &query_AddRef },
        { "Release", &query_Release },
        { "GetDevice", &d3d_ok<8, 0> },
        { "GetType", &d3d_ok<4, 8> },
        { "GetDataSize", &d3d_ok<4, 4> },
        { "Issue", &d3d_ok<8, 0> },
        { "GetData", [](CpuCtx* c) {
            uint32_t p = arg32(c, 1), sz = arg32(c, 2);
            if (p && sz >= 4) wr32(c->mem, p, 1);
            ret_stdcall(c, 16, 0);
        }},
    });

    g_vt_stateblock = com_create_vtable("IDirect3DStateBlock9", {
        { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        { "AddRef",  &sb_AddRef },
        { "Release", &sb_Release },
        { "GetDevice", &d3d_ok<8, 0> },
        { "Capture", &d3d_ok<4, 0> },
        { "Apply",   &d3d_ok<4, 0> },
    });

    g_vt_dev9ex = com_create_vtable("IDirect3DDevice9Ex", {
        /* 0  */ { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        /* 1  */ { "AddRef", &dev_AddRef },
        /* 2  */ { "Release", &dev_Release },
        /* 3  */ { "TestCooperativeLevel", &d3d_ok<4, 0> },
        /* 4  */ { "GetAvailableTextureMem", &dev_GetAvailableTextureMem },
        /* 5  */ { "EvictManagedResources", &d3d_ok<4, 0> },
        /* 6  */ { "GetDirect3D", &dev_GetDirect3D },
        /* 7  */ { "GetDeviceCaps", &dev_GetDeviceCaps },
        /* 8  */ { "GetDisplayMode", [](CpuCtx* c) { if (uint32_t p = arg32(c, 2)) fill_desktop_mode(c->mem, p, false); ret_stdcall(c, 12, 0); } },
        /* 9  */ { "GetCreationParameters", &d3d_ok<8, 0> },
        /* 10 */ { "SetCursorProperties", &d3d_ok<16, 0> },
        /* 11 */ { "SetCursorPosition", &d3d_ok<16, 0> },
        /* 12 */ { "ShowCursor", &d3d_ok<8, 0> },
        /* 13 */ { "CreateAdditionalSwapChain", &d3d_ok<12, 0x80004001u> },
        /* 14 */ { "GetSwapChain", &d3d_ok<12, 0x80004001u> },
        /* 15 */ { "GetNumberOfSwapChains", &d3d_ok<4, 1> },
        /* 16 */ { "Reset", &dev_Reset },
        /* 17 */ { "Present", &dev_Present },
        /* 18 */ { "GetBackBuffer", &dev_GetBackBuffer },
        /* 19 */ { "GetRasterStatus", &d3d_ok<12, 0> },
        /* 20 */ { "SetDialogBoxMode", &d3d_ok<8, 0> },
        /* 21 */ { "SetGammaRamp", &d3d_ok<16, 0> },
        /* 22 */ { "GetGammaRamp", &d3d_ok<12, 0> },
        /* 23 */ { "CreateTexture", &dev_CreateTexture },
        /* 24 */ { "CreateVolumeTexture", &d3d_ok<40, 0x80004001u> },
        /* 25 */ { "CreateCubeTexture", &dev_CreateCubeTexture },
        /* 26 */ { "CreateVertexBuffer", &dev_CreateVertexBuffer },
        /* 27 */ { "CreateIndexBuffer", &dev_CreateIndexBuffer },
        /* 28 */ { "CreateRenderTarget", &dev_CreateRenderTarget },
        /* 29 */ { "CreateDepthStencilSurface", &dev_CreateDepthStencilSurface },
        /* 30 */ { "UpdateSurface", &dev_UpdateSurface },
        /* 31 */ { "UpdateTexture", &dev_UpdateTexture },
        /* 32 */ { "GetRenderTargetData", &dev_GetRenderTargetData },
        /* 33 */ { "GetFrontBufferData", &d3d_ok<12, 0> },
        /* 34 */ { "StretchRect", &dev_StretchRect },
        /* 35 */ { "ColorFill", &dev_ColorFill },
        /* 36 */ { "CreateOffscreenPlainSurface", &dev_CreateOffscreenPlainSurface },
        /* 37 */ { "SetRenderTarget", &dev_SetRenderTarget },
        /* 38 */ { "GetRenderTarget", &dev_GetRenderTarget },
        /* 39 */ { "SetDepthStencilSurface", &dev_SetDepthStencilSurface },
        /* 40 */ { "GetDepthStencilSurface", &dev_GetDepthStencilSurface },
        /* 41 */ { "BeginScene", &dev_BeginScene },
        /* 42 */ { "EndScene", &dev_EndScene },
        /* 43 */ { "Clear", &dev_Clear },
        /* 44 */ { "SetTransform", &d3d_ok<12, 0> },
        /* 45 */ { "GetTransform", &d3d_ok<12, 0> },
        /* 46 */ { "MultiplyTransform", &d3d_ok<12, 0> },
        /* 47 */ { "SetViewport", &dev_SetViewport },
        /* 48 */ { "GetViewport", &dev_GetViewport },
        /* 49 */ { "SetMaterial", &d3d_ok<8, 0> },
        /* 50 */ { "GetMaterial", &d3d_ok<8, 0> },
        /* 51 */ { "SetLight", &d3d_ok<12, 0> },
        /* 52 */ { "GetLight", &d3d_ok<12, 0> },
        /* 53 */ { "LightEnable", &d3d_ok<12, 0> },
        /* 54 */ { "GetLightEnable", &d3d_ok<12, 0> },
        /* 55 */ { "SetClipPlane", &dev_SetClipPlane },
        /* 56 */ { "GetClipPlane", &d3d_ok<12, 0> },
        /* 57 */ { "SetRenderState", &dev_SetRenderState },
        /* 58 */ { "GetRenderState", &dev_GetRenderState },
        /* 59 */ { "CreateStateBlock", &dev_CreateStateBlock },
        /* 60 */ { "BeginStateBlock", &d3d_ok<4, 0> },
        /* 61 */ { "EndStateBlock", &d3d_ok<8, 0> },
        /* 62 */ { "SetClipStatus", &d3d_ok<8, 0> },
        /* 63 */ { "GetClipStatus", &d3d_ok<8, 0> },
        /* 64 */ { "GetTexture", &dev_GetTexture },
        /* 65 */ { "SetTexture", &dev_SetTexture },
        /* 66 */ { "GetTextureStageState", &d3d_ok<16, 0> },
        /* 67 */ { "SetTextureStageState", &d3d_ok<16, 0> },
        /* 68 */ { "GetSamplerState", &dev_GetSamplerState },
        /* 69 */ { "SetSamplerState", &dev_SetSamplerState },
        /* 70 */ { "ValidateDevice", &d3d_ok<8, 0> },
        /* 71 */ { "SetPaletteEntries", &d3d_ok<12, 0> },
        /* 72 */ { "GetPaletteEntries", &d3d_ok<12, 0> },
        /* 73 */ { "SetCurrentTexturePalette", &d3d_ok<8, 0> },
        /* 74 */ { "GetCurrentTexturePalette", &d3d_ok<8, 0> },
        /* 75 */ { "SetScissorRect", &dev_SetScissorRect },
        /* 76 */ { "GetScissorRect", &dev_GetScissorRect },
        /* 77 */ { "SetSoftwareVertexProcessing", &d3d_ok<8, 0> },
        /* 78 */ { "GetSoftwareVertexProcessing", &d3d_ok<4, 0> },
        /* 79 */ { "SetNPatchMode", &d3d_ok<8, 0> },
        /* 80 */ { "GetNPatchMode", &d3d_ok<4, 0> },
        /* 81 */ { "DrawPrimitive", &dev_DrawPrimitive },
        /* 82 */ { "DrawIndexedPrimitive", &dev_DrawIndexedPrimitive },
        /* 83 */ { "DrawPrimitiveUP", &dev_DrawPrimitiveUP },
        /* 84 */ { "DrawIndexedPrimitiveUP", &dev_DrawIndexedPrimitiveUP },
        /* 85 */ { "ProcessVertices", &d3d_ok<28, 0> },
        /* 86 */ { "CreateVertexDeclaration", &dev_CreateVertexDeclaration },
        /* 87 */ { "SetVertexDeclaration", &dev_SetVertexDeclaration },
        /* 88 */ { "GetVertexDeclaration", &dev_GetVertexDeclaration },
        /* 89 */ { "SetFVF", &d3d_ok<8, 0> },
        /* 90 */ { "GetFVF", &d3d_ok<8, 0> },
        /* 91 */ { "CreateVertexShader", &dev_CreateVertexShader },
        /* 92 */ { "SetVertexShader", &dev_SetVertexShader },
        /* 93 */ { "GetVertexShader", &dev_GetVertexShader },
        /* 94 */ { "SetVertexShaderConstantF", &dev_SetVertexShaderConstantF },
        /* 95 */ { "GetVertexShaderConstantF", &d3d_ok<16, 0> },
        /* 96 */ { "SetVertexShaderConstantI", &dev_SetVertexShaderConstantI },
        /* 97 */ { "GetVertexShaderConstantI", &d3d_ok<16, 0> },
        /* 98 */ { "SetVertexShaderConstantB", &dev_SetVertexShaderConstantB },
        /* 99 */ { "GetVertexShaderConstantB", &d3d_ok<16, 0> },
        /* 100*/ { "SetStreamSource", &dev_SetStreamSource },
        /* 101*/ { "GetStreamSource", &dev_GetStreamSource },
        /* 102*/ { "SetStreamSourceFreq", &d3d_ok<12, 0> },
        /* 103*/ { "GetStreamSourceFreq", &d3d_ok<12, 0> },
        /* 104*/ { "SetIndices", &dev_SetIndices },
        /* 105*/ { "GetIndices", &dev_GetIndices },
        /* 106*/ { "CreatePixelShader", &dev_CreatePixelShader },
        /* 107*/ { "SetPixelShader", &dev_SetPixelShader },
        /* 108*/ { "GetPixelShader", &dev_GetPixelShader },
        /* 109*/ { "SetPixelShaderConstantF", &dev_SetPixelShaderConstantF },
        /* 110*/ { "GetPixelShaderConstantF", &d3d_ok<16, 0> },
        /* 111*/ { "SetPixelShaderConstantI", &dev_SetPixelShaderConstantI },
        /* 112*/ { "GetPixelShaderConstantI", &d3d_ok<16, 0> },
        /* 113*/ { "SetPixelShaderConstantB", &dev_SetPixelShaderConstantB },
        /* 114*/ { "GetPixelShaderConstantB", &d3d_ok<16, 0> },
        /* 115*/ { "DrawRectPatch", &d3d_ok<16, 0> },
        /* 116*/ { "DrawTriPatch", &d3d_ok<16, 0> },
        /* 117*/ { "DeletePatch", &d3d_ok<8, 0> },
        /* 118*/ { "CreateQuery", &dev_CreateQuery },
        /* 119*/ { "SetConvolutionMonoKernel", &d3d_ok<20, 0> },
        /* 120*/ { "ComposeRects", &d3d_ok<36, 0> },
        /* 121*/ { "PresentEx", &dev_PresentEx },
        /* 122*/ { "GetGPUThreadPriority", &d3d_ok<8, 0> },
        /* 123*/ { "SetGPUThreadPriority", &d3d_ok<8, 0> },
        /* 124*/ { "WaitForVBlank", &d3d_ok<8, 0> },
        /* 125*/ { "CheckResourceResidency", &d3d_ok<12, 0> },
        /* 126*/ { "SetMaximumFrameLatency", &d3d_ok<8, 0> },
        /* 127*/ { "GetMaximumFrameLatency", &d3d_ok<8, 0> },
        /* 128*/ { "CheckDeviceState", &d3d_ok<8, 0> },
        /* 129*/ { "CreateRenderTargetEx", &dev_CreateRenderTargetEx },
        /* 130*/ { "CreateOffscreenPlainSurfaceEx", &dev_CreateOffscreenPlainSurfaceEx },
        /* 131*/ { "CreateDepthStencilSurfaceEx", &dev_CreateDepthStencilSurfaceEx },
        /* 132*/ { "ResetEx", &dev_ResetEx },
        /* 133*/ { "GetDisplayModeEx", [](CpuCtx* c) { if (uint32_t p = arg32(c, 2)) fill_desktop_mode(c->mem, p, true); ret_stdcall(c, 16, 0); } },
    });

    g_vt_d3d9ex = com_create_vtable("IDirect3D9Ex", {
        /* 0  */ { "QueryInterface", &d3d_ok<12, 0x80004002u> },
        /* 1  */ { "AddRef", &d3d9_AddRef },
        /* 2  */ { "Release", &d3d9_Release },
        /* 3  */ { "RegisterSoftwareDevice", &d3d_ok<8, 0> },
        /* 4  */ { "GetAdapterCount", &d3d_ok<4, 1> },
        /* 5  */ { "GetAdapterIdentifier", &d3d9_GetAdapterIdentifier },
        /* 6  */ { "GetAdapterModeCount", &d3d9_GetAdapterModeCount },
        /* 7  */ { "EnumAdapterModes", &d3d9_EnumAdapterModes },
        /* 8  */ { "GetAdapterDisplayMode", &d3d9_GetAdapterDisplayMode },
        /* 9  */ { "CheckDeviceType", &d3d_ok<24, 0> },
        /* 10 */ { "CheckDeviceFormat", &d3d_ok<28, 0> },
        /* 11 */ { "CheckDeviceMultiSampleType", [](CpuCtx* c) {
            uint32_t mst = arg32(c, 5);
            if (mst == 0 || mst == 2 || mst == 4 || mst == 8) {
                if (uint32_t q = arg32(c, 6)) wr32(c->mem, q, 1);
                ret_stdcall(c, 28, 0);
            } else {
                ret_stdcall(c, 28, 0x8876086Au);
            }
        } },
        /* 12 */ { "CheckDepthStencilMatch", &d3d_ok<24, 0> },
        /* 13 */ { "CheckDeviceFormatConversion", &d3d_ok<20, 0> },
        /* 14 */ { "GetDeviceCaps", &d3d9_GetDeviceCaps },
        /* 15 */ { "GetAdapterMonitor", &d3d_ok<8, 0x00010001u> },
        /* 16 */ { "CreateDevice", &d3d9_CreateDevice },
        /* 17 */ { "GetAdapterModeCountEx", &d3d9_GetAdapterModeCountEx },
        /* 18 */ { "EnumAdapterModesEx", &d3d9_EnumAdapterModesEx },
        /* 19 */ { "GetAdapterDisplayModeEx", &d3d9_GetAdapterDisplayModeEx },
        /* 20 */ { "CreateDeviceEx", &d3d9_CreateDeviceEx },
        /* 21 */ { "GetAdapterLUID", &d3d_ok<12, 0> },
    });
}

void d3d9_Direct3DCreate9Ex(CpuCtx* ctx) {
    init_d3d9_vtables();
    uint32_t out = arg32(ctx, 1);
    auto* root = new D3D9Root();
    uint32_t obj = com_create_object(g_vt_d3d9ex, root);
    root->self_va = obj;
    if (out) wr32(ctx->mem, out, obj);
    std::fprintf(stderr, "[scarborough] Direct3DCreate9Ex() -> 0x%08x\n", obj);
    ret_stdcall(ctx, 8, 0);
}
void d3d9_D3DPERF_BeginEvent(CpuCtx* ctx) { ret_stdcall(ctx, 8, 0); }
void d3d9_D3DPERF_EndEvent(CpuCtx* ctx)   { ret_stdcall(ctx, 0, 0); }

} // namespace

uint32_t d3d9_helper_create_texture(CpuCtx* ctx, uint32_t dev_va, uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool) {
    init_d3d9_vtables();
    auto* dev = com_get<D3D9Device>(ctx, dev_va);
    auto* t = new D3D9Texture();
    t->dev = dev;
    t->orig_width = std::max(1u, w);
    t->orig_height = std::max(1u, h);
    t->rt_scale = 1;

    // Detect Bayonetta's hardcoded 720p DoF/Bloom pyramid RTs (320x176 -> 32x16) and scale to match display resolution
    if (dev && (usage & 1u) && !is_d3d_depth_fmt(fmt)) {
        bool is_dof_size =
            (w == 320 && h == 176) ||
            (w == 160 && h == 80)  ||
            (w == 80  && h == 48)  ||
            (w == 48  && h == 32)  ||
            (w == 32  && h == 16);
        bool is_sh_filter = (fmt == 114 /*R32F*/ || fmt == 113 /*A16B16G16R16F*/) &&
                            ((w == 256 && h == 256) || (w == 128 && h == 128));
        if (is_dof_size) {
            t->is_dof_rt = true;
            t->rt_scale = mods_get_effective_dof_scale(dev->height);
        } else if (is_sh_filter) {
            t->is_shadow_filter_rt = true;
            t->rt_scale = mods_get_effective_shadow_blur_scale();
        }
        if (t->is_dof_rt || t->is_shadow_filter_rt) {
            std::lock_guard<std::mutex> slk(dev->scaled_rt_mtx);
            dev->scaled_rt_textures.push_back(t);
        }
    }

    t->width = std::max(1u, t->orig_width * t->rt_scale);
    t->height = std::max(1u, t->orig_height * t->rt_scale);
    if (levels == 0) {
        if ((usage & 3u) && !(usage & 0x400u)) {
            t->levels = 1;
        } else {
            uint32_t m = 1, d = std::max(t->width, t->height);
            while (d > 1) { d >>= 1; ++m; }
            t->levels = m;
        }
    } else {
        t->levels = levels;
    }
    t->usage = usage;
    t->format = fmt;
    t->pool = pool;
    t->self_va = com_create_object(g_vt_tex, t);
    return t->self_va;
}

uint32_t d3d9_helper_create_cube_texture(CpuCtx* ctx, uint32_t dev_va, uint32_t edge, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool) {
    init_d3d9_vtables();
    auto* dev = com_get<D3D9Device>(ctx, dev_va);
    auto* t = new D3D9Texture();
    t->dev = dev;
    t->width = std::max(1u, edge);
    t->height = t->width;
    t->orig_width = t->width;
    t->orig_height = t->height;
    if (levels == 0) {
        uint32_t m = 1, d = t->width;
        while (d > 1) { d >>= 1; ++m; }
        t->levels = m;
    } else {
        t->levels = levels;
    }
    t->usage = usage;
    t->format = fmt;
    t->pool = pool;
    t->is_cube = true;
    t->self_va = com_create_object(g_vt_cubetex, t);
    return t->self_va;
}

void d3d9_helper_upload_dds_2d(CpuCtx* ctx, uint32_t tex_va, const uint8_t* dds, size_t dds_size) {
    auto* t = com_get<D3D9Texture>(ctx, tex_va);
    if (!t || dds_size <= 128) return;
    std::lock_guard<std::mutex> lk(t->mtx);
    size_t off = 128;
    t->mips[0].resize(t->levels);
    for (uint32_t lvl = 0; lvl < t->levels; ++lvl) {
        uint32_t lw = std::max(1u, t->width >> lvl);
        uint32_t lh = std::max(1u, t->height >> lvl);
        uint32_t need = calc_surface_bytes(lw, lh, t->format);
        if (off + need > dds_size) break;
        auto& m = t->mips[0][lvl];
        m.width = lw; m.height = lh;
        m.bytes.assign(dds + off, dds + off + need);
        m.dirty = true;
        off += need;
    }
    t->dirty = true;
}

void d3d9_helper_upload_dds_cube(CpuCtx* ctx, uint32_t tex_va, const uint8_t* dds, size_t dds_size) {
    auto* t = com_get<D3D9Texture>(ctx, tex_va);
    if (!t || dds_size <= 128) return;
    std::lock_guard<std::mutex> lk(t->mtx);
    size_t off = 128;
    for (int f = 0; f < 6; ++f) {
        t->mips[f].resize(t->levels);
        for (uint32_t lvl = 0; lvl < t->levels; ++lvl) {
            uint32_t lw = std::max(1u, t->width >> lvl);
            uint32_t need = calc_surface_bytes(lw, lw, t->format);
            if (off + need > dds_size) break;
            auto& m = t->mips[f][lvl];
            m.width = lw; m.height = lw;
            m.bytes.assign(dds + off, dds + off + need);
            m.dirty = true;
            off += need;
        }
    }
    t->dirty = true;
}

void d3d9_helper_upload_raw_2d(CpuCtx* ctx, uint32_t tex_va, const uint8_t* pixels, size_t size) {
    auto* t = com_get<D3D9Texture>(ctx, tex_va);
    if (!t || !pixels || size == 0) return;
    std::lock_guard<std::mutex> lk(t->mtx);
    uint32_t need = calc_surface_bytes(t->width, t->height, t->format);
    if (size < need) return;
    if (t->mips[0].empty()) t->mips[0].resize(std::max(1u, t->levels));
    auto& m = t->mips[0][0];
    m.width = t->width;
    m.height = t->height;
    m.bytes.assign(pixels, pixels + need);
    m.dirty = true;
    t->dirty = true;
}

void d3d9_helper_set_const_f(CpuCtx* ctx, uint32_t dev_va, bool is_ps, uint32_t start_reg, const float* data, uint32_t vec4_cnt) {
    auto* d = com_get<D3D9Device>(ctx, dev_va);
    if (!d || !data || start_reg >= 256) return;
    std::lock_guard<std::mutex> lk(d->cmd_mtx);
    uint32_t n = std::min(vec4_cnt, 256u - start_reg);
    if (is_ps) {
        std::memcpy(&d->ps_consts.c[start_reg * 4], data, n * 16);
        d->ps_consts_dirty = true;
    } else {
        std::memcpy(&d->vs_consts.c[start_reg * 4], data, n * 16);
        d->vs_consts_dirty = true;
    }
}

void register_d3d9_shims() {
    register_dll_export("d3d9.dll", "Direct3DCreate9Ex", &d3d9_Direct3DCreate9Ex);
    register_dll_export("d3d9.dll", "D3DPERF_BeginEvent", &d3d9_D3DPERF_BeginEvent);
    register_dll_export("d3d9.dll", "D3DPERF_EndEvent", &d3d9_D3DPERF_EndEvent);
}

} // namespace scarborough

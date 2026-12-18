// ---------------------------------------------------------------------------
// General NVN draw path on Vulkan.
//
// The recording layer has already resolved the game's NVN state and the
// offline build has translated its shaders to SPIR-V (nvn_spv.c). This block
// links the two: it builds a Vulkan pipeline and descriptor set from the
// shader reflection, uploads the guest's vertex/uniform/storage data, binds
// the guest textures and samplers, and replays the draw.
//
// It deliberately refuses what it cannot do correctly (runtime descriptor
// arrays, bindless pools, mesh/task stages and unknown reflection kinds) with a
// red line instead of drawing a wrong picture. Fixed arrays of directly bound
// textures and samplers use the NVN slot + element mapping established by the
// translator and the Metal replay. Geometry, tessellation, compute, buffer
// textures and bindless handles in the game's uniform buffers are replayed.
// The same file replays the operations that use no game program: the clears a
// load action cannot express and nvnCommandBufferDrawTexture, both drawn as one
// triangle with the built-in shaders in nvn_spv_builtin.h.
// ---------------------------------------------------------------------------
#include "nvn_spv.h"
#include "dmsh_chain.h"
#include "dmsh_abi.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static int copy_format(const tex_t *t, VkFormat *vf, size_t *bpp);

int prog_key(const prog_t *p, unsigned st, uint8_t key[8]);

static int shader_cache_dir(char *out, size_t n) {
    const char *e = nx_env("NX_NVN_SHADER_CACHE");
    if (e && *e) { snprintf(out, n, "%s", e); return 0; }
    snprintf(out, n, "%s/nxnative/shaders/b-%s", nx_cache_dir(), DMSH_CHAIN);
    return 0;
}

// Apple GPUs (and so Honeykrisp) expose no 24-bit depth format: D24 and
// D24S8 become the 32-bit float depth formats of the same aspect. As a render
// target that is a precision upgrade with the same comparisons; depth bytes
// are never handed back to the guest (depth/stencil copies are refused), so
// the storage layout difference does not leak. The Metal host substitutes the
// same way (nvn_fmt_mtl.c).
static VkFormat nvn_depth_format(int with_stencil) {
    VkFormat want = with_stencil ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_X8_D24_UNORM_PACK32;
    VkFormat fallback = with_stencil ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT;
    static VkFormat cached[2];
    if (cached[with_stencil]) return cached[with_stencil];
    VkFormatProperties p = {0};
    vkGetPhysicalDeviceFormatProperties(g_vk.physical, want, &p);
    uint32_t need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    cached[with_stencil] = (p.optimalTilingFeatures & need) == need ? want : fallback;
    return cached[with_stencil];
}

static VkFormat vkfmt(int f) {
    switch (f) {
    case NVN_FORMAT_R8: return VK_FORMAT_R8_UNORM;
    case NVN_FORMAT_R8SN: return VK_FORMAT_R8_SNORM;
    case NVN_FORMAT_R8UI: return VK_FORMAT_R8_UINT;
    case NVN_FORMAT_R8I: return VK_FORMAT_R8_SINT;
    case NVN_FORMAT_R16F: return VK_FORMAT_R16_SFLOAT;
    case NVN_FORMAT_R16: return VK_FORMAT_R16_UNORM;
    case NVN_FORMAT_R16SN: return VK_FORMAT_R16_SNORM;
    case NVN_FORMAT_R16UI: return VK_FORMAT_R16_UINT;
    case NVN_FORMAT_R16I: return VK_FORMAT_R16_SINT;
    case NVN_FORMAT_R32F: return VK_FORMAT_R32_SFLOAT;
    case NVN_FORMAT_R32UI: return VK_FORMAT_R32_UINT;
    case NVN_FORMAT_R32I: return VK_FORMAT_R32_SINT;
    case NVN_FORMAT_RG8: return VK_FORMAT_R8G8_UNORM;
    case NVN_FORMAT_RG8SN: return VK_FORMAT_R8G8_SNORM;
    case NVN_FORMAT_RG8UI: return VK_FORMAT_R8G8_UINT;
    case NVN_FORMAT_RG8I: return VK_FORMAT_R8G8_SINT;
    case NVN_FORMAT_RG16F: return VK_FORMAT_R16G16_SFLOAT;
    case NVN_FORMAT_RG16: return VK_FORMAT_R16G16_UNORM;
    case NVN_FORMAT_RG16SN: return VK_FORMAT_R16G16_SNORM;
    case NVN_FORMAT_RG16UI: return VK_FORMAT_R16G16_UINT;
    case NVN_FORMAT_RG16I: return VK_FORMAT_R16G16_SINT;
    case NVN_FORMAT_RG32F: return VK_FORMAT_R32G32_SFLOAT;
    case NVN_FORMAT_RG32UI: return VK_FORMAT_R32G32_UINT;
    case NVN_FORMAT_RG32I: return VK_FORMAT_R32G32_SINT;
    case NVN_FORMAT_RGB8: return VK_FORMAT_R8G8B8_UNORM;
    case NVN_FORMAT_RGB8SN: return VK_FORMAT_R8G8B8_SNORM;
    case NVN_FORMAT_RGB8UI: return VK_FORMAT_R8G8B8_UINT;
    case NVN_FORMAT_RGB8I: return VK_FORMAT_R8G8B8_SINT;
    case NVN_FORMAT_RGB16F: return VK_FORMAT_R16G16B16_SFLOAT;
    case NVN_FORMAT_RGB16: return VK_FORMAT_R16G16B16_UNORM;
    case NVN_FORMAT_RGB16SN: return VK_FORMAT_R16G16B16_SNORM;
    case NVN_FORMAT_RGB16UI: return VK_FORMAT_R16G16B16_UINT;
    case NVN_FORMAT_RGB16I: return VK_FORMAT_R16G16B16_SINT;
    case NVN_FORMAT_RGB32F: return VK_FORMAT_R32G32B32_SFLOAT;
    case NVN_FORMAT_RGB32UI: return VK_FORMAT_R32G32B32_UINT;
    case NVN_FORMAT_RGB32I: return VK_FORMAT_R32G32B32_SINT;
    case NVN_FORMAT_RGBA8: return VK_FORMAT_R8G8B8A8_UNORM;
    case NVN_FORMAT_RGBA8SN: return VK_FORMAT_R8G8B8A8_SNORM;
    case NVN_FORMAT_RGBA8UI: return VK_FORMAT_R8G8B8A8_UINT;
    case NVN_FORMAT_RGBA8I: return VK_FORMAT_R8G8B8A8_SINT;
    case NVN_FORMAT_RGBA16F: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case NVN_FORMAT_RGBA16: return VK_FORMAT_R16G16B16A16_UNORM;
    case NVN_FORMAT_RGBA16SN: return VK_FORMAT_R16G16B16A16_SNORM;
    case NVN_FORMAT_RGBA16UI: return VK_FORMAT_R16G16B16A16_UINT;
    case NVN_FORMAT_RGBA16I: return VK_FORMAT_R16G16B16A16_SINT;
    case NVN_FORMAT_RGBA32F: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case NVN_FORMAT_RGBA32UI: return VK_FORMAT_R32G32B32A32_UINT;
    case NVN_FORMAT_RGBA32I: return VK_FORMAT_R32G32B32A32_SINT;
    case NVN_FORMAT_RGBA8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case NVN_FORMAT_RGB10A2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case NVN_FORMAT_RGB10A2SN: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    // Vertex-fetch conversions: NVN's *_UI2F / *_I2F formats hand the shader a
    // float built from an unnormalized (scaled) integer, Vulkan's USCALED /
    // SSCALED formats, and RGB10A2I is the packed signed integer of its bits.
    case NVN_FORMAT_R8_UI2F: return VK_FORMAT_R8_USCALED;
    case NVN_FORMAT_R8_I2F: return VK_FORMAT_R8_SSCALED;
    case NVN_FORMAT_R16_UI2F: return VK_FORMAT_R16_USCALED;
    case NVN_FORMAT_R16_I2F: return VK_FORMAT_R16_SSCALED;
    case NVN_FORMAT_R32_UI2F: return VK_FORMAT_R32_UINT;
    case NVN_FORMAT_R32_I2F: return VK_FORMAT_R32_SINT;
    case NVN_FORMAT_RG8_UI2F: return VK_FORMAT_R8G8_USCALED;
    case NVN_FORMAT_RG8_I2F: return VK_FORMAT_R8G8_SSCALED;
    case NVN_FORMAT_RG16_UI2F: return VK_FORMAT_R16G16_USCALED;
    case NVN_FORMAT_RG16_I2F: return VK_FORMAT_R16G16_SSCALED;
    case NVN_FORMAT_RG32_UI2F: return VK_FORMAT_R32G32_UINT;
    case NVN_FORMAT_RG32_I2F: return VK_FORMAT_R32G32_SINT;
    case NVN_FORMAT_RGB8_UI2F: return VK_FORMAT_R8G8B8_USCALED;
    case NVN_FORMAT_RGB8_I2F: return VK_FORMAT_R8G8B8_SSCALED;
    case NVN_FORMAT_RGB16_UI2F: return VK_FORMAT_R16G16B16_USCALED;
    case NVN_FORMAT_RGB16_I2F: return VK_FORMAT_R16G16B16_SSCALED;
    case NVN_FORMAT_RGB32_UI2F: return VK_FORMAT_R32G32B32_UINT;
    case NVN_FORMAT_RGB32_I2F: return VK_FORMAT_R32G32B32_SINT;
    case NVN_FORMAT_RGBA8_UI2F: return VK_FORMAT_R8G8B8A8_USCALED;
    case NVN_FORMAT_RGBA8_I2F: return VK_FORMAT_R8G8B8A8_SSCALED;
    case NVN_FORMAT_RGBA16_UI2F: return VK_FORMAT_R16G16B16A16_USCALED;
    case NVN_FORMAT_RGBA16_I2F: return VK_FORMAT_R16G16B16A16_SSCALED;
    case NVN_FORMAT_RGBA32_UI2F: return VK_FORMAT_R32G32B32A32_UINT;
    case NVN_FORMAT_RGBA32_I2F: return VK_FORMAT_R32G32B32A32_SINT;
    case NVN_FORMAT_RGB10A2I: return VK_FORMAT_A2B10G10R10_SINT_PACK32;
    case NVN_FORMAT_RGB10A2_UI2F: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case NVN_FORMAT_RGB10A2_I2F: return VK_FORMAT_A2B10G10R10_SINT_PACK32;
    case NVN_FORMAT_R11G11B10F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    // The packed 16-bit family, by its NVN name order: RGB* puts red in the high
    // bits (as the Metal table's r/b swap says), BGR* puts blue there. The
    // alpha-less members read alpha as 1 (nvn_fmt_no_alpha).
    case NVN_FORMAT_RGB5: return VK_FORMAT_R5G5B5A1_UNORM_PACK16;
    case NVN_FORMAT_RGB565: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case NVN_FORMAT_RGB5A1: return VK_FORMAT_R5G5B5A1_UNORM_PACK16;
    case NVN_FORMAT_RGBA4: return VK_FORMAT_R4G4B4A4_UNORM_PACK16;
    case NVN_FORMAT_BGR565: return VK_FORMAT_B5G6R5_UNORM_PACK16;
    case NVN_FORMAT_BGR5: return VK_FORMAT_B5G5R5A1_UNORM_PACK16;
    case NVN_FORMAT_BGR5A1: return VK_FORMAT_B5G5R5A1_UNORM_PACK16;
    case NVN_FORMAT_A1BGR5: return VK_FORMAT_A1B5G5R5_UNORM_PACK16;
    case NVN_FORMAT_BGRX8: return VK_FORMAT_B8G8R8A8_UNORM;
    case NVN_FORMAT_BGRX8_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case NVN_FORMAT_DEPTH16: return VK_FORMAT_D16_UNORM;
    case NVN_FORMAT_DEPTH24: return nvn_depth_format(0);
    case NVN_FORMAT_DEPTH32F: return VK_FORMAT_D32_SFLOAT;
    case NVN_FORMAT_DEPTH24_STENCIL8: return nvn_depth_format(1);
    case NVN_FORMAT_DEPTH32F_STENCIL8: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    case NVN_FORMAT_STENCIL8: return VK_FORMAT_S8_UINT;
    case NVN_FORMAT_BGRA8: return VK_FORMAT_B8G8R8A8_UNORM;
    case NVN_FORMAT_BGRA8_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case NVN_FORMAT_RGBA_DXT1: case NVN_FORMAT_RGB_DXT1: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_DXT1_SRGB: case NVN_FORMAT_RGB_DXT1_SRGB: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_DXT3: return VK_FORMAT_BC2_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_DXT3_SRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_DXT5: return VK_FORMAT_BC3_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_DXT5_SRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
    case NVN_FORMAT_RGTC1_UNORM: return VK_FORMAT_BC4_UNORM_BLOCK;
    case NVN_FORMAT_RGTC1_SNORM: return VK_FORMAT_BC4_SNORM_BLOCK;
    case NVN_FORMAT_RGTC2_UNORM: return VK_FORMAT_BC5_UNORM_BLOCK;
    case NVN_FORMAT_RGTC2_SNORM: return VK_FORMAT_BC5_SNORM_BLOCK;
    case NVN_FORMAT_BPTC_UNORM: return VK_FORMAT_BC7_UNORM_BLOCK;
    case NVN_FORMAT_BPTC_UNORM_SRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
    case NVN_FORMAT_BPTC_SFLOAT: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
    case NVN_FORMAT_BPTC_UFLOAT: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_4x4: return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_5x4: return VK_FORMAT_ASTC_5x4_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_5x5: return VK_FORMAT_ASTC_5x5_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_6x5: return VK_FORMAT_ASTC_6x5_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_6x6: return VK_FORMAT_ASTC_6x6_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_8x5: return VK_FORMAT_ASTC_8x5_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_8x6: return VK_FORMAT_ASTC_8x6_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_8x8: return VK_FORMAT_ASTC_8x8_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_10x5: return VK_FORMAT_ASTC_10x5_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_10x6: return VK_FORMAT_ASTC_10x6_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_10x8: return VK_FORMAT_ASTC_10x8_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_10x10: return VK_FORMAT_ASTC_10x10_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_12x10: return VK_FORMAT_ASTC_12x10_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_12x12: return VK_FORMAT_ASTC_12x12_UNORM_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_4x4_SRGB: return VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_5x4_SRGB: return VK_FORMAT_ASTC_5x4_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_5x5_SRGB: return VK_FORMAT_ASTC_5x5_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_6x5_SRGB: return VK_FORMAT_ASTC_6x5_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_6x6_SRGB: return VK_FORMAT_ASTC_6x6_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_8x5_SRGB: return VK_FORMAT_ASTC_8x5_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_8x6_SRGB: return VK_FORMAT_ASTC_8x6_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_8x8_SRGB: return VK_FORMAT_ASTC_8x8_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_10x5_SRGB: return VK_FORMAT_ASTC_10x5_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_10x6_SRGB: return VK_FORMAT_ASTC_10x6_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_10x8_SRGB: return VK_FORMAT_ASTC_10x8_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_10x10_SRGB: return VK_FORMAT_ASTC_10x10_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_12x10_SRGB: return VK_FORMAT_ASTC_12x10_SRGB_BLOCK;
    case NVN_FORMAT_RGBA_ASTC_12x12_SRGB: return VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
    // RGBX: Vulkan has no X component; the RGBA format of the same size holds
    // the same texels and a sampled view reads alpha as 1 (nvn_fmt_no_alpha).
    case NVN_FORMAT_RGBX8: return VK_FORMAT_R8G8B8A8_UNORM;
    case NVN_FORMAT_RGBX8SN: return VK_FORMAT_R8G8B8A8_SNORM;
    case NVN_FORMAT_RGBX8UI: return VK_FORMAT_R8G8B8A8_UINT;
    case NVN_FORMAT_RGBX8I: return VK_FORMAT_R8G8B8A8_SINT;
    case NVN_FORMAT_RGBX8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case NVN_FORMAT_RGBX16F: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case NVN_FORMAT_RGBX16: return VK_FORMAT_R16G16B16A16_UNORM;
    case NVN_FORMAT_RGBX16SN: return VK_FORMAT_R16G16B16A16_SNORM;
    case NVN_FORMAT_RGBX32F: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case NVN_FORMAT_RGB9E5F: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    default: return VK_FORMAT_UNDEFINED;
    }
}

static VkFilter vkfilter_mag(int f) { return f == NVN_MAG_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; }
static VkFilter vkfilter_min(int f) { return (f == NVN_MIN_FILTER_LINEAR || f == NVN_MIN_FILTER_LINEAR_MIPMAP_NEAREST || f == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; }
static VkSamplerMipmapMode vkmip(int f) { return (f == NVN_MIN_FILTER_NEAREST_MIPMAP_LINEAR || f == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST; }
static VkSamplerAddressMode vkwrap(int w) {
    switch (w) {
    case NVN_WRAP_MODE_REPEAT: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: case NVN_WRAP_MODE_CLAMP_TO_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case NVN_WRAP_MODE_CLAMP_TO_EDGE: case NVN_WRAP_MODE_CLAMP: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case NVN_WRAP_MODE_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}
static VkCompareOp vkcmp(int f) {
    switch (f) {
    case NVN_COMPARE_FUNC_NEVER: return VK_COMPARE_OP_NEVER;
    case NVN_COMPARE_FUNC_LESS: return VK_COMPARE_OP_LESS;
    case NVN_COMPARE_FUNC_EQUAL: return VK_COMPARE_OP_EQUAL;
    case NVN_COMPARE_FUNC_LEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case NVN_COMPARE_FUNC_GREATER: return VK_COMPARE_OP_GREATER;
    case NVN_COMPARE_FUNC_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
    case NVN_COMPARE_FUNC_GEQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}
static VkStencilOp vkstop(int o) {
    switch (o) {
    case NVN_STENCIL_OP_ZERO: return VK_STENCIL_OP_ZERO;
    case NVN_STENCIL_OP_REPLACE: return VK_STENCIL_OP_REPLACE;
    case NVN_STENCIL_OP_INCR: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case NVN_STENCIL_OP_DECR: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case NVN_STENCIL_OP_INVERT: return VK_STENCIL_OP_INVERT;
    case NVN_STENCIL_OP_INCR_WRAP: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case NVN_STENCIL_OP_DECR_WRAP: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}
static VkBlendFactor vkbfac(int f) {
    switch (f) {
    case NVN_BLEND_FUNC_ZERO: return VK_BLEND_FACTOR_ZERO;
    case NVN_BLEND_FUNC_ONE: return VK_BLEND_FACTOR_ONE;
    case NVN_BLEND_FUNC_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
    case NVN_BLEND_FUNC_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case NVN_BLEND_FUNC_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
    case NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case NVN_BLEND_FUNC_DST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
    case NVN_BLEND_FUNC_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case NVN_BLEND_FUNC_DST_COLOR: return VK_BLEND_FACTOR_DST_COLOR;
    case NVN_BLEND_FUNC_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case NVN_BLEND_FUNC_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case NVN_BLEND_FUNC_SRC1_COLOR: return VK_BLEND_FACTOR_SRC1_COLOR;
    case NVN_BLEND_FUNC_ONE_MINUS_SRC1_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case NVN_BLEND_FUNC_SRC1_ALPHA: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case NVN_BLEND_FUNC_ONE_MINUS_SRC1_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case NVN_BLEND_FUNC_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case NVN_BLEND_FUNC_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case NVN_BLEND_FUNC_CONSTANT_ALPHA: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case NVN_BLEND_FUNC_ONE_MINUS_CONSTANT_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}
static VkLogicOp vklogic(int o) {
    switch (o) {
    case NVN_LOGIC_OP_CLEAR: return VK_LOGIC_OP_CLEAR;
    case NVN_LOGIC_OP_AND: return VK_LOGIC_OP_AND;
    case NVN_LOGIC_OP_AND_REVERSE: return VK_LOGIC_OP_AND_REVERSE;
    case NVN_LOGIC_OP_AND_INVERTED: return VK_LOGIC_OP_AND_INVERTED;
    case NVN_LOGIC_OP_NOOP: return VK_LOGIC_OP_NO_OP;
    case NVN_LOGIC_OP_XOR: return VK_LOGIC_OP_XOR;
    case NVN_LOGIC_OP_OR: return VK_LOGIC_OP_OR;
    case NVN_LOGIC_OP_NOR: return VK_LOGIC_OP_NOR;
    case NVN_LOGIC_OP_EQUIV: return VK_LOGIC_OP_EQUIVALENT;
    case NVN_LOGIC_OP_INVERT: return VK_LOGIC_OP_INVERT;
    case NVN_LOGIC_OP_OR_REVERSE: return VK_LOGIC_OP_OR_REVERSE;
    case NVN_LOGIC_OP_COPY_INVERTED: return VK_LOGIC_OP_COPY_INVERTED;
    case NVN_LOGIC_OP_OR_INVERTED: return VK_LOGIC_OP_OR_INVERTED;
    case NVN_LOGIC_OP_NAND: return VK_LOGIC_OP_NAND;
    case NVN_LOGIC_OP_SET: return VK_LOGIC_OP_SET;
    default: return VK_LOGIC_OP_COPY;
    }
}
static VkBlendOp vkbeq(int e) {
    switch (e) {
    case NVN_BLEND_EQUATION_SUB: return VK_BLEND_OP_SUBTRACT;
    case NVN_BLEND_EQUATION_REVERSE_SUB: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case NVN_BLEND_EQUATION_MIN: return VK_BLEND_OP_MIN;
    case NVN_BLEND_EQUATION_MAX: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}
// Fixed-function fallback for the Porter-Duff advanced modes. The native
// VK_EXT_blend_operation_advanced path below handles the complete equations
// when the device capabilities and NVN state match. On other devices these
// factors preserve the modes expressible with ordinary Vulkan blending.
static blend_st adv_blend(blend_st b) {
    if (!b.adv) return b;
    enum { Z = NVN_BLEND_FUNC_ZERO, O = NVN_BLEND_FUNC_ONE, SA = NVN_BLEND_FUNC_SRC_ALPHA,
           ISA = NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, DA = NVN_BLEND_FUNC_DST_ALPHA,
           IDA = NVN_BLEND_FUNC_ONE_MINUS_DST_ALPHA };
    // {source, destination} for colour, then for alpha
    static const uint8_t pd[][4] = {
        [NVN_BLEND_ADVANCED_MODE_ZERO] = {Z, Z, Z, Z},
        [NVN_BLEND_ADVANCED_MODE_SRC] = {O, Z, O, Z},
        [NVN_BLEND_ADVANCED_MODE_DST] = {Z, O, Z, O},
        [NVN_BLEND_ADVANCED_MODE_SRC_OVER] = {O, ISA, O, ISA},
        [NVN_BLEND_ADVANCED_MODE_DST_OVER] = {IDA, O, IDA, O},
        [NVN_BLEND_ADVANCED_MODE_SRC_IN] = {DA, Z, DA, Z},
        [NVN_BLEND_ADVANCED_MODE_DST_IN] = {Z, SA, Z, SA},
        [NVN_BLEND_ADVANCED_MODE_SRC_OUT] = {IDA, Z, IDA, Z},
        [NVN_BLEND_ADVANCED_MODE_DST_OUT] = {Z, ISA, Z, ISA},
        [NVN_BLEND_ADVANCED_MODE_SRC_ATOP] = {DA, ISA, Z, O},
        [NVN_BLEND_ADVANCED_MODE_DST_ATOP] = {IDA, SA, O, Z},
        [NVN_BLEND_ADVANCED_MODE_XOR] = {IDA, ISA, IDA, ISA},
        [NVN_BLEND_ADVANCED_MODE_PLUS] = {O, O, O, O},
        [NVN_BLEND_ADVANCED_MODE_PLUS_CLAMPED] = {O, O, O, O},
        [NVN_BLEND_ADVANCED_MODE_PLUS_CLAMPED_ALPHA] = {O, O, O, O},
    };
    const uint8_t *f = b.adv < sizeof pd / sizeof *pd && pd[b.adv][0] ? pd[b.adv] : NULL;
    if (!f || b.adv_ovl || (b.adv_npm && f[0] != O && f[0] != Z)) {
        static uint64_t seen;
        if (!(seen >> (b.adv & 63) & 1)) {
            seen |= 1ull << (b.adv & 63);
            LOG("[RED] advanced blend mode %#x (overlap %d, %spremultiplied source) has no fixed-function equivalent: the state's blend functions are used",
                (unsigned)b.adv, (int)b.adv_ovl, b.adv_npm ? "not " : "");
        }
        return b;
    }
    b.src_rgb = b.adv_npm && f[0] == O ? SA : f[0];
    b.dst_rgb = f[1]; b.src_a = f[2]; b.dst_a = f[3];
    b.eq_rgb = b.eq_a = NVN_BLEND_EQUATION_ADD;
    return b;
}
// Vulkan advanced blend equations map directly to these NVN modes. Only use
// them when the device reports all operations and supports the requested
// overlap and premultiplication state.
static int nvn_advanced_blend_op(unsigned mode, VkBlendOp *out) {
    switch (mode) {
    case NVN_BLEND_ADVANCED_MODE_ZERO: *out = VK_BLEND_OP_ZERO_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_SRC: *out = VK_BLEND_OP_SRC_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_DST: *out = VK_BLEND_OP_DST_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_SRC_OVER: *out = VK_BLEND_OP_SRC_OVER_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_DST_OVER: *out = VK_BLEND_OP_DST_OVER_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_SRC_IN: *out = VK_BLEND_OP_SRC_IN_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_DST_IN: *out = VK_BLEND_OP_DST_IN_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_SRC_OUT: *out = VK_BLEND_OP_SRC_OUT_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_DST_OUT: *out = VK_BLEND_OP_DST_OUT_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_SRC_ATOP: *out = VK_BLEND_OP_SRC_ATOP_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_DST_ATOP: *out = VK_BLEND_OP_DST_ATOP_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_XOR: *out = VK_BLEND_OP_XOR_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_PLUS: *out = VK_BLEND_OP_PLUS_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_PLUS_CLAMPED: *out = VK_BLEND_OP_PLUS_CLAMPED_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_PLUS_CLAMPED_ALPHA: *out = VK_BLEND_OP_PLUS_CLAMPED_ALPHA_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_PLUS_DARKER: *out = VK_BLEND_OP_PLUS_DARKER_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_MULTIPLY: *out = VK_BLEND_OP_MULTIPLY_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_SCREEN: *out = VK_BLEND_OP_SCREEN_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_OVERLAY: *out = VK_BLEND_OP_OVERLAY_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_DARKEN: *out = VK_BLEND_OP_DARKEN_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_LIGHTEN: *out = VK_BLEND_OP_LIGHTEN_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_COLORDODGE: *out = VK_BLEND_OP_COLORDODGE_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_COLORBURN: *out = VK_BLEND_OP_COLORBURN_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_HARDLIGHT: *out = VK_BLEND_OP_HARDLIGHT_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_SOFTLIGHT: *out = VK_BLEND_OP_SOFTLIGHT_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_DIFFERENCE: *out = VK_BLEND_OP_DIFFERENCE_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_MINUS: *out = VK_BLEND_OP_MINUS_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_MINUS_CLAMPED: *out = VK_BLEND_OP_MINUS_CLAMPED_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_EXCLUSION: *out = VK_BLEND_OP_EXCLUSION_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_CONTRAST: *out = VK_BLEND_OP_CONTRAST_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_INVERT: *out = VK_BLEND_OP_INVERT_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_INVERT_RGB: *out = VK_BLEND_OP_INVERT_RGB_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_INVERT_OVG: *out = VK_BLEND_OP_INVERT_OVG_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_LINEARDODGE: *out = VK_BLEND_OP_LINEARDODGE_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_LINEARBURN: *out = VK_BLEND_OP_LINEARBURN_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_VIVIDLIGHT: *out = VK_BLEND_OP_VIVIDLIGHT_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_LINEARLIGHT: *out = VK_BLEND_OP_LINEARLIGHT_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_PINLIGHT: *out = VK_BLEND_OP_PINLIGHT_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_HARDMIX: *out = VK_BLEND_OP_HARDMIX_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_RED: *out = VK_BLEND_OP_RED_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_GREEN: *out = VK_BLEND_OP_GREEN_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_BLUE: *out = VK_BLEND_OP_BLUE_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_HSL_HUE: *out = VK_BLEND_OP_HSL_HUE_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_HSL_SATURATION: *out = VK_BLEND_OP_HSL_SATURATION_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_HSL_COLOR: *out = VK_BLEND_OP_HSL_COLOR_EXT; return 1;
    case NVN_BLEND_ADVANCED_MODE_HSL_LUMINOSITY: *out = VK_BLEND_OP_HSL_LUMINOSITY_EXT; return 1;
    default: return 0;
    }
}

static int nvn_advanced_blend_supported(blend_st b, int ncolor, VkBlendOp *op) {
    const VkPhysicalDeviceBlendOperationAdvancedPropertiesEXT *p = &g_vk.caps.advanced_blend_properties;
    if (!b.adv || !nx_vk_supports_extension(&g_vk, VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME) ||
        !p->advancedBlendAllOperations || ncolor > (int)p->advancedBlendMaxColorAttachments ||
        (b.adv_npm && !p->advancedBlendNonPremultipliedSrcColor) ||
        b.adv_dst_free || b.adv_ovl > NVN_BLEND_ADVANCED_OVERLAP_CONJOINT ||
        (b.adv_ovl && !p->advancedBlendCorrelatedOverlap)) return 0;
    return nvn_advanced_blend_op((unsigned)b.adv, op);
}

static VkPrimitiveTopology vktopo(int p) {
    switch (p) {
    case NVN_DRAW_PRIMITIVE_POINTS: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case NVN_DRAW_PRIMITIVE_LINES: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case NVN_DRAW_PRIMITIVE_LINE_LOOP: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;   // loop has no Vulkan equivalent; first vertex is re-appended by the caller when needed
    case NVN_DRAW_PRIMITIVE_LINE_STRIP: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case NVN_DRAW_PRIMITIVE_TRIANGLES: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case NVN_DRAW_PRIMITIVE_TRIANGLE_FAN: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    case NVN_DRAW_PRIMITIVE_PATCHES: return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}
static int nvkd_expand_segment(int prim, const uint32_t *src, size_t count,
                               uint32_t *dst, size_t capacity, size_t *written) {
    size_t need = 0;
    switch (prim) {
    case NVN_DRAW_PRIMITIVE_LINE_LOOP: need = count >= 2 ? count * 2 : 0; break;
    case NVN_DRAW_PRIMITIVE_QUADS: need = (count / 4) * 6; break;
    case NVN_DRAW_PRIMITIVE_QUAD_STRIP: need = count >= 4 ? ((count - 2) / 2) * 6 : 0; break;
    case NVN_DRAW_PRIMITIVE_POLYGON: need = count >= 3 ? (count - 2) * 3 : 0; break;
    default: return -1;
    }
    if (need > capacity - *written) return -1;
    size_t n = *written;
    if (prim == NVN_DRAW_PRIMITIVE_LINE_LOOP) {
        for (size_t i = 0; i + 1 < count; i++) { dst[n++] = src[i]; dst[n++] = src[i + 1]; }
        dst[n++] = src[count - 1]; dst[n++] = src[0];
    } else if (prim == NVN_DRAW_PRIMITIVE_QUADS) {
        for (size_t i = 0; i + 3 < count; i += 4) {
            dst[n++] = src[i]; dst[n++] = src[i + 1]; dst[n++] = src[i + 2];
            dst[n++] = src[i + 2]; dst[n++] = src[i + 3]; dst[n++] = src[i];
        }
    } else if (prim == NVN_DRAW_PRIMITIVE_QUAD_STRIP) {
        for (size_t i = 0; i + 3 < count; i += 2) {
            dst[n++] = src[i]; dst[n++] = src[i + 1]; dst[n++] = src[i + 3];
            dst[n++] = src[i]; dst[n++] = src[i + 3]; dst[n++] = src[i + 2];
        }
    } else {
        for (size_t i = 1; i + 1 < count; i++) {
            dst[n++] = src[0]; dst[n++] = src[i]; dst[n++] = src[i + 1];
        }
    }
    *written = n;
    return 0;
}
static int nvkd_expand_primitive(int prim, const uint32_t *src, size_t count,
                                 int restart, uint32_t restart_index,
                                 uint32_t **out, uint32_t *out_count) {
    if (count > SIZE_MAX / (3 * sizeof(uint32_t))) return -1;
    size_t capacity = count * 3;
    uint32_t *dst = capacity ? malloc(capacity * sizeof *dst) : NULL;
    if (capacity && !dst) return -1;
    size_t written = 0, start = 0;
    for (size_t i = 0; i <= count; i++) {
        if (i != count && (!restart || src[i] != restart_index)) continue;
        if (nvkd_expand_segment(prim, src + start, i - start, dst, capacity, &written) != 0) {
            free(dst); return -1;
        }
        start = i + 1;
    }
    if (written > UINT32_MAX) { free(dst); return -1; }
    *out = dst;
    *out_count = (uint32_t)written;
    return 0;
}
static int geo_topo_index(VkPrimitiveTopology t) {
    // dmsh_build's geometry variants: 0 points, 1 lines, 2 lines with
    // adjacency, 3 triangles, 4 triangles with adjacency.
    switch (t) {
    case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return 0;
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return 1;
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY:
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return 2;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return 3;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY:
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return 4;
    default: return -1;
    }
}

// Some programs cycle through dozens of render states every frame. Retain
// those pipelines so the replay does not repeatedly rebuild and retire them.
enum { GRAPHICS_PIPELINE_VARIANTS = 64 };
typedef struct {
    uint64_t key;
    VkRenderPass render_pass;
    VkPipeline pipeline;
} graphics_pipeline_variant;

typedef struct {
    uint64_t serial; int state;         // 0 not built, 1 ready, -1 failed
    uint64_t cserial[6];              // the program bound to each stage
    nvn_shader sh[6]; int have[6]; uint32_t loaded;
    VkShaderModule mod[6];
    nvn_shader gsh[5]; int ghave[5];    // geometry variants by input topology (0 is sh[2] / mod[2])
    VkShaderModule gmod[5];
    VkDescriptorSetLayout setl;
    int push_descriptors;
    VkShaderStageFlags push_stages;
    VkPipelineLayout pl;
    graphics_pipeline_variant variants[GRAPHICS_PIPELINE_VARIANTS];
    VkPipeline cpipe; uint64_t cpipe_key;
    int has_alpha, alpha_ref_id, alpha_mask_id;
    uint32_t draw_total_desc, draw_write_cap;
    uint32_t vloc_mask;
    int has_push;
    uint64_t vhash, vhash_gen;         // cached vertex-input hash for g_vstate_gen
    uint64_t vlayout_gen;              // cached vertex layout fields for g_vstate_gen
    uint32_t vused_mask, vunknown_mask;
    uint32_t vstream_end[16];
} prog_vk;
static prog_vk *g_pvks;
static size_t g_npvk, g_cpvk;
// The hash holds indices so it remains valid when the shader table grows.
static size_t *g_program_slots, g_program_slot_count;

static uint32_t nvn_vk_descriptor_limit(VkDescriptorType type) {
    const VkPhysicalDeviceLimits *l = &g_vk.caps.props.limits;
    uint32_t per_set = 0, per_stage = 0;
    switch (type) {
    case VK_DESCRIPTOR_TYPE_SAMPLER:
        per_set = l->maxDescriptorSetSamplers; per_stage = l->maxPerStageDescriptorSamplers; break;
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        per_set = l->maxDescriptorSetSamplers < l->maxDescriptorSetSampledImages ? l->maxDescriptorSetSamplers : l->maxDescriptorSetSampledImages;
        per_stage = l->maxPerStageDescriptorSamplers < l->maxPerStageDescriptorSampledImages ? l->maxPerStageDescriptorSamplers : l->maxPerStageDescriptorSampledImages; break;
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        per_set = l->maxDescriptorSetSampledImages; per_stage = l->maxPerStageDescriptorSampledImages; break;
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        per_set = l->maxDescriptorSetStorageImages; per_stage = l->maxPerStageDescriptorStorageImages; break;
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        per_set = l->maxDescriptorSetSampledImages; per_stage = l->maxPerStageDescriptorSampledImages; break;
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        per_set = l->maxDescriptorSetStorageImages; per_stage = l->maxPerStageDescriptorStorageImages; break;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        per_set = l->maxDescriptorSetUniformBuffers; per_stage = l->maxPerStageDescriptorUniformBuffers; break;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        per_set = l->maxDescriptorSetUniformBuffersDynamic; per_stage = l->maxPerStageDescriptorUniformBuffers; break;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        per_set = l->maxDescriptorSetStorageBuffers; per_stage = l->maxPerStageDescriptorStorageBuffers; break;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
        per_set = l->maxDescriptorSetStorageBuffersDynamic; per_stage = l->maxPerStageDescriptorStorageBuffers; break;
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
        per_set = l->maxDescriptorSetInputAttachments; per_stage = l->maxPerStageDescriptorInputAttachments; break;
    default: return 0;
    }
    return per_set < per_stage ? per_set : per_stage;
}

static size_t pvk_slot(const uint64_t cserial[6]) {
    uint64_t hash = 1469598103934665603ull;
    for (int stage = 0; stage < 6; stage++) {
        hash ^= cserial[stage];
        hash *= 1099511628211ull;
    }
    size_t mask = g_program_slot_count - 1;
    size_t slot = (size_t)(hash ^ (hash >> 32)) & mask;
    while (g_program_slots[slot]) {
        size_t index = g_program_slots[slot] - 1;
        if (!memcmp(g_pvks[index].cserial, cserial, sizeof g_pvks[index].cserial)) break;
        slot = (slot + 1) & mask;
    }
    return slot;
}

static void pvk_grow_slots(void) {
    size_t count = g_program_slot_count ? g_program_slot_count * 2 : 64;
    size_t *slots = calloc(count, sizeof *slots);
    if (!slots) die("NVN Vulkan backend: cannot grow the program index");
    free(g_program_slots);
    g_program_slots = slots;
    g_program_slot_count = count;
    for (size_t i = 0; i < g_npvk; i++)
        g_program_slots[pvk_slot(g_pvks[i].cserial)] = i + 1;
}
static int stage_index(const char *s) {
    // dmsh_build.py writes the long names; the tests use the short ones.
    if (!strcmp(s, "vs") || !strcmp(s, "vertex")) return 0;
    if (!strcmp(s, "ps") || !strcmp(s, "pixel") || !strcmp(s, "fragment")) return 1;
    if (!strcmp(s, "gs") || !strcmp(s, "geometry")) return 2;
    if (!strcmp(s, "hs") || !strcmp(s, "hull") || !strcmp(s, "tess_control")) return 3;
    if (!strcmp(s, "ds") || !strcmp(s, "domain") || !strcmp(s, "tess_evaluation")) return 4;
    if (!strcmp(s, "cs") || !strcmp(s, "compute")) return 5;
    return -1;
}
// Load the stages a bound program object holds. A program carries its own
// stage(s) — one per shader, as the reflection says — and a game may bind the
// same object for several stage slots (Unity binds one program per stage).
static void pvk_load_program(prog_vk *pv, const prog_t *p, const char *dir) {
    for (unsigned i = 0; i < p->nstage && i < 6; i++) {
        uint8_t key[8];
        if (!prog_key(p, i, key)) continue;
        char hex[17]; nvn_shader_key_hex(key, hex);
        nvn_shader sh;
        if (nvn_shader_load(dir, hex, &sh) != 0) {
            LOG("[RED] [nvn/vk] shader %s (stage %u): %s (build it with dm/gfx/tools/dmsh_build.py)", hex, i, sh.load_error);
            continue;
        }
        if (!strcmp(sh.stage, "mesh") || !strcmp(sh.stage, "task")) {
            LOG("[RED] [nvn/vk] shader %s is an NVN2 %s stage: mesh/task replay is not implemented", hex, sh.stage);
            nvn_shader_free(&sh);
            pv->state = -1;
            return;
        }
        int st = stage_index(sh.stage);
        if (st < 0) st = (int)i;
        if (st >= 6) { nvn_shader_free(&sh); continue; }
        pv->sh[st] = sh; pv->have[st] = 1; pv->loaded |= 1u << st;
    }
}
// The combination the bound stage slots name: each graphics (and compute)
// stage's shader comes from the program that last claimed it, as NVN's
// per-stage program binding does (the Metal host's bind_stages).
// A graphics draw combines the draw stages (0-4); a dispatch is the compute
// stage (5) alone. NVN binds the compute program independently and it stays
// bound across draws, so a combination key that included stage 5 mixed a
// leftover compute program into graphics pipelines: its ubo_ptr bindings then
// had no place in the draw's descriptor set (Super Mario Odyssey's effect
// passes after the first compute dispatch). mask selects the stages.
static uint8_t desc_kind_of(const nvn_desc_bind *d, const nvn_refl_bind *r) {
    int support = r ? !strcmp(r->kind, DMSH_KIND_SUPPORT) : !strcmp(d->name, "support_buffer");
    if (support) return NVDK_SUPPORT;
    if (!r) return NVDK_UNKNOWN;
    const char *k = r->kind;
    if (!strcmp(k, DMSH_KIND_C1)) return NVDK_C1;
    if (!strcmp(k, DMSH_KIND_DRVCB)) return NVDK_DRVCB;
    if (!strcmp(k, DMSH_KIND_CBUF)) return NVDK_CBUF;
    if (!strcmp(k, DMSH_KIND_SBUF)) return NVDK_SBUF;
    if (!strcmp(k, DMSH_KIND_SBUF_PUSH)) return NVDK_SBUF_PUSH;
    if (!strcmp(k, DMSH_KIND_SBUF_UBO)) return NVDK_SBUF_UBO;
    if (!strcmp(k, DMSH_KIND_CBSIZE)) return NVDK_CBSIZE;
    if (!strcmp(k, DMSH_KIND_SBLEN)) return NVDK_SBLEN;
    if (!strcmp(k, DMSH_KIND_GMEM_MAP)) return NVDK_GMEM_MAP;
    if (!strcmp(k, DMSH_KIND_GMEM_LOG)) return NVDK_GMEM_LOG;
    if (!strcmp(k, DMSH_KIND_TBIAS) || !strcmp(k, DMSH_KIND_BORDER) || !strcmp(k, DMSH_KIND_GEOMETRY)) return NVDK_ZERO2K;
    if (!strcmp(k, DMSH_KIND_TBUF)) return NVDK_TBUF;
    if (!strcmp(k, DMSH_KIND_IMG_UBO)) return NVDK_IMG_UBO;
    if (!strcmp(k, DMSH_KIND_TBUF_UBO)) return NVDK_TBUF_UBO;
    if (!strcmp(k, DMSH_KIND_TEX_UBO)) return NVDK_TEX_UBO;
    if (!strcmp(k, DMSH_KIND_SAMP_UBO)) return NVDK_SAMP_UBO;
    if (!strcmp(k, DMSH_KIND_TEX)) return NVDK_TEX;
    if (!strcmp(k, DMSH_KIND_SAMP_TEX)) return NVDK_SAMP_TEX;
    if (!strcmp(k, DMSH_KIND_SAMP)) return NVDK_SAMP;
    if (!strcmp(k, DMSH_KIND_IMG)) return NVDK_IMG;
    if (!strcmp(k, DMSH_KIND_SAMP_ID)) return NVDK_SAMP_ID;
    return NVDK_UNKNOWN;
}

static upload_block *g_c1_slab;
static int c1_slab_alloc(const void *data, size_t len, VkBuffer *buf_out, VkDeviceSize *off_out, VkDeviceSize *sz_out) {
    static const uint8_t zero[16] = {0};
    const void *src = len ? data : zero;
    size_t n = len ? len : 16;
    size_t align = (size_t)g_vk.caps.props.limits.minUniformBufferOffsetAlignment;
    if (align < 16) align = 16;
    if (g_vk.caps.props.limits.minStorageBufferOffsetAlignment > align)
        align = (size_t)g_vk.caps.props.limits.minStorageBufferOffsetAlignment;
    size_t slab_cap = n > 1024 * 1024 ? ((n + 4095) & ~(size_t)4095) : 1024 * 1024;
    size_t off = g_c1_slab ? (g_c1_slab->used + align - 1) & ~(align - 1) : 0;
    if (!g_c1_slab || off > g_c1_slab->cap || n > g_c1_slab->cap - off) {
        upload_block *slab = calloc(1, sizeof *slab);
        if (!slab) return -1;
        slab->cap = slab_cap;
        VkBufferUsageFlags usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VkMemoryPropertyFlags mem = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (nx_vk_create_buffer(&g_vk, slab->cap, usage, mem, &slab->buf, &slab->mem, &slab->map) != 0) {
            free(slab); return -1;
        }
        g_c1_slab = slab;
        off = 0;
    }
    memcpy((uint8_t *)g_c1_slab->map + off, src, n);
    g_c1_slab->used = off + n;
    *buf_out = g_c1_slab->buf;
    *off_out = off;
    *sz_out = n;
    return 0;
}

static prog_vk *pvk_get_stages(const prog_t *const stg[6], unsigned mask) {
    uint64_t cserial[6] = {0};
    int any = 0;
    for (int s = 0; s < 6; s++) if ((mask >> s & 1) && stg[s] && stg[s]->serial) { cserial[s] = stg[s]->serial; any = 1; }
    if (!any) return NULL;
    if (!g_program_slot_count) pvk_grow_slots();
    size_t slot = pvk_slot(cserial);
    if (g_program_slots[slot]) {
        prog_vk *pv = &g_pvks[g_program_slots[slot] - 1];
        return pv->state == 1 ? pv : NULL;
    }
    if (g_npvk >= g_program_slot_count / 2) {
        pvk_grow_slots();
        slot = pvk_slot(cserial);
    }
    if (g_npvk == g_cpvk) {
        size_t count = g_cpvk ? g_cpvk * 2 : 32;
        prog_vk *programs = realloc(g_pvks, count * sizeof *programs);
        if (!programs) die("NVN Vulkan backend: cannot grow the program table");
        g_pvks = programs;
        g_cpvk = count;
        desc_cache_reset();
    }
    prog_vk *pv = &g_pvks[g_npvk++];
    g_program_slots[slot] = g_npvk;
    memset(pv, 0, sizeof *pv);
    memcpy(pv->cserial, cserial, sizeof cserial);
    pv->serial = cserial[0] ? cserial[0] : cserial[1];
    char dir[1024];
    shader_cache_dir(dir, sizeof dir);
    for (int s = 0; s < 6; s++) {
        const prog_t *p = (mask >> s & 1) ? stg[s] : NULL;
        if (!p || !p->serial) continue;
        // One object bound for several stages (mask 3) appears in several
        // slots as separate copies with the same serial: load its shaders once.
        int seen = 0;
        for (int t = 0; t < s; t++) if ((mask >> t & 1) && stg[t] && stg[t]->serial == p->serial) seen = 1;
        if (seen) continue;
        pvk_load_program(pv, p, dir);
        if (pv->state < 0) return NULL;
    }
    // A geometry shader is built once per input topology (dmsh_build's
    // geometry_finish); the draw picks the variant matching its primitive.
    // Topology 0 is already loaded as the base stage above.
    if (pv->have[2]) {
        for (int t = 1; t < 5; t++) {
            nvn_shader g;
            if (nvn_shader_load_geo(dir, pv->sh[2].key, t, &g) == 0) { pv->gsh[t] = g; pv->ghave[t] = 1; }
        }
    }
    // NVN's default depth mode is near=-w (GL): transform the final
    // vertex-processing stage's gl_Position. The translator emits near=0
    // SPIR-V; this is the same z' = z/2 + w/2 the Metal main0 entry uses.
    if (!g_st.depth_zero) {
        int ds = pv->have[2] ? 2 : pv->have[4] ? 4 : 0;
        if (pv->have[ds]) {
            int dr = nvn_spv_depth_gl(&pv->sh[ds]);
            if (g_debug) LOG("[nvn/vk] depth-convention rewrite stage %d: %s", ds, dr == 0 ? "applied" : "no position output");
        }
        if (ds == 2) for (int t = 1; t < 5; t++) if (pv->ghave[t]) {
            int dr = nvn_spv_depth_gl(&pv->gsh[t]);
            if (g_debug) LOG("[nvn/vk] depth-convention rewrite stage %d/%d: %s", t, ds, dr == 0 ? "applied" : "no position output");
        }
    }
    if (pv->have[1] && nvn_spv_alpha_test(&pv->sh[1]) == 0) {
        pv->has_alpha = 1;
        pv->alpha_ref_id = pv->sh[1].alpha_ref_id;
        pv->alpha_mask_id = pv->sh[1].alpha_mask_id;
    }
    if (nx_env("NX_VK_DUMP_SPV")) for (int st = 0; st < 6; st++) if (pv->have[st]) {
        LOG("[nvn/vk] spvdump: prog %llx stage %d key %s", (unsigned long long)pv->serial, st, pv->sh[st].key);
        char path[1200]; snprintf(path, sizeof path, "%s/%s_%d.spv", nx_env("NX_VK_DUMP_SPV"), pv->sh[st].key, st);
        FILE *df = fopen(path, "wb");
        if (df) { fwrite(pv->sh[st].spv, 4, pv->sh[st].spv_words, df); fclose(df); }
        else LOG("[RED] [nvn/vk] cannot write %s: %s", path, strerror(errno));
    }
    for (int st = 0; st < 6; st++) if (pv->have[st]) {
        nvn_spv_rebind(&pv->sh[st], (uint32_t)st * 1000u);
        pv->mod[st] = nx_vk_shader_module(&g_vk, pv->sh[st].spv, pv->sh[st].spv_words * 4);
        if (!pv->mod[st]) { LOG("[RED] [nvn/vk] shader %s did not make a Vulkan module", pv->sh[st].key); pv->state = -1; return NULL; }
    }
    if (pv->have[2]) {
        pv->gmod[0] = pv->mod[2];
        for (int t = 1; t < 5; t++) if (pv->ghave[t]) {
            nvn_spv_rebind(&pv->gsh[t], 2000u);   // the geometry stage's binding range
            pv->gmod[t] = nx_vk_shader_module(&g_vk, pv->gsh[t].spv, pv->gsh[t].spv_words * 4);
            if (!pv->gmod[t]) { LOG("[RED] [nvn/vk] geometry variant %d of %s did not make a Vulkan module", t, pv->sh[2].key); pv->state = -1; return NULL; }
        }
    }
    if (!pv->have[5] && !pv->have[0]) {
        char stages[256]; size_t used = 0;
        for (int s = 0; s < 5; s++) if (pv->have[s]) {
            int n = snprintf(stages + used, sizeof stages - used, "%s%d:%s", used ? "," : "", s, pv->sh[s].key);
            if (n > 0 && (size_t)n < sizeof stages - used) used += (size_t)n;
        }
        if (!used) snprintf(stages, sizeof stages, "none loaded");
        LOG("[RED] [nvn/vk] the bound programs have no vertex stage; the draws are dropped (loaded: %s, serials %llu %llu %llu %llu %llu / compute %llu)",
            stages, (unsigned long long)cserial[0], (unsigned long long)cserial[1], (unsigned long long)cserial[2],
            (unsigned long long)cserial[3], (unsigned long long)cserial[4], (unsigned long long)cserial[5]);
        pv->state = -1; return NULL;
    }
    // Runtime descriptor arrays need descriptor-indexing layout flags and
    // features. Fixed arrays use the guest NVN slot tables (256 textures, 128
    // samplers) and the queried Vulkan descriptor limits; they are not capped
    // by the temporary descriptor-write storage, which is sized per draw.
    for (int st = 0; st < 6; st++) if (pv->have[st]) {
        nvn_shader *sh = &pv->sh[st];
        for (int i = 0; i < sh->ndesc; i++) {
            const nvn_desc_bind *d = &sh->desc[i];
            if (!d->count) {
                LOG("[RED] [nvn/vk] shader %s binding %u is a runtime descriptor array; descriptor indexing is not replayed yet", sh->key, d->binding);
                pv->state = -1; return NULL;
            }
            if (d->count > 256) {
                LOG("[RED] [nvn/vk] shader %s binding %u has %u descriptors; this replay cannot address more than 256 elements", sh->key, d->binding, d->count);
                pv->state = -1; return NULL;
            }
            uint32_t device_limit = nvn_vk_descriptor_limit(d->type);
            if (!device_limit || d->count > device_limit) {
                LOG("[RED] [nvn/vk] shader %s binding %u requests %u descriptors of type %u; device limit is %u",
                    sh->key, d->binding, d->count, (unsigned)d->type, device_limit);
                pv->state = -1; return NULL;
            }
        }
    }
    // One descriptor set for all stages, each stage's bindings in its own range.
    for (int st = 0; st < 6; st++) if (pv->have[st]) {
        nvn_shader *sh = &pv->sh[st];
        int need_c1 = 0;
        for (int i = 0; i < sh->ndesc; i++) {
            nvn_desc_bind *d = &sh->desc[i];
            const nvn_refl_bind *r = d->refl >= 0 ? &sh->rb[d->refl] : NULL;
            d->kind_id = desc_kind_of(d, r);
            if (d->kind_id == NVDK_C1) need_c1 = 1;
        }
        if (need_c1) c1_slab_alloc(sh->c1, sh->c1_len, &sh->c1_buf, &sh->c1_off, &sh->c1_size);
    }
    VkDescriptorSetLayoutBinding b[64 * 6]; int nb = 0;
    uint32_t descriptors = 0;
    int use_push = pv->have[0] && g_max_push_descriptors;
    for (int st = 0; st < 6; st++) if (pv->have[st]) {
        VkShaderStageFlags flags = st == 0 ? VK_SHADER_STAGE_VERTEX_BIT : st == 2 ? VK_SHADER_STAGE_GEOMETRY_BIT :
                                    st == 3 ? VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT : st == 4 ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT :
                                    st == 5 ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        for (int i = 0; i < pv->sh[st].ndesc; i++) {
            if (pv->sh[st].desc[i].set != 0) {
                LOG("[RED] [nvn/vk] shader %s uses descriptor set %u; the replay binds set 0 only", pv->sh[st].key, pv->sh[st].desc[i].set);
                pv->state = -1; return NULL;
            }
            if (nb >= (int)(sizeof b / sizeof *b)) {
                LOG("[RED] [nvn/vk] the bound programs have more than %zu descriptor bindings", sizeof b / sizeof *b);
                pv->state = -1; return NULL;
            }
            VkDescriptorSetLayoutBinding *x = &b[nb++];
            memset(x, 0, sizeof *x);
            x->binding = pv->sh[st].desc[i].binding;
            x->descriptorType = pv->sh[st].desc[i].type;
            x->descriptorCount = pv->sh[st].desc[i].count;
            x->stageFlags = flags;
            descriptors += x->descriptorCount;
            if (x->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                x->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) use_push = 0;
        }
    }
    VkDescriptorSetLayoutCreateInfo sl = {0};
    sl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    sl.bindingCount = (uint32_t)nb; sl.pBindings = b;
    pv->push_descriptors = use_push && descriptors && descriptors <= g_max_push_descriptors;
    if (pv->push_descriptors) sl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    if (vkCreateDescriptorSetLayout(g_vk.device, &sl, NULL, &pv->setl) != VK_SUCCESS) { pv->state = -1; return NULL; }
    VkShaderStageFlags pcs = pv->have[0] ? (VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
        (pv->have[2] ? VK_SHADER_STAGE_GEOMETRY_BIT : 0) | (pv->have[3] ? VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT : 0) |
        (pv->have[4] ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT : 0)) : VK_SHADER_STAGE_COMPUTE_BIT;
    pv->push_stages = pcs;
    VkPushConstantRange pcr = {pcs, 0, 256};
    VkPipelineLayoutCreateInfo pl = {0};
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1; pl.pSetLayouts = &pv->setl;
    if (pv->sh[0].push_size || pv->sh[1].push_size || pv->sh[2].push_size || pv->sh[3].push_size || pv->sh[4].push_size || pv->sh[5].push_size) { pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pcr; pv->has_push = 1; }
    if (vkCreatePipelineLayout(g_vk.device, &pl, NULL, &pv->pl) != VK_SUCCESS) { pv->state = -1; return NULL; }
    for (int st = 0; st < 5; st++) if (pv->have[st])
        for (int i = 0; i < pv->sh[st].ndesc; i++) {
            pv->draw_total_desc += pv->sh[st].desc[i].count ? pv->sh[st].desc[i].count : 1;
            pv->draw_write_cap++;
        }
    if (pv->have[0])
        for (int i = 0; i < pv->sh[0].nvin; i++) {
            int loc = pv->sh[0].vin[i].location;
            if (loc >= 0 && loc < 32) pv->vloc_mask |= 1u << loc;
        }
    pv->state = 1;
    static int logged;
    if (g_debug || logged++ < 8) {
        if (pv->have[0]) LOG("[nvn/vk] program %llu: %d Vulkan shader bindings (%s + %s)", (unsigned long long)pv->serial, nb, pv->sh[0].key, pv->have[1] ? pv->sh[1].key : "no fragment");
        else LOG("[nvn/vk] program %llu: %d Vulkan compute bindings (%s)", (unsigned long long)pv->serial, nb, pv->sh[5].key);
    }
    return pv;
}

// A program object now carries only its own stages, so there is no single
// program to prebuild the bound combination from: the first draw of each
// combination loads its shaders. (The pipeline cache persists the compiled
// pipelines across runs.)
static void nvkd_prefetch(const prog_t *p) { vk_ready(); (void)p; }

static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static uint64_t g_cached_state_hash[9];
static uint64_t state_hash(int ncolor, prog_vk *pv) {
    if (g_state_dirty) {
        uint64_t h = 1469598103934665603ull;
#define MIX(x) do { h ^= (uint64_t)(x); h *= 1099511628211ull; } while (0)
        MIX(g_st.poly.cull); MIX(g_st.poly.front); MIX(g_st.poly.offset_en);
        MIX(g_st.chmask.mask); MIX(g_st.color.logic_op);
        MIX(g_st.ds.dt); MIX(g_st.ds.dw); MIX(g_st.ds.df); MIX(g_st.ds.st); MIX(g_st.ds.sf_f); MIX(g_st.ds.sf_b);
        MIX(g_st.ds.fail_f); MIX(g_st.ds.zfail_f); MIX(g_st.ds.zpass_f); MIX(g_st.ds.fail_b); MIX(g_st.ds.zfail_b); MIX(g_st.ds.zpass_b);
        MIX(g_st.ms.enable); MIX(g_st.depth_clamp); MIX(g_st.rast_discard); MIX(g_st.patch_size);
        MIX(g_st.has_po && (g_st.po.factor != 0 || g_st.po.units != 0));
        MIX(g_st.restart.on);
        g_cached_state_hash[0] = h;
        for (int i = 0; i < 8; i++) {
            int enabled = (g_st.color.blend_en >> i) & 1;
            MIX(enabled);
            if (enabled) {
                blend_st blend = g_st.blend[i];
                MIX(blend.src_rgb); MIX(blend.dst_rgb); MIX(blend.src_a); MIX(blend.dst_a);
                MIX(blend.eq_rgb); MIX(blend.eq_a); MIX(blend.adv); MIX(blend.adv_npm);
                MIX(blend.adv_ovl); MIX(blend.adv_dst_free);
            }
            // States for slots past the attachment count cannot change this pipeline.
            g_cached_state_hash[i + 1] = h;
        }
        g_state_dirty = 0;
    }
    // The pipeline only declares attributes consumed by this vertex shader.
    // State left in other locations and streams cannot affect its input layout.
    // Cache that portion per program until OP_BIND_VATTR/VSTREAM changes it.
    if (pv->vhash_gen != g_vstate_gen) {
        uint64_t hv = 1469598103934665603ull;
#define MIXV(x) do { hv ^= (uint64_t)(x); hv *= 1099511628211ull; } while (0)
        unsigned streams = 0;
        for (int i = 0; i < pv->sh[0].nvin; i++) {
            int loc = pv->sh[0].vin[i].location;
            if (loc < 0 || loc >= 32) continue;
            va_st a = g_st.attr[loc];
            MIXV(a.fmt); MIXV(a.offset); MIXV(a.stream);
            if (!a.fmt) MIXV(0xD15EA5E);   // unbound input: the pipeline declares it against the zero buffer
            if (a.fmt && a.stream < 16) streams |= 1u << a.stream;
        }
        for (int i = 0; i < 16; i++) if (streams & (1u << i)) {
            MIXV(g_st.stream[i].stride);
            MIXV(g_st.stream[i].divisor != 0);
        }
#undef MIXV
        pv->vhash = hv;
        pv->vhash_gen = g_vstate_gen;
    }
    uint64_t h = g_cached_state_hash[ncolor];
    h ^= pv->vhash; h *= 1099511628211ull;
    if (pv->has_alpha) { MIX(g_st.color.alpha_func); MIX(float_bits(g_st.alpha_ref)); }
    h ^= (uint64_t)(int)g_draw_topo; h *= 1099511628211ull;
    h ^= (uint64_t)g_queue_origin_ll; h *= 1099511628211ull;
    return h;
}

typedef struct { int ncolor; VkFormat color[8]; VkFormat depth; uint32_t samples; VkRenderPass rp; } rp_ent;
static rp_ent *g_rps; static int g_nrp, g_crp;

static VkRenderPass rp_get(int ncolor, const VkFormat *color, VkFormat depth, uint32_t samples) {
    for (int i = 0; i < g_nrp; i++) {
        rp_ent *r = &g_rps[i];
        if (r->ncolor != ncolor || r->depth != depth || r->samples != samples) continue;
        int same = 1;
        for (int k = 0; k < ncolor; k++) if (r->color[k] != color[k]) same = 0;
        if (same) return r->rp;
    }
    if (g_nrp == g_crp) {
        int cap = g_crp ? g_crp * 2 : 64;
        rp_ent *nr = realloc(g_rps, (size_t)cap * sizeof *nr);
        if (!nr) { LOG("[RED] [nvn/vk] cannot grow render pass cache (%d entries)", g_nrp); return VK_NULL_HANDLE; }
        g_rps = nr; g_crp = cap;
    }
    rp_ent *r = &g_rps[g_nrp];
    VkAttachmentDescription at[9] = {{0}};
    VkAttachmentReference ref[9] = {{0}};
    uint32_t attachment_count = 0;
    for (int i = 0; i < ncolor; i++) {
        if (color[i] == VK_FORMAT_UNDEFINED) {
            ref[i] = (VkAttachmentReference){VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
            continue;
        }
        uint32_t j = attachment_count++;
        at[j].format = color[i]; at[j].samples = (VkSampleCountFlagBits)samples;
        at[j].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; at[j].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        at[j].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[j].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        at[j].initialLayout = VK_IMAGE_LAYOUT_GENERAL; at[j].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        ref[i] = (VkAttachmentReference){j, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    }
    VkAttachmentReference dref = {0};
    int has_depth = depth != VK_FORMAT_UNDEFINED;
    if (has_depth) {
        uint32_t j = attachment_count++;
        at[j].format = depth; at[j].samples = (VkSampleCountFlagBits)samples;
        at[j].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; at[j].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        at[j].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD; at[j].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        at[j].initialLayout = VK_IMAGE_LAYOUT_GENERAL; at[j].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        dref = (VkAttachmentReference){j, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    }
    VkSubpassDescription sub = {0};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = (uint32_t)ncolor; sub.pColorAttachments = ref;
    sub.pDepthStencilAttachment = has_depth ? &dref : NULL;
    VkSubpassDependency dep[2] = {{0}};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; dep[0].dstStageMask = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    dep[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT; dep[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT; dep[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkRenderPassCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    ci.attachmentCount = attachment_count; ci.pAttachments = at;
    ci.subpassCount = 1; ci.pSubpasses = &sub;
    ci.dependencyCount = 2; ci.pDependencies = dep;
    if (vkCreateRenderPass(g_vk.device, &ci, NULL, &r->rp) != VK_SUCCESS) return VK_NULL_HANDLE;
    r->ncolor = ncolor; r->depth = depth; r->samples = samples;
    for (int k = 0; k < ncolor; k++) r->color[k] = color[k];
    g_nrp++;
    return r->rp;
}

static size_t g_last_pipe_pv_idx;   // 1 + index in g_pvks; indices survive realloc
static VkRenderPass g_last_pipe_rp;
static uint64_t g_last_pipe_key;
static VkPipeline g_last_pipe;

static VkPipeline pvk_pipeline(prog_vk *pv, VkRenderPass rp, int ncolor, const VkFormat *color, VkFormat depth, uint32_t samples) {
    uint64_t key = state_hash(ncolor, pv);
    size_t pv_idx = (size_t)(pv - g_pvks) + 1;
    if (pv_idx == g_last_pipe_pv_idx && rp == g_last_pipe_rp && key == g_last_pipe_key && g_last_pipe)
        return g_last_pipe;
    graphics_pipeline_variant *variants = pv->variants;
    // Keep recurring states for this shader combination at the front. A
    // pipeline may still be bound in this or an in-flight command buffer.
    for (int i = 0; i < GRAPHICS_PIPELINE_VARIANTS && variants[i].pipeline; i++) {
        if (variants[i].key != key || variants[i].render_pass != rp) continue;
        graphics_pipeline_variant hit = variants[i];
        if (i) {
            memmove(&variants[1], variants, (size_t)i * sizeof *variants);
            variants[0] = hit;
        }
        g_last_pipe_pv_idx = pv_idx; g_last_pipe_rp = rp; g_last_pipe_key = key; g_last_pipe = hit.pipeline;
        return hit.pipeline;
    }
    if (pv->have[3] != pv->have[4]) { LOG("[RED] [nvn/vk] program %llu has only one tessellation stage", (unsigned long long)pv->serial); return VK_NULL_HANDLE; }
    VkShaderModule geo_mod = VK_NULL_HANDLE;
    if (pv->have[2]) {
        // After tessellation the geometry stage sees triangles; otherwise the
        // draw primitive selects the variant.
        int gtopo = pv->have[3] ? 3 : geo_topo_index(g_draw_topo);
        if (gtopo < 0 || gtopo > 4 || !pv->gmod[gtopo]) {
            LOG("[RED] [nvn/vk] program %llu has no geometry shader for input topology %d (draw topology %d): the draw is dropped",
                (unsigned long long)pv->serial, gtopo, (int)g_draw_topo);
            return VK_NULL_HANDLE;
        }
        geo_mod = pv->gmod[gtopo];
    }
    VkPipelineShaderStageCreateInfo st[5] = {{0}};
    int ns = 0, frag_i = -1;
    st[ns].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[ns].stage = VK_SHADER_STAGE_VERTEX_BIT; st[ns].module = pv->mod[0]; st[ns].pName = pv->sh[0].entry; ns++;
    if (pv->have[3]) { st[ns].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[ns].stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT; st[ns].module = pv->mod[3]; st[ns].pName = pv->sh[3].entry; ns++; }
    if (pv->have[4]) { st[ns].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[ns].stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT; st[ns].module = pv->mod[4]; st[ns].pName = pv->sh[4].entry; ns++; }
    if (pv->have[2]) { st[ns].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[ns].stage = VK_SHADER_STAGE_GEOMETRY_BIT; st[ns].module = geo_mod; st[ns].pName = pv->sh[2].entry; ns++; }
    if (pv->have[1]) { frag_i = ns; st[ns].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[ns].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[ns].module = pv->mod[1]; st[ns].pName = pv->sh[1].entry; ns++; }
    if (!pv->have[1] && ncolor > 0) { LOG("[RED] [nvn/vk] program %llu has no fragment stage but colour targets are bound", (unsigned long long)pv->serial); return VK_NULL_HANDLE; }
    struct { float ref; uint32_t mask; } aspec;
    VkSpecializationMapEntry aspec_entries[2] = {{0, 0, 4}, {0, 4, 4}};
    VkSpecializationInfo aspec_info = {0};
    if (pv->has_alpha && frag_i >= 0) {
        int f = g_st.color.alpha_func;
        uint32_t mask = 7;
        switch (f) {
        case NVN_ALPHA_FUNC_NEVER: mask = 0; break;
        case NVN_ALPHA_FUNC_LESS: mask = 1; break;
        case NVN_ALPHA_FUNC_EQUAL: mask = 2; break;
        case NVN_ALPHA_FUNC_LEQUAL: mask = 3; break;
        case NVN_ALPHA_FUNC_GREATER: mask = 4; break;
        case NVN_ALPHA_FUNC_NOTEQUAL: mask = 5; break;
        case NVN_ALPHA_FUNC_GEQUAL: mask = 6; break;
        default: mask = 7; break;
        }
        aspec.ref = g_st.alpha_ref;
        aspec.mask = mask;
        aspec_entries[0].constantID = (uint32_t)pv->alpha_ref_id;
        aspec_entries[1].constantID = (uint32_t)pv->alpha_mask_id;
        aspec_info.mapEntryCount = 2; aspec_info.pMapEntries = aspec_entries;
        aspec_info.dataSize = sizeof aspec; aspec_info.pData = &aspec;
        st[frag_i].pSpecializationInfo = &aspec_info;
    }
    VkVertexInputBindingDescription vb[16] = {{0}};
    VkVertexInputAttributeDescription va[32] = {{0}};
    int nvb = 0, nva = 0;
    int used_stream[16] = {0};
    // An unbound shader input reads as zero on NVN. Declare it against the
    // zero buffer bound at draw time on the first stream binding no real
    // attribute uses (there is no spare binding beyond the guest's sixteen),
    // instead of omitting it, which Vulkan forbids without maintenance9.
    int dummy_stream = -1;
    {
        int any_unbound = 0;
        for (int i = 0; i < pv->sh[0].nvin; i++) {
            int loc = pv->sh[0].vin[i].location;
            if (loc < 0 || loc >= 32) continue;
            va_st a = g_st.attr[loc];
            if (!a.fmt) any_unbound = 1;
            else if (a.stream < 16) used_stream[a.stream] = 1;
        }
        if (any_unbound)
            for (int s = 0; s < 16; s++) if (!used_stream[s]) { dummy_stream = s; break; }
        memset(used_stream, 0, sizeof used_stream);
    }
    for (int i = 0; i < pv->sh[0].nvin && nva < 32; i++) {
        int loc = pv->sh[0].vin[i].location;
        if (loc < 0 || loc >= 32) continue;
        va_st a = g_st.attr[loc];
        if (!a.fmt) {
            if (dummy_stream >= 0)
                va[nva++] = (VkVertexInputAttributeDescription){(uint32_t)loc, (uint32_t)dummy_stream, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
            continue;
        }
        VkFormat f = vkfmt((int)a.fmt);
        if (f == VK_FORMAT_UNDEFINED) { LOG("[RED] [nvn/vk] vertex attribute %d format %u is not mapped", loc, a.fmt); continue; }
        if (a.stream >= 16) continue;
        va[nva++] = (VkVertexInputAttributeDescription){(uint32_t)loc, a.stream, f, a.offset};
        used_stream[a.stream] = 1;
    }
    for (int s = 0; s < 16; s++) if (used_stream[s]) {
        vb[nvb++] = (VkVertexInputBindingDescription){(uint32_t)s, g_st.stream[s].stride,
                                                      g_st.stream[s].divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
    }
    if (dummy_stream >= 0) vb[nvb++] = (VkVertexInputBindingDescription){(uint32_t)dummy_stream, 0, VK_VERTEX_INPUT_RATE_VERTEX};
    VkPipelineVertexInputStateCreateInfo vi = {0};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = (uint32_t)nvb; vi.pVertexBindingDescriptions = vb;
    vi.vertexAttributeDescriptionCount = (uint32_t)nva; vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia = {0};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = pv->have[3] ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : g_draw_topo;
    ia.primitiveRestartEnable = g_st.restart.on != 0 && (g_draw_topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || g_draw_topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP);
    VkPipelineTessellationStateCreateInfo tess = {0};
    tess.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
    tess.patchControlPoints = g_st.patch_size > 0 ? (uint32_t)g_st.patch_size : 3;
    VkPipelineViewportStateCreateInfo vps = {0};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {0};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.depthClampEnable = VK_FALSE;   // guest clamp is emulated per-vertex (see pvk_pipeline)
    rs.rasterizerDiscardEnable = g_st.rast_discard;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = g_st.poly.cull == NVN_FACE_FRONT ? VK_CULL_MODE_FRONT_BIT : g_st.poly.cull == NVN_FACE_BACK ? VK_CULL_MODE_BACK_BIT : g_st.poly.cull == 3 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_NONE;
    // NVN's declared front face is the winding after the viewport swizzle. A
    // lower-left queue origin flips the raster direction, so it flips the
    // Vulkan front-face enum with it (the same rule as the Metal host).
    rs.frontFace = (g_st.poly.front == NVN_FRONT_FACE_CW) != g_queue_origin_ll
                   ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    // NVN draws lines wider than a pixel; Vulkan can only exceed 1 when the
    // device advertises wideLines (queried in nx_vk.c). Clamp to the device's
    // supported range instead of rejecting the draw.
    float lw = g_st.line_width > 0.0f ? g_st.line_width : 1.0f;
    if (!g_vk.caps.features.wideLines) lw = 1.0f;
    if (lw > g_vk.caps.props.limits.lineWidthRange[1]) lw = g_vk.caps.props.limits.lineWidthRange[1];
    if (lw < g_vk.caps.props.limits.lineWidthRange[0]) lw = g_vk.caps.props.limits.lineWidthRange[0];
    rs.lineWidth = lw;
    // Setting bias values does not enable them: NVN enables each rasterized
    // primitive class separately. Polygon mode is currently filled here.
    unsigned offset_class = NVN_POLYGON_OFFSET_ENABLE_FILL;
    switch (g_draw_topo) {
    case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
        offset_class = NVN_POLYGON_OFFSET_ENABLE_POINT; break;
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY:
        offset_class = NVN_POLYGON_OFFSET_ENABLE_LINE; break;
    default: break;
    }
    rs.depthBiasEnable = g_st.has_po && (g_st.poly.offset_en & offset_class) &&
                         (g_st.po.factor != 0 || g_st.po.units != 0);
    rs.depthBiasConstantFactor = g_st.po.units;
    rs.depthBiasSlopeFactor = g_st.po.factor;
    rs.depthBiasClamp = g_st.po.clamp;
    VkPipelineMultisampleStateCreateInfo ms = {0};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = (VkSampleCountFlagBits)samples;
    VkPipelineDepthStencilStateCreateInfo dss = {0};
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dss.depthTestEnable = depth != VK_FORMAT_UNDEFINED && g_st.ds.dt;
    dss.depthWriteEnable = g_st.ds.dw;
    dss.depthCompareOp = vkcmp(g_st.ds.df);
    dss.depthBoundsTestEnable = VK_FALSE;
    dss.stencilTestEnable = g_st.ds.st;
    dss.front.failOp = vkstop(g_st.ds.fail_f);
    dss.front.passOp = vkstop(g_st.ds.zpass_f);
    dss.front.depthFailOp = vkstop(g_st.ds.zfail_f);
    dss.front.compareOp = vkcmp(g_st.ds.sf_f);
    dss.front.compareMask = g_st.st_vmask[0];
    dss.front.writeMask = g_st.st_wmask[0];
    dss.front.reference = (uint32_t)g_st.st_ref[0];
    dss.back.failOp = vkstop(g_st.ds.fail_b);
    dss.back.passOp = vkstop(g_st.ds.zpass_b);
    dss.back.depthFailOp = vkstop(g_st.ds.zfail_b);
    dss.back.compareOp = vkcmp(g_st.ds.sf_b);
    dss.back.compareMask = g_st.st_vmask[1];
    dss.back.writeMask = g_st.st_wmask[1];
    dss.back.reference = (uint32_t)g_st.st_ref[1];
    int logic = ncolor > 0 && g_st.color.logic_op != NVN_LOGIC_OP_COPY;
    VkBlendOp advanced_ops[8];
    int advanced_target = -1;
    int native_advanced = !logic;
    for (int i = 0; native_advanced && i < ncolor; i++) {
        if (!(g_st.color.blend_en & (1u << i))) continue;
        blend_st blend = g_st.blend[i];
        if (!nvn_advanced_blend_supported(blend, ncolor, &advanced_ops[i])) {
            native_advanced = 0;
        } else if (advanced_target < 0) {
            advanced_target = i;
        } else {
            blend_st first = g_st.blend[advanced_target];
            native_advanced = blend.adv_npm == first.adv_npm && blend.adv_ovl == first.adv_ovl &&
                (advanced_ops[i] == advanced_ops[advanced_target] ||
                 g_vk.caps.advanced_blend_properties.advancedBlendIndependentBlend);
        }
    }
    native_advanced = native_advanced && advanced_target >= 0;
    VkPipelineColorBlendAttachmentState cba[8] = {{0}};
    for (int i = 0; i < ncolor; i++) {
        int on = (g_st.color.blend_en >> i) & 1;
        cba[i].blendEnable = (VkBool32)(!logic && on);   // a logic operation takes the place of blending
        if (native_advanced && on) {
            cba[i].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            cba[i].dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
            cba[i].colorBlendOp = advanced_ops[i];
            cba[i].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cba[i].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            cba[i].alphaBlendOp = advanced_ops[i];
        } else {
            blend_st bl = adv_blend(g_st.blend[i]);
            cba[i].srcColorBlendFactor = vkbfac(bl.src_rgb);
            cba[i].dstColorBlendFactor = vkbfac(bl.dst_rgb);
            cba[i].colorBlendOp = vkbeq(bl.eq_rgb);
            cba[i].srcAlphaBlendFactor = vkbfac(bl.src_a);
            cba[i].dstAlphaBlendFactor = vkbfac(bl.dst_a);
            cba[i].alphaBlendOp = vkbeq(bl.eq_a);
        }
        cba[i].colorWriteMask = (VkColorComponentFlags)((g_st.chmask.mask >> (4 * i)) & 0xf);
    }
    VkPipelineColorBlendAdvancedStateCreateInfoEXT advanced_state = {0};
    advanced_state.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_ADVANCED_STATE_CREATE_INFO_EXT;
    if (native_advanced) {
        advanced_state.srcPremultiplied = !g_st.blend[advanced_target].adv_npm;
        advanced_state.dstPremultiplied = VK_TRUE;
        advanced_state.blendOverlap = (VkBlendOverlapEXT)g_st.blend[advanced_target].adv_ovl;
    }
    VkPipelineColorBlendStateCreateInfo cbs = {0};
    cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cbs.attachmentCount = (uint32_t)ncolor; cbs.pAttachments = ncolor ? cba : NULL;
    if (native_advanced) cbs.pNext = &advanced_state;
    if (logic) {
        cbs.logicOpEnable = VK_TRUE;
        cbs.logicOp = vklogic(g_st.color.logic_op);
    }
    cbs.blendConstants[0] = g_st.blend_color[0]; cbs.blendConstants[1] = g_st.blend_color[1];
    cbs.blendConstants[2] = g_st.blend_color[2]; cbs.blendConstants[3] = g_st.blend_color[3];
    VkDynamicState dyn[8] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_LINE_WIDTH,
    };
    VkPipelineDynamicStateCreateInfo ds = {0};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 8; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    if (g_feedback_loop_on) {
        ci.flags |= VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT |
                    VK_PIPELINE_CREATE_DEPTH_STENCIL_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    }
    ci.stageCount = (uint32_t)ns; ci.pStages = st;
    ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vps; ci.pRasterizationState = &rs; ci.pMultisampleState = &ms;
    if (pv->have[3]) ci.pTessellationState = &tess;
    ci.pDepthStencilState = &dss; ci.pColorBlendState = &cbs; ci.pDynamicState = &ds;
    ci.layout = pv->pl; ci.renderPass = rp; ci.subpass = 0;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint64_t _pipe_t0 = nx_monotonic_ns();
    if (vkCreateGraphicsPipelines(g_vk.device, g_vk.pipeline_cache, 1, &ci, NULL, &pipeline) != VK_SUCCESS) {
        LOG("[RED] [nvn/vk] pipeline creation failed for program %llu", (unsigned long long)pv->serial);
        if (pipeline) vkDestroyPipeline(g_vk.device, pipeline, NULL);
        return VK_NULL_HANDLE;
    }
    pipe_created_ns(_pipe_t0);
    VkPipeline evicted = variants[GRAPHICS_PIPELINE_VARIANTS - 1].pipeline;
    if (g_profile) {
        g_prof_pipeline_created++;
        if (evicted) g_prof_pipeline_evicted++;
    }
    if (evicted) {
        if (evicted == g_last_pipe) g_last_pipe = VK_NULL_HANDLE;
        sub_free_pipeline(evicted);
    }
    memmove(&variants[1], variants, (GRAPHICS_PIPELINE_VARIANTS - 1) * sizeof *variants);
    variants[0] = (graphics_pipeline_variant){key, rp, pipeline};
    g_last_pipe_pv_idx = pv_idx; g_last_pipe_rp = rp; g_last_pipe_key = key; g_last_pipe = pipeline;
    g_pipeline_dirty = 1;
    return pipeline;
}

typedef struct { VkBuffer buf; void *map; size_t size; upload_block *block; VkDeviceSize offset; } hbuf;

// A block can be overwritten once the fence for its last batch has signaled.
static upload_block *hb_take(size_t size) {
    upload_block **link = &g_available_uploads;
    while (*link && (*link)->cap < size) link = &(*link)->next;
    if (*link) {
        upload_block *block = *link;
        *link = block->next;
        return block;
    }
    upload_block *block = calloc(1, sizeof *block);
    if (!block) return NULL;
    block->cap = (size + 4095) & ~(size_t)4095;
    VkBufferUsageFlags usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                               VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkMemoryPropertyFlags memory = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (nx_vk_create_buffer(&g_vk, block->cap, usage, memory, &block->buf, &block->mem, &block->map) == 0)
        return block;
    free(block);
    return NULL;
}

static int hbuf_make(hbuf *buffer, const void *source, size_t size) {
    uint64_t start = prof_start();
    if (!size) size = 4;
    if (g_profile) {
        g_hbuf_calls++;
        g_hbuf_bytes += size;
        if (size > 65536) g_hbuf_big++;
    }
    upload_block *block = hb_take(size);
    *buffer = (hbuf){0};
    if (block) {
        *buffer = (hbuf){block->buf, block->map, size, block, 0};
        if (source) memcpy(buffer->map, source, size);
    }
    prof_add(PROF_HBUF, start);
    return block ? 0 : -1;
}

// Pack read-only uniforms, vertices and indices into aligned slices. A
// bounded draw may leave a prefix unread. Its binding can point into an older
// slice as long as every fetched byte is in the new slice. The fence protects
// both slices from reuse.
static int draw_upload_range(hbuf *buffer, const void *source, size_t size, size_t first) {
    const size_t page_size = 1024 * 1024;
    if (size > page_size || !size) {
        if (!first) return hbuf_make(buffer, source, size);
        if (hbuf_make(buffer, NULL, size) != 0) return -1;
        memcpy((uint8_t *)buffer->map + first, (const uint8_t *)source + first, size - first);
        if (g_profile) g_hbuf_bytes -= first;
        return 0;
    }

    uint64_t start = prof_start();
    size_t alignment = (size_t)g_vk.caps.props.limits.minUniformBufferOffsetAlignment;
    if (alignment < 16) alignment = 16;
    upload_block *page = g_uniform_page;
    size_t offset = page && page->used > first ? (page->used - first + alignment - 1) & ~(alignment - 1) : 0;
    if (!page || offset > page_size - size) {
        page = g_available_uniform_pages;
        if (page) {
            g_available_uniform_pages = page->next;
        } else {
            page = calloc(1, sizeof *page);
            if (!page) return -1;
            VkMemoryPropertyFlags memory = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            if (nx_vk_create_buffer(&g_vk, page_size, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, memory,
                                    &page->buf, &page->mem, &page->map) != 0) {
                free(page);
                return -1;
            }
            page->uniform_page = 1;
        }
        page->next = g_recorded_uploads;
        g_recorded_uploads = page;
        g_uniform_page = page;
        offset = 0;
    }
    page->used = offset + size;
    *buffer = (hbuf){page->buf, (uint8_t *)page->map + offset, size, NULL, offset};
    if (source) memcpy((uint8_t *)buffer->map + first, (const uint8_t *)source + first, size - first);
    if (g_profile) {
        g_hbuf_calls++;
        g_hbuf_bytes += size - first;
        if (size - first > 65536) g_hbuf_big++;
    }
    prof_add(PROF_HBUF, start);
    return 0;
}

static int draw_upload(hbuf *buffer, const void *source, size_t size) {
    return draw_upload_range(buffer, source, size, 0);
}

static void sub_free_hbuf(hbuf *buffer) {
    upload_block *block = buffer->block;
    if (!block) return;
    block->next = g_recorded_uploads;
    g_recorded_uploads = block;
    *buffer = (hbuf){0};
}

static VkSampler sampler_get_impl(int sid, uint64_t *generation, int nocmp);
enum { SAMP_FAST_N = 512 };
static struct { int id; VkSampler vk; VkSampler vk_nocmp; uint64_t gen; } g_samp_fast[SAMP_FAST_N];
static uint64_t g_samp_fast_gen;

static VkSampler sampler_get_cached(int sid, int nocmp) {
    uint64_t t0 = prof_start();
    uint64_t gen = atomic_load_explicit(&g_samp_gen, memory_order_acquire);
    uint32_t slot = ((uint32_t)sid * 2654435761u) & (SAMP_FAST_N - 1);
    if (g_samp_fast_gen == gen && g_samp_fast[slot].gen == gen && g_samp_fast[slot].id == sid) {
        VkSampler cached = nocmp ? g_samp_fast[slot].vk_nocmp : g_samp_fast[slot].vk;
        if (cached) {
            prof_add(PROF_SAMP, t0);
            return cached;
        }
    }
    VkSampler r = sampler_get_impl(sid, &gen, nocmp);
    if (g_samp_fast_gen != gen) g_samp_fast_gen = gen;
    if (r) {
        if (g_samp_fast[slot].id != sid || g_samp_fast[slot].gen != gen) {
            g_samp_fast[slot].id = sid;
            g_samp_fast[slot].vk = VK_NULL_HANDLE;
            g_samp_fast[slot].vk_nocmp = VK_NULL_HANDLE;
            g_samp_fast[slot].gen = gen;
        }
        if (nocmp) g_samp_fast[slot].vk_nocmp = r;
        else g_samp_fast[slot].vk = r;
    }
    prof_add(PROF_SAMP, t0);
    return r;
}

// The sampler for one descriptor binding: the guest sampler's compare state
// serves the shader's depth-reference samples, but a binding the shader only
// samples normally must not carry it (Vulkan would compare every fetch, and
// a format without depth-comparison support cannot be bound at all).
static VkSampler sampler_get_for(int sid, const nvn_desc_bind *d) {
    return sampler_get_cached(sid, (!d || d->dref) ? 0 : 1);
}
static VkSampler sampler_get_impl(int sid, uint64_t *generation, int nocmp) {
    mu_lock();
    *generation = atomic_load_explicit(&g_samp_gen, memory_order_relaxed);
    for (int i = g_nsamp - 1; i >= 0; i--) if (g_samps[i].id == sid) {
        VkSampler *slot = nocmp ? &g_samps[i].vk_nocmp : &g_samps[i].vk;
        if (*slot) { VkSampler r = *slot; mu_unlock(); return r; }
        samp_par p = g_samps[i].p;
        VkSamplerCreateInfo ci = {0};
        ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        ci.magFilter = vkfilter_mag(p.magf);
        ci.minFilter = vkfilter_min(p.minf);
        ci.mipmapMode = vkmip(p.minf);
        ci.addressModeU = vkwrap(p.ws); ci.addressModeV = vkwrap(p.wt); ci.addressModeW = vkwrap(p.wr);
        // Mipmap LOD bias (NX_VK_LOD_BIAS, or the profile's nvn_lod_bias): a
        // negative offset samples finer mips, countering the console picture's
        // softness at desktop output sizes on surface textures.
        static float lod_bias_force = -999.0f;
        if (lod_bias_force < -900.0f) {
#ifndef DM_GAME_NVn_LOD_BIAS
#define DM_GAME_NVn_LOD_BIAS 0.0f
#endif
            lod_bias_force = DM_GAME_NVn_LOD_BIAS;
            const char *lb = nx_env("NX_VK_LOD_BIAS");
            if (lb && *lb) lod_bias_force = (float)strtod(lb, NULL);
            if (lod_bias_force > 4.0f) lod_bias_force = 4.0f;
            if (lod_bias_force < -4.0f) lod_bias_force = -4.0f;
            if (lod_bias_force != 0.0f) LOG("[nvn/vk] sampler LOD bias offset %+.3g (profile, NX_VK_LOD_BIAS overrides)", lod_bias_force);
        }
        float lod_bias = nvn_lod_bias_add(p.lod_bias, lod_bias_force,
                                          p.minf, p.magf, p.cmp_mode != NVN_COMPARE_MODE_NONE, p.reduction, p.lod_min, p.lod_max);
        float lod_bias_max = g_vk.caps.props.limits.maxSamplerLodBias;
        if (lod_bias_max > 0.0f) {
            if (lod_bias > lod_bias_max) lod_bias = lod_bias_max;
            else if (lod_bias < -lod_bias_max) lod_bias = -lod_bias_max;
        }
        ci.mipLodBias = lod_bias;
        // Forced anisotropy (NX_VK_ANISO, or the profile's nvn_aniso): many games
        // ask for none (aniso 1) because the console's fixed-function sampler
        // hides it, which leaves grazing-angle ground mush on a desktop GPU.
        // The guest's own request wins when it is higher.
        static float aniso_force = -999.0f;
        if (aniso_force < -900.0f) {
#ifndef DM_GAME_NVn_ANISO
#define DM_GAME_NVn_ANISO 1.0f
#endif
            aniso_force = DM_GAME_NVn_ANISO;
            const char *ea = nx_env("NX_VK_ANISO");
            if (ea && *ea) aniso_force = (float)strtod(ea, NULL);
            if (aniso_force > 1.0f && g_vk.caps.features.samplerAnisotropy)
                LOG("[nvn/vk] sampler anisotropy at least %.3g (profile, NX_VK_ANISO overrides)", aniso_force);
        }
        float aniso = nvn_aniso_floor(p.minf, p.magf, p.cmp_mode != NVN_COMPARE_MODE_NONE, p.reduction,
                                      p.lod_min, p.lod_max, p.aniso, aniso_force);
        float aniso_max = g_vk.caps.props.limits.maxSamplerAnisotropy;
        if (aniso_max >= 1.0f && aniso > aniso_max) aniso = aniso_max;
        ci.anisotropyEnable = aniso > 1.0f && g_vk.caps.features.samplerAnisotropy;
        ci.maxAnisotropy = aniso > 1.0f ? aniso : 1.0f;
        { static int sl = -1; if (sl < 0) sl = nx_env_bool("NX_VK_SAMPLOG", 0); if (sl) LOG("[nvn/vk] sampler %d created: minf %d magf %d aniso %.3f (guest %.3f) lod_bias %.3f lod [%.3f, %.3f] cmp %d", sid, p.minf, p.magf, aniso, p.aniso, p.lod_bias, p.lod_min, p.lod_max, p.cmp_mode); }
        ci.compareEnable = !nocmp && p.cmp_mode != NVN_COMPARE_MODE_NONE;
        ci.compareOp = vkcmp(p.cmp_func);
        // NVN_MIN_FILTER_NEAREST / LINEAR disable mipmapping (always sample mip 0).
        int no_mip = (p.minf == NVN_MIN_FILTER_NEAREST || p.minf == NVN_MIN_FILTER_LINEAR);
        ci.minLod = no_mip ? 0.0f : p.lod_min;
        ci.maxLod = no_mip ? 0.25f : p.lod_max;
        // Vulkan provides three fixed float border colors. Pick the closest
        // one when the guest requests a color outside that set.
        static const float colors[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 1}, {1, 1, 1, 1}};
        static const VkBorderColor vk_colors[3] = {VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
            VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE};
        int closest = 0;
        float closest_distance = INFINITY;
        for (int color = 0; color < 3; color++) {
            float distance = 0.0f;
            for (int channel = 0; channel < 4; channel++) {
                float delta = p.border[channel] - colors[color][channel];
                distance += delta * delta;
            }
            if (distance < closest_distance) {
                closest_distance = distance;
                closest = color;
            }
        }
        ci.borderColor = vk_colors[closest];
        ci.unnormalizedCoordinates = VK_FALSE;
        if (vkCreateSampler(g_vk.device, &ci, NULL, slot) != VK_SUCCESS) { mu_unlock(); return VK_NULL_HANDLE; }
        *generation = atomic_fetch_add_explicit(&g_samp_gen, 1, memory_order_release) + 1;
        VkSampler r = *slot; mu_unlock(); return r;
    }
    // A handle with no registered sampler: NVN's default (nearest, clamp)
    static VkSampler fallback;
    if (fallback) { mu_unlock(); return fallback; }
    VkSamplerCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    ci.magFilter = VK_FILTER_NEAREST; ci.minFilter = VK_FILTER_NEAREST; ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = ci.addressModeV = ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    vkCreateSampler(g_vk.device, &ci, NULL, &fallback);
    mu_unlock();
    return fallback;
}

static void drv_fill(uint8_t *d, int bank, int st, const char *shader_key) {
    memset(d, 0, DMSH_DRV_SIZE);
    if (bank == 0) {
        static const unsigned bases[6] = {DMSH_C0_SSBO_VS, DMSH_C0_SSBO_PS, DMSH_C0_SSBO_GS, 0, 0, DMSH_C0_SSBO_CS};
        unsigned base = st < 6 ? bases[st] : 0;
        if (st == 5) {
            memcpy(d + DMSH_C0_DISPATCH, g_st.dispatch, sizeof g_st.dispatch);
            memcpy(d + DMSH_C0_DISPATCH_NVN2, g_st.dispatch, sizeof g_st.dispatch);
            if (g_debug)
                LOG("[nvn/vk] shader %s driver c0 stage=%d dispatch=(%u,%u,%u)", shader_key, st,
                    g_st.dispatch[0], g_st.dispatch[1], g_st.dispatch[2]);
            for (int r = 0; r < DMSH_C0_CS_UBO_SLOTS; r++) {
                uint64_t a = g_st.ubo[5][r].addr; uint32_t n = (uint32_t)g_st.ubo[5][r].size;
                memcpy(d + DMSH_C0_CS_UBO + DMSH_C0_ROW * r, &a, 8);
                memcpy(d + DMSH_C0_CS_UBO + DMSH_C0_ROW * r + 8, &n, 4);
                if (a && g_debug)
                    LOG("[nvn/vk] shader %s driver c0 stage=%d ubo[%d] address=%#llx size=%u", shader_key, st, r,
                        (unsigned long long)a, n);
            }
        }
        if (base) for (int r = 0; r < DMSH_C0_SSBO_SLOTS; r++) {
            uint64_t a = g_st.ssbo[st][r].addr; uint32_t n = (uint32_t)g_st.ssbo[st][r].size;
            memcpy(d + base + DMSH_C0_ROW * r, &a, 8);
            memcpy(d + base + DMSH_C0_ROW * r + 8, &n, 4);
            if (a && g_debug)
                LOG("[nvn/vk] shader %s driver c0 stage=%d ssbo[%d] address=%#llx size=%u", shader_key, st, r,
                    (unsigned long long)a, n);
        }
        return;
    }
    if (bank == 2) {
        for (int r = 0; r < 256; r++) {
            uint64_t h = g_st.tex[st][r];
            if (!h) continue;
            unsigned t = (unsigned)(h & 0xfffff);
            unsigned s = (unsigned)(h >> 20);
            if (t) t += (unsigned)g_st.tex_base;
            if (s) s += (unsigned)g_st.samp_base;
            uint64_t v = t | ((uint64_t)(s & 0xfff) << 20);
            unsigned off;
            if (r < DMSH_C2_TEX_SLOTS) off = DMSH_C2_TEX + DMSH_C2_ROW * (unsigned)r;
            else off = DMSH_C2_SEPTEX + DMSH_C2_ROW * (unsigned)(r - NVN_SEPTEX_SLOT0);
            if (off + 8 <= DMSH_DRV_SIZE) memcpy(d + off, &v, 4);
            if (v && g_debug)
                LOG("[nvn/vk] shader %s driver c2 stage=%d texture[%d] handle=%#llx", shader_key, st, r, (unsigned long long)v);
        }
        for (int r = 0; r < 8; r++) {
            uint64_t h = g_st.img[st][r];
            if (!h) continue;
            uint64_t v = (h & 0xfffff) + (uint64_t)g_st.tex_base;
            unsigned off = DMSH_C2_IMG + DMSH_C2_ROW * (unsigned)r;
            if (off + 8 <= DMSH_DRV_SIZE) memcpy(d + off, &v, 4);
            if (v && g_debug)
                LOG("[nvn/vk] shader %s driver c2 stage=%d image[%d] handle=%#llx", shader_key, st, r, (unsigned long long)v);
        }
        for (int r = 0; r < 128; r++) {
            uint64_t h = g_st.samp[st][r];
            if (!h) continue;
            uint64_t v = (h & 0xfffff) + (uint64_t)g_st.samp_base;
            unsigned off = DMSH_C2_SAMP + DMSH_C2_ROW * (unsigned)r;
            if (off + 8 <= DMSH_DRV_SIZE) memcpy(d + off, &v, 4);
            if (v && g_debug)
                LOG("[nvn/vk] shader %s driver c2 stage=%d sampler[%d] handle=%#llx", shader_key, st, r, (unsigned long long)v);
        }
    }
}

// Views: NVN texture views can change the format (an sRGB twin of a linear
// texture) and pick a level/layer range. Vulkan requires a separate image view
// for that; the images are created mutable, as Vulkan requires for twin views.
typedef struct { uint64_t serial, used; VkImage img; int fmt, base, levels, minl, nlayers; VkImageViewType type; uint8_t has_swz, swz[4], one_alpha; VkImageView view; int hnext; tex_ent *owner; } tex_view_ent;
static tex_view_ent g_tviews[1024]; static int g_ntv;
// A hash of the cache key: walking up to 1,024 entries cost a frame's 2.5 ms.
// Buckets hold entry index + 1; a removal that swaps entries rebuilds them.
static int *g_tv_hash; static int g_tv_hash_n;
static unsigned tv_hash_of(uint64_t serial, int fmt, int base, int levels, int minl, int nlayers, VkImageViewType type, int has_swz, const uint8_t swz[4], int one_alpha) {
    uint64_t h = serial * 0x9E3779B97F4A7C15ull ^ (uint64_t)(fmt * 131 + base * 17 + levels * 7 + minl * 3 + nlayers + (int)type * 53);
    h ^= (uint64_t)has_swz << 60 ^ (uint64_t)one_alpha << 59;
    if (has_swz) for (int i = 0; i < 4; i++) h = (h ^ swz[i]) * 0x100000001B3ull;
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 29;
    return (int)(h & (uint64_t)(g_tv_hash_n - 1));
}
static void tv_hash_rebuild(void) {
    if (!g_tv_hash) { g_tv_hash_n = 2048; g_tv_hash = calloc((size_t)g_tv_hash_n, sizeof *g_tv_hash); }
    if (!g_tv_hash) return;
    memset(g_tv_hash, 0, (size_t)g_tv_hash_n * sizeof *g_tv_hash);
    for (int i = 0; i < g_ntv; i++) {
        tex_view_ent *x = &g_tviews[i];
        int h = tv_hash_of(x->serial, x->fmt, x->base, x->levels, x->minl, x->nlayers, x->type, x->has_swz, x->swz, x->one_alpha);
        x->hnext = g_tv_hash[h]; g_tv_hash[h] = i + 1;
    }
}
// Grow the table before the new entry is written: a rebuild walks the live
// entries, and adding an entry a rebuild already linked would link it to
// itself (the chain then never ends, which hung the replay inside cached_view).
static void tv_hash_ensure(void) {
    if (!g_tv_hash) tv_hash_rebuild();
    else if (g_ntv >= g_tv_hash_n * 2) tv_hash_rebuild();
}
static void tv_hash_add(int ix) {
    if (!g_tv_hash) return;
    tex_view_ent *x = &g_tviews[ix];
    int h = tv_hash_of(x->serial, x->fmt, x->base, x->levels, x->minl, x->nlayers, x->type, x->has_swz, x->swz, x->one_alpha);
    x->hnext = g_tv_hash[h]; g_tv_hash[h] = ix + 1;
}
static void tv_hash_del(int ix) {
    if (!g_tv_hash) return;
    tex_view_ent *x = &g_tviews[ix];
    int h = tv_hash_of(x->serial, x->fmt, x->base, x->levels, x->minl, x->nlayers, x->type, x->has_swz, x->swz, x->one_alpha);
    int *pp = &g_tv_hash[h];
    while (*pp && *pp != ix + 1) pp = &g_tviews[*pp - 1].hnext;
    if (*pp) *pp = x->hnext;
}
static uint64_t g_tv_clock;   // a view cache entry's last use, for eviction
// 64-entry direct-mapped memo of recent non-plain view lookups.
enum { TV_MEMO_N = 64 };
static struct { uint64_t serial; VkImage img; int fmt, base, levels, minl, nlayers; VkImageViewType type; uint8_t has_swz, swz[4], one_alpha; VkImageView view; } g_tv_memo[TV_MEMO_N];

static VkImageAspectFlags nvn_view_aspect(int fmt) {
    if (fmt == NVN_FORMAT_DEPTH16 || fmt == NVN_FORMAT_DEPTH24 || fmt == NVN_FORMAT_DEPTH32F) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (fmt == NVN_FORMAT_DEPTH24_STENCIL8 || fmt == NVN_FORMAT_DEPTH32F_STENCIL8) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (fmt == NVN_FORMAT_STENCIL8) return VK_IMAGE_ASPECT_STENCIL_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}
// The channel swizzle a sampled view reads through: the view's own, else the
// texture builder's, as on Metal (treg_swizzle). NVN names the source channel
// each output component takes (ZERO/ONE/R/G/B/A).
static int nvn_view_swz(const tex_ent *e, const view_t *v, uint8_t out[4]) {
    if (v && v->set_swizzle) { memcpy(out, v->swz, 4); return 1; }
    if (e->t.set_swz) { for (int c = 0; c < 4; c++) out[c] = (uint8_t)(e->t.swz >> (3 * c) & 7); return 1; }
    return 0;
}
static VkComponentSwizzle nvn_swz_vk(uint8_t s) {
    switch (s) {
    case NVN_TEXTURE_SWIZZLE_ZERO: return VK_COMPONENT_SWIZZLE_ZERO;
    case NVN_TEXTURE_SWIZZLE_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    case NVN_TEXTURE_SWIZZLE_R: return VK_COMPONENT_SWIZZLE_R;
    case NVN_TEXTURE_SWIZZLE_G: return VK_COMPONENT_SWIZZLE_G;
    case NVN_TEXTURE_SWIZZLE_B: return VK_COMPONENT_SWIZZLE_B;
    case NVN_TEXTURE_SWIZZLE_A: return VK_COMPONENT_SWIZZLE_A;
    default: return VK_COMPONENT_SWIZZLE_IDENTITY;
    }
}
// A view's format/levels/layers as a cached VkImageView. Without a view, the
// texture's base view. A sampled view also carries its channel swizzle: Vulkan
// allows a component mapping on sampled image views only, so render targets and
// storage images pass sampled = 0 and keep the identity.
// One render pass spans consecutive draws with the same attachments. Beginning
// and ending a pass per draw (as this replay did) loaded and stored every
// attachment for each of a frame's ~500 draws: on a tile-based Apple GPU that
// was the frame's whole GPU cost. The pass closes when the attachments or the
// command buffer change, before any copy/clear/dispatch, and at submission.
static struct { int on; VkCommandBuffer cb; VkRenderPass rp; VkFramebuffer fb; uint32_t w, h, nv, draws; int swrite; int barrier_pending; VkImageView views[9]; tex_ent *lin_rt[8]; uint32_t nlin_rt; int lin_has_rect; uint32_t lin_x0, lin_y0, lin_x1, lin_y1; uint64_t passlog_serial[9]; int passlog_ncolor; } g_rp;
static int linear_tex_cpu_visible(const tex_ent *e) {
    return e && e->img && e->t.mem &&
           (e->t.d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) &&
           e->t.d.target == NVN_TEXTURE_TARGET_2D && e->samples == 1 &&
           (!e->t.pool || !(e->t.pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS));
}
static void linear_tex_readback_record(VkCommandBuffer cb, tex_ent *e, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h);

enum { FB_CACHE_N = 256 };
typedef struct {
    int used;
    uint64_t stamp;
    VkRenderPass rp;
    uint32_t w, h, nv;
    VkImageView views[9];
    VkFramebuffer fb;
} fb_cache_ent;
static fb_cache_ent g_fb_cache[FB_CACHE_N];
static uint64_t g_fb_clock;

static void fb_cache_drop_view(VkImageView iv) {
    if (!iv) return;
    for (int i = 0; i < FB_CACHE_N; i++) {
        fb_cache_ent *e = &g_fb_cache[i];
        if (!e->used) continue;
        for (uint32_t j = 0; j < e->nv; j++) {
            if (e->views[j] == iv) {
                sub_free_fb(e->fb);
                memset(e, 0, sizeof *e);
                break;
            }
        }
    }
}

static VkFramebuffer fb_cache_get(VkRenderPass rp, uint32_t w, uint32_t h, uint32_t nv, const VkImageView *views) {
    // 64-set x 4-way set-associative cache (256 entries total): O(1) lookup.
    uint64_t kh = (uint64_t)(uintptr_t)rp * 11400714819323198485ull;
    kh ^= ((uint64_t)w << 16) ^ (uint64_t)h ^ ((uint64_t)nv << 32);
    for (uint32_t j = 0; j < nv; j++) {
        kh ^= (uint64_t)(uintptr_t)views[j];
        kh *= 1099511628211ull;
    }
    int base = (int)((kh >> 58) & 63u) * 4;
    int lru = base;
    for (int i = base; i < base + 4; i++) {
        fb_cache_ent *e = &g_fb_cache[i];
        if (e->used) {
            if (e->rp == rp && e->w == w && e->h == h && e->nv == nv &&
                !memcmp(e->views, views, nv * sizeof *views)) {
                e->stamp = ++g_fb_clock;
                return e->fb;
            }
            if (g_fb_cache[lru].used && e->stamp < g_fb_cache[lru].stamp) lru = i;
        } else {
            lru = i;
        }
    }
    VkFramebufferCreateInfo fci = {0};
    fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fci.renderPass = rp; fci.attachmentCount = nv; fci.pAttachments = views;
    fci.width = w; fci.height = h; fci.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (vkCreateFramebuffer(g_vk.device, &fci, NULL, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    fb_cache_ent *slot = &g_fb_cache[lru];
    if (slot->used && slot->fb) sub_free_fb(slot->fb);
    slot->used = 1;
    slot->stamp = ++g_fb_clock;
    slot->rp = rp; slot->w = w; slot->h = h; slot->nv = nv;
    memcpy(slot->views, views, nv * sizeof *views);
    slot->fb = fb;
    return fb;
}

// The pipeline, viewport, scissor and stencil reference of the open pass: a
// draw that repeats them skips the command (Mesa records each as a command and
// processes it at submit).
static VkPipeline g_cur_pipe;
static VkViewport g_cur_vp; static VkRect2D g_cur_sc; static int g_cur_vp_valid, g_cur_sc_valid;
static uint32_t g_cur_stencil[2]; static int g_cur_stencil_valid;
static uint32_t g_cur_st_cmask[2], g_cur_st_wmask[2]; static int g_cur_st_masks_valid;
static float g_cur_blend_const[4]; static int g_cur_blend_const_valid;
static float g_cur_dbias[3]; static int g_cur_dbias_valid;
static float g_cur_line_width; static int g_cur_line_width_valid;
static VkBuffer g_cur_vbuf[16]; static int g_cur_vbuf_valid[16];
// The zero buffer for shader inputs the guest program leaves unbound (see
// pvk_pipeline); created once and never destroyed. g_cur_dummy_stream is the
// binding it is currently bound at, or -1.
static VkBuffer g_dummy_vbuf; static int g_cur_dummy_stream = -1;
static VkBuffer dummy_vbuf(void) {
    if (g_dummy_vbuf) return g_dummy_vbuf;
    VkDeviceMemory mem = VK_NULL_HANDLE; void *map = NULL;
    if (nx_vk_create_buffer(&g_vk, 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            &g_dummy_vbuf, &mem, &map) != 0) { g_dummy_vbuf = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    if (map) memset(map, 0, 16);
    return g_dummy_vbuf;
}
static VkDeviceSize g_cur_vbuf_offset[16], g_cur_ibuf_offset;
static VkBuffer g_cur_ibuf; static VkIndexType g_cur_itype; static int g_cur_ibuf_valid;
typedef struct {
    uint32_t binding;
    VkDescriptorType type;
    union {
        VkDescriptorBufferInfo b;
        VkDescriptorImageInfo i;
    };
} cur_desc_ent;
static size_t g_cur_desc_pv_idx;   // 1 + index in g_pvks; indices survive realloc
static int g_cur_desc_nw;
static cur_desc_ent g_cur_desc[64];
typedef struct { tex_ent *texture; int writable; } nvn_image_use;
static void desc_cache_reset(void) { g_cur_desc_pv_idx = 0; g_cur_desc_nw = 0; }

// Vulkan dynamic state, bound vertex/index buffers and push descriptors all
// persist across render passes inside one command buffer. Caches are therefore
// reset only when a new command buffer starts (rp_cb), not at every
// EndRenderPass; direct binders that bypass nvkd_draw_common (clear triangle,
// DrawTexture) call this after their draw so the next NVN draw re-binds.
static void nvkd_cb_state_reset(void) {
    g_cur_pipe = VK_NULL_HANDLE;
    g_cur_vp_valid = g_cur_sc_valid = g_cur_stencil_valid = 0;
    g_cur_st_masks_valid = g_cur_blend_const_valid = g_cur_dbias_valid = g_cur_line_width_valid = 0;
    memset(g_cur_vbuf_valid, 0, sizeof g_cur_vbuf_valid);
    memset(g_cur_vbuf_offset, 0, sizeof g_cur_vbuf_offset);
    memset(g_cur_vbuf, 0, sizeof g_cur_vbuf);
    g_cur_ibuf_valid = 0; g_cur_ibuf = VK_NULL_HANDLE; g_cur_ibuf_offset = 0;
    g_cur_dummy_stream = -1;
    desc_cache_reset();
    g_cur_push_pl = VK_NULL_HANDLE;
    g_push_dirty = 1;
}

// Metal keeps a render pass open across an NVN barrier when its draws wrote no
// shader-visible memory (perf-analysis-20261214.md). nvkd_barrier does the same;
// the barrier's memory dependency is then recorded after EndRenderPass, before
// the next command that could observe it. NX_VK_BARRIER_KEEP=0 restores the
// old split-at-every-barrier behaviour.
static int barrier_keep_enabled(void) {
    static int on = -1;
    if (on < 0) on = nx_env_bool("NX_VK_BARRIER_KEEP", 1);
    return on;
}
static void nvkd_barrier_global(VkCommandBuffer cb) {
    VkMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b,
                         0, NULL, 0, NULL);
    atomic_fetch_add_explicit(&g_vk_barriers, 1, memory_order_relaxed);
}

void nvkd_rp_close(int why) {
    if (!g_rp.on) return;
    if (g_profile) {
        if (why < 0 || why >= RP_CLOSE_COUNT) why = RP_CLOSE_OTHER;
        g_prof_pass_close[why]++;
        uint32_t d = g_rp.draws;
        int b = d == 0 ? 0 : d <= 4 ? 1 : d <= 16 ? 2 : d <= 64 ? 3 : d <= 256 ? 4 : 5;
        g_prof_pass_draws[b]++;
        g_prof_pass_area += (uint64_t)g_rp.w * g_rp.h;
        int di;
        for (di = 0; di < g_prof_pass_ndim; di++)
            if (g_prof_pass_dims[di].w == g_rp.w && g_prof_pass_dims[di].h == g_rp.h) { g_prof_pass_dims[di].n++; break; }
        if (di == g_prof_pass_ndim) {
            if (g_prof_pass_ndim < 24) { g_prof_pass_dims[di] = (struct prof_dim_ent){g_rp.w, g_rp.h, 1}; g_prof_pass_ndim++; }
            else {
                int mi = 0;
                for (int k = 1; k < 24; k++) if (g_prof_pass_dims[k].n < g_prof_pass_dims[mi].n) mi = k;
                if (g_prof_pass_dims[mi].n <= 1) g_prof_pass_dims[mi] = (struct prof_dim_ent){g_rp.w, g_rp.h, 1};
                else g_prof_pass_dims[mi].n++;
            }
        }
    }
    if (g_passlog_on) {
        static uint64_t seq;
        char cols[256]; cols[0] = 0; size_t cu = 0;
        for (int k = 0; k < g_rp.passlog_ncolor && k < 8; k++)
            cu += (size_t)snprintf(cols + cu, sizeof cols - cu, "%s%llx", k ? "," : "", (unsigned long long)g_rp.passlog_serial[k]);
        LOG("[nvn/vk] passlog pass=%llu present=%llu why=%d %ux%u nv=%u draws=%u sw=%d col=%s depth=%llx rp=%p",
            (unsigned long long)++seq, (unsigned long long)g_present_count, why, g_rp.w, g_rp.h, g_rp.nv,
            g_rp.draws, g_rp.swrite, cols, (unsigned long long)g_rp.passlog_serial[8], (void *)g_rp.rp);
    }
    VkCommandBuffer cb = g_rp.cb;
    tex_ent *lin_rts[8];
    uint32_t nlin = g_rp.nlin_rt;
    int lin_has_rect = g_rp.lin_has_rect;
    uint32_t lx0 = g_rp.lin_x0, ly0 = g_rp.lin_y0, lx1 = g_rp.lin_x1, ly1 = g_rp.lin_y1;
    if (nlin) memcpy(lin_rts, g_rp.lin_rt, nlin * sizeof lin_rts[0]);
    vkCmdEndRenderPass(cb);
    if (g_rp.barrier_pending) nvkd_barrier_global(cb);
    memset(&g_rp, 0, sizeof g_rp);
    // Keep g_cur_pipe / dynamic state / descriptor diff cache across passes:
    // they live in the command buffer and are reset by nvkd_cb_state_reset()
    // when rp_cb() opens a new command buffer (or by a direct binder below).
    for (uint32_t i = 0; i < nlin; i++) {
        if (lin_has_rect) {
            if (lx1 > lx0 && ly1 > ly0)
                linear_tex_readback_record(cb, lin_rts[i], lx0, ly0, lx1 - lx0, ly1 - ly0);
        } else {
            linear_tex_readback_record(cb, lin_rts[i], 0, 0, 0, 0);
        }
    }
}

// Drop cached views for a finalized or replaced texture image so no view
// outlives its VkImage. Match by VkImage when provided: a texture finalized
// while still referenced in a texture-ID slot can be recreated with the same
// serial before tex_gc_drain() runs, and its new image's views must survive.
// Invalidation is per texture (e->view_gen), not global: retiring one
// transient texture must not make every other cached sampled view miss the
// texid_image fast path. Called under the replay lock.
void nvn_views_drop_image(uint64_t serial, VkImage img) {
    g_rt_cache_valid = 0;
    for (int i = 0; i < TV_MEMO_N; i++)
        if (g_tv_memo[i].serial == serial && (!img || g_tv_memo[i].img == img))
            memset(&g_tv_memo[i], 0, sizeof g_tv_memo[i]);
    int removed = 0;
    for (int i = 0; i < g_ntv; i++) if (g_tviews[i].serial == serial && (!img || g_tviews[i].img == img)) {
        if (g_tviews[i].owner) tex_view_gen_bump(g_tviews[i].owner);
        if (g_tviews[i].view) sub_free_iv(g_tviews[i].view);
        g_tviews[i] = g_tviews[--g_ntv];
        i--; removed = 1;
    }
    if (removed) {
        tv_hash_rebuild();
    }
}

void nvn_views_drop_serial(uint64_t serial) {
    nvn_views_drop_image(serial, VK_NULL_HANDLE);
}

static void tex_drop_format_list(tex_ent *e) {
    if (!e || !e->has_fmt_list || !e->img) return;
    VkExtent3D extent = {
        e->t.d.width ? e->t.d.width : 1,
        e->t.d.height ? e->t.d.height : 1,
        (e->t.d.target == NVN_TEXTURE_TARGET_3D && e->t.d.depth) ? e->t.d.depth : 1,
    };
    VkImageType itype = e->has_ikey ? e->ikey_type : (e->t.d.target == NVN_TEXTURE_TARGET_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D);
    VkImageCreateFlags iflags = e->has_ikey ? e->ikey_flags : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkImageUsageFlags iusage = e->has_ikey ? e->ikey_usage : (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    VkImage new_img = VK_NULL_HANDLE;
    VkDeviceMemory new_mem = VK_NULL_HANDLE;
    if (nx_vk_create_image_ex(&g_vk, itype, e->fmt, extent, e->levels, e->layers, e->samples,
                              VK_IMAGE_TILING_OPTIMAL, iflags, iusage, VK_IMAGE_LAYOUT_UNDEFINED,
                              0, NULL, &new_img, &new_mem) != 0)
        return;
    VkImageViewCreateInfo vi = {0};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = new_img; vi.viewType = e->view_type; vi.format = e->fmt;
    vi.subresourceRange = tex_subresources(e);
    VkImageView new_view = VK_NULL_HANDLE;
    if (vkCreateImageView(g_vk.device, &vi, NULL, &new_view) != VK_SUCCESS) {
        nx_vk_destroy_image(&g_vk, new_img, new_mem);
        return;
    }
    VkImageLayout new_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (e->gpu_dirty || e->up_valid) {
        nvkd_rp_close(RP_CLOSE_TEX_REBUILD);
        VkCommandBuffer cb = rp_cb();
        if (cb) {
            VkImageSubresourceRange sr = tex_subresources(e);
            VkImageMemoryBarrier b[2] = {
                { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                  .oldLayout = e->layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                  .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                  .image = e->img, .subresourceRange = sr },
                { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                  .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                  .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                  .image = new_img, .subresourceRange = sr },
            };
            tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, e, &b[0]);
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b[1]);
            VkExtent3D me = extent;
            for (uint32_t mip = 0; mip < e->levels; mip++) {
                VkImageCopy copy = {.extent = me};
                for (VkImageAspectFlags aspects = e->aspect; aspects; aspects &= aspects - 1) {
                    VkImageAspectFlags aspect = aspects & (0u - aspects);
                    copy.srcSubresource = copy.dstSubresource = (VkImageSubresourceLayers){aspect, mip, 0, e->layers};
                    vkCmdCopyImage(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, new_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                }
                if (me.width > 1) me.width /= 2;
                if (me.height > 1) me.height /= 2;
                if (me.depth > 1) me.depth /= 2;
            }
            VkImageMemoryBarrier b2 = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                .image = new_img, .subresourceRange = sr,
            };
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b2);
            new_layout = VK_IMAGE_LAYOUT_GENERAL;
            rp_done(cb);
        }
    }
    nvn_views_drop_serial(e->serial);
    if (e->fb) { sub_free_fb(e->fb); e->fb = VK_NULL_HANDLE; }
    if (e->view) sub_free_iv(e->view);
    if (e->has_ikey) {
        img_pool_key ikey = {e->ikey_type, e->fmt, e->ikey_w, e->ikey_h, e->ikey_d, e->levels, e->layers, e->samples, e->ikey_flags, e->ikey_usage, e->has_fmt_list};
        sub_free_image_keyed(e->img, e->mem, 1, &ikey);
    } else {
        sub_free_image(e->img, e->mem);
    }
    e->img = new_img; e->mem = new_mem; e->view = new_view;
    e->layout = new_layout;
    e->has_fmt_list = 0;
    e->recycled_dirty = 0;
    e->plain_view_state = 0;
    tex_view_gen_bump(e);
    g_dbg_img_create++;
}

static VkImageView cached_view(tex_ent *e, const view_t *v, VkFormat *fmt_out, int sampled,
                               VkImageViewType requested) {
    uint64_t _tv = prof_start();
    uint8_t swz[4] = {0};
    int has_swz = sampled && nvn_view_swz(e, v, swz);
    if (has_swz && swz[0] == NVN_TEXTURE_SWIZZLE_R && swz[1] == NVN_TEXTURE_SWIZZLE_G &&
        swz[2] == NVN_TEXTURE_SWIZZLE_B && swz[3] == NVN_TEXTURE_SWIZZLE_A) has_swz = 0;
    int plain = !v || (!v->set_format && !v->set_levels && !v->set_layers);
    int fmt = v && v->set_format ? v->format : 0, base = v && v->set_levels ? v->base_level : 0;
    // An attachment selects one mip; the view level count applies to sampling.
    // In NVN, nlevels == 0 / nlayers == 0 mean "all remaining levels/layers".
    int levels = sampled ? ((v && v->set_levels && v->nlevels) ? v->nlevels : ((int)e->levels > base ? (int)e->levels - base : 1)) : 1;
    int minl = v && v->set_layers ? v->min_layer : 0;
    int nlayers = (v && v->set_layers && v->nlayers) ? v->nlayers : ((sampled || !v) ? ((int)e->layers > minl ? (int)e->layers - minl : 1) : 1);
    VkImageViewType type = plain || sampled ? e->view_type : VK_IMAGE_VIEW_TYPE_2D;
    // A one-layer array can feed a shader's non-array image. The view still
    // needs to match the declared SPIR-V type even though the storage aliases.
    if (sampled && requested != VK_IMAGE_VIEW_TYPE_MAX_ENUM &&
        e->view_type != VK_IMAGE_VIEW_TYPE_3D) {
        type = requested;
        if (type == VK_IMAGE_VIEW_TYPE_2D) nlayers = 1;
    }
    VkFormat vf = fmt ? vkfmt(fmt) : e->fmt;
    if (vf == VK_FORMAT_UNDEFINED) vf = e->fmt;
    if (e->has_fmt_list && !nx_vk_format_list_compatible(e->fmt, vf))
        tex_drop_format_list(e);
    if (fmt_out) *fmt_out = vf;
    // A format with no alpha channel (an RGBX texture, read through the RGBA
    // format of the same size) reads alpha as 1. An explicit swizzle wins.
    int one_alpha = sampled && !has_swz && nvn_fmt_no_alpha(fmt ? fmt : e->t.d.format);
    if (!v && sampled && type == e->view_type)
        e->plain_view_state = (!has_swz && !one_alpha) ? 1 : 2;
    if (plain && type == e->view_type && !has_swz && !one_alpha &&
        (sampled || e->levels == 1)) { prof_add(PROF_VIEW, _tv); return e->view; }
    int mh = (int)(((e->serial * 0x9E3779B97F4A7C15ull) ^ (uint64_t)(fmt * 131 + base * 17 + levels * 7 + minl * 3 + nlayers + (int)type * 53)) & (TV_MEMO_N - 1));
    if (g_tv_memo[mh].serial == e->serial && g_tv_memo[mh].img == e->img && g_tv_memo[mh].fmt == fmt && g_tv_memo[mh].base == base &&
        g_tv_memo[mh].levels == levels && g_tv_memo[mh].minl == minl && g_tv_memo[mh].nlayers == nlayers && g_tv_memo[mh].type == type &&
        g_tv_memo[mh].has_swz == (uint8_t)has_swz && g_tv_memo[mh].one_alpha == (uint8_t)one_alpha &&
        (!has_swz || !memcmp(g_tv_memo[mh].swz, swz, 4)))
        { prof_add(PROF_VIEW, _tv); return g_tv_memo[mh].view; }
    if (g_tv_hash) {
        int h = tv_hash_of(e->serial, fmt, base, levels, minl, nlayers, type, has_swz, swz, one_alpha);
        for (int i = g_tv_hash[h]; i; i = g_tviews[i - 1].hnext) {
            tex_view_ent *x = &g_tviews[i - 1];
            if (x->serial != e->serial || x->img != e->img || x->fmt != fmt || x->base != base || x->levels != levels ||
                x->minl != minl || x->nlayers != nlayers || x->type != type || x->has_swz != (uint8_t)has_swz ||
                x->one_alpha != (uint8_t)one_alpha || (has_swz && memcmp(x->swz, swz, 4))) continue;
            x->used = ++g_tv_clock;
            x->owner = e;
            g_tv_memo[mh].serial = e->serial; g_tv_memo[mh].img = e->img; g_tv_memo[mh].fmt = fmt; g_tv_memo[mh].base = base;
            g_tv_memo[mh].levels = levels; g_tv_memo[mh].minl = minl; g_tv_memo[mh].nlayers = nlayers; g_tv_memo[mh].type = type;
            g_tv_memo[mh].has_swz = (uint8_t)has_swz; memcpy(g_tv_memo[mh].swz, swz, 4);
            g_tv_memo[mh].one_alpha = (uint8_t)one_alpha; g_tv_memo[mh].view = x->view;
            prof_add(PROF_VIEW, _tv); return x->view;
        }
    }
    VkImageViewUsageCreateInfo usage = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
    };
    VkImageViewCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ci.pNext = e->block_attachment ? &usage : NULL;
    ci.image = e->img; ci.format = vf;
    ci.viewType = type;
    if (sampled && plain && type == e->view_type) ci.subresourceRange = tex_subresources(e);
    else ci.subresourceRange = (VkImageSubresourceRange){nvn_view_aspect(fmt ? fmt : e->t.d.format),
        (uint32_t)base, (uint32_t)levels, (uint32_t)minl, (uint32_t)nlayers};
    if (has_swz) {
        ci.components.r = nvn_swz_vk(swz[0]); ci.components.g = nvn_swz_vk(swz[1]);
        ci.components.b = nvn_swz_vk(swz[2]); ci.components.a = nvn_swz_vk(swz[3]);
    } else if (one_alpha) ci.components.a = VK_COMPONENT_SWIZZLE_ONE;
    VkImageView iv = VK_NULL_HANDLE;
    VkResult view_result = vkCreateImageView(g_vk.device, &ci, NULL, &iv);
    if (view_result != VK_SUCCESS) {
        LOG("[RED] [nvn/vk] image view creation failed: %d", (int)view_result);
        prof_add(PROF_VIEW, _tv);
        return VK_NULL_HANDLE;
    }
    // The cache is bounded: a game with thousands of textures and swizzled or
    // sRGB views needs more than any fixed count. Evict the least recently used
    // entry; its view is destroyed when the batch that may still use it completes.
    tex_view_ent *slot = NULL;
    if (g_ntv >= (int)(sizeof g_tviews / sizeof *g_tviews)) {
        slot = &g_tviews[0];
        for (int i = 1; i < g_ntv; i++) if (g_tviews[i].used < slot->used) slot = &g_tviews[i];
        tv_hash_del((int)(slot - g_tviews));
        for (int i = 0; i < TV_MEMO_N; i++)
            if (g_tv_memo[i].view == slot->view) memset(&g_tv_memo[i], 0, sizeof g_tv_memo[i]);
        if (slot->owner && slot->owner->live && slot->owner->serial == slot->serial) tex_view_gen_bump(slot->owner);
        sub_free_iv(slot->view);   // in use by this batch, freed with it
        memset(slot, 0, sizeof *slot);
    }
    if (!slot) tv_hash_ensure();
    tex_view_ent *x = slot ? slot : &g_tviews[g_ntv++];
    *x = (tex_view_ent){e->serial, 0, e->img, fmt, base, levels, minl, nlayers, type, (uint8_t)has_swz, {0}, (uint8_t)one_alpha, iv, 0, e};
    if (has_swz) memcpy(x->swz, swz, 4);
    x->used = ++g_tv_clock;
    tv_hash_add((int)(x - g_tviews));
    g_tv_memo[mh].serial = e->serial; g_tv_memo[mh].img = e->img; g_tv_memo[mh].fmt = fmt; g_tv_memo[mh].base = base;
    g_tv_memo[mh].levels = levels; g_tv_memo[mh].minl = minl; g_tv_memo[mh].nlayers = nlayers; g_tv_memo[mh].type = type;
    g_tv_memo[mh].has_swz = (uint8_t)has_swz; memcpy(g_tv_memo[mh].swz, swz, 4);
    g_tv_memo[mh].one_alpha = (uint8_t)one_alpha; g_tv_memo[mh].view = iv;
    { prof_add(PROF_VIEW, _tv); return iv; }
}

typedef struct {
    tex_ent *texture;
    const view_t *view;
} feedback_attachment;

typedef struct {
    VkCommandBuffer cb;
    feedback_attachment attachments[9];
    unsigned count;
    uint64_t draw;
} feedback_draw;

typedef struct {
    tex_ent image;
    uint64_t source, fence, barrier, upload, draw;
    uint32_t mip0, mips, layer0, layers;
} feedback_snapshot;

static uint64_t g_feedback_draw, g_feedback_barrier;
static feedback_snapshot g_feedback_snapshots[64];
extern uint64_t nvn_new_serial(void);

static int feedback_view_overlaps(const tex_ent *e, const view_t *attachment,
                                  const view_t *sampled, VkImageViewType type) {
    uint32_t mip = attachment && attachment->set_levels ? attachment->base_level : 0;
    uint32_t base = sampled && sampled->set_levels ? sampled->base_level : 0;
    uint32_t levels = (sampled && sampled->set_levels && sampled->nlevels) ? sampled->nlevels : (e->levels > base ? e->levels - base : 1);
    if (mip < base || mip - base >= levels) return 0;
    if (e->view_type == VK_IMAGE_VIEW_TYPE_3D) return 1;

    uint32_t layer = attachment && attachment->set_layers ? attachment->min_layer : 0;
    uint32_t layers = (attachment && attachment->set_layers && attachment->nlayers) ? attachment->nlayers : (e->layers > layer ? e->layers - layer : 1);
    uint32_t first = sampled && sampled->set_layers ? sampled->min_layer : 0;
    uint32_t count = (sampled && sampled->set_layers && sampled->nlayers) ? sampled->nlayers : (e->layers > first ? e->layers - first : 1);
    if (type == VK_IMAGE_VIEW_TYPE_2D) count = 1;
    return layer < first + count && first < layer + layers;
}

static int feedback_compatible(const tex_ent *a, const tex_ent *b) {
    return a->img && a->fmt == b->fmt && a->aspect == b->aspect &&
        a->view_type == b->view_type && a->levels == b->levels &&
        a->layers == b->layers && a->samples == b->samples &&
        a->t.d.width == b->t.d.width && a->t.d.height == b->t.d.height &&
        a->t.d.depth == b->t.d.depth;
}

static int feedback_allocate(tex_ent *dst, const tex_ent *src) {
    int is_3d = src->view_type == VK_IMAGE_VIEW_TYPE_3D;
    VkImageType type = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    VkImageCreateFlags flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (src->view_type == VK_IMAGE_VIEW_TYPE_CUBE || src->view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    VkExtent3D extent = {src->t.d.width, src->t.d.height, is_3d ? src->t.d.depth : 1};
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (nx_vk_create_image(&g_vk, type, src->fmt, extent, src->levels, src->layers, src->samples,
                           VK_IMAGE_TILING_OPTIMAL, flags, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, &image, &memory) != 0) return 0;
    VkImageViewCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = src->view_type, .format = src->fmt, .subresourceRange = tex_subresources(src),
    };
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(g_vk.device, &ci, NULL, &view) != VK_SUCCESS) {
        nx_vk_destroy_image(&g_vk, image, memory);
        return 0;
    }

    if (dst->img) {
        sub_free_image(dst->img, dst->mem);
        sub_free_iv(dst->view);
        nvn_views_drop_serial(dst->serial);
    }
    *dst = (tex_ent){
        .serial = nvn_new_serial(), .t = src->t, .img = image, .mem = memory, .view = view,
        .fmt = src->fmt, .view_type = src->view_type, .aspect = src->aspect, .can_sample = 1,
        .levels = src->levels, .layers = src->layers, .samples = src->samples,
        .layout = VK_IMAGE_LAYOUT_UNDEFINED, .view_gen = tex_view_gen_next(),
    };
    return 1;
}

static void feedback_copy(VkCommandBuffer cb, tex_ent *dst, tex_ent *src,
                          uint32_t mip0, uint32_t mips, uint32_t layer0, uint32_t layers) {
    nvkd_rp_close(RP_CLOSE_FEEDBACK);
    // Keep the source in GENERAL outside its passes and publish its stored
    // tiles before the transfer. Finish older reads of a recycled snapshot
    // before replacing its contents.
    VkImageMemoryBarrier barriers[2] = {
        { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
          .oldLayout = src->layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
          .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
          .image = src->img, .subresourceRange = tex_subresources(src) },
        { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
          .oldLayout = dst->layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .srcAccessMask = dst->layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT,
          .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
          .image = dst->img, .subresourceRange = tex_subresources(dst) },
    };
    tex_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, src, &barriers[0]);
    tex_barrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, dst, &barriers[1]);

    if (mip0 >= src->levels) mip0 = 0;
    if (!mips || mip0 + mips > src->levels) mips = src->levels - mip0;
    if (layer0 >= src->layers) layer0 = 0;
    if (!layers || layer0 + layers > src->layers) layers = src->layers - layer0;
    uint32_t w = src->t.d.width >> mip0, h = src->t.d.height >> mip0;
    uint32_t d = src->view_type == VK_IMAGE_VIEW_TYPE_3D ? (src->t.d.depth >> mip0) : 1;
    if (!w) w = 1;
    if (!h) h = 1;
    if (!d) d = 1;
    VkExtent3D extent = {w, h, d};
    {
        int fbw = 1, fbh = 1, fbpp = nvn_fmt_bpb(src->t.d.format, &fbw, &fbh);
        if (!fbpp || !fbw || !fbh) fbpp = 4, fbw = 1, fbh = 1;
        unsigned nasp = 0;
        for (VkImageAspectFlags a = src->aspect; a; a &= a - 1) nasp++;
        size_t fb_bytes = (size_t)w * h * d * (size_t)fbpp / ((size_t)fbw * fbh) * (nasp ? nasp : 1);
        g_fb_copies++;
        g_fb_bytes += fb_bytes;
    }
    for (uint32_t mip = mip0; mip < mip0 + mips; mip++) {
        VkImageCopy copy = {.extent = extent};
        for (VkImageAspectFlags aspects = src->aspect; aspects; aspects &= aspects - 1) {
            VkImageAspectFlags aspect = aspects & (0u - aspects);
            copy.srcSubresource = copy.dstSubresource = (VkImageSubresourceLayers){aspect, mip, layer0, layers};
            vkCmdCopyImage(cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        }
        if (extent.width > 1) extent.width /= 2;
        if (extent.height > 1) extent.height /= 2;
        if (extent.depth > 1) extent.depth /= 2;
    }
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barriers[0].newLayout = barriers[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    tex_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                src, &barriers[0]);
    tex_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                dst, &barriers[1]);
    dst->layout = src->layout = VK_IMAGE_LAYOUT_GENERAL;
    src->rgen = src->wgen;
    if (g_profile) g_feedback_copies++;
}

static tex_ent *feedback_sample(const feedback_draw *draw, tex_ent *src, const view_t *view,
                                VkImageViewType type) {
    if (!draw) return src;
    unsigned i = 0;
    for (; i < draw->count; i++) {
        const feedback_attachment *a = &draw->attachments[i];
        if (a->texture == src && feedback_view_overlaps(src, a->view, view, type)) break;
    }
    if (i == draw->count) return src;
    static int fb_loop_direct = -1;
    if (fb_loop_direct < 0)
        fb_loop_direct = g_feedback_loop_on;
    if (fb_loop_direct) return src;

    uint32_t mip0 = view && view->set_levels ? view->base_level : 0;
    uint32_t mips = view && view->set_levels && view->nlevels ? view->nlevels : src->levels - (mip0 < src->levels ? mip0 : 0);
    uint32_t layer0 = view && view->set_layers ? view->min_layer : 0;
    uint32_t layers = view && view->set_layers && view->nlayers ? view->nlayers : src->layers - (layer0 < src->layers ? layer0 : 0);
    if (type == VK_IMAGE_VIEW_TYPE_2D) layers = 1;

    feedback_snapshot *available = NULL, *compatible = NULL;
    for (size_t j = 0; j < sizeof g_feedback_snapshots / sizeof *g_feedback_snapshots; j++) {
        feedback_snapshot *s = &g_feedback_snapshots[j];
        if (s->source == src->serial && s->fence == g_logical_fence &&
            s->barrier == g_feedback_barrier && s->upload == src->up_flush &&
            mip0 >= s->mip0 && mip0 + mips <= s->mip0 + s->mips &&
            layer0 >= s->layer0 && layer0 + layers <= s->layer0 + s->layers) {
            s->draw = draw->draw;
            return &s->image;
        }
        if (s->draw == draw->draw) continue;
        if (!available || s->draw < available->draw) available = s;
        if (feedback_compatible(&s->image, src) && (!compatible || s->draw < compatible->draw))
            compatible = s;
    }
    feedback_snapshot *s = compatible ? compatible : available;
    if (!s || (!compatible && !feedback_allocate(&s->image, src))) return NULL;
    // Keep the snapshot visible until an NVN ordering point. Its view must
    // keep the original format and channel mapping even when storage is reused.
    if (s->source != src->serial) s->image.t = src->t;
    feedback_copy(draw->cb, &s->image, src, mip0, mips, layer0, layers);
    s->source = src->serial;
    s->fence = g_logical_fence;
    s->barrier = g_feedback_barrier;
    s->upload = src->up_flush;
    s->draw = draw->draw;
    s->mip0 = mip0; s->mips = mips; s->layer0 = layer0; s->layers = layers;
    return &s->image;
}

typedef struct {
    int id;
    uint64_t tid_epoch;
    tex_ent *e;
    uint64_t serial;       // guest texture serial the entry was resolved for
    uint8_t has_view;
    VkImageView view;      // resolved sampled view for (id, vtype) at tid_epoch
    VkImage img;           // image the view was created from; a recreated image misses
    int vtype;
    uint64_t view_generation;
} tid_fast_ent;
enum { TID_FAST_N = 16384 };
static tid_fast_ent g_tid_fast[TID_FAST_N];
static _Atomic uint32_t g_tid_slot_gen[TID_FAST_N];
static void tid_fast_bump_id(int id) {
    atomic_fetch_add_explicit(&g_tid_slot_gen[id & (TID_FAST_N - 1)], 1, memory_order_release);
}

// One guest texture id -> sampled image view. Uploads the guest storage when the
// GPU has not written it since the last CPU write.
// Diagnostics (NX_VK_DRAWAT only): record probe targets at sample time and
// read them back at draw end (a mid-draw readback flush corrupts recording).
// _22 is BOTW's half-res linearised depth (already measured correct), df its
// light-direction texels, cube its sky texture.
static tex_t g_probe_t[7];
static int g_probe_have[7];
static uint64_t g_probe_present;
static void texid_probe_r(tex_ent *e, int reg, int st, const char *fragkey) {
    if (!g_draw_at_enabled || g_draw_at != g_present_count || !e->img) return;
    if (g_probe_present != g_present_count) {
        memset(g_probe_have, 0, sizeof g_probe_have);
        g_probe_present = g_present_count;
    }
    int kind = -1;
    if (e->t.d.format == NVN_FORMAT_R32F && e->t.d.width == 800 && e->t.d.height == 450) kind = 0;
    else if (e->t.d.format == NVN_FORMAT_R11G11B10F && e->t.d.width == 12 && e->t.d.height == 1) kind = 1;
    else if (e->t.d.format == NVN_FORMAT_R11G11B10F && e->t.d.width == 64 && e->t.d.height == 64) kind = 2;
    else if (e->t.d.format == NVN_FORMAT_RGTC1_UNORM && e->t.d.width == 1024 && e->t.d.height == 1024) kind = 4;
    else if (e->t.d.format == NVN_FORMAT_R11G11B10F && e->t.d.width == 1600 && e->t.d.height == 900) kind = 5;
    else if (e->t.d.format == NVN_FORMAT_RGB10A2 && e->t.d.width == 1600 && e->t.d.height == 900) kind = 6;
    else if (reg == 8 && st == 1 && fragkey && !strcmp(fragkey, "8f0ff2214cf2f3d5") &&
             e->t.d.format == NVN_FORMAT_RGBA8 && e->t.d.width == 800 && e->t.d.height == 450) kind = 3;
    if (kind >= 0 && !g_probe_have[kind]) {
        g_probe_t[kind] = e->t;
        g_probe_have[kind] = 1;
    }
}
static void texid_probe_run(void) {
    if (g_profile) g_emit_calls[EM_PROBE]++;
    if (!g_draw_at_enabled || g_draw_at != g_present_count) return;
    if (g_probe_have[0]) {
        static const int pts[3][2] = {{400, 225}, {100, 100}, {700, 400}};
        for (int q = 0; q < 3; q++) {
            NVNcopyRegion region = {pts[q][0], pts[q][1], 0, 1, 1, 1};
            float v = -1.0f;
            mtl_read_texels(&g_probe_t[0], 0, 0, &region, (uint8_t *)&v, 4, 4);
            LOG("[nvn/vk] probe _22 serial %llx texel (%d,%d) = %.9g", (unsigned long long)g_probe_t[0].serial, pts[q][0], pts[q][1], v);
        }
        g_probe_have[0] = 0;
    }
    if (g_probe_have[1]) {
        uint32_t px[4] = {0, 0, 0, 0};
        NVNcopyRegion region = {0, 0, 0, 4, 1, 1};
        mtl_read_texels(&g_probe_t[1], 0, 0, &region, (uint8_t *)px, 16, 16);
        LOG("[nvn/vk] probe df serial %llx texels0-3 bits %08x %08x %08x %08x",
            (unsigned long long)g_probe_t[1].serial, px[0], px[1], px[2], px[3]);
        g_probe_have[1] = 0;
    }
    if (g_probe_have[2]) {
        for (unsigned layer = 0; layer < 6; layer++) {
            uint32_t px = 0;
            NVNcopyRegion region = {32, 32, 0, 1, 1, 1};
            mtl_read_texels(&g_probe_t[2], 0, layer, &region, (uint8_t *)&px, 4, 4);
            LOG("[nvn/vk] probe cube serial %llx layer %u centre bits %08x", (unsigned long long)g_probe_t[2].serial, layer, px);
        }
        g_probe_have[2] = 0;
    }
    if (g_probe_have[4]) {
        // Shadow atlas (BC4): read back raw blocks at three spots and log the
        // block bytes; endpoints decode to the depth the lighting compares.
        static const int pts[3][2] = {{512, 512}, {256, 256}, {64, 64}};
        for (int q = 0; q < 3; q++) {
            uint8_t blk[32] = {0};
            NVNcopyRegion region = {pts[q][0], pts[q][1], 0, 16, 16, 1};
            mtl_read_texels(&g_probe_t[4], 0, 0, &region, blk, 32, 32);
            LOG("[nvn/vk] probe shadow serial %llx at (%d,%d) blocks %02x%02x%02x%02x%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x",
                (unsigned long long)g_probe_t[4].serial, pts[q][0], pts[q][1],
                blk[0],blk[1],blk[2],blk[3],blk[4],blk[5],blk[6],blk[7],
                blk[8],blk[9],blk[10],blk[11],blk[12],blk[13],blk[14],blk[15],
                blk[16],blk[17],blk[18],blk[19],blk[20],blk[21],blk[22],blk[23],
                blk[24],blk[25],blk[26],blk[27],blk[28],blk[29],blk[30],blk[31]);
        }
        g_probe_have[4] = 0;
    }
    if (g_probe_have[5]) {
        static const int pts[3][2] = {{800, 450}, {250, 167}, {1200, 700}};
        for (int q = 0; q < 3; q++) {
            uint32_t px = 0;
            NVNcopyRegion region = {pts[q][0], pts[q][1], 0, 1, 1, 1};
            mtl_read_texels(&g_probe_t[5], 0, 0, &region, (uint8_t *)&px, 4, 4);
            LOG("[nvn/vk] probe HDR serial %llx texel (%d,%d) bits %08x", (unsigned long long)g_probe_t[5].serial, pts[q][0], pts[q][1], px);
        }
        g_probe_have[5] = 0;
    }
    if (g_probe_have[6]) {
        static const int pts[3][2] = {{800, 450}, {250, 167}, {1200, 700}};
        for (int q = 0; q < 3; q++) {
            uint32_t px = 0;
            NVNcopyRegion region = {pts[q][0], pts[q][1], 0, 1, 1, 1};
            mtl_read_texels(&g_probe_t[6], 0, 0, &region, (uint8_t *)&px, 4, 4);
            LOG("[nvn/vk] probe TMOUT serial %llx texel (%d,%d) bits %08x", (unsigned long long)g_probe_t[6].serial, pts[q][0], pts[q][1], px);
        }
        g_probe_have[6] = 0;
    }
    if (g_probe_have[3]) {
        static const int pts[3][2] = {{400, 225}, {100, 100}, {0, 0}};
        for (int q = 0; q < 3; q++) {
            NVNcopyRegion region = {pts[q][0], pts[q][1], 0, 1, 1, 1};
            uint8_t px[4] = {9, 9, 9, 9};
            mtl_read_texels(&g_probe_t[3], 0, 0, &region, px, 4, 4);
            LOG("[nvn/vk] probe _18 serial %llx pool %p mem %p off %lld texel (%d,%d) = %u %u %u %u", (unsigned long long)g_probe_t[3].serial, g_probe_t[3].pool, g_probe_t[3].mem, (long long)g_probe_t[3].off, pts[q][0], pts[q][1], px[0], px[1], px[2], px[3]);
        }
        g_probe_have[3] = 0;
    }
}
// Depth-reference sampling (OpImage*Dref*) of a colour texture: Vulkan allows
// it only on formats with SAMPLED_IMAGE_DEPTH_COMPARISON (depth formats on
// Honeykrisp), but NVN compares any texture's sampled value. For the formats
// whose texel bits are identical in a depth format (R16_UNORM/D16_UNORM,
// R32_SFLOAT/D32_SFLOAT: same numeric comparison) the replay keeps a depth
// twin of the texture, refreshed through a staging buffer in the current
// command buffer whenever the source generation moves, and binds its view
// for Dref-marked bindings. Twins are leaked on eviction (a batch in flight
// may still reference them), like the raw-global-memory mirrors.
typedef struct {
    uint64_t serial, wgen, up_flush, last_use, epoch;
    size_t up_size;
    int up_valid, gpu_dirty, initialized;
    VkImageViewType view_type;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
} dref_twin;
enum { DREF_TWIN_N = 8, DREF_TWIN_MAX_REGIONS = 4096 };
static dref_twin g_dref_twins[DREF_TWIN_N];
static uint64_t g_dref_twin_clock;
static int fmt_depthcmp_ok(VkFormat fmt) {
    static int8_t cache[256];   // 0 unknown, 1 no, 2 yes
    if ((uint32_t)fmt >= 256) return 0;
    if (!cache[fmt]) {
        VkFormatProperties3 fp3 = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 fp = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &fp3};
        vkGetPhysicalDeviceFormatProperties2(g_vk.physical, fmt, &fp);
        cache[fmt] = (fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT) ? 2 : 1;
    }
    return cache[fmt] == 2;
}
static int dref_twin_fresh(const dref_twin *tw, const tex_ent *e, VkImageViewType view_type) {
    if (tw->serial != e->serial || tw->view_type != view_type) return 0;
    if (e->gpu_dirty) return tw->gpu_dirty && tw->wgen == e->wgen;
    if (!e->up_valid) return !tw->gpu_dirty && !tw->up_valid && tw->initialized;
    return !tw->gpu_dirty && tw->up_valid &&
           tw->up_flush == e->up_flush && tw->up_size == e->up_size;
}
static void dref_twin_capture(dref_twin *tw, const tex_ent *e) {
    tw->wgen = e->wgen;
    tw->gpu_dirty = e->gpu_dirty;
    tw->up_valid = e->up_valid;
    tw->up_flush = e->up_flush;
    tw->up_size = e->up_size;
}
static dref_twin *dref_twin_create(tex_ent *e, VkFormat tfmt, VkImageViewType view_type) {
    dref_twin *tw = NULL;
    for (int i = 0; i < DREF_TWIN_N; i++) if (!g_dref_twins[i].img) { tw = &g_dref_twins[i]; break; }
    if (!tw) {
        tw = &g_dref_twins[0];
        for (int i = 1; i < DREF_TWIN_N; i++) if (g_dref_twins[i].last_use < tw->last_use) tw = &g_dref_twins[i];
        // Retire through the batch free lists: batches in flight may still
        // reference the evicted twin, and they retire before this batch does.
        sub_free_iv(tw->view);
        sub_free_image(tw->img, tw->mem);
    }
    memset(tw, 0, sizeof *tw);
    const tex_t *t = &e->t;
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    VkExtent3D ext = {t->d.width ? t->d.width : 1, t->d.height ? t->d.height : 1, is3d && t->d.depth ? t->d.depth : 1};
    VkImageCreateFlags flags = (view_type == VK_IMAGE_VIEW_TYPE_CUBE || view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
        ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    if (nx_vk_create_image(&g_vk, is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, tfmt, ext,
                           e->levels, e->layers, 1, VK_IMAGE_TILING_OPTIMAL, flags,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, &tw->img, &tw->mem) != 0) { memset(tw, 0, sizeof *tw); return NULL; }
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = tw->img;
    vi.viewType = view_type;
    vi.format = tfmt;
    vi.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_DEPTH_BIT, 0, e->levels, 0, e->layers};
    if (vkCreateImageView(g_vk.device, &vi, NULL, &tw->view) != VK_SUCCESS) { nx_vk_destroy_image(&g_vk, tw->img, tw->mem); memset(tw, 0, sizeof *tw); return NULL; }
    tw->serial = e->serial;
    tw->view_type = view_type;
    return tw;
}
static int dref_twin_refresh(VkCommandBuffer cb, tex_ent *e, dref_twin *tw, int in_pass) {
    const tex_t *t = &e->t;
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    int bw = 0, bh = 0;
    size_t bpp = (size_t)nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpp || bw != 1 || bh != 1) { static int s1; if (s1++ < 4) LOG("[nvn/vk] dref twin refresh: block format bpp %zu bw %d bh %d", bpp, bw, bh); return 0; }
    uint32_t w = t->d.width ? t->d.width : 1, h = t->d.height ? t->d.height : 1;
    // One copy region per (mip level, layer or depth slice), tightly packed.
    uint32_t maxreg = e->levels * (is3d ? (t->d.depth ? t->d.depth : 1) : e->layers);
    if (!maxreg || maxreg > DREF_TWIN_MAX_REGIONS) return 0;
    // Grow-only scratch (single replay thread): a malloc/free pair on every
    // depth-reference refresh was visible in the retire/allocator profile.
    static VkBufferImageCopy *dref_regs;
    static size_t dref_regs_cap;
    if (maxreg > dref_regs_cap) {
        size_t nc = maxreg < 128 ? 128 : maxreg;
        void *nr = realloc(dref_regs, nc * sizeof *dref_regs);
        if (!nr) return 0;
        dref_regs = (VkBufferImageCopy *)nr;
        dref_regs_cap = nc;
    }
    VkBufferImageCopy *regs = dref_regs;
    size_t bytes = 0;
    uint32_t nr = 0;
    for (uint32_t l = 0; l < e->levels; l++) {
        uint32_t wl = (w >> l) ? (w >> l) : 1, hl = (h >> l) ? (h >> l) : 1;
        uint32_t depth_l = t->d.depth ? t->d.depth : 1;
        uint32_t slices = is3d ? ((depth_l >> l) ? (depth_l >> l) : 1) : e->layers;
        for (uint32_t s = 0; s < slices; s++) {
            regs[nr++] = (VkBufferImageCopy){
                .bufferOffset = 0,   // rebased once the staging block is known
                .bufferRowLength = 0, .bufferImageHeight = 0,
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, is3d ? 0 : s, 1},
                .imageOffset = {0, 0, is3d ? (int32_t)s : 0},
                .imageExtent = {wl, hl, 1},
            };
            bytes += (size_t)wl * hl * bpp;
        }
    }
    // Staging from the upload-block pool directly: recycled after this batch
    // retires (sub_free_hbuf), so it need not come from the caller's hb array.
    upload_block *blk = hb_take(bytes);
    if (!blk) { static int s3; if (s3++ < 4) LOG("[nvn/vk] dref twin refresh: staging %zu bytes failed", bytes); return 0; }
    hbuf b = {blk->buf, blk->map, bytes, blk, 0};
    for (uint32_t i = 0; i < nr; i++) {
        regs[i].bufferOffset = 0;
        if (i) regs[i].bufferOffset = regs[i - 1].bufferOffset +
            (size_t)regs[i - 1].imageExtent.width * regs[i - 1].imageExtent.height * bpp;
    }
    // Transfer commands (vkCmdCopyImageToBuffer / vkCmdCopyBufferToImage) are
    // only legal outside a render pass.
    (void)in_pass;
    if (g_rp.on) nvkd_rp_close(RP_CLOSE_READBACK);
    VkImageMemoryBarrier sb = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    sb.oldLayout = e->layout; sb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    sb.srcQueueFamilyIndex = sb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    sb.image = e->img; sb.subresourceRange = tex_subresources(e);
    sb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; sb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, e, &sb);
    vkCmdCopyImageToBuffer(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.buf, nr, regs);
    VkBufferMemoryBarrier bmb = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    bmb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bmb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bmb.srcQueueFamilyIndex = bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bmb.buffer = b.buf; bmb.offset = 0; bmb.size = bytes;
    VkImageMemoryBarrier tb = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    tb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    tb.oldLayout = tw->initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    tb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    tb.srcQueueFamilyIndex = tb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    tb.image = tw->img;
    tb.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_DEPTH_BIT, 0, e->levels, 0, e->layers};
    tb.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    tb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &bmb, 1, &tb);
    for (uint32_t i = 0; i < nr; i++) regs[i].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    vkCmdCopyBufferToImage(cb, b.buf, tw->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nr, regs);
    tb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; tb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    tb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    tb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &tb);
    VkImageLayout restore_layout = e->layout != VK_IMAGE_LAYOUT_UNDEFINED ? e->layout : VK_IMAGE_LAYOUT_GENERAL;
    sb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; sb.newLayout = restore_layout;
    sb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; sb.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    tex_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, e, &sb);
    e->layout = restore_layout;
    sub_free_hbuf(&b);
    tw->initialized = 1;
    tw->epoch = g_gmem_epoch;
    dref_twin_capture(tw, e);
    return 1;
}
// The view to bind for one sampled-texture descriptor: the depth twin's view
// when the shader depth-reference-samples this binding and the texture's
// format cannot, else the texture's own view (*view from texid_image).
static int dref_in_pass(const tex_ent *te, const feedback_draw *fb) {
    if (!fb) return 0;
    for (unsigned i = 0; i < fb->count; i++) if (fb->attachments[i].texture == te) return 1;
    return 0;
}
static VkImageView dref_view_for(VkCommandBuffer cb, tex_ent *te, const nvn_desc_bind *d,
                                 VkImageViewType view_type, VkImageView plain, int in_pass) {
    if (!d || !d->dref || !te || te->samples != 1 || fmt_depthcmp_ok(te->fmt)) return plain;
    VkFormat tfmt = VK_FORMAT_UNDEFINED;
    if (te->fmt == VK_FORMAT_R16_UNORM) tfmt = VK_FORMAT_D16_UNORM;
    else if (te->fmt == VK_FORMAT_R32_SFLOAT) tfmt = VK_FORMAT_D32_SFLOAT;
    if (tfmt == VK_FORMAT_UNDEFINED || !fmt_depthcmp_ok(tfmt)) return plain;
    if (te->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return plain;
    for (int i = 0; i < DREF_TWIN_N; i++) {
        dref_twin *tw = &g_dref_twins[i];
        if (tw->img && tw->serial == te->serial && tw->view_type == view_type) {
            tw->last_use = ++g_dref_twin_clock;
            if (!dref_twin_fresh(tw, te, view_type)) {
                if (!dref_twin_refresh(cb, te, tw, in_pass)) return plain;
            }
            return tw->view;
        }
    }
    dref_twin *tw = dref_twin_create(te, tfmt, view_type);
    if (!tw) { static int s4; if (s4++ < 4) LOG("[nvn/vk] dref twin create failed serial %llx", (unsigned long long)te->serial); return plain; }
    tw->last_use = ++g_dref_twin_clock;
    if (!dref_twin_refresh(cb, te, tw, in_pass)) return plain;
    return tw->view;
}

static tex_ent *texid_image(int id, VkImageViewType type, VkImageView *view, const feedback_draw *draw, VkFormat *fmt_out) {
    uint64_t _tt = prof_start();
    uint64_t ep0 = atomic_load_explicit(&g_tid_epoch, memory_order_acquire);
    // A miss reason for the counters below; a hit returns before fast_miss.
    int miss_reason = (ep0 & 1) ? TEXID_MISS_EPOCH : TEXID_MISS_NO_ENTRY;
    if (!fmt_out && !(ep0 & 1)) {
        int slot = id & (TID_FAST_N - 1);
        uint32_t sg = atomic_load_explicit(&g_tid_slot_gen[slot], memory_order_acquire);
        tid_fast_ent *fc = &g_tid_fast[slot];
        if (fc->id == id && fc->tid_epoch == (uint64_t)sg && fc->e && fc->serial) {
            tex_ent *fe = fc->e;
            // The entry may have been retired and its slot reused since the
            // cache was populated (retires no longer bump the epoch above):
            // only the same live guest texture in the slot can hit.
            if (!fe->live || fe->serial != fc->serial) { miss_reason = TEXID_MISS_RETIRED; goto fast_miss; }
            int plain = !fc->has_view && (type == fe->view_type || type == VK_IMAGE_VIEW_TYPE_MAX_ENUM) &&
                        fe->plain_view_state == 1;
            int cached = fc->view && fc->img == fe->img && fc->vtype == (int)type &&
                         fc->view_generation == fe->view_gen;
            // Freshness: the global flush epoch moves on any flush anywhere, so
            // fall back to this texture's own flush stamp (as tex_stale does)
            // before taking the slow path. Only virtual-pool textures depend on
            // nvn_sparse_gen().
            int is_virtual = fe->t.pool && (fe->t.pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL);
            int fresh = fe->gpu_dirty;
            if (!fresh && fe->up_valid && (!is_virtual || !nvn_sparse_gen())) {
                if (fe->up_flush_epoch == nvn_flush_epoch()) fresh = 1;
                else if (fe->t.mem && fe->up_size == fe->t.L.size &&
                         nvn_flush_stamp(fe->t.mem, fe->t.L.size) == fe->up_flush) fresh = 1;
            }
            if (fe->img && (plain || cached) && fresh) {
                int fb_hit = 0;
                if (draw) {
                    for (unsigned fi = 0; fi < draw->count; fi++)
                        if (draw->attachments[fi].texture == fe) { fb_hit = 1; break; }
                }
                if (g_defer_n && defer_find(fe->serial) >= 0) fb_hit = 1;
                if (!fb_hit && fe->live && fe->serial == fc->serial &&
                    atomic_load_explicit(&g_tid_epoch, memory_order_acquire) == ep0) {
                    *view = cached ? fc->view : fe->view;
                    if (g_profile) __atomic_fetch_add(&g_texid_fast_hits, 1, __ATOMIC_RELAXED);
                    prof_add(PROF_TEX, _tt);
                    return fe;
                }
                miss_reason = fb_hit ? TEXID_MISS_FEEDBACK
                           : fe->serial != fc->serial || !fe->live ? TEXID_MISS_RETIRED
                           : TEXID_MISS_EPOCH;
            } else {
                miss_reason = !fe->img ? TEXID_MISS_NO_IMAGE
                            : !(plain || cached) ? TEXID_MISS_NO_VIEW
                            : TEXID_MISS_STALE;
            }
        }
    }
fast_miss:
    if (g_profile) {
        __atomic_fetch_add(&g_texid_fast_misses, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_texid_miss_reason[miss_reason], 1, __ATOMIC_RELAXED);
    }
    mu_lock();
    tex_id_ent *t = tid_find_locked(id);
    if (!t || t->gone) { mu_unlock(); prof_add(PROF_TEX, _tt); return NULL; }
    uint64_t rgen = atomic_load_explicit(&g_tex_retire_gen, memory_order_relaxed);
    tex_ent *e = NULL;
    if (t->cached_tex && t->cached_serial == t->t.serial && t->cached_retire_gen == rgen) {
        e = t->cached_tex;
    } else {
        e = tex_find_locked(t->t.serial);
        if (e && e->storage) e = e->storage;
        if (!e) {
            mtl_tex_init(&t->t);
            e = tex_find_locked(t->t.serial);
            if (e && e->storage) e = e->storage;
        }
        if (e) {
            t->cached_tex = e;
            t->cached_serial = t->t.serial;
            t->cached_retire_gen = atomic_load_explicit(&g_tex_retire_gen, memory_order_relaxed);
        }
    }
    if (!e) { mu_unlock(); prof_add(PROF_TEX, _tt); return NULL; }
    uint64_t locked_ep = atomic_load_explicit(&g_tid_epoch, memory_order_relaxed);
    uint32_t locked_sg = atomic_load_explicit(&g_tid_slot_gen[id & (TID_FAST_N - 1)], memory_order_relaxed);
    int has_view = t->has_view;
    view_t sampled_copy;
    if (has_view) sampled_copy = t->v;
    // The resolved owner supplies storage. The registered texture supplies
    // its format and builder mapping unless the descriptor overrides them.
    if (t->t.d.format != e->t.d.format && (!has_view || !sampled_copy.set_format)) {
        if (!has_view) sampled_copy = (view_t){0};
        sampled_copy.set_format = 1;
        sampled_copy.format = t->t.d.format;
        has_view = 1;
    }
    if (t->t.serial != e->serial && (!has_view || !sampled_copy.set_swizzle) &&
        (t->t.set_swz != e->t.set_swz || (t->t.set_swz && t->t.swz != e->t.swz))) {
        if (!has_view) sampled_copy = (view_t){0};
        sampled_copy.set_swizzle = 1;
        for (int c = 0; c < 4; c++)
            sampled_copy.swz[c] = t->t.set_swz ? (t->t.swz >> (3 * c)) & 7 : NVN_TEXTURE_SWIZZLE_R + c;
        has_view = 1;
    }
    int need_img = !e->img;
    int stale = !need_img && tex_stale(e, &t->t);
    tex_t t_copy;
    if (need_img || stale) t_copy = t->t;
    mu_unlock();
    prof_add(PROF_TEX, _tt);

    if (need_img) {
        e = tex_ensure(&t_copy);
        if (!e) return NULL;
        stale = tex_stale(e, &t_copy);
    }
    defer_flush_for(e);
    if (stale && upload_guest_texture(&t_copy, e) != 0) return NULL;
    tex_ent *e_pre = e;
    const view_t *sampled = has_view ? &sampled_copy : NULL;
    e = feedback_sample(draw, e, sampled, type);
    if (!e) return NULL;
    VkFormat actual_fmt = e->fmt;
    if (!sampled && (type == e->view_type || type == VK_IMAGE_VIEW_TYPE_MAX_ENUM) && e->plain_view_state == 1) {
        *view = e->view;
        if (!*view) return NULL;
    } else {
        *view = cached_view(e, sampled, &actual_fmt, 1, type);
        if (!*view) return NULL;
    }
    if (fmt_out) *fmt_out = actual_fmt;
    if (e == e_pre && !(locked_ep & 1)) {
        // The resolved entry's serial (an alias resolves to its owner): the
        // fast path compares it against the slot's current serial, so a
        // retired-and-reused slot misses even at the same registration epoch.
        g_tid_fast[id & (TID_FAST_N - 1)] = (tid_fast_ent){id, (uint64_t)locked_sg, e, e->serial, (uint8_t)has_view, *view, e->img, type, e->view_gen};
    }
    texid_probe_r(e, -1, -1, NULL);
    return e;
}


static int nvn_image_use_add(nvn_image_use *uses, size_t *count, size_t capacity,
                             tex_ent *texture, int writable) {
    if (!texture) return 0;
    if (writable && !texture->can_storage) {
        LOG("[RED] [nvn/vk] texture format %d with %u samples cannot be used as a storage image",
            texture->t.d.format, texture->samples);
        return -1;
    }
    if (texture->use_epoch == g_draw_use_epoch && texture->use_slot < *count &&
        uses[texture->use_slot].texture == texture) {
        uses[texture->use_slot].writable |= writable;
        return 0;
    }
    if (*count >= capacity) return -1;
    uint32_t slot = (uint32_t)*count;
    uses[slot] = (nvn_image_use){texture, writable};
    texture->use_epoch = g_draw_use_epoch;
    texture->use_slot = slot;
    (*count)++;
    return 0;
}

static void nvn_image_shader_barrier(VkCommandBuffer cb, tex_ent *texture,
                                     VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = texture->layout;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = texture->img;
    b.subresourceRange = tex_subresources(texture);
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    // Emit the dependency when a write is not yet ordered for reads, or the
    // layout changes. A texture read by consecutive draws was already ordered
    // by the first read's barrier; a barrier per sampled image per draw was
    // thousands of commands a frame (2 ms of the submit's CPU).
    if (texture->layout == VK_IMAGE_LAYOUT_GENERAL && texture->rgen == texture->wgen) return;
    if (g_profile && g_rp.on) g_prof_rp_barrier_close++;
    if (g_passlog_on) LOG("[nvn/vk] passlog shaderbar serial=%llx rpon=%d", (unsigned long long)texture->serial, g_rp.on);
    nvkd_rp_close(RP_CLOSE_SHADER_BARRIER);  // This dependency is outside the render pass.
    tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dst_stage, texture, &b);
    texture->rgen = texture->wgen;
    texture->layout = VK_IMAGE_LAYOUT_GENERAL;
}

// NVN barriers order earlier command-stream writes before later primitive,
// fragment, cache-invalidate, or indirect-data consumers. The renderer submits
// replay operations on one Vulkan queue, so a global memory dependency is the
// conservative Vulkan equivalent for every defined NVN barrier bit.
static void nvkd_barrier(int32_t bits) {
    const uint32_t known = NVN_BARRIER_ORDER_PRIMITIVES_BIT |
                           NVN_BARRIER_ORDER_FRAGMENTS_BIT |
                           NVN_BARRIER_ORDER_FRAGMENTS_TILED_BIT |
                           NVN_BARRIER_ORDER_INDIRECT_DATA_BIT |
                           NVN_BARRIER_INVALIDATE_TEXTURE_BIT |
                           NVN_BARRIER_INVALIDATE_SHADER_BIT |
                           NVN_BARRIER_INVALIDATE_TEXTURE_DESCRIPTOR_BIT |
                           NVN_BARRIER_INVALIDATE_ZCULL_BIT;
    uint32_t requested = (uint32_t)bits;
    if (g_profile) {
        g_prof_bar_calls++;
        if ((requested & ~0xffu) == 0) {
            g_prof_bar_req[requested]++;
            if (g_rp.on) g_prof_bar_rpon[requested]++;
        }
    }
    if (!requested) return;
    if (requested & ~known)
        LOG("[RED] [nvn/vk] barrier contains unknown bits %#x; applying a full Vulkan memory dependency", requested & ~known);
    // Primitives, tiled fragment order (within a TBDR pass), descriptor cache
    // and ZCull invalidations are already guaranteed by Vulkan / Apple Silicon
    // TBDR without splitting the render pass or stalling the GPU.
    const uint32_t noop_mask = NVN_BARRIER_ORDER_PRIMITIVES_BIT |
                               NVN_BARRIER_ORDER_FRAGMENTS_TILED_BIT |
                               NVN_BARRIER_INVALIDATE_TEXTURE_DESCRIPTOR_BIT |
                               NVN_BARRIER_INVALIDATE_ZCULL_BIT;
    uint32_t active = requested & ~noop_mask;
    if (!active) {
        atomic_fetch_add_explicit(&g_vk_barriers_skip, 1, memory_order_relaxed);
        return;
    }
    g_feedback_barrier++;
    // Between render passes (g_rp.on == 0), rp_get() subpass dependencies and
    // nvn_image_shader_barrier() already order attachment writes to subsequent
    // passes/shaders. Only emit a global pipeline barrier when closing an open
    // pass or when indirect/shader/unknown memory ordering is requested.
    if (!g_rp.on && !(active & (NVN_BARRIER_ORDER_INDIRECT_DATA_BIT |
                                NVN_BARRIER_INVALIDATE_SHADER_BIT | ~known))) {
        atomic_fetch_add_explicit(&g_vk_barriers_skip, 1, memory_order_relaxed);
        return;
    }
    if (g_passlog_on) LOG("[nvn/vk] passlog barrier bits=%#x rpon=%d sw=%d", requested, g_rp.on, g_rp.on ? g_rp.swrite : 0);
    // A barrier inside a draw pass whose draws wrote no shader-visible memory
    // orders fixed-function attachment work only. Those draws are already
    // ordered within the pass (rasterization order), and a sampled attachment
    // or texture written by an earlier pass goes through feedback_copy or
    // nvn_image_shader_barrier. Keep the pass open; a later shader-writing
    // draw ends it and records the dependency before its writes.
    if (barrier_keep_enabled() && g_rp.on && !g_rp.swrite && !(requested & ~known)) {
        g_rp.barrier_pending = 1;
        if (g_passlog_on) LOG("[nvn/vk] passlog barkeep bits=%#x rpon=1 sw=0", requested);
        atomic_fetch_add_explicit(&g_vk_barriers_skip, 1, memory_order_relaxed);
        return;
    }
    nvkd_rp_close(RP_CLOSE_BARRIER);
    VkCommandBuffer cb = rp_cb();
    if (!cb) {
        LOG("[RED] [nvn/vk] could not record NVN barrier bits %#x", requested);
        return;
    }
    nvkd_barrier_global(cb);
    rp_done(cb);
}

// A bindless handle the game stores in one of its own uniform buffers
// (dmsh_reflect.py KIND_TEX_UBO / KIND_SAMP_UBO: reg = c[3..16] slot, off =
// byte offset). The value is read at draw time, as the game may rewrite it
// between draws.
static int ubo_handle(int stage, int reg, int off, uint32_t *out) {
    if (reg < 0 || reg >= 16 || off < 0) return -1;
    const p_bind_buf *b = &g_st.ubo[stage][reg];
    if (!b->addr || b->size < (uint32_t)off + 4) return -1;
    memcpy(out, (const void *)(uintptr_t)(b->addr + (uint64_t)off), 4);
    return 0;
}

// A bindless sampler's other half (dmsh_reflect.py decode_ubo_tex type 1):
// sreg = a uniform slot (3..16), 'c2' (2) or 'id' (-2); soff = byte offset or
// the constant sampler ID.
static int bindless_sampler(int stage, int sreg, int soff, int *sid) {
    if (sreg == -2) { *sid = soff; return 0; }
    if (sreg >= 3 && sreg <= 16) {
        uint32_t w = 0;
        if (ubo_handle(stage, sreg - 3, soff, &w) != 0) return -1;
        *sid = (int)(w & 0xfffff) + g_st.samp_base;
        return 0;
    }
    if (sreg == 2 && soff >= DMSH_C2_SAMP) {
        unsigned idx = (unsigned)(soff - DMSH_C2_SAMP) / 8;
        if (idx < 128) { *sid = (int)(g_st.samp[stage][idx] & 0xfffff) + g_st.samp_base; return 0; }
    }
    return -1;
}

static int add_write(VkWriteDescriptorSet *w, VkDescriptorBufferInfo *bi, VkDescriptorImageInfo *ii, VkBufferView *bv,
                     int *nw, int write_cap, size_t info_cap, VkDescriptorSet set, const nvn_desc_bind *d,
                     size_t *buffer_info_at, size_t *image_info_at,
                     VkBuffer buf, VkDeviceSize offset, VkDeviceSize range, VkImageView img, VkSampler samp, VkBufferView tbuf,
                     const VkDescriptorImageInfo *image_array) {
    if (*nw < 0 || *nw >= write_cap) { LOG("[RED] [nvn/vk] descriptor write storage exhausted (%d entries)", write_cap); return -1; }
    int wi = *nw;
    uint32_t count = d->count ? d->count : 1;
    VkWriteDescriptorSet *x = &w[wi];
    *x = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set, .dstBinding = d->binding, .descriptorCount = count,
        .descriptorType = d->type,
    };
    if (tbuf) {
        bv[wi] = tbuf;
        x->pTexelBufferView = &bv[wi];
    } else if (d->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || d->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || d->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || d->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
        if (*buffer_info_at > info_cap || count > info_cap - *buffer_info_at) return -1;
        if (count == 1) bi[*buffer_info_at] = (VkDescriptorBufferInfo){buf, offset, range};
        else for (uint32_t i = 0; i < count; i++) bi[*buffer_info_at + i] = (VkDescriptorBufferInfo){buf, offset, range};
        x->pBufferInfo = &bi[*buffer_info_at];
        *buffer_info_at += count;
    } else {
        if (*image_info_at > info_cap || count > info_cap - *image_info_at) return -1;
        if (image_array) x->pImageInfo = image_array;
        else {
            if (count == 1) ii[*image_info_at] = (VkDescriptorImageInfo){samp, img, VK_IMAGE_LAYOUT_GENERAL};
            else for (uint32_t i = 0; i < count; i++)
                ii[*image_info_at + i] = (VkDescriptorImageInfo){samp, img, VK_IMAGE_LAYOUT_GENERAL};
            x->pImageInfo = &ii[*image_info_at];
        }
        *image_info_at += count;
    }
    (*nw)++;
    return 0;
}

// Resolve one element of a fixed direct NVN texture/sampler array. NVN's
// BindTextures / BindSeparateTextures and BindSamplers commands bind a range
// beginning at `reg`, so element k is the resource at reg + k. Bindless UBO,
// c2-table and pool arrays have different index sources and remain separate
// reflection kinds; do not infer their semantics from this rule.
static int nvn_direct_array_image(VkCommandBuffer cb, int stage, const nvn_refl_bind *r, const nvn_desc_bind *desc,
                                  uint32_t elem, VkDescriptorImageInfo *out, tex_ent **texture_out, const feedback_draw *feedback) {
    VkDescriptorType type = desc->type;
    memset(out, 0, sizeof *out);
    if (texture_out) *texture_out = NULL;
    out->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    if (!strcmp(r->kind, DMSH_KIND_TEX)) {
        int slot = r->reg + (int)elem;
        if (slot < 0 || slot >= 256) return -1;
        uint64_t h = g_st.tex[stage][slot];
        if (!h) return 0;
        int tid = (int)(h & 0xfffff) + g_st.tex_base;
        int sid = (int)(h >> 20) + (slot >= NVN_SEPTEX_SLOT0 ? 0 : g_st.samp_base);
        if ((h >> 20) == 0) sid = 0;
        tex_ent *te = texid_image(tid, desc->view_type, &out->imageView, feedback, NULL);
        if (!te) {
            LOG("[RED] [nvn/vk] array texture id %d (slot %d) is not registered", tid, slot);
            return -1;
        }
        if (texture_out) *texture_out = te;
        out->imageView = dref_view_for(cb, te, desc, desc->view_type, out->imageView, dref_in_pass(te, feedback));
        if (type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) out->sampler = sampler_get_for(sid, desc);
        else if (type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) return -1;
        return 0;
    }
    if (!strcmp(r->kind, DMSH_KIND_SAMP_TEX)) {
        int slot = r->reg + (int)elem;
        if (slot < 0 || slot >= 256 || type != VK_DESCRIPTOR_TYPE_SAMPLER) return -1;
        uint64_t h = g_st.tex[stage][slot];
        if (h) {
            int sid = (int)(h >> 20) + (slot >= NVN_SEPTEX_SLOT0 ? 0 : g_st.samp_base);
            if ((h >> 20) == 0) sid = 0;
            out->sampler = sampler_get_for(sid, desc);
        }
        return 0;
    }
    if (!strcmp(r->kind, DMSH_KIND_SAMP)) {
        int slot = r->reg + (int)elem;
        if (slot < 0 || slot >= 128 || type != VK_DESCRIPTOR_TYPE_SAMPLER) return -1;
        uint64_t h = g_st.samp[stage][slot];
        out->sampler = sampler_get_for((int)(h & 0xfffff) + g_st.samp_base, desc);
        return 0;
    }
    if (!strcmp(r->kind, DMSH_KIND_IMG)) {
        int slot = r->reg + (int)elem;
        if (slot < 0 || slot >= 32 || type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) return -1;
        uint64_t h = g_st.img[stage][slot];
        if (!h) return -1;
        img_id_ent *im = imgid_find((int)(h & 0xfffff) + g_st.tex_base);
        if (!im) {
            LOG("[RED] [nvn/vk] storage image id %u (slot %d) is not registered", (unsigned)(h & 0xfffff), slot);
            return -1;
        }
        tex_ent *te = tex_ensure(&im->t);
        if (!te) return -1;
        defer_flush_for(te);
        if (tex_stale(te, &im->t)) upload_guest_texture(&im->t, te);
        out->imageView = te->view;
        if (texture_out) *texture_out = te;
        return 0;
    }
    return -1;
}

// Build and submit one draw. Indexed draws take their indices from the guest.
static int nvkd_indirect_count_live(uint64_t count_addr, uint32_t index, int *live) {
    if (nvn_range_gpu_written(count_addr, 4)) sub_flush();   // a count the GPU wrote this submission
    uint32_t count = 0;
    if (!count_addr || !nvn_host_readable(count_addr, sizeof count)) {
        LOG("[RED] [nvn/vk] indirect-count value at %#llx is not host-readable",
            (unsigned long long)count_addr);
        return -1;
    }
    memcpy(&count, (const void *)(uintptr_t)count_addr, sizeof count);
    *live = index < count;
    return 0;
}

static int nvkd_indirect_args(uint64_t addr, void *out, size_t size) {
    if (nvn_range_gpu_written(addr, size)) sub_flush();   // arguments the GPU may have written this submission
    if (!addr || !nvn_host_readable(addr, size)) {
        LOG("[RED] [nvn/vk] indirect arguments at %#llx (%zu bytes) are not host-readable",
            (unsigned long long)addr, size);
        return -1;
    }
    memcpy(out, (const void *)(uintptr_t)addr, size);
    return 0;
}

// The translator's support buffer (route B): a 64 KB zero block whose render
// scale is 1, at the same layout the Metal host fills (Ryujinx's SupportBuffer:
// alpha_test u32, is_bgra u32[8], viewport_inverse f4, viewport_size f4,
// frag_scale_count i32, then render_scale float4[73] from byte 192). A shader
// that names it gets it at its own binding, which shifts every other binding
// by one when the JSON reflection omits the support member.
static VkBuffer g_support_buf; static VkDeviceMemory g_support_mem; static int g_support_ready;
static VkBuffer nvn_support_buffer(void) {
    if (g_support_ready) return g_support_buf;
    g_support_ready = 1;
    void *map = NULL;
    if (nx_vk_create_buffer(&g_vk, 65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            &g_support_buf, &g_support_mem, &map) != 0 || !map) {
        LOG("[RED] [nvn/vk] cannot create the shader support buffer");
        g_support_buf = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    for (int i = 0; i < 73; i++) *(float *)((uint8_t *)map + 192 + 16 * i) = 1.0f;
    return g_support_buf;
}

// Per-binding overlap results cached across draws. The bound UBO/SSBO/vbuf
// ranges change on bind ops (dirty bits set in nvn_vk.c's OP_BIND_* handlers);
// the pending compute-write set, sample reports and sparse generation change
// on dispatch/submit/retire/report. Re-evaluate only dirty slots, and all
// bound slots when one of those global inputs moves. The bitmap is exact:
// every slot keeps the answer of the last query for this stamp.
static uint64_t g_ovl_cw_epoch, g_ovl_samp_gen, g_ovl_sparse;
static uint32_t g_ovl_ubo_bad[6], g_ovl_ssbo_bad[6];
static uint16_t g_ovl_vbuf_bad;
static int g_ovl_valid;
struct ovl_idx_ent { uint64_t ibuf, bytes, ep, sg; int bad, used; };
static struct ovl_idx_ent g_ovl_idx[8];

static int ovl_any_bad(int first_stage, int end_stage) {
    for (int st = first_stage; st < end_stage; st++)
        if (g_ovl_ubo_bad[st] || g_ovl_ssbo_bad[st]) return 1;
    return g_ovl_vbuf_bad != 0;
}

// Compute dispatches are rare (about 30 a frame); keep the direct scan for the
// compute stage (stage 5) instead of maintaining a draw cache for it.
static int compute_bindings_overlap(int first, int end) {
    for (int st = first; st < end; st++) for (int i = 0; i < 16; i++) {
        const p_bind_buf *u = &g_st.ubo[st][i], *s = &g_st.ssbo[st][i];
        if ((u->addr && compute_write_overlaps(u->addr, u->size ? u->size : 16)) ||
            (s->addr && compute_write_overlaps(s->addr, s->size ? s->size : 4))) return 1;
    }
    return 0;
}

static void compute_prepare_draw(const p_draw_idx *di) {
    if (!g_compute_write_count && !g_submitted_compute_batches && !g_sample_reports_pending) return;
    // A sparse mapping makes every texture/range potentially aliased; the old
    // per-query path returned 1 from compute_write_overlaps_slow for it.
    uint64_t sp = nvn_sparse_gen();
    if (sp || compute_texture_ranges_changed()) { sub_flush(); return; }
    uint64_t ep = g_cw_epoch, sg = g_sample_report_generation;
    if (!g_ovl_valid || g_ovl_cw_epoch != ep || g_ovl_samp_gen != sg || g_ovl_sparse != sp) {
        for (int st = 0; st < 6; st++) {
            g_ovl_ubo_dirty[st] = 0xffffu;
            g_ovl_ssbo_dirty[st] = 0xffffu;
        }
        g_ovl_vbuf_dirty = 0xffffu;
        g_ovl_cw_epoch = ep; g_ovl_samp_gen = sg; g_ovl_sparse = sp; g_ovl_valid = 1;
    }
    for (int st = 0; st < 5; st++) {
        uint32_t dm = g_ovl_ubo_dirty[st];
        if (dm) {
            uint32_t bad = g_ovl_ubo_bad[st];
            while (dm) {
                int i = __builtin_ctz(dm); dm &= dm - 1;
                const p_bind_buf *u = &g_st.ubo[st][i];
                int b = u->addr && compute_write_overlaps(u->addr, u->size ? u->size : 16);
                if (b) bad |= (uint32_t)1u << i; else bad &= ~((uint32_t)1u << i);
            }
            g_ovl_ubo_bad[st] = bad;
            g_ovl_ubo_dirty[st] = 0;
        }
        dm = g_ovl_ssbo_dirty[st];
        if (dm) {
            uint32_t bad = g_ovl_ssbo_bad[st];
            while (dm) {
                int i = __builtin_ctz(dm); dm &= dm - 1;
                const p_bind_buf *s = &g_st.ssbo[st][i];
                int b = s->addr && compute_write_overlaps(s->addr, s->size ? s->size : 4);
                if (b) bad |= (uint32_t)1u << i; else bad &= ~((uint32_t)1u << i);
            }
            g_ovl_ssbo_bad[st] = bad;
            g_ovl_ssbo_dirty[st] = 0;
        }
    }
    uint16_t vm = g_ovl_vbuf_dirty;
    if (vm) {
        uint16_t bad = g_ovl_vbuf_bad;
        while (vm) {
            int i = __builtin_ctz(vm); vm &= (uint16_t)(vm - 1);
            uint64_t address = g_st.vbuf[i].address, bytes = g_st.vbuf[i].size;
            int b = address && (sample_write_overlaps(address, bytes) ||
                (compute_write_overlaps(address, bytes) && !compute_vertex_source(address, bytes)));
            if (b) bad |= (uint16_t)(1u << i); else bad &= (uint16_t)~(1u << i);
        }
        g_ovl_vbuf_bad = bad;
        g_ovl_vbuf_dirty = 0;
    }
    if (ovl_any_bad(0, 5)) { sub_flush(); return; }
    if (di && di->count > 0) {
        uint64_t bytes = (uint64_t)di->count *
                         (di->itype == NVN_INDEX_TYPE_UNSIGNED_INT ? 4 : di->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 1);
        struct ovl_idx_ent *ie = &g_ovl_idx[(di->ibuf >> 4) & 7];
        int bad;
        if (ie->used && ie->ibuf == di->ibuf && ie->bytes == bytes && ie->ep == ep && ie->sg == sg) bad = ie->bad;
        else {
            bad = compute_write_overlaps(di->ibuf, bytes);
            *ie = (struct ovl_idx_ent){di->ibuf, bytes, ep, sg, bad, 1};
        }
        if (bad) { sub_flush(); return; }
    }
}

enum { UBO_CACHE_N = 4096, IDX_CACHE_N = 4096, VTX_CACHE_BUCKETS = 1024 };
// The staging caches are dropped at every submission (the guest can write the
// memory the staged copies came from once the batch retires) and at every
// dispatch. Entries carry the generation they were filled in; a drop bumps the
// generation and clears the occupied masks, so lookup (which checks the
// generation) never hits a stale entry and invalidation never touches one.
// Clearing the 464 KB of entries themselves cost ~0.3 ms a frame in Breath of
// the Wild and pushed them out of cache.
typedef struct {
    int used;
    uint32_t gen;
    uint64_t addr;
    size_t ubo_n, size;
    VkBuffer buf;
    VkDeviceSize offset;
} ubo_cache_ent;
typedef struct {
    int used;
    uint32_t gen;
    uint64_t ibuf;
    uint32_t count;
    int itype;
    VkBuffer buf;
    VkDeviceSize offset;
    uint32_t min_idx, max_idx;
} idx_cache_ent;
typedef struct {
    int used;
    uint32_t gen;
    uint64_t addr;
    size_t lo, hi;
    VkBuffer buf;
    VkDeviceSize base_offset;
} vtx_cache_ent;
static ubo_cache_ent g_ubo_cache[UBO_CACHE_N];
static idx_cache_ent g_idx_cache[IDX_CACHE_N];
static vtx_cache_ent g_vtx_cache[VTX_CACHE_BUCKETS][2];
typedef struct {
    int valid;
    uint64_t gen;
    VkBuffer buf;
    VkDeviceSize offset;
} drv_cache_ent;
static drv_cache_ent g_drv_cache[3][6];
static uint64_t g_ubo_used[UBO_CACHE_N / 64];
static uint64_t g_idx_used[IDX_CACHE_N / 64];
static uint64_t g_vtx_used[(VTX_CACHE_BUCKETS * 2) / 64];
static uint64_t g_ubo_lo = UINT64_MAX, g_ubo_hi = 0;
static uint64_t g_idx_lo = UINT64_MAX, g_idx_hi = 0;
static uint64_t g_vtx_lo = UINT64_MAX, g_vtx_hi = 0;
static uint32_t g_staging_cache_active;
static uint32_t g_staging_gen = 1;

static inline void staging_mask_set(uint64_t *mask, uint32_t idx) {
    mask[idx >> 6] |= 1ull << (idx & 63);
}

static void staging_cache_clear(void) {
    g_placed_ubo_lo = UINT64_MAX;
    g_placed_ubo_hi = 0;
    if (!g_staging_cache_active) return;
    if (++g_staging_gen == 0) {
        // Wrapped: every entry would collide with the new generation. This
        // takes 4 billion submissions; clear the entries once when it does.
        memset(g_ubo_cache, 0, sizeof g_ubo_cache);
        memset(g_idx_cache, 0, sizeof g_idx_cache);
        memset(g_vtx_cache, 0, sizeof g_vtx_cache);
        g_staging_gen = 1;
    }
    memset(g_drv_cache, 0, sizeof g_drv_cache);
    memset(g_ubo_used, 0, sizeof g_ubo_used);
    memset(g_idx_used, 0, sizeof g_idx_used);
    memset(g_vtx_used, 0, sizeof g_vtx_used);
    g_ubo_lo = g_idx_lo = g_vtx_lo = UINT64_MAX;
    g_ubo_hi = g_idx_hi = g_vtx_hi = 0;
    g_staging_cache_active = 0;
}

static void staging_cache_invalidate_range(uint64_t addr, uint64_t size) {
    if (!g_staging_cache_active || !addr || !size) return;
    uint64_t end = addr + size;
    if (addr < g_ubo_hi && end > g_ubo_lo) {
        for (int w = 0; w < UBO_CACHE_N / 64; w++) {
            uint64_t m = g_ubo_used[w];
            while (m) {
                int b = __builtin_ctzll(m);
                m &= m - 1;
                ubo_cache_ent *c = &g_ubo_cache[(w << 6) + b];
                if (c->addr < end && addr < c->addr + c->ubo_n) {
                    c->used = 0;
                    g_ubo_used[w] &= ~(1ull << b);
                }
            }
        }
    }
    if (addr < g_idx_hi && end > g_idx_lo) {
        for (int w = 0; w < IDX_CACHE_N / 64; w++) {
            uint64_t m = g_idx_used[w];
            while (m) {
                int b = __builtin_ctzll(m);
                m &= m - 1;
                idx_cache_ent *c = &g_idx_cache[(w << 6) + b];
                uint64_t isz = c->itype == NVN_INDEX_TYPE_UNSIGNED_INT ? 4 : 2;
                if (c->ibuf < end && addr < c->ibuf + (uint64_t)c->count * isz) {
                    c->used = 0;
                    g_idx_used[w] &= ~(1ull << b);
                }
            }
        }
    }
    if (addr < g_vtx_hi && end > g_vtx_lo) {
        for (int w = 0; w < (VTX_CACHE_BUCKETS * 2) / 64; w++) {
            uint64_t m = g_vtx_used[w];
            while (m) {
                int b = __builtin_ctzll(m);
                m &= m - 1;
                int slot = (w << 6) + b;
                vtx_cache_ent *c = &g_vtx_cache[slot >> 1][slot & 1];
                if (c->addr + c->lo < end && addr < c->addr + c->hi) {
                    c->used = 0;
                    g_vtx_used[w] &= ~(1ull << b);
                }
            }
        }
    }
}

// The extrema of a draw's index range bound the vertex bytes fixed-function
// input can fetch. A draw reads its whole index list here, and a frame with
// thousands of draws spends 1.4 ms of the replay's CPU on it (Breath of the
// Wild, 3,600 draws at 1080p): two dependent compare-and-selects an index.
// Reduce eight indices a vector at a time.
static void index_extrema(const void *map, uint32_t count, VkIndexType type, uint32_t *min_out, uint32_t *max_out) {
    uint32_t mn = UINT32_MAX, mx = 0;
    if (type == VK_INDEX_TYPE_UINT32) {
        const uint32_t *indices = map;
        uint32_t i = 0;
#if defined(__aarch64__)
        uint32x4_t vmin = vdupq_n_u32(UINT32_MAX), vmax = vdupq_n_u32(0);
        for (; i + 4 <= count; i += 4) {
            uint32x4_t v = vld1q_u32(indices + i);
            vmin = vminq_u32(vmin, v);
            vmax = vmaxq_u32(vmax, v);
        }
        mn = vminvq_u32(vmin);
        mx = vmaxvq_u32(vmax);
#endif
        for (; i < count; i++) {
            uint32_t v = indices[i];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
    } else {
        const uint16_t *indices = map;
        uint32_t i = 0;
#if defined(__aarch64__)
        uint16x8_t vmin = vdupq_n_u16(UINT16_MAX), vmax = vdupq_n_u16(0);
        for (; i + 8 <= count; i += 8) {
            uint16x8_t v = vld1q_u16(indices + i);
            vmin = vminq_u16(vmin, v);
            vmax = vmaxq_u16(vmax, v);
        }
        mn = vminvq_u16(vmin);
        mx = vmaxvq_u16(vmax);
#endif
        for (; i < count; i++) {
            uint32_t v = indices[i];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
    }
    *min_out = mn;
    *max_out = mx;
}

static void nvkd_draw_common(const prog_t *const stg[6], int indexed, const p_draw *da, const p_draw_idx *di) {
    if (++g_draw_use_epoch == 0) g_draw_use_epoch = 1;
    const VkPhysicalDeviceLimits *const vk_limits = &g_vk.caps.props.limits;
    const VkDeviceSize min_ubo_align = vk_limits->minUniformBufferOffsetAlignment;
    const VkDeviceSize min_ssbo_align = vk_limits->minStorageBufferOffsetAlignment;
    const VkDeviceSize max_ubo_range = vk_limits->maxUniformBufferRange;
    const int wide_lines = g_vk.caps.features.wideLines != 0;
    p_draw resolved_da;
    p_draw_idx resolved_di;
    if (!indexed && (da->ind || da->mdi_cnt)) {
        resolved_da = *da;
        if (da->mdi_cnt) {
            int live = 0;
            if (da->mdi_i < 0 || nvkd_indirect_count_live(da->mdi_cnt, (uint32_t)da->mdi_i, &live) != 0 || !live) return;
        }
        struct { uint32_t count, instances, first, first_instance; } args;
        if (nvkd_indirect_args(da->ind, &args, sizeof args) != 0 || args.count > INT32_MAX ||
            args.instances > INT32_MAX || args.first > INT32_MAX || args.first_instance > INT32_MAX) return;
        if (!args.count || !args.instances) return;
        resolved_da.first = (int32_t)args.first;
        resolved_da.count = (int32_t)args.count;
        resolved_da.instances = (int32_t)args.instances;
        resolved_da.base_instance = (int32_t)args.first_instance;
        resolved_da.ind = resolved_da.mdi_cnt = 0;
        da = &resolved_da;
    } else if (indexed && (di->ind || di->mdi_cnt)) {
        resolved_di = *di;
        if (di->mdi_cnt) {
            int live = 0;
            if (di->mdi_i < 0 || nvkd_indirect_count_live(di->mdi_cnt, (uint32_t)di->mdi_i, &live) != 0 || !live) return;
        }
        struct { uint32_t count, instances, first_index; int32_t vertex_offset; uint32_t first_instance; } args;
        if (nvkd_indirect_args(di->ind, &args, sizeof args) != 0 || args.count > INT32_MAX ||
            args.instances > INT32_MAX || args.first_index > INT32_MAX || args.first_instance > INT32_MAX ||
            (di->itype != NVN_INDEX_TYPE_UNSIGNED_BYTE && di->itype != NVN_INDEX_TYPE_UNSIGNED_SHORT && di->itype != NVN_INDEX_TYPE_UNSIGNED_INT)) return;
        if (!args.count || !args.instances) return;
        uint64_t index_size = di->itype == NVN_INDEX_TYPE_UNSIGNED_INT ? 4 : di->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 1;
        if (args.first_index > (UINT64_MAX - di->ibuf) / index_size) return;
        resolved_di.count = (int32_t)args.count;
        resolved_di.instances = (int32_t)args.instances;
        resolved_di.base_vertex = args.vertex_offset;
        resolved_di.base_instance = (int32_t)args.first_instance;
        resolved_di.ibuf = di->ibuf + (uint64_t)args.first_index * index_size;
        resolved_di.ind = resolved_di.mdi_cnt = 0;
        di = &resolved_di;
    }
    uint64_t _tp = prof_start();
    prog_vk *pv = NULL;
    if (stg == g_bound_stage && g_draw_pvk_idx && g_draw_pvk_idx <= g_npvk) {
        pv = &g_pvks[g_draw_pvk_idx - 1];
    } else {
        pv = pvk_get_stages(stg, 0x1fu);   // the draw stages, not a bound compute program
        if (pv && stg == g_bound_stage) g_draw_pvk_idx = (size_t)(pv - g_pvks) + 1;
    }
    prof_add(PROF_STAGES, _tp);
    if (g_debug) LOG("[nvn/vk] draw: program %llu pv %p rt %d count %d", pv ? (unsigned long long)pv->serial : 0ull, (void *)pv, g_rt.n, indexed ? di->count : da->count);
    if (!pv) return;
    compute_prepare_draw(indexed ? di : NULL);
    if ((g_rt.n <= 0 || !g_rt.color[0]) && !g_rt.depth) { warn_once(&g_draw_warned, "NVN draw without a colour or depth target"); return; }
    int ncolor = g_rt.n > 8 ? 8 : g_rt.n;
    if (ncolor > 0 && !g_rt.color[0]) ncolor = 0;
    const int trace_draw = g_draw_at_enabled && g_draw_at == g_present_count;
    {   // Readback may submit the current batch. Do it before taking its command buffer.
        const char *ds = g_texture_dump;
        if (ds && *ds && ds[0] >= '0' && ds[0] <= '9') {
            static tex_t keep[9]; static int have; static uint64_t last, last_depth;
            static uint32_t dw, dh;
            if (!dw) sscanf(ds, "%ux%u", &dw, &dh);
            uint32_t cw = (ncolor && g_rt.color[0]) ? g_rt.color[0]->d.width : 0;
            uint32_t ch = (ncolor && g_rt.color[0]) ? g_rt.color[0]->d.height : 0;
            uint64_t cur = (ncolor && g_rt.color[0]) ? g_rt.color[0]->serial : 0;

            int want = trace_draw || (!g_draw_at_enabled && g_present_count >= 1500 && g_present_count <= 1620);
            uint64_t cur_depth = g_rt.depth ? g_rt.depth->serial : 0;
            static uint32_t last_minl;
            uint32_t cur_minl = (g_rt.has_dview && g_rt.dview.set_layers) ? g_rt.dview.min_layer : 0;
            int seq_trig = nx_env("NX_VK_TEXSEQ") && *nx_env("NX_VK_TEXSEQ") && cur_depth && cur_depth == last_depth && cur_minl != last_minl;
            if (want && have && (cur != last || seq_trig || (nx_env_bool("NX_VK_TEXDUMP_ALL", 0) && cur_depth != last_depth))) {
                static int seen; const char *sk = nx_env("NX_VK_TEXSKIP"); int skip = sk ? atoi(sk) : 0;
                static uint32_t seq;
                if (seen++ >= skip) for (int i = 0; i < have; i++)
                    if (keep[i].serial) tex_dump_now(&keep[i], nx_env("NX_VK_TEXSEQ") && *nx_env("NX_VK_TEXSEQ") ? (uint32_t)keep[i].serial * 16 + (seq & 15) : (uint32_t)keep[i].serial);
                seq++;
                have = 0;
            }
            last_minl = cur_minl;
            int depth_match = g_rt.depth && g_rt.depth->d.width == dw && g_rt.depth->d.height == dh;
            if (want && ((cw == dw && ch == dh) || depth_match)) {
                static int nlog; if (nlog++ < 3) LOG("[nvn/vk] texdump: pass %llx %ux%u (want %ux%u), present %llu", (unsigned long long)cur, cw, ch, dw, dh, (unsigned long long)g_present_count);
                int all = nx_env_bool("NX_VK_TEXDUMP_ALL", 0);
                if (cw == dw && ch == dh) {
                    have = all ? ncolor : 1;
                    for (int i = 0; i < have; i++) {
                        if (g_rt.color[i]) keep[i] = *g_rt.color[i];
                        else memset(&keep[i], 0, sizeof keep[i]);
                    }
                    if (all && g_rt.depth) keep[have++] = *g_rt.depth;
                } else {
                    have = 1;
                    keep[0] = *g_rt.depth;
                }
                last = cur; last_depth = cur_depth;
            }
        }
    }
    static struct {
        int ncolor;
        VkFormat color[8];
        tex_ent *ce[8];
        VkImageView views[9];
        uint32_t nv, dww, dhh, samples;
        tex_ent *de;
        VkFormat depth_fmt;
        VkImageView depth_view;
        VkRenderPass rp;
        uint32_t chmask;
        uint64_t retire_gen;
    } rtc;
    VkFormat color[8]; tex_ent *ce[8] = {0};
    VkImageView views[9]; uint32_t nv = 0;
    uint32_t dww = 1, dhh = 1;
    uint32_t samples = 1;
    tex_ent *de = NULL; VkFormat depth_fmt = VK_FORMAT_UNDEFINED; VkImageView depth_view = VK_NULL_HANDLE;
    VkRenderPass rp = VK_NULL_HANDLE;
    uint64_t cur_rgen = atomic_load_explicit(&g_tex_retire_gen, memory_order_relaxed);
    if (g_rt_cache_valid && !trace_draw && rtc.chmask == g_st.chmask.mask && rtc.retire_gen == cur_rgen) {
        ncolor = rtc.ncolor;
        if (ncolor) {
            memcpy(color, rtc.color, (size_t)ncolor * sizeof color[0]);
            memcpy(ce, rtc.ce, (size_t)ncolor * sizeof ce[0]);
        }
        nv = rtc.nv;
        if (nv) memcpy(views, rtc.views, (size_t)nv * sizeof views[0]);
        dww = rtc.dww; dhh = rtc.dhh; samples = rtc.samples;
        de = rtc.de; depth_fmt = rtc.depth_fmt; depth_view = rtc.depth_view;
        rp = rtc.rp;
    } else {
    for (int i = 0; i < ncolor; i++) {
        const tex_t *texture = g_rt.color[i];
        if (!texture) { ncolor = i; break; }
        ce[i] = tex_ensure(texture);
        if (!ce[i]) return;
        const view_t *view = g_rt.has_cview[i] ? &g_rt.cview[i] : NULL;
        view_t alias_view;
        if (texture->d.format != ce[i]->t.d.format && (!view || !view->set_format)) {
            alias_view = view ? *view : (view_t){0};
            alias_view.set_format = 1;
            alias_view.format = texture->d.format;
            view = &alias_view;
        }
        int view_format = view && view->set_format ? view->format : texture->d.format;
        int bw = 1, bh = 1, block_view = 0;
        if (ce[i]->block_attachment && view_format != texture->d.format && vkfmt(view_format) != VK_FORMAT_UNDEFINED) {
            int vw, vh;
            int view_bytes = nvn_fmt_bpb(view_format, &vw, &vh);
            int block_bytes = nvn_fmt_bpb(texture->d.format, &bw, &bh);
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(g_vk.physical, vkfmt(view_format), &fp);
            block_view = view_bytes == block_bytes && vw == 1 && vh == 1 &&
                         (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
        }
        if (!ce[i]->can_attach && !block_view) {
            static int warned;
            if (!warned++) LOG("[RED] [nvn/vk] colour target format %d cannot be a render target on this device (%ux%ux%u, target %d, view format %d); the draw is dropped",
                               texture->d.format, texture->d.width, texture->d.height, texture->d.depth, texture->d.target, view_format);
            return;
        }
        if (i == 0) {
            uint32_t mip = view && view->set_levels ? view->base_level : 0;
            if (mip >= ce[i]->levels) return;
            uint32_t w = (uint32_t)texture->d.width >> mip, h = (uint32_t)texture->d.height >> mip;
            dww = w ? (w + bw - 1) / bw : 1;
            dhh = h ? (h + bh - 1) / bh : 1;
        }
        color[i] = ce[i]->fmt;
        VkImageView attachment = cached_view(ce[i], view, &color[i], 0, VK_IMAGE_VIEW_TYPE_MAX_ENUM);
        if (!attachment) return;
        if (((g_st.chmask.mask >> (4 * i)) & 0xf) == 0) {
            // A disabled duplicate must not load and store over the active
            // attachment's writes. Keep the shader's colour locations intact.
            for (uint32_t j = 0; j < nv; j++) if (views[j] == attachment) {
                color[i] = VK_FORMAT_UNDEFINED;
                break;
            }
            if (color[i] == VK_FORMAT_UNDEFINED) continue;
        }
        views[nv++] = attachment;
    }
    if (!ncolor && !g_rt.depth) return;
    samples = ncolor ? ce[0]->samples : 1;
    if (g_rt.depth) { de = tex_ensure(g_rt.depth); if (de && !de->can_attach) {
        static int warned;
        if (!warned++) LOG("[RED] [nvn/vk] depth target format %d cannot be a render target on this device; the draw is dropped",
                           g_rt.depth->d.format);
        return;
    } else if (de) {
        depth_fmt = de->fmt;
        if (!ncolor) {
            uint32_t mip = g_rt.has_dview && g_rt.dview.set_levels ? g_rt.dview.base_level : 0;
            if (mip >= de->levels) return;
            dww = g_rt.depth->d.width >> mip;
            dhh = g_rt.depth->d.height >> mip;
            if (!dww) dww = 1;
            if (!dhh) dhh = 1;
            samples = de->samples;
        }
        const view_t *dview = g_rt.has_dview ? &g_rt.dview : NULL;
        view_t alias_dview;
        if (g_rt.depth->d.format != de->t.d.format && (!dview || !dview->set_format)) {
            alias_dview = dview ? *dview : (view_t){0};
            alias_dview.set_format = 1;
            alias_dview.format = g_rt.depth->d.format;
            dview = &alias_dview;
        }
        depth_view = cached_view(de, dview, &depth_fmt, 0, VK_IMAGE_VIEW_TYPE_MAX_ENUM);
        if (!depth_view) return;
    }
    if (trace_draw && de && de->t.d.width == 896 && de->t.d.format == NVN_FORMAT_DEPTH16)
        LOG("[nvn/vk] d896draw serial %llx has_dview %d min_layer %u nlayers %u depth_view %p", (unsigned long long)de->serial, g_rt.has_dview, g_rt.has_dview ? g_rt.dview.min_layer : 0, g_rt.has_dview ? g_rt.dview.nlayers : 0, (void*)depth_view); }
    if (trace_draw) {
        static uint64_t last_color, last_depth;
        uint64_t c0 = ncolor ? g_rt.color[0]->serial : 0;
        uint64_t ds = g_rt.depth ? g_rt.depth->serial : 0;
        if (c0 != last_color || ds != last_depth) {
            for (int i = 0; i < ncolor; i++)
                LOG("[nvn/vk] attachment %d object %llx owner %llx format %#x img %p view %p pool %p mem %p off %lld %ux%u",
                    i, (unsigned long long)g_rt.color[i]->serial, (unsigned long long)ce[i]->serial, g_rt.color[i]->d.format,
                    (void *)ce[i]->img, (void *)ce[i]->view, g_rt.color[i]->pool, g_rt.color[i]->mem, (long long)g_rt.color[i]->off,
                    g_rt.color[i]->d.width, g_rt.color[i]->d.height);
            if (de) LOG("[nvn/vk] depth object %llx owner %llx format %#x Vulkan %d has_dview %d set_layers %d min_layer %u nlayers %u set_levels %d base_level %u nlevels %u target %d view %p",
                        (unsigned long long)ds, (unsigned long long)de->serial, g_rt.depth->d.format, (int)depth_fmt,
                        g_rt.has_dview, g_rt.has_dview ? g_rt.dview.set_layers : -1, g_rt.has_dview ? g_rt.dview.min_layer : 0,
                        g_rt.has_dview ? g_rt.dview.nlayers : 0, g_rt.has_dview ? g_rt.dview.set_levels : -1,
                        g_rt.has_dview ? g_rt.dview.base_level : 0, g_rt.has_dview ? g_rt.dview.nlevels : 0,
                        g_rt.has_dview ? g_rt.dview.target : -1, (void*)depth_view);
            last_color = c0; last_depth = ds;
        }
    }
    rp = rp_get(ncolor, color, depth_fmt, samples);
    if (!rp) return;
    rtc.ncolor = ncolor;
    if (ncolor) {
        memcpy(rtc.color, color, (size_t)ncolor * sizeof color[0]);
        memcpy(rtc.ce, ce, (size_t)ncolor * sizeof ce[0]);
    }
    rtc.nv = nv;
    if (nv) memcpy(rtc.views, views, (size_t)nv * sizeof views[0]);
    rtc.dww = dww; rtc.dhh = dhh; rtc.samples = samples;
    rtc.de = de; rtc.depth_fmt = depth_fmt; rtc.depth_view = depth_view;
    rtc.rp = rp;
    rtc.chmask = g_st.chmask.mask;
    rtc.retire_gen = atomic_load_explicit(&g_tex_retire_gen, memory_order_relaxed);
    g_rt_cache_valid = 1;
    }
    int prim = da ? da->prim : di->prim;
    int expand_prim = prim == NVN_DRAW_PRIMITIVE_QUADS || prim == NVN_DRAW_PRIMITIVE_QUAD_STRIP ||
                      prim == NVN_DRAW_PRIMITIVE_POLYGON || prim == NVN_DRAW_PRIMITIVE_LINE_LOOP;
    g_draw_topo = expand_prim ? (prim == NVN_DRAW_PRIMITIVE_LINE_LOOP ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                                       : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                              : vktopo(prim);
    uint64_t _tpipe = prof_start();
    VkPipeline pipe = pvk_pipeline(pv, rp, ncolor, color, depth_fmt, samples);
    prof_add(PROF_PIPELINE, _tpipe);
    if (!pipe) return;
    if (g_debug) {
        LOG("[nvn/vk] draw: pipe %p rp %p ncolor %d fmt0 %d depth %d vbuf0 %#llx+%llu attr0 fmt %u off %u stream %u stride %u target serial %llu %ux%u depth serial %llu %ux%u",
            (void *)pipe, (void *)rp, ncolor, (int)color[0], (int)depth_fmt,
            (unsigned long long)g_st.vbuf[0].address, (unsigned long long)g_st.vbuf[0].size,
            g_st.attr[0].fmt, g_st.attr[0].offset, g_st.attr[0].stream, g_st.stream[0].stride,
            ncolor ? (unsigned long long)g_rt.color[0]->serial : 0ull, ncolor ? g_rt.color[0]->d.width : 0u, ncolor ? g_rt.color[0]->d.height : 0u,
            g_rt.depth ? (unsigned long long)g_rt.depth->serial : 0ull, g_rt.depth ? g_rt.depth->d.width : 0u, g_rt.depth ? g_rt.depth->d.height : 0u);
        const float *fv = (const float *)(uintptr_t)g_st.vbuf[0].address;
        if (fv) LOG("[nvn/vk] draw: first vertices %g %g, %g %g, %g %g", fv[0], fv[1], fv[2], fv[3], fv[4], fv[5]);
    }
    // A CPU-visible linear render target (e.g. BotW's 256x256 R16 heightmap
    // clipmap rings) may be recreated over existing guest pool memory and
    // updated only inside a scissored strip. Upload its guest memory before
    // the first draw so pixels outside the scissor are preserved on readback.
    for (int i = 0; i < ncolor; i++) if (color[i] != VK_FORMAT_UNDEFINED && linear_tex_cpu_visible(ce[i]) && !ce[i]->gpu_dirty && !ce[i]->up_valid) {
        nvkd_rp_close(RP_CLOSE_UPLOAD);
        if (linear_readback_overlaps(ce[i]->t.mem, ce[i]->t.L.size)) sub_flush();
        upload_guest_texture(&ce[i]->t, ce[i]);
        ce[i]->recycled_dirty = 0;
    }

    VkCommandBuffer cb = rp_cb();
    if (!cb) return;

    // Every attachment the pass reads or writes is in GENERAL. If an image was
    // recycled from img_pool and has not been cleared or uploaded yet, zero it
    // once so LOAD_OP_LOAD matches fresh zero-initialized Vulkan memory.
    for (int i = 0; i < ncolor; i++) if (color[i] != VK_FORMAT_UNDEFINED && (ce[i]->layout != VK_IMAGE_LAYOUT_GENERAL || ce[i]->recycled_dirty)) {
        nvkd_rp_close(RP_CLOSE_LAYOUT);
        if (ce[i]->recycled_dirty) {
            VkImageSubresourceRange sr = tex_subresources(ce[i]);
            VkImageMemoryBarrier b0 = {0};
            b0.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b0.oldLayout = ce[i]->layout; b0.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b0.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b0.image = ce[i]->img; b0.subresourceRange = sr;
            b0.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b0.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, ce[i], &b0);
            VkClearColorValue zero = {{0.0f, 0.0f, 0.0f, 0.0f}};
            vkCmdClearColorImage(cb, ce[i]->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &sr);
            ce[i]->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ce[i]->recycled_dirty = 0;
        }
        VkImageMemoryBarrier b = {0};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = ce[i]->layout; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = ce[i]->img; b.subresourceRange = tex_subresources(ce[i]);
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, ce[i], &b);
        ce[i]->layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    if (de && (de->layout != VK_IMAGE_LAYOUT_GENERAL || de->recycled_dirty)) {
        nvkd_rp_close(RP_CLOSE_LAYOUT);
        if (de->recycled_dirty) {
            VkImageSubresourceRange sr = tex_subresources(de);
            VkImageMemoryBarrier b0 = {0};
            b0.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b0.oldLayout = de->layout; b0.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b0.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b0.image = de->img; b0.subresourceRange = sr;
            b0.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b0.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, de, &b0);
            VkClearDepthStencilValue zero = {0.0f, 0};
            vkCmdClearDepthStencilImage(cb, de->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &sr);
            de->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            de->recycled_dirty = 0;
        }
        VkImageMemoryBarrier b = {0};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = de->layout; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = de->img; b.subresourceRange = tex_subresources(de);
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, de, &b);
        de->layout = VK_IMAGE_LAYOUT_GENERAL;
    }

    if (de) views[nv++] = depth_view;
    feedback_draw feedback = {.cb = cb, .draw = ++g_feedback_draw};
    for (int i = 0; i < ncolor; i++) {
        if (color[i] == VK_FORMAT_UNDEFINED) continue;
        if (((g_st.chmask.mask >> (4 * i)) & 0xf) == 0) continue;
        feedback.attachments[feedback.count++] = (feedback_attachment){
            ce[i], g_rt.has_cview[i] ? &g_rt.cview[i] : NULL,
        };
    }
    int de_writes = de && (g_st.ds.dw || (g_st.ds.st && (g_st.st_wmask[0] || g_st.st_wmask[1])));
    if (de_writes) feedback.attachments[feedback.count++] = (feedback_attachment){
        de, g_rt.has_dview ? &g_rt.dview : NULL,
    };


    // Descriptors: one set for all stages, built from each stage's reflection.
    uint32_t total = pv->draw_total_desc, write_cap = pv->draw_write_cap;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (write_cap && !pv->push_descriptors) {
        VkDescriptorPool pool = batch_desc_pool();
        if (!pool) { rp_done(cb); return; }
        VkDescriptorSetAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &pv->setl,
        };
        if (vkAllocateDescriptorSets(g_vk.device, &ai, &set) != VK_SUCCESS) { rp_done(cb); return; }
    }

    // Grow-only scratch: one replay thread, and a calloc/free pair per draw
    // (seven of them) was part of the frame's CPU.
    static void *scr_wr, *scr_bvs, *scr_hb, *scr_tbufs, *scr_bi, *scr_ii, *scr_images;
    static size_t cap_wr, cap_bvs, cap_hb, cap_tbufs, cap_bi, cap_ii, cap_images;
    size_t write_slots = write_cap ? write_cap : 1;
    size_t info_slots = total ? total : 1;
    #define SCRATCH(var, cap, type, n) ((cap) >= (size_t)(n) ? (type *)(var) : ((void)((var) = realloc((var), ((cap) = (n)) * sizeof(type))), (type *)(var)))
    VkWriteDescriptorSet *wr = SCRATCH(scr_wr, cap_wr, VkWriteDescriptorSet, write_slots);
    VkBufferView *bvs = SCRATCH(scr_bvs, cap_bvs, VkBufferView, write_slots);
    hbuf *hb = SCRATCH(scr_hb, cap_hb, hbuf, write_slots);
    VkBufferView *tbufs = SCRATCH(scr_tbufs, cap_tbufs, VkBufferView, write_slots);
    VkDescriptorBufferInfo *bi = SCRATCH(scr_bi, cap_bi, VkDescriptorBufferInfo, info_slots);
    VkDescriptorImageInfo *ii = SCRATCH(scr_ii, cap_ii, VkDescriptorImageInfo, info_slots);
    nvn_image_use *image_uses = SCRATCH(scr_images, cap_images, nvn_image_use, info_slots);
    size_t nimage_uses = 0;
    if (!wr || !bvs || !hb || !tbufs || !bi || !ii || !image_uses) {
        rp_done(cb); return;
    }
    if (g_profile || trace_draw) g_sub_draws++;
    { extern uint64_t g_last_window_draw; if (ncolor && g_rt.color[0] && g_rt.color[0]->serial >= 2 && g_rt.color[0]->serial <= 4) g_last_window_draw = g_rt.color[0]->serial; }
    if (trace_draw) {
        LOG("[nvn/vk] desc prog %llu: have %d%d%d%d%d keys %s %s ndesc %d %d %d %d %d", (unsigned long long)pv->serial,
                pv->have[0], pv->have[1], pv->have[2], pv->have[3], pv->have[4],
                pv->have[0] ? pv->sh[0].key : "-", pv->have[1] ? pv->sh[1].key : "-",
                pv->sh[0].ndesc, pv->sh[1].ndesc, pv->sh[2].ndesc, pv->sh[3].ndesc, pv->sh[4].ndesc);
        LOG("[nvn/vk] draw #%d prog %llu color0 %llx %ux%u fmt %d depth %llx %ux%u verts %d inst %d indexed %d",
                g_sub_draws, (unsigned long long)pv->serial,
                (unsigned long long)(g_rt.color[0] ? g_rt.color[0]->serial : 0), dww, dhh, ncolor ? (int)color[0] : 0,
                (unsigned long long)(g_rt.depth ? g_rt.depth->serial : 0),
                g_rt.depth ? g_rt.depth->d.width : 0, g_rt.depth ? g_rt.depth->d.height : 0,
                indexed ? di->count : da->count, indexed ? di->instances : da->instances, indexed);
        LOG("[nvn/vk] samples prog %llu color0 %d depth %d", (unsigned long long)pv->serial,
                ncolor ? (int)ce[0]->samples : 0, de ? (int)de->samples : 0);
        LOG("[nvn/vk] tests depth %d write %d func %d stencil %d funcs %d/%d refs %#x/%#x masks %#x/%#x",
                g_st.ds.dt, g_st.ds.dw, g_st.ds.df, g_st.ds.st, g_st.ds.sf_f, g_st.ds.sf_b,
                g_st.st_ref[0], g_st.st_ref[1], g_st.st_vmask[0], g_st.st_vmask[1]);
        LOG("[nvn/vk] depth range %.9g %.9g depth mode %d", g_st.dr[0], g_st.dr[1], g_st.depth_zero);
        LOG("[nvn/vk] polygon offset enables %#x values %.9g %.9g %.9g set %d",
                g_st.poly.offset_en, g_st.po.factor, g_st.po.units, g_st.po.clamp, g_st.has_po);
        for (int i = 0; i < ncolor; i++) {
            blend_st blend = g_st.blend[i];
            LOG("[nvn/vk] blend prog %llu target %d en %d src/dst rgb %d/%d a %d/%d eq %d/%d adv %#x chmask %#x",
                (unsigned long long)pv->serial, i, (g_st.color.blend_en >> i) & 1,
                blend.src_rgb, blend.dst_rgb, blend.src_a, blend.dst_a,
                blend.eq_rgb, blend.eq_a, blend.adv, (g_st.chmask.mask >> (4 * i)) & 0xf);
        }
    }
    int ntbuf = 0;
    int nw = 0, nhb = 0; size_t buffer_info_at = 0, image_info_at = 0;
    int ok = 1;
    int sbuf_wrote = 0;
    uint64_t sbuf_ranges[64][2];
    int nsbuf_ranges = 0, sbuf_ranges_overflow = 0;
    uint64_t _td = prof_start();
    for (int st = 0; st < 5 && ok; st++) if (pv->have[st]) {
        nvn_shader *sh = &pv->sh[st];
        for (int k = 0; k < sh->ndesc && ok; k++) {
            nvn_desc_bind *d = &sh->desc[k];
            const nvn_refl_bind *r = d->refl >= 0 ? &sh->rb[d->refl] : NULL;
            {
              if (trace_draw && (pv->serial == 264 || pv->serial == 37))
                  LOG("[nvn/vk] bind prog %llu st%d k%d binding %u name %s kind %s reg %d refl %d count %u type %d",
                      (unsigned long long)pv->serial, st, k, d->binding, d->name, r ? r->kind : "-", r ? r->reg : -99, d->refl, d->count, (int)d->type); }
            VkBuffer buf = VK_NULL_HANDLE; VkDeviceSize offset = 0, range = VK_WHOLE_SIZE; VkImageView iv = VK_NULL_HANDLE; VkSampler sm = VK_NULL_HANDLE;
            if (d->kind_id == NVDK_SUPPORT) {
                if (d->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || d->count > 1) {
                    LOG("[RED] [nvn/vk] shader %s support buffer binding %u is not a single uniform buffer", sh->key, d->binding); ok = 0; break;
                }
                buf = nvn_support_buffer(); range = 65536;
                if (!buf || add_write(wr, bi, ii, bvs, &nw, (int)write_cap, total, set, d, &buffer_info_at, &image_info_at,
                                      buf, 0, range, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL) != 0) { ok = 0; break; }
                continue;
            }
            if (!r) { LOG("[RED] [nvn/vk] shader %s binding %u (%s) has no reflection entry", sh->key, d->binding, d->name); ok = 0; break; }
            if (d->count > 1) {
                if (nw >= (int)write_cap) { LOG("[RED] [nvn/vk] descriptor write storage exhausted (%u entries)", write_cap); ok = 0; break; }
                VkDescriptorImageInfo *array = &ii[image_info_at];
                for (uint32_t e = 0; e < d->count; e++) {
                    tex_ent *te = NULL;
                    if (nvn_direct_array_image(cb, st, r, d, e, &array[e], &te, &feedback) != 0) {
                        LOG("[RED] [nvn/vk] shader %s binding %u array kind '%s' is not a fixed direct texture/sampler array", sh->key, d->binding, r->kind);
                        ok = 0; break;
                    }
                    if (te && nvn_image_use_add(image_uses, &nimage_uses, total, te,
                                                d->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) != 0) { ok = 0; break; }
                }
                if (!ok) break;
                if (add_write(wr, bi, ii, bvs, &nw, (int)write_cap, total, set, d, &buffer_info_at, &image_info_at, buf, 0, range, iv, sm, VK_NULL_HANDLE, array) != 0) { ok = 0; break; }
                continue;
            }
            int uniform = d->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                          d->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            int first_hbuf = nhb;
            int (*make_uniform)(hbuf *, const void *, size_t) = uniform ? draw_upload : hbuf_make;
            switch (d->kind_id) {
            case NVDK_C1:
                if (uniform && sh->c1_buf) {
                    buf = sh->c1_buf; offset = sh->c1_off; range = sh->c1_size;
                } else {
                    size_t n = sh->c1_len ? sh->c1_len : 16;
                    hbuf *b = &hb[nhb];
                    uint8_t zero[16] = {0};
                    if (make_uniform(b, sh->c1_len ? sh->c1 : zero, n) != 0) { ok = 0; break; }
                    if (g_profile) g_prof_c1_b += n;
                    nhb++; buf = b->buf;
                }
                break;
            case NVDK_DRVCB: {
                if (uniform && (r->bank == 0 || r->bank == 2)) {
                    drv_cache_ent *dc = &g_drv_cache[r->bank][st];
                    uint64_t gen = g_drv_gen[r->bank][st];
                    if (dc->valid && dc->gen == gen) {
                        buf = dc->buf; offset = dc->offset; range = DMSH_DRV_SIZE;
                        break;
                    }
                    hbuf *b = &hb[nhb];
                    if (make_uniform(b, NULL, DMSH_DRV_SIZE) != 0) { ok = 0; break; }
                    drv_fill(b->map, r->bank, st, sh->key);
                    if (g_profile) g_prof_drv_b += DMSH_DRV_SIZE;
                    dc->valid = 1; dc->gen = gen; dc->buf = b->buf; dc->offset = b->offset;
                    g_staging_cache_active = 1;
                    nhb++; buf = b->buf;
                    break;
                }
                hbuf *b = &hb[nhb];
                if (make_uniform(b, NULL, DMSH_DRV_SIZE) != 0) { ok = 0; break; }
                drv_fill(b->map, r->bank, st, sh->key);
                if (g_profile) g_prof_drv_b += DMSH_DRV_SIZE;
                nhb++; buf = b->buf;
                break;
            }
            case NVDK_CBUF: {
                {
                  if (trace_draw && (pv->serial == 14061 || pv->serial == 28158) && r->reg >= 0 && r->reg < 16 && g_st.ubo[st][r->reg].addr) {
                      const float *g = (const float *)(uintptr_t)g_st.ubo[st][r->reg].addr;
                      LOG("[nvn/vk] cbuf tail prog %llu st%d slot%d: f32..39 %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f | f40..47 %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f | f48..55 %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f",
                          (unsigned long long)pv->serial, st, r->reg, g[32],g[33],g[34],g[35],g[36],g[37],g[38],g[39],
                          g[40],g[41],g[42],g[43],g[44],g[45],g[46],g[47], g[48],g[49],g[50],g[51],g[52],g[53],g[54],g[55]);
                  } }
                {
                  if (trace_draw && r->reg >= 0 && r->reg < 16 && g_st.ubo[st][r->reg].addr) {
                      const float *f = (const float *)(uintptr_t)g_st.ubo[st][r->reg].addr;
                      if (r->fixed >= 4 && (unsigned)r->fixed <= g_st.ubo[st][r->reg].size && !(r->fixed & 3))
                          LOG("[nvn/vk] cbuf fixed-end prog %llu st%d slot%d offset %d: %.9g", (unsigned long long)pv->serial, st, r->reg, r->fixed - 4, f[r->fixed / 4 - 1]);
                      LOG("[nvn/vk] cbuf prog %llu st%d slot %d size %u: %.9g %.9g %.9g %.9g | %.9g %.9g %.9g %.9g | %.9g %.9g %.9g %.9g | %.9g %.9g %.9g %.9g",
                          (unsigned long long)pv->serial, st, r->reg, (unsigned)g_st.ubo[st][r->reg].size, f[0],f[1],f[2],f[3], f[4],f[5],f[6],f[7], f[8],f[9],f[10],f[11], f[12],f[13],f[14],f[15]);
                      { static int cbuf_full = -1;
                        if (cbuf_full < 0) { const char *e = getenv("NX_VK_CBUF_FULL"); cbuf_full = e ? atoi(e) : 0; }
                        if (cbuf_full && r->reg <= 2) {
                            unsigned nf = g_st.ubo[st][r->reg].size / 4; if (nf > 200) nf = 200;
                            for (unsigned q = 0; q < nf; q += 8)
                                LOG("[nvn/vk] cbufFULL prog %llu st%d slot%d f[%u..]: %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g",
                                    (unsigned long long)pv->serial, st, r->reg, q,
                                    f[q], q+1<nf?f[q+1]:0, q+2<nf?f[q+2]:0, q+3<nf?f[q+3]:0, q+4<nf?f[q+4]:0, q+5<nf?f[q+5]:0, q+6<nf?f[q+6]:0, q+7<nf?f[q+7]:0);
                        } }
                  } }
                int slot = r->reg;
                if ((pv->serial == 264 || pv->serial == 37) && trace_draw)
                    LOG("[nvn/vk] cbuf prog %llu st%d slot %d is %s", (unsigned long long)pv->serial, st, slot, (slot >= 0 && slot < 16 && g_st.ubo[st][slot].addr) ? "bound" : "NULL");
                if (slot < 0 || slot >= 16 || !g_st.ubo[st][slot].addr) {
                    uint8_t zero[16] = {0}; hbuf *b = &hb[nhb]; if (make_uniform(b, zero, 16) != 0) { ok = 0; break; } nhb++; buf = b->buf;
                } else {
                    uint64_t addr = g_st.ubo[st][slot].addr;
                    size_t n = (size_t)g_st.ubo[st][slot].size;
                    if (n < 16) n = 16;
                    if (g_debug) {
                        const float *f = (const float *)(uintptr_t)addr;
                        LOG("[nvn/vk] cbuf stage %d slot %d: %zu bytes at %#llx, first %g %g %g %g", st, slot, n,
                            (unsigned long long)addr, f[0], f[1], f[2], f[3]);
                    }
                    size_t copy_n = n;
                    if (r->cb_extent > 0) {
                        size_t ext = (size_t)r->cb_extent;
                        if (r->fixed > 0 && (size_t)r->fixed > ext) ext = (size_t)r->fixed;
                        if (ext < copy_n) copy_n = ext;
                    }
                    size_t padded = r->fixed > 0 && (size_t)r->fixed > copy_n ? (size_t)r->fixed : copy_n;
                    if (uniform && padded <= n && padded <= max_ubo_range &&
                        (addr & (min_ubo_align - 1)) == 0 &&
                        !ub_dyn_overlaps(addr, padded) && !compute_write_overlaps(addr, padded) &&
                        placed_pool_find(addr, padded, &buf, &offset)) {
                        range = padded;
                        if (addr < g_placed_ubo_lo) g_placed_ubo_lo = addr;
                        if (addr + padded > g_placed_ubo_hi) g_placed_ubo_hi = addr + padded;
                        break;
                    }
                    if (uniform && padded <= 1024 * 1024) {
                        uint32_t uh = (uint32_t)((addr >> 4) * 2654435761ull) & (UBO_CACHE_N - 1);
                        ubo_cache_ent *uc = &g_ubo_cache[uh];
                        if (uc->used && uc->gen == g_staging_gen && uc->addr == addr && uc->ubo_n >= copy_n && uc->size >= padded) {
                            buf = uc->buf; offset = uc->offset; range = padded;
                            break;
                        }
                    }
                    hbuf *b = &hb[nhb];
                    if (make_uniform(b, NULL, padded) != 0) { ok = 0; break; }
                    memcpy(b->map, (const void *)(uintptr_t)addr, copy_n);
                    if (padded > copy_n) memset((uint8_t *)b->map + copy_n, 0, padded - copy_n);
                    if (uniform && padded <= 1024 * 1024) {
                        uint32_t uh = (uint32_t)((addr >> 4) * 2654435761ull) & (UBO_CACHE_N - 1);
                        g_ubo_cache[uh] = (ubo_cache_ent){1, g_staging_gen, addr, copy_n, padded, b->buf, b->offset};
                        staging_mask_set(g_ubo_used, uh);
                        if (addr < g_ubo_lo) g_ubo_lo = addr;
                        if (addr + copy_n > g_ubo_hi) g_ubo_hi = addr + copy_n;
                        g_staging_cache_active = 1;
                    }
                    if (g_profile) {
                        g_prof_ubo_b += padded;
                        if (r->cb_extent > 0) g_prof_ubo_ext_b += padded;
                        else if (padded > 4096) { g_prof_ubo_full_b += padded; g_prof_ubo_full_n++; }
                    }
                    nhb++; buf = b->buf;
                }
                break;
            }
            case NVDK_SBUF: {
                int slot = r->reg;
                if (slot < 0 || slot >= 16 || !g_st.ssbo[st][slot].addr) {
                    uint8_t zero[16] = {0}; hbuf *b = &hb[nhb]; if (hbuf_make(b, zero, 16) != 0) { ok = 0; break; } nhb++; buf = b->buf;
                } else {
                    size_t n = (size_t)g_st.ssbo[st][slot].size;
                    if (r->rw) {
                        sbuf_wrote = 1;
                        if (nsbuf_ranges < 64) {
                            sbuf_ranges[nsbuf_ranges][0] = g_st.ssbo[st][slot].addr;
                            sbuf_ranges[nsbuf_ranges][1] = n;
                            nsbuf_ranges++;
                        } else sbuf_ranges_overflow = 1;
                    }
                    if (trace_draw) LOG("[nvn/vk] storage read stage %d slot %d %#llx+%zu",
                        st, slot, (unsigned long long)g_st.ssbo[st][slot].addr, n);
                    {
                        uint64_t saddr = g_st.ssbo[st][slot].addr;
                        VkDeviceSize salign = min_ssbo_align;
                        if (!r->rw && n > 0 && salign && (saddr & (salign - 1)) == 0 &&
                            !ub_dyn_overlaps(saddr, n) && !compute_write_overlaps(saddr, n) &&
                            placed_pool_find(saddr, n, &buf, &offset)) {
                            range = n;
                            break;
                        }
                    }
                    hbuf *b = &hb[nhb];
                    if (hbuf_make(b, (const void *)(uintptr_t)g_st.ssbo[st][slot].addr, n) != 0) { ok = 0; break; }
                    nhb++; buf = b->buf;
                }
                break;
            }
            case NVDK_SBUF_PUSH:
            case NVDK_SBUF_UBO: {
                uint64_t saddr = 0;
                uint64_t ssize = 0;
                if (d->kind_id == NVDK_SBUF_PUSH) {
                    if (r->off >= 0 && (size_t)r->off + 8 <= sizeof g_st.push[0]) {
                        memcpy(&saddr, g_st.push[0] + r->off, 8);
                        if ((size_t)r->off + 12 <= sizeof g_st.push[0]) {
                            uint32_t sz32 = 0; memcpy(&sz32, g_st.push[0] + r->off + 8, 4);
                            ssize = sz32;
                        }
                    }
                } else {
                    int slot = r->reg;
                    if (slot >= 0 && slot < 16 && g_st.ubo[st][slot].addr && r->off >= 0 &&
                        (uint64_t)r->off + 8 <= g_st.ubo[st][slot].size) {
                        memcpy(&saddr, (const uint8_t *)(uintptr_t)g_st.ubo[st][slot].addr + r->off, 8);
                        if ((uint64_t)r->off + 12 <= g_st.ubo[st][slot].size) {
                            uint32_t sz32 = 0; memcpy(&sz32, (const uint8_t *)(uintptr_t)g_st.ubo[st][slot].addr + r->off + 8, 4);
                            ssize = sz32;
                        }
                    }
                }
                if (!saddr) {
                    uint8_t zero[16] = {0}; hbuf *b = &hb[nhb]; if (hbuf_make(b, zero, 16) != 0) { ok = 0; break; } nhb++; buf = b->buf;
                    break;
                }
                if (r->rw) {
                    sbuf_wrote = 1;
                    if (nsbuf_ranges < 64) {
                        sbuf_ranges[nsbuf_ranges][0] = saddr;
                        sbuf_ranges[nsbuf_ranges][1] = ssize ? ssize : 65536;
                        nsbuf_ranges++;
                    } else sbuf_ranges_overflow = 1;
                }
                VkDeviceSize salign = min_ssbo_align;
                uint64_t bind_sz = ssize ? ssize : 65536;
                if (salign && (saddr & (salign - 1)) == 0 && placed_pool_find(saddr, bind_sz, &buf, &offset)) {
                    range = ssize ? ssize : VK_WHOLE_SIZE;
                    break;
                }
                hbuf *b = &hb[nhb];
                if (hbuf_make(b, (const void *)(uintptr_t)saddr, (size_t)bind_sz) != 0) { ok = 0; break; }
                nhb++; buf = b->buf;
                break;
            }
            case NVDK_CBSIZE: {
                uint32_t sz[DMSH_CBSIZE_SLOTS] = {0};
                for (int q = 0; q < DMSH_CBSIZE_SLOTS; q++) {
                    uint32_t s = (uint32_t)g_st.ubo[st][q].size;
                    sz[q] = s ? ((s + 0xffu) & ~0xffu) : 0;
                }
                hbuf *b = &hb[nhb];
                if (make_uniform(b, sz, sizeof sz) != 0) { ok = 0; break; }
                nhb++; buf = b->buf;
                break;
            }
            case NVDK_SBLEN: {
                uint32_t sz[DMSH_SBLEN_SLOTS * 2] = {0};
                for (int q = 0; q < DMSH_SBLEN_SLOTS && q < 16; q++) { sz[2*q] = (uint32_t)(g_st.ssbo[st][q].size / 4); sz[2*q+1] = sz[2*q]; }
                hbuf *b = &hb[nhb];
                if (make_uniform(b, sz, sizeof sz) != 0) { ok = 0; break; }
                nhb++; buf = b->buf;
                break;
            }
            case NVDK_ZERO2K: {
                static VkBuffer zbuf; static VkDeviceMemory zmem;
                if (!zbuf) {
                    void *zmap = NULL;
                    if (nx_vk_create_buffer(&g_vk, 2048, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                            &zbuf, &zmem, &zmap) == 0 && zmap) {
                        memset(zmap, 0, 2048);
                    }
                }
                if (zbuf) { buf = zbuf; offset = 0; range = 2048; }
                else { ok = 0; }
                break;
            }
            case NVDK_GMEM_MAP:
            case NVDK_GMEM_LOG: {
                // GMEM_LOG records stores to raw global memory: a draw that
                // binds it may write shader-visible memory just like an SSBO.
                if (d->kind_id == NVDK_GMEM_LOG) sbuf_wrote = 1;
                buf = gmem_bind_buffer(d->kind_id == NVDK_GMEM_MAP, !g_rp.on, &ok);
                if (!ok) break;
                break;
            }
            case NVDK_TBUF: {
                if (g_debug) LOG("[nvn/vk] tbuf binding %u type %d reg %d", d->binding, (int)d->type, r->reg);
                uint64_t h = (r->reg >= 0 && r->reg < 256) ? g_st.tex[st][r->reg] : 0;
                if (!h) { ok = 0; break; }
                int tid = (int)(h & 0xfffff) + g_st.tex_base;
                tex_id_ent *ti = tid_find(tid);
                if (!ti) { LOG("[RED] [nvn/vk] buffer texture id %d is not registered", tid); ok = 0; break; }
                size_t bpp = 0; VkFormat tf = VK_FORMAT_UNDEFINED;
                if (copy_format(&ti->t, &tf, &bpp) != 0) { LOG("[RED] [nvn/vk] buffer texture format %d is not mapped", ti->t.d.format); ok = 0; break; }
                size_t bytes = (size_t)ti->t.d.width * bpp;
                hbuf *b = &hb[nhb];
                if (hbuf_make(b, ti->t.mem, bytes) != 0) { ok = 0; break; }
                nhb++; buf = b->buf;
                VkBufferViewCreateInfo bvi = {0};
                bvi.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
                bvi.buffer = b->buf; bvi.format = tf; bvi.offset = 0; bvi.range = bytes;
                VkBufferView tv = VK_NULL_HANDLE;
                if (vkCreateBufferView(g_vk.device, &bvi, NULL, &tv) != VK_SUCCESS) { ok = 0; break; }
                if (ntbuf < (int)write_cap) tbufs[ntbuf++] = tv;
                else { sub_free_bv(tv); ok = 0; break; }
                break;
            }
            case NVDK_IMG_UBO: {
                uint32_t h = 0;
                if (ubo_handle(st, r->reg, r->off, &h) != 0) { LOG("[RED] [nvn/vk] bindless image handle at stage %d c[%d]+%#x is not in a bound uniform buffer", st, r->reg, r->off); ok = 0; break; }
                int tid = (int)(h & 0xfffff) + g_st.tex_base;
                img_id_ent *im = imgid_find(tid);
                if (!im) { LOG("[RED] [nvn/vk] bindless image id %d is not registered", tid); ok = 0; break; }
                tex_ent *te = tex_ensure(&im->t);
                if (!te) { ok = 0; break; }
                defer_flush_for(te);
            if (tex_stale(te, &im->t)) upload_guest_texture(&im->t, te);
                iv = te->view;
                if (nvn_image_use_add(image_uses, &nimage_uses, total, te,
                                      d->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) != 0) { ok = 0; break; }
                break;
            }
            case NVDK_TBUF_UBO: {
                uint32_t h = 0;
                if (ubo_handle(st, r->reg, r->off, &h) != 0) { LOG("[RED] [nvn/vk] bindless buffer texture handle at stage %d c[%d]+%#x is not in a bound uniform buffer", st, r->reg, r->off); ok = 0; break; }
                int tid = (int)(h & 0xfffff) + g_st.tex_base;
                tex_id_ent *ti = tid_find(tid);
                if (!ti) { LOG("[RED] [nvn/vk] bindless buffer texture id %d is not registered", tid); ok = 0; break; }
                size_t bpp = 0; VkFormat tf = VK_FORMAT_UNDEFINED;
                if (copy_format(&ti->t, &tf, &bpp) != 0) { LOG("[RED] [nvn/vk] buffer texture format %d is not mapped", ti->t.d.format); ok = 0; break; }
                size_t bytes = (size_t)ti->t.d.width * bpp;
                hbuf *b = &hb[nhb];
                if (hbuf_make(b, ti->t.mem, bytes) != 0) { ok = 0; break; }
                nhb++; buf = b->buf;
                VkBufferViewCreateInfo bvi = {0};
                bvi.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
                bvi.buffer = b->buf; bvi.format = tf; bvi.offset = 0; bvi.range = bytes;
                VkBufferView tv = VK_NULL_HANDLE;
                if (vkCreateBufferView(g_vk.device, &bvi, NULL, &tv) != VK_SUCCESS) { ok = 0; break; }
                if (ntbuf < (int)write_cap) tbufs[ntbuf++] = tv; else { sub_free_bv(tv); ok = 0; break; }
                break;
            }
            case NVDK_TEX_UBO: {
                uint32_t h = 0;
                if (ubo_handle(st, r->reg, r->off, &h) != 0) { LOG("[RED] [nvn/vk] bindless texture handle at stage %d c[%d]+%#x is not in a bound uniform buffer", st, r->reg, r->off); ok = 0; break; }
                int tid = (int)(h & 0xfffff) + g_st.tex_base;
                tex_ent *te = texid_image(tid, d->view_type, &iv, &feedback, NULL);
                if (!te) { LOG("[RED] [nvn/vk] bindless texture id %d is not registered", tid); ok = 0; break; }
                iv = dref_view_for(cb, te, d, d->view_type, iv, dref_in_pass(te, &feedback));
                if (nvn_image_use_add(image_uses, &nimage_uses, total, te, 0) != 0) { ok = 0; break; }
                if (d->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
                    int sid = (int)(h >> 20) + g_st.samp_base;
                    if (r->sreg != -1 && bindless_sampler(st, r->sreg, r->soff, &sid) != 0) {
                        LOG("[RED] [nvn/vk] bindless sampler beside texture id %d is not readable", tid);
                        ok = 0;
                        break;
                    }
                    sm = sampler_get_for(sid, d);
                }
                break;
            }
            case NVDK_SAMP_UBO: {
                uint32_t h = 0;
                if (ubo_handle(st, r->reg, r->off, &h) != 0) { LOG("[RED] [nvn/vk] bindless sampler handle at stage %d c[%d]+%#x is not in a bound uniform buffer", st, r->reg, r->off); ok = 0; break; }
                int sid = r->raw_id ? (int)h : (int)(h & 0xfffff) + g_st.samp_base;
                sm = sampler_get_for(sid, d);
                break;
            }
            case NVDK_TEX:
            case NVDK_SAMP_TEX: {
                uint64_t h = (r->reg >= 0 && r->reg < 256) ? g_st.tex[st][r->reg] : 0;
                if (!h) { iv = NULL; sm = NULL; }
                else {
                    int sid = (int)(h >> 20) + (r->reg >= NVN_SEPTEX_SLOT0 ? 0 : g_st.samp_base);
                    if ((h >> 20) == 0) sid = 0;
                    // A standalone sampler consumes only the sampler half of
                    // the NVN handle. Resolving its image can upload textures
                    // or split a render pass for an image this draw never uses.
                    if (d->type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                        sm = sampler_get_for(sid, d);
                        break;
                    }
                    int tid = (int)(h & 0xfffff) + g_st.tex_base;
                    tex_ent *te = texid_image(tid, d->view_type, &iv, &feedback, NULL);
                    if (!te) { LOG("[RED] [nvn/vk] texture id %d (slot %d) is not registered", tid, r->reg); ok = 0; break; }
                    iv = dref_view_for(cb, te, d, d->view_type, iv, dref_in_pass(te, &feedback));
                    {
                      if (trace_draw && ncolor && g_rt.color[0]) {
                          samp_par sp = {0}; int have_sp = 0;
                          for (int q = g_nsamp - 1; q >= 0; q--) if (g_samps[q].id == sid) { sp = g_samps[q].p; have_sp = 1; break; }
                          tex_id_ent *tg = tid_find(tid);
                          int hv = tg ? tg->has_view : 0;
                          LOG("[nvn/vk] graph: prog %llx tgt %llx -> %llx (reg %d st %d, %ux%u fmt %#x lv %u, view %d base %d nlv %d, samp %d bias %.3f lod %.2f..%.2f filt %d/%d) img %p iv %p storage %llx",
                              (unsigned long long)pv->serial, (unsigned long long)g_rt.color[0]->serial, (unsigned long long)te->serial, r->reg, st,
                              te->t.d.width, te->t.d.height, te->t.d.format, te->t.d.levels,
                              hv, hv && tg->v.set_levels ? tg->v.base_level : 0, hv && tg->v.set_levels ? tg->v.nlevels : 0, sid,
                              have_sp ? sp.lod_bias : 0.0f, have_sp ? sp.lod_min : 0.0f, have_sp ? sp.lod_max : 0.0f,
                              have_sp ? sp.magf : -1, have_sp ? sp.minf : -1,
                              (void *)te->img, (void *)iv, (unsigned long long)(te->storage ? te->storage->serial : 0));
                          texid_probe_r(te, r->reg, st, pv->have[1] ? pv->sh[1].key : NULL);
                      } }
                    if (g_texture_bind_enabled && ncolor && g_rt.color[0] && g_rt.color[0]->serial == g_texture_bind)
                        LOG("[nvn/vk] bind target %llx: tex id %d slot %d -> serial %llx %ux%u fmt %#x gpu_dirty %d", (unsigned long long)g_rt.color[0]->serial, tid, r->reg,
                            (unsigned long long)te->serial, te->t.d.width, te->t.d.height, te->t.d.format, te->gpu_dirty);
                    if (nvn_image_use_add(image_uses, &nimage_uses, total, te, 0) != 0) { ok = 0; break; }
                    if (g_debug) {
                        tex_id_ent *ti = tid_find(tid);
                        LOG("[nvn/vk] tex id %d: serial %llu %ux%u fmt %d mem %p off %lld L.size %llu layer %llu dirty %d layout %d",
                            tid, (unsigned long long)ti->t.serial, ti->t.d.width, ti->t.d.height, ti->t.d.format,
                            (void *)ti->t.mem, (long long)ti->t.off, (unsigned long long)ti->t.L.size,
                            (unsigned long long)ti->t.L.layer_size, te->gpu_dirty, (int)te->layout);
                    }
                    if (g_debug) LOG("[nvn/vk] tex slot %d id %d sampler %d -> view %p", r->reg, tid, sid, (void *)iv);
                    if (d->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) sm = sampler_get_for(sid, d);
                }
                break;
            }
            case NVDK_SAMP: {
                uint64_t h = (r->reg >= 0 && r->reg < 128) ? g_st.samp[st][r->reg] : 0;
                sm = sampler_get_for((int)(h & 0xfffff) + g_st.samp_base, d);
                break;
            }
            case NVDK_IMG: {
                uint64_t h = (r->reg >= 0 && r->reg < 32) ? g_st.img[st][r->reg] : 0;
                if (!h) { ok = 0; break; }
                img_id_ent *im = imgid_find((int)(h & 0xfffff) + g_st.tex_base);
                if (!im) { ok = 0; break; }
                tex_ent *te = tex_ensure(&im->t);
                if (!te) { ok = 0; break; }
                defer_flush_for(te);
            if (tex_stale(te, &im->t)) upload_guest_texture(&im->t, te);
                iv = te->view;
                if (nvn_image_use_add(image_uses, &nimage_uses, total, te,
                                      d->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) != 0) { ok = 0; break; }
                break;
            }
            case NVDK_SAMP_ID:
                sm = sampler_get_for(r->reg, d);
                break;
            default:
                LOG("[RED] [nvn/vk] binding kind '%s' is not replayed yet (program %llu)", r->kind, (unsigned long long)pv->serial);
                ok = 0;
                break;
            }
            if (!ok) break;
            if (uniform && nhb > first_hbuf) {
                offset = hb[first_hbuf].offset;
                range = hb[first_hbuf].size;
            }
            VkBufferView tv = (ntbuf && (d->kind_id == NVDK_TBUF || d->kind_id == NVDK_TBUF_UBO)) ? tbufs[ntbuf - 1] : VK_NULL_HANDLE;
            if (add_write(wr, bi, ii, bvs, &nw, (int)write_cap, total, set, d, &buffer_info_at, &image_info_at, buf, offset, range, iv, sm, tv, NULL) != 0) { ok = 0; break; }
        }
    }
    if (ok && sbuf_wrote) {
        // Only cache entries overlapping a written storage range can be stale;
        // clearing everything on every SSBO draw threw away the whole frame's
        // staging-cache reuse. Overflow falls back to the full clear.
        if (!sbuf_ranges_overflow) {
            for (int q = 0; q < nsbuf_ranges; q++)
                staging_cache_invalidate_range(sbuf_ranges[q][0], sbuf_ranges[q][1]);
        } else staging_cache_clear();
    }
    if (ok && nw && g_debug) {
        for (int q = 0; q < nw; q++)
            LOG("[nvn/vk] desc %d: set %p binding %u type %d count %u img %p buf %p tbuf %p", q, (void *)wr[q].dstSet, wr[q].dstBinding,
                (int)wr[q].descriptorType, wr[q].descriptorCount, (void *)(wr[q].pImageInfo ? wr[q].pImageInfo->imageView : NULL),
                (void *)(wr[q].pBufferInfo ? wr[q].pBufferInfo->buffer : NULL), (void *)wr[q].pTexelBufferView);
    }
    prof_add(PROF_DESC, _td);
    uint64_t _tu = prof_start();
    if (ok && nw && !pv->push_descriptors) vkUpdateDescriptorSets(g_vk.device, (uint32_t)nw, wr, 0, NULL);
    prof_add(PROF_UPD, _tu);
    uint64_t _tc = prof_start();

    // Synchronize every sampled or storage image, even when its layout is
    // already GENERAL. Keep write ownership only for storage descriptors.
    { uint64_t _timg = prof_start();
    if (ok) for (size_t i = 0; i < nimage_uses; i++) {
        if (g_profile) g_emit_calls[EM_IMG]++;
        nvn_image_shader_barrier(cb, image_uses[i].texture, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT);
    }
    prof_add(PROF_E_IMG, _timg); }

    // Stage indices first so vertex uploads can stop at the last element used.
    uint64_t _tidx = prof_start();
    hbuf ib; int has_ib = 0;
    int draw_indexed = indexed || expand_prim;
    uint32_t draw_count = indexed ? (uint32_t)di->count : (uint32_t)da->count;
    int32_t draw_vertex_offset = indexed ? di->base_vertex : 0;
    VkIndexType draw_index_type = indexed && di->itype == NVN_INDEX_TYPE_UNSIGNED_INT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    int idx_cached = 0;
    uint32_t cached_min_idx = 0, cached_max_idx = 0;
    if (ok && expand_prim) {
        int bad_count = indexed ? di->count < 0 : (da->count < 0 || da->first < 0);
        size_t count = (size_t)(indexed ? di->count : da->count);
        if (bad_count || count > SIZE_MAX / sizeof(uint32_t) || (indexed && (!di->ibuf || !count))) {
            LOG("[RED] [nvn/vk] invalid input for primitive expansion (primitive %d, count %zu)", prim, count);
            ok = 0;
        } else if (!count) {
            ok = 0;
        } else {
            uint32_t *source = malloc(count * sizeof *source), *expanded = NULL;
            if (!source) ok = 0;
            else {
                if (indexed) {
                    const uint8_t *raw = (const uint8_t *)(uintptr_t)di->ibuf;
                    size_t stride = di->itype == NVN_INDEX_TYPE_UNSIGNED_INT ? 4 : di->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 1;
                    if (di->itype != NVN_INDEX_TYPE_UNSIGNED_BYTE && di->itype != NVN_INDEX_TYPE_UNSIGNED_SHORT && di->itype != NVN_INDEX_TYPE_UNSIGNED_INT) ok = 0;
                    else for (size_t i = 0; i < count; i++) {
                        if (stride == 4) memcpy(&source[i], raw + i * stride, sizeof(uint32_t));
                        else if (stride == 2) { uint16_t v; memcpy(&v, raw + i * stride, sizeof v); source[i] = v; }
                        else source[i] = raw[i];
                    }
                } else for (size_t i = 0; i < count; i++) source[i] = (uint32_t)da->first + (uint32_t)i;
                uint32_t restart = indexed ? g_st.restart.index : 0;
                if (indexed && g_st.restart.on) {
                    uint32_t mask = di->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE ? 0xffu : di->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 0xffffu : UINT32_MAX;
                    restart &= mask;
                }
                if (ok && nvkd_expand_primitive(prim, source, count, indexed && g_st.restart.on, restart,
                                                &expanded, &draw_count) != 0) {
                    LOG("[RED] [nvn/vk] failed to expand primitive %d with %zu indices", prim, count);
                    ok = 0;
                }
                free(source);
                if (ok && draw_count) {
                    ok = draw_upload(&ib, expanded, (size_t)draw_count * sizeof *expanded) == 0;
                    has_ib = ok;
                    draw_index_type = VK_INDEX_TYPE_UINT32;
                } else if (ok) ok = 0;
                free(expanded);
            }
        }
    } else if (ok && indexed) {
        uint64_t count = (uint64_t)di->count, isz = di->itype == NVN_INDEX_TYPE_UNSIGNED_INT ? 4 : di->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 1;
        if (!di->ibuf || !count || di->count < 0) { warn_once(&g_draw_warned, "NVN indexed draw without indices"); ok = 0; }
        else if (di->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE) {
            // Vulkan has no core uint8 index type; widen to uint16.
            uint16_t *tmp = malloc((size_t)count * 2);
            if (!tmp) ok = 0;
            else {
                const uint8_t *src = (const uint8_t *)(uintptr_t)di->ibuf;
                for (uint64_t i = 0; i < count; i++) tmp[i] = src[i];
                ok = draw_upload(&ib, tmp, (size_t)count * 2) == 0;
                free(tmp);
                has_ib = ok;
            }
        } else {
            size_t ibytes = (size_t)(count * isz);
            if (ibytes <= 1024 * 1024) {
                uint32_t ih = (uint32_t)(((di->ibuf >> 2) * 2654435761ull) ^ (count * 131) ^ (uint64_t)di->itype) & (IDX_CACHE_N - 1);
                idx_cache_ent *ic = &g_idx_cache[ih];
                if (ic->used && ic->gen == g_staging_gen && ic->ibuf == di->ibuf && ic->count == (uint32_t)count && ic->itype == di->itype) {
                    ib = (hbuf){ic->buf, NULL, ibytes, NULL, ic->offset};
                    has_ib = 1;
                    idx_cached = 1;
                    cached_min_idx = ic->min_idx;
                    cached_max_idx = ic->max_idx;
                }
            }
            if (!idx_cached) {
                VkBuffer pbuf = VK_NULL_HANDLE; VkDeviceSize poff = 0;
                if (placed_pool_find(di->ibuf, ibytes, &pbuf, &poff)) {
                    ib = (hbuf){pbuf, (void *)(uintptr_t)di->ibuf, ibytes, NULL, poff};
                    has_ib = 1;
                } else if (draw_upload(&ib, (const void *)(uintptr_t)di->ibuf, ibytes) != 0) ok = 0;
                else { has_ib = 1; if (g_profile) g_prof_idx_b += ibytes; }
            }
        }
    }
    hbuf vb[16]; int nvb = 0;
    int used_stream[16] = {0}, unknown_format[16] = {0};
    uint32_t element_end[16] = {0};
    if (pv->vlayout_gen != g_vstate_gen) {
        uint32_t um = 0, unk = 0, ends[16] = {0};
        for (int i = 0; i < pv->sh[0].nvin; i++) {
            int loc = pv->sh[0].vin[i].location;
            if (loc < 0 || loc >= 32) continue;
            va_st attr = g_st.attr[loc];
            if (!attr.fmt || attr.stream >= 16) continue;
            um |= 1u << attr.stream;
            int bytes = nvn_fmt_bpb(attr.fmt, NULL, NULL);
            if (!bytes) unk |= 1u << attr.stream;
            else if (attr.offset + (uint32_t)bytes > ends[attr.stream])
                ends[attr.stream] = attr.offset + (uint32_t)bytes;
        }
        pv->vused_mask = um;
        pv->vunknown_mask = unk;
        memcpy(pv->vstream_end, ends, sizeof ends);
        pv->vlayout_gen = g_vstate_gen;
    }
    for (int s = 0; s < 16; s++) if (pv->vused_mask & (1u << s)) {
        used_stream[s] = 1;
        unknown_format[s] = (pv->vunknown_mask >> s) & 1;
        element_end[s] = pv->vstream_end[s];
    }

    // Resolve used vertex streams to the zero-copy placed heap (or a
    // compute-written backing buffer) before scanning indices. Only a stream
    // that actually needs host staging bounds its fetch with index extrema;
    // on BotW all streams are placed (vtx_kb = idx_kb = 0), so the index
    // min/max pass is skipped for every draw.
    VkBuffer vbufs[16] = {0};
    VkDeviceSize voffsets[16] = {0};
    int need_bounds = 0;
    if (ok) for (int s = 0; s < 16; s++) if (used_stream[s]) {
        uint64_t address = g_st.vbuf[s].address, size = g_st.vbuf[s].size;
        if (!address || !size) continue;   // reported in the staging loop below
        // Call directly (not gated by the overlap cache's comp bit): when the
        // cache flushed on its own in compute_prepare_draw it may not have
        // refreshed this query yet, and compute_vertex_source's range check is
        // cheap for the common case where no compute write covers the stream.
        const compute_write *computed = (g_compute_write_count || g_submitted_compute_batches)
            ? compute_vertex_source(address, size) : NULL;
        if (computed) {
            if (g_profile) g_compute_vertex_reads++;
            vbufs[s] = computed->buffer;
            voffsets[s] = address - computed->address;
            continue;
        }
        if (placed_pool_find(address, size, &vbufs[s], &voffsets[s])) continue;
        need_bounds = 1;
    }

    // Keep the draw parameters so shaders see the original vertex and
    // instance indices. The extrema bound the bytes that fixed-function
    // vertex input can fetch.
    int64_t first_vertex = -1, last_vertex = -1;
    if (ok && need_bounds && draw_count && draw_indexed && has_ib) {
        if (idx_cached) {
            first_vertex = (int64_t)cached_min_idx + draw_vertex_offset;
            last_vertex = (int64_t)cached_max_idx + draw_vertex_offset;
        } else {
            uint32_t min_index, max_index;
            index_extrema(ib.map, draw_count, draw_index_type, &min_index, &max_index);
            first_vertex = (int64_t)min_index + draw_vertex_offset;
            last_vertex = (int64_t)max_index + draw_vertex_offset;
            if (!expand_prim && indexed && di->itype != NVN_INDEX_TYPE_UNSIGNED_BYTE && ib.size <= 1024 * 1024) {
                uint32_t ih = (uint32_t)(((di->ibuf >> 2) * 2654435761ull) ^ ((uint64_t)di->count * 131) ^ (uint64_t)di->itype) & (IDX_CACHE_N - 1);
                g_idx_cache[ih] = (idx_cache_ent){1, g_staging_gen, di->ibuf, (uint32_t)di->count, di->itype, ib.buf, ib.offset, min_index, max_index};
                staging_mask_set(g_idx_used, ih);
                if (di->ibuf < g_idx_lo) g_idx_lo = di->ibuf;
                if (di->ibuf + ib.size > g_idx_hi) g_idx_hi = di->ibuf + ib.size;
                g_staging_cache_active = 1;
            }
        }
    } else if (ok && need_bounds && draw_count && !draw_indexed && da->first >= 0) {
        first_vertex = da->first;
        last_vertex = first_vertex + draw_count - 1;
    }
    prof_add(PROF_IDX, _tidx);
    uint64_t _tvtx = prof_start();
    int32_t base_instance = indexed ? di->base_instance : da->base_instance;
    int32_t instances = indexed ? di->instances : da->instances;
    int64_t last_instance = base_instance >= 0 && instances >= 0
                          ? (int64_t)base_instance + (instances ? instances - 1 : 0) : -1;
    if (ok) for (int s = 0; s < 16; s++) if (used_stream[s]) {
        uint64_t size = g_st.vbuf[s].size;
        if (trace_draw) LOG("[nvn/vk] vertex read stream %d %#llx+%llu", s,
            (unsigned long long)g_st.vbuf[s].address, (unsigned long long)size);
        if (!g_st.vbuf[s].address || !size) { LOG("[RED] [nvn/vk] vertex stream %d is used but not bound", s); ok = 0; break; }
        if (vbufs[s]) continue;   // placed heap or compute-written source resolved above
        uint32_t stride = g_st.stream[s].stride;
        int instanced = g_st.stream[s].divisor != 0;
        int64_t first = instanced ? base_instance : first_vertex;
        int64_t last = instanced ? last_instance : last_vertex;
        int bounded = !unknown_format[s] && first >= 0 && last >= first && element_end[s] <= size &&
                      (!stride || (uint64_t)last <= (size - element_end[s]) / stride);
        size_t start = 0;
        if (bounded) {
            start = (size_t)first * stride;
            size = (uint64_t)last * stride + element_end[s];
        }
        if (trace_draw) LOG("[nvn/vk] vertex stage stream %d %#llx+%llu (stride %u first %lld last %lld bounded %d)",
            s, (unsigned long long)g_st.vbuf[s].address, (unsigned long long)size,
            stride, (long long)first, (long long)last, bounded);
        uint64_t vaddr = g_st.vbuf[s].address;
        if (bounded && size <= 1024 * 1024) {
            uint32_t vh = (uint32_t)((vaddr >> 4) * 2654435761ull) & (VTX_CACHE_BUCKETS - 1);
            int hit = 0;
            for (int w = 0; w < 2; w++) {
                vtx_cache_ent *vc = &g_vtx_cache[vh][w];
                if (vc->used && vc->gen == g_staging_gen && vc->addr == vaddr && start >= vc->lo && size <= vc->hi) {
                    vbufs[s] = vc->buf;
                    voffsets[s] = vc->base_offset;
                    hit = 1;
                    break;
                }
            }
            if (hit) continue;
        }
        const void *source = (const void *)(uintptr_t)vaddr;
        int r = bounded ? draw_upload_range(&vb[nvb], source, (size_t)size, start)
                        : hbuf_make(&vb[nvb], source, (size_t)size);
        if (r != 0) { ok = 0; break; }
        if (bounded && size <= 1024 * 1024) {
            uint32_t vh = (uint32_t)((vaddr >> 4) * 2654435761ull) & (VTX_CACHE_BUCKETS - 1);
            g_vtx_cache[vh][1] = g_vtx_cache[vh][0];
            if (g_vtx_cache[vh][1].used && g_vtx_cache[vh][1].gen == g_staging_gen) staging_mask_set(g_vtx_used, vh * 2 + 1);
            g_vtx_cache[vh][0] = (vtx_cache_ent){1, g_staging_gen, vaddr, start, (size_t)size, vb[nvb].buf, vb[nvb].offset};
            staging_mask_set(g_vtx_used, vh * 2);
            if (vaddr + start < g_vtx_lo) g_vtx_lo = vaddr + start;
            if (vaddr + size > g_vtx_hi) g_vtx_hi = vaddr + size;
            g_staging_cache_active = 1;
        }
        if (g_profile) { g_vertex_prefix_saved += start; g_prof_vtx_b += size - start; }
        vbufs[s] = vb[nvb].buf;
        voffsets[s] = vb[nvb++].offset;
    }
    prof_add(PROF_VTX, _tvtx);
    int draw_swrites = sbuf_wrote;
    for (size_t i = 0; i < nimage_uses; i++) if (image_uses[i].writable) draw_swrites = 1;
    // A draw that writes shader-visible memory must be ordered after the work
    // an NVN barrier named. The barrier left the pass open; end it here so its
    // deferred global dependency can be recorded outside the render pass.
    if (ok && draw_swrites && g_rp.barrier_pending) nvkd_rp_close(RP_CLOSE_BARRIER);
    if (ok) {
        // A texture upload during the descriptor build may have closed the
        // pass: any open pass that is not this one closes now, and this one
        // begins with a cached framebuffer.
        if (g_rp.on && (g_rp.cb != cb || g_rp.rp != rp || g_rp.w != dww || g_rp.h != dhh || g_rp.nv != nv)) nvkd_rp_close(RP_CLOSE_TARGET);
        for (uint32_t i = 0; i < nv && g_rp.on; i++) if (g_rp.views[i] != views[i]) { nvkd_rp_close(RP_CLOSE_TARGET); break; }
        if (!g_rp.on) {
            uint64_t _tfb = prof_start();
            // Flush deferred colour clears with transfer commands before the
            // pass starts, in stream order. The render pass load path stays
            // unchanged (LOAD_OP_CLEAR variants lost the in-game 3D scene on
            // Honeykrisp). Depth clears are never deferred.
            for (int i = 0; i < ncolor; i++) if (color[i] != VK_FORMAT_UNDEFINED && ce[i]) {
                int di = defer_find(ce[i]->serial);
                if (di >= 0) defer_flush_one(di);
            }
            if (de) {
                int di = defer_find(de->serial);
                if (di >= 0) defer_flush_one(di);
            }
            VkFramebuffer fb = fb_cache_get(rp, dww, dhh, nv, views);
            if (!fb) { prof_add(PROF_FB, _tfb); rp_done(cb); return; }
            VkRenderPassBeginInfo rbi = {0};
            rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rbi.renderPass = rp; rbi.framebuffer = fb;
            rbi.renderArea = (VkRect2D){{0, 0}, {dww, dhh}};
            atomic_fetch_add_explicit(&g_stat_passes, 1, memory_order_relaxed);
            sample_ensure_active(cb);
            vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            g_rp.on = 1; g_rp.cb = cb; g_rp.rp = rp; g_rp.fb = fb;
            g_rp.w = dww; g_rp.h = dhh; g_rp.nv = nv;
            memcpy(g_rp.views, views, nv * sizeof *views);
            g_rp.passlog_ncolor = ncolor;
            for (int k = 0; k < ncolor && k < 8; k++) g_rp.passlog_serial[k] = g_rt.color[k] ? g_rt.color[k]->serial : 0;
            g_rp.passlog_serial[8] = g_rt.depth ? g_rt.depth->serial : 0;
            g_rp.nlin_rt = 0;
            for (int i = 0; i < ncolor; i++) {
                if (color[i] != VK_FORMAT_UNDEFINED && linear_tex_cpu_visible(ce[i]) && g_rp.nlin_rt < 8)
                    g_rp.lin_rt[g_rp.nlin_rt++] = ce[i];
            }
            prof_add(PROF_FB, _tfb);
        }
    }
    uint64_t _temit = prof_start();
    uint64_t _te;
    if (ok) {
        _te = prof_start();
        if (pipe != g_cur_pipe) { if (g_profile) g_emit_calls[EM_PIPE]++; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); g_cur_pipe = pipe; }
        prof_add(PROF_E_PIPE, _te);
        if (nw) {
            if (pv->push_descriptors) {
                size_t pv_idx = (size_t)(pv - g_pvks) + 1;
                if (pv_idx == g_cur_desc_pv_idx && nw == g_cur_desc_nw && nw <= 64) {
                    _te = prof_start();
                    VkWriteDescriptorSet diff_wr[64];
                    int nchg = 0;
                    for (int q = 0; q < nw; q++) {
                        cur_desc_ent *cd = &g_cur_desc[q];
                        const VkWriteDescriptorSet *w = &wr[q];
                        int same = 0;
                        if (w->descriptorCount == 1 && !w->pTexelBufferView &&
                            cd->binding == w->dstBinding && cd->type == w->descriptorType) {
                            if (w->pBufferInfo) {
                                const VkDescriptorBufferInfo *nb = w->pBufferInfo;
                                same = cd->b.buffer == nb->buffer && cd->b.offset == nb->offset && cd->b.range == nb->range;
                                if (!same) cd->b = *nb;
                            } else if (w->pImageInfo) {
                                const VkDescriptorImageInfo *ni = w->pImageInfo;
                                same = cd->i.imageView == ni->imageView && cd->i.sampler == ni->sampler && cd->i.imageLayout == ni->imageLayout;
                                if (!same) cd->i = *ni;
                            }
                        } else {
                            cd->binding = UINT32_MAX;
                        }
                        if (!same) diff_wr[nchg++] = *w;
                    }
                    prof_add(PROF_E_DIFF, _te);
                    _te = prof_start();
                    if (nchg > 0) { if (g_profile) { g_emit_calls[EM_DIFF]++; g_emit_calls[EM_DPUSH]++; } g_push_descriptor_set(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pv->pl, 0, (uint32_t)nchg, diff_wr); }
                    prof_add(PROF_E_DPUSH, _te);
                    if (g_profile) { g_prof_desc_pushed += (uint64_t)nchg; g_prof_desc_skipped += (uint64_t)(nw - nchg); }
                } else {
                    _te = prof_start();
                    if (g_profile) g_emit_calls[EM_DPUSH]++;
                    g_push_descriptor_set(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pv->pl, 0, (uint32_t)nw, wr);
                    if (g_profile) g_prof_desc_pushed += (uint64_t)nw;
                    if (nw <= 64) {
                        for (int q = 0; q < nw; q++) {
                            const VkWriteDescriptorSet *w = &wr[q];
                            cur_desc_ent *cd = &g_cur_desc[q];
                            if (w->descriptorCount == 1 && !w->pTexelBufferView) {
                                cd->binding = w->dstBinding;
                                cd->type = w->descriptorType;
                                if (w->pBufferInfo) cd->b = *w->pBufferInfo;
                                else if (w->pImageInfo) cd->i = *w->pImageInfo;
                            } else {
                                cd->binding = UINT32_MAX;
                            }
                        }
                        g_cur_desc_pv_idx = pv_idx;
                        g_cur_desc_nw = nw;
                    } else {
                        desc_cache_reset();
                    }
                    prof_add(PROF_E_DPUSH, _te);
                }
            } else {
                _te = prof_start();
                if (g_profile) g_emit_calls[EM_DSET]++;
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pv->pl, 0, 1, &set, 0, NULL);
                desc_cache_reset();
                prof_add(PROF_E_DSET, _te);
            }
        }
        _te = prof_start();
        if (pv->has_push && (g_push_dirty || g_cur_push_pl != pv->pl)) {
            if (g_profile) g_emit_calls[EM_PUSH]++;
            vkCmdPushConstants(cb, pv->pl, pv->push_stages, 0, 256, g_st.push[0]);
            g_push_dirty = 0;
            g_cur_push_pl = pv->pl;
        }
        prof_add(PROF_E_PUSH, _te);
        float vx = 0, vy = 0, vw = (float)dww, vh = (float)dhh;
        if (g_st.has_vp) { vx = g_st.vp[0][0]; vy = g_st.vp[0][1]; vw = g_st.vp[0][2]; vh = g_st.vp[0][3]; }
        float vpy = g_origin_ll ? vy : vy + vh, vph = g_origin_ll ? vh : -vh;
        // SetViewportSwizzles: NEGATIVE_Y negates clip y, which is the same as
        // flipping the viewport about its centre (nvn_mtl.m). Other source
        // swizzles exchange or negate other axes and have no viewport-only
        // equivalent; they are reported and drawn unswizzled, as on Metal.
        { uint32_t sw; memcpy(&sw, g_st.vp_sw[0], sizeof sw);
          if (sw == 0x100) { vpy += vph; vph = -vph; }
          else if (sw) {
              static int warned_sw;
              if (!warned_sw++) LOG("[RED] [nvn/vk] viewport swizzle %d,%d,%d,%d is not a viewport flip; the draw is unswizzled",
                                    g_st.vp_sw[0][0], g_st.vp_sw[0][1] ^ 2, g_st.vp_sw[0][2] ^ 4, g_st.vp_sw[0][3] ^ 6);
          } }
        VkViewport vp = {vx, vpy, vw, vph,
                         g_st.has_vp ? g_st.dr[0] : 0.0f, g_st.has_vp ? g_st.dr[1] : 1.0f};
        VkRect2D sc;
        if (g_st.has_scissor) {
            int64_t sx0 = g_st.sc_x, sy0 = g_st.sc_y;
            int64_t sx1 = sx0 + (g_st.sc_w > 0 ? g_st.sc_w : 0);
            int64_t sy1 = sy0 + (g_st.sc_h > 0 ? g_st.sc_h : 0);
            if (sx0 < 0) sx0 = 0;
            if (sy0 < 0) sy0 = 0;
            if (sx1 < sx0) sx1 = sx0;
            if (sy1 < sy0) sy1 = sy0;
            if (sx0 > (int64_t)dww) sx0 = (int64_t)dww;
            if (sy0 > (int64_t)dhh) sy0 = (int64_t)dhh;
            if (sx1 > (int64_t)dww) sx1 = (int64_t)dww;
            if (sy1 > (int64_t)dhh) sy1 = (int64_t)dhh;
            sc = (VkRect2D){{(int32_t)sx0, (int32_t)sy0}, {(uint32_t)(sx1 - sx0), (uint32_t)(sy1 - sy0)}};
        } else {
            sc = (VkRect2D){{0, 0}, {dww, dhh}};
        }
        if (g_rp.nlin_rt) {
            uint32_t sx0 = (uint32_t)sc.offset.x, sy0 = (uint32_t)sc.offset.y;
            uint32_t sx1 = sx0 + sc.extent.width, sy1 = sy0 + sc.extent.height;
            if (!g_rp.lin_has_rect) {
                g_rp.lin_x0 = sx0; g_rp.lin_y0 = sy0; g_rp.lin_x1 = sx1; g_rp.lin_y1 = sy1;
                g_rp.lin_has_rect = 1;
            } else {
                if (sx0 < g_rp.lin_x0) g_rp.lin_x0 = sx0;
                if (sy0 < g_rp.lin_y0) g_rp.lin_y0 = sy0;
                if (sx1 > g_rp.lin_x1) g_rp.lin_x1 = sx1;
                if (sy1 > g_rp.lin_y1) g_rp.lin_y1 = sy1;
            }
        }
        _te = prof_start();
        if (!g_cur_vp_valid || memcmp(&g_cur_vp, &vp, sizeof vp)) { if (g_profile) g_emit_calls[EM_VP]++; vkCmdSetViewport(cb, 0, 1, &vp); g_cur_vp = vp; g_cur_vp_valid = 1; }
        prof_add(PROF_E_VP, _te);
        _te = prof_start();
        if (!g_cur_sc_valid || g_cur_sc.offset.x != sc.offset.x || g_cur_sc.offset.y != sc.offset.y ||
            g_cur_sc.extent.width != sc.extent.width || g_cur_sc.extent.height != sc.extent.height) {
            if (g_profile) g_emit_calls[EM_SC]++; vkCmdSetScissor(cb, 0, 1, &sc); g_cur_sc = sc; g_cur_sc_valid = 1;
        }
        prof_add(PROF_E_SC, _te);
        _te = prof_start();
        if (!g_cur_blend_const_valid || memcmp(g_cur_blend_const, g_st.blend_color, sizeof g_cur_blend_const)) {
            if (g_profile) g_emit_calls[EM_BLEND]++;
            vkCmdSetBlendConstants(cb, g_st.blend_color);
            memcpy(g_cur_blend_const, g_st.blend_color, sizeof g_cur_blend_const);
            g_cur_blend_const_valid = 1;
        }
        prof_add(PROF_E_BLEND, _te);
        _te = prof_start();
        {
            float db0 = g_st.has_po ? g_st.po.units : 0.0f;
            float db1 = g_st.has_po ? g_st.po.clamp : 0.0f;
            float db2 = g_st.has_po ? g_st.po.factor : 0.0f;
            if (!g_cur_dbias_valid || g_cur_dbias[0] != db0 || g_cur_dbias[1] != db1 || g_cur_dbias[2] != db2) {
                if (g_profile) g_emit_calls[EM_DBIAS]++;
                vkCmdSetDepthBias(cb, db0, db1, db2);
                g_cur_dbias[0] = db0; g_cur_dbias[1] = db1; g_cur_dbias[2] = db2;
                g_cur_dbias_valid = 1;
            }
        }
        prof_add(PROF_E_DBIAS, _te);
        _te = prof_start();
        {
            float lw = g_st.line_width > 0.0f ? g_st.line_width : 1.0f;
            if (!wide_lines) lw = 1.0f;
            if (lw > vk_limits->lineWidthRange[1]) lw = vk_limits->lineWidthRange[1];
            if (lw < vk_limits->lineWidthRange[0]) lw = vk_limits->lineWidthRange[0];
            if (!g_cur_line_width_valid || g_cur_line_width != lw) {
                if (g_profile) g_emit_calls[EM_LW]++;
                vkCmdSetLineWidth(cb, lw);
                g_cur_line_width = lw;
                g_cur_line_width_valid = 1;
            }
        }
        prof_add(PROF_E_LW, _te);
        _te = prof_start();
        if (g_st.ds.st) {
            uint32_t front = g_st.st_ref[0], back = g_st.st_ref[1];
            if (front == back && (!g_cur_stencil_valid || g_cur_stencil[0] != front || g_cur_stencil[1] != back)) {
                if (g_profile) g_emit_calls[EM_STEN]++;
                vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, front);
            } else if (front != back) {
                if (!g_cur_stencil_valid || g_cur_stencil[0] != front) {
                    if (g_profile) g_emit_calls[EM_STEN]++;
                    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, front);
                }
                if (!g_cur_stencil_valid || g_cur_stencil[1] != back) {
                    if (g_profile) g_emit_calls[EM_STEN]++;
                    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, back);
                }
            }
            g_cur_stencil[0] = front; g_cur_stencil[1] = back; g_cur_stencil_valid = 1;
            uint32_t cf = g_st.st_vmask[0], cb_m = g_st.st_vmask[1];
            uint32_t wf = g_st.st_wmask[0], wb = g_st.st_wmask[1];
            if (!g_cur_st_masks_valid || g_cur_st_cmask[0] != cf || g_cur_st_cmask[1] != cb_m) {
                if (cf == cb_m) { if (g_profile) g_emit_calls[EM_STEN]++; vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, cf); }
                else {
                    if (g_profile) g_emit_calls[EM_STEN]++;
                    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_BIT, cf);
                    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_BACK_BIT, cb_m);
                }
                g_cur_st_cmask[0] = cf; g_cur_st_cmask[1] = cb_m;
            }
            if (!g_cur_st_masks_valid || g_cur_st_wmask[0] != wf || g_cur_st_wmask[1] != wb) {
                if (wf == wb) { if (g_profile) g_emit_calls[EM_STEN]++; vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, wf); }
                else {
                    if (g_profile) g_emit_calls[EM_STEN]++;
                    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_BIT, wf);
                    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_BACK_BIT, wb);
                }
                g_cur_st_wmask[0] = wf; g_cur_st_wmask[1] = wb;
            }
            g_cur_st_masks_valid = 1;
        }
        prof_add(PROF_E_STEN, _te);
        _te = prof_start();
        for (int s = 0; s < 16; ) {
            if (used_stream[s] && (!g_cur_vbuf_valid[s] || g_cur_vbuf[s] != vbufs[s] || g_cur_vbuf_offset[s] != voffsets[s])) {
                int first = s;
                while (s < 16 && used_stream[s] && (!g_cur_vbuf_valid[s] || g_cur_vbuf[s] != vbufs[s] || g_cur_vbuf_offset[s] != voffsets[s])) {
                    g_cur_vbuf[s] = vbufs[s];
                    g_cur_vbuf_offset[s] = voffsets[s];
                    g_cur_vbuf_valid[s] = 1;
                    if (s == g_cur_dummy_stream) g_cur_dummy_stream = -1;
                    s++;
                }
                if (g_profile) g_emit_calls[EM_VBUF]++;
                vkCmdBindVertexBuffers(cb, (uint32_t)first, (uint32_t)(s - first), &vbufs[first], &voffsets[first]);
            } else {
                s++;
            }
        }
        prof_add(PROF_E_VBUF, _te);
        _te = prof_start();
        {
            // The same first-unused-stream choice pvk_pipeline made (see it).
            int dummy_stream = -1, any_unbound = 0;
            uint32_t m = pv->vloc_mask;
            while (m) {
                int loc = __builtin_ctz(m);
                m &= m - 1;
                if (!g_st.attr[loc].fmt) { any_unbound = 1; break; }
            }
            if (any_unbound)
                for (int s = 0; s < 16; s++) if (!used_stream[s]) { dummy_stream = s; break; }
            if (dummy_stream >= 0 && dummy_stream != g_cur_dummy_stream) {
                VkBuffer db = dummy_vbuf();
                if (db) {
                    VkDeviceSize off = 0;
                    if (g_profile) g_emit_calls[EM_DUMMY]++;
                    vkCmdBindVertexBuffers(cb, (uint32_t)dummy_stream, 1, &db, &off);
                    g_cur_dummy_stream = dummy_stream;
                    g_cur_vbuf_valid[dummy_stream] = 0;
                }
            }
        }
        prof_add(PROF_E_DUMMY, _te);
        _te = prof_start();
        atomic_fetch_add_explicit(&g_stat_draws, 1, memory_order_relaxed);
        g_rp.draws++;
        if (draw_indexed) {
            if (has_ib && (!g_cur_ibuf_valid || g_cur_ibuf != ib.buf ||
                           g_cur_ibuf_offset != ib.offset || g_cur_itype != draw_index_type)) {
                if (g_profile) g_emit_calls[EM_IBUF]++;
                vkCmdBindIndexBuffer(cb, ib.buf, ib.offset, draw_index_type);
                g_cur_ibuf = ib.buf;
                g_cur_ibuf_offset = ib.offset;
                g_cur_itype = draw_index_type;
                g_cur_ibuf_valid = 1;
            }
            prof_add(PROF_E_IBUF, _te);
            _te = prof_start();
            if (g_profile) g_emit_calls[EM_DRAW]++;
            uint32_t inst = indexed ? (di->instances ? (uint32_t)di->instances : 1)
                                    : (da->instances ? (uint32_t)da->instances : 1);
            if (expand_prim) {
                vkCmdDrawIndexed(cb, draw_count, inst, 0, draw_vertex_offset,
                                 (uint32_t)(indexed ? di->base_instance : da->base_instance));
            } else vkCmdDrawIndexed(cb, draw_count, inst, 0, draw_vertex_offset, (uint32_t)di->base_instance);
        } else {
            prof_add(PROF_E_IBUF, _te);
            _te = prof_start();
            if (g_profile) g_emit_calls[EM_DRAW]++;
            uint32_t inst = da->instances ? (uint32_t)da->instances : 1;
            vkCmdDraw(cb, draw_count, inst, (uint32_t)da->first, (uint32_t)da->base_instance);
        }
        prof_add(PROF_E_DRAW, _te);
        for (int i = 0; i < ncolor; i++) if (color[i] != VK_FORMAT_UNDEFINED && ((g_st.chmask.mask >> (4 * i)) & 0xf) != 0) {
            // rp_get's subpass-to-external dependency orders every attachment
            // write of this pass before later reads, so when nothing older is
            // unordered this write is already read-ordered: mark it here and
            // the next pass's sample needs no image barrier or pass close.
            uint64_t before = ce[i]->wgen;
            ce[i]->gpu_dirty = 1;
            ce[i]->wgen++;
            if (ce[i]->rgen == before) ce[i]->rgen = ce[i]->wgen;
        }
        if (de_writes) {
            uint64_t before = de->wgen;
            de->gpu_dirty = 1;
            de->wgen++;
            if (de->rgen == before) de->rgen = de->wgen;
        }
        if (sbuf_wrote) g_rp.swrite = 1;
        for (size_t i = 0; i < nimage_uses; i++)
            if (image_uses[i].writable) {
                image_uses[i].texture->gpu_dirty = 1; image_uses[i].texture->wgen++;
                g_rp.swrite = 1;
            }
    }
    prof_add(PROF_EMIT, _temit);
    _te = prof_start();
    texid_probe_run();
    prof_add(PROF_E_PROBE, _te);
    _te = prof_start();
    rp_done(cb);
    prof_add(PROF_E_RPDONE, _te);
    _te = prof_start();
    for (int i = 0; i < ntbuf; i++) sub_free_bv(tbufs[i]);
    for (int i = 0; i < nhb; i++) sub_free_hbuf(&hb[i]);
    for (int i = 0; i < nvb; i++) sub_free_hbuf(&vb[i]);
    if (has_ib) sub_free_hbuf(&ib);
    prof_add(PROF_E_FREE, _te);
    prof_add(PROF_CMD2, _tc);
}

// Large NVN indirect-count batches are CPU-expanded here because this replay
// backend submits each preceding operation synchronously. The count and
// argument reads therefore observe earlier compute writes in command order.
static void nvkd_multi_draw(const p_multi_draw *m) {
    // The count and records may be GPU-written by earlier commands in this
    // submission: wait for them only when the GPU owns those bytes. A list the
    // CPU built (the usual case) is read where it is, without a stall.
    if (m && m->max > 0 && m->cnt && m->ind) {
        uint64_t end = m->ind + (uint64_t)m->max * (uint64_t)(m->stride > 0 ? m->stride : 1);
        if (nvn_range_gpu_written(m->cnt, 4) || nvn_range_gpu_written(m->ind, end - m->ind)) sub_flush();
    }
    if (!m || m->max <= 0 || !m->ind || !m->cnt || m->stride < 0) {
        LOG("[RED] [nvn/vk] invalid NVN multi-draw range");
        return;
    }
    uint32_t count = 0;
    if (!nvn_host_readable(m->cnt, sizeof count)) {
        LOG("[RED] [nvn/vk] multi-draw count at %#llx is not host-readable", (unsigned long long)m->cnt);
        return;
    }
    memcpy(&count, (const void *)(uintptr_t)m->cnt, sizeof count);
    uint32_t n = count < (uint32_t)m->max ? count : (uint32_t)m->max;
    if (m->itype == -1) {
        const size_t arg_size = 4 * sizeof(uint32_t);
        if ((uint64_t)m->stride < arg_size) { LOG("[RED] [nvn/vk] arrays multi-draw stride %lld is smaller than %zu", (long long)m->stride, arg_size); return; }
        for (uint32_t i = 0; i < n; i++) {
            if ((uint64_t)i > (UINT64_MAX - m->ind) / (uint64_t)m->stride) break;
            struct { uint32_t count, instances, first, first_instance; } args;
            uint64_t addr = m->ind + (uint64_t)i * (uint64_t)m->stride;
            if (nvkd_indirect_args(addr, &args, sizeof args) != 0) break;
            if (args.count > INT32_MAX || args.instances > INT32_MAX || args.first > INT32_MAX || args.first_instance > INT32_MAX) {
                LOG("[RED] [nvn/vk] arrays multi-draw argument %u exceeds supported integer range", i); break;
            }
            if (!args.count || !args.instances) continue;
            p_draw d = {m->prim, (int32_t)args.first, (int32_t)args.count, (int32_t)args.instances, (int32_t)args.first_instance, 0, 0, 0, 0};
            if (g_bound_stage[0]) nvkd_draw_common(g_bound_stage, 0, &d, NULL);
        }
    } else {
        const size_t arg_size = 5 * sizeof(uint32_t);
        if (m->itype < NVN_INDEX_TYPE_UNSIGNED_BYTE || m->itype > NVN_INDEX_TYPE_UNSIGNED_INT ||
            (uint64_t)m->stride < arg_size || !m->ibuf) {
            LOG("[RED] [nvn/vk] invalid indexed multi-draw type, stride or index buffer"); return;
        }
        uint64_t index_size = m->itype == NVN_INDEX_TYPE_UNSIGNED_INT ? 4 : m->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 1;
        for (uint32_t i = 0; i < n; i++) {
            if ((uint64_t)i > (UINT64_MAX - m->ind) / (uint64_t)m->stride) break;
            struct { uint32_t count, instances, first_index; int32_t vertex_offset; uint32_t first_instance; } args;
            uint64_t addr = m->ind + (uint64_t)i * (uint64_t)m->stride;
            if (nvkd_indirect_args(addr, &args, sizeof args) != 0) break;
            if (args.count > INT32_MAX || args.instances > INT32_MAX || args.first_index > INT32_MAX || args.first_instance > INT32_MAX ||
                args.first_index > (UINT64_MAX - m->ibuf) / index_size) {
                LOG("[RED] [nvn/vk] indexed multi-draw argument %u exceeds supported range", i); break;
            }
            if (!args.count || !args.instances) continue;
            p_draw_idx d = {m->prim, m->itype, (int32_t)args.count, args.vertex_offset,
                            (int32_t)args.first_instance, (int32_t)args.instances,
                            m->ibuf + (uint64_t)args.first_index * index_size, 0, 0, 0, 0};
            if (g_bound_stage[0]) nvkd_draw_common(g_bound_stage, 1, NULL, &d);
        }
    }
}

// Compute dispatch: a compute pipeline from the program's stage 5, the same
// descriptor mapping as a draw, and a copy-back of the storage buffers the
// shader wrote so the guest sees the results.
typedef struct { hbuf *b; uint64_t addr; size_t size; } ssbo_out;

// Buffer readback can be postponed for ordinary pool storage used only as
// buffers. Texture replay may stage guest storage while recording a draw,
// so keep the immediate path when the writes also name texture bytes.
static int compute_output_hits_texture(uint64_t lo, uint64_t hi) {
    if (!tex_address_maybe_used(lo, hi)) return 0;
    for (int i = 0; i < g_nactive_tex; i++) {
        const tex_range *r = &g_active_range[i];
        if (r->lo < r->hi && r->lo < hi && r->hi > lo) return 1;
    }
    return 0;
}

static int compute_defer_outputs(const ssbo_out *outputs, int count) {
    if ((size_t)count > sizeof g_compute_writes / sizeof *g_compute_writes - g_compute_write_count ||
        g_npost || nvn_sparse_gen()) return 0;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (int i = 0; i < count; i++) {
        const ssbo_out *out = &outputs[i];
        if (out->addr > UINT64_MAX - out->size || !mtl_addr_known(out->addr, out->size)) return 0;
        for (int j = 0; j < i; j++) {
            const ssbo_out *previous = &outputs[j];
            if (previous->addr < out->addr + out->size && out->addr < previous->addr + previous->size) return 0;
        }
        if (out->addr < lo) lo = out->addr;
        if (out->addr + out->size > hi) hi = out->addr + out->size;
    }
    mu_lock();
    uint64_t generation = atomic_load(&g_tex_generation);
    if (((g_compute_write_count || g_submitted_compute_batches) &&
         g_compute_tex_generation != generation) || compute_output_hits_texture(lo, hi)) {
        mu_unlock();
        return 0;
    }
    g_compute_tex_generation = generation;
    mu_unlock();
    for (int i = 0; i < count; i++) {
        const ssbo_out *out = &outputs[i];
        g_compute_writes[g_compute_write_count++] = (compute_write){
            out->addr, out->size, out->b->buf, out->b->map,
        };
    }
    if (lo < g_compute_write_lo) g_compute_write_lo = lo;
    if (hi > g_compute_write_hi) g_compute_write_hi = hi;
    compute_writes_changed();
    return 1;
}

#include "nvn_upscaler.inc"

static void nvkd_dispatch(const p_dispatch *d) {
    if (++g_draw_use_epoch == 0) g_draw_use_epoch = 1;
    const VkPhysicalDeviceLimits *const vk_limits = &g_vk.caps.props.limits;
    const VkDeviceSize min_ssbo_align = vk_limits->minStorageBufferOffsetAlignment;
    uint64_t _td0 = prof_start();
    staging_cache_clear();
    if ((g_compute_write_count || g_submitted_compute_batches || g_sample_reports_pending) &&
        (compute_texture_ranges_changed() || compute_bindings_overlap(5, 6) ||
        compute_write_overlaps(d->ind, 3 * sizeof(uint32_t)))) sub_flush();
    nvkd_rp_close(RP_CLOSE_DISPATCH);   // these record outside a render pass
    if (g_profile) g_prof_disp_chk += nx_monotonic_ns() - _td0;
    if (g_profile) g_sub_dispatches++;
    prog_vk *pv = pvk_get_stages(g_bound_stage, 0x20u);   // the compute stage alone
    if (!pv) return;
    if (!pv->have[5]) { warn_once(&g_dispatch_warned, "NVN compute dispatch replay"); return; }
    uint32_t groups[3];
    if (d->ind) {
        if (d->ind & 3) { LOG("[RED] [nvn/vk] indirect compute argument address %#llx is not 4-byte aligned", (unsigned long long)d->ind); return; }
        if (!nvn_host_readable(d->ind, sizeof groups)) {
            LOG("[RED] [nvn/vk] indirect compute arguments at %#llx are not host-readable", (unsigned long long)d->ind); return;
        }
        // Previous replay operations submit and wait before returning, and
        // storage-buffer writes are copied back before the next command. Read
        // the three guest counts here so this indirect dispatch stays in
        // command-stream order and preserves its group counts in driver state.
        memcpy(groups, (const void *)(uintptr_t)d->ind, sizeof groups);
    } else {
        if (d->x < 0 || d->y < 0 || d->z < 0) {
            LOG("[RED] [nvn/vk] negative compute group count %d %d %d", d->x, d->y, d->z); return;
        }
        groups[0] = (uint32_t)d->x; groups[1] = (uint32_t)d->y; groups[2] = (uint32_t)d->z;
    }
    for (int i = 0; i < 3; i++) if (groups[i] > vk_limits->maxComputeWorkGroupCount[i]) {
        LOG("[RED] [nvn/vk] compute group count %u on axis %d exceeds device limit %u", groups[i], i,
            vk_limits->maxComputeWorkGroupCount[i]); return;
    }
    g_st.dispatch[0] = groups[0]; g_st.dispatch[1] = groups[1]; g_st.dispatch[2] = groups[2];
    if (!groups[0] || !groups[1] || !groups[2]) return;
    if (nvn_up_active() && nvn_upscaler_dispatch(&pv->sh[5], d)) return;
    if (!pv->cpipe) {
        VkComputePipelineCreateInfo ci = {0};
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = pv->mod[5];
        ci.stage.pName = pv->sh[5].entry;
        ci.layout = pv->pl;
        uint64_t _pipe_t0 = nx_monotonic_ns();
        if (vkCreateComputePipelines(g_vk.device, g_vk.pipeline_cache, 1, &ci, NULL, &pv->cpipe) != VK_SUCCESS) {
            LOG("[RED] [nvn/vk] compute pipeline creation failed for program %llu", (unsigned long long)pv->serial);
            pv->cpipe = VK_NULL_HANDLE; return;
        }
        pipe_created_ns(_pipe_t0);
        g_pipeline_dirty = 1;
    }
    nvn_shader *sh = &pv->sh[5];
    uint32_t desc_total = 0;
    for (int k = 0; k < sh->ndesc; k++) desc_total += sh->desc[k].count ? sh->desc[k].count : 1;
    size_t write_slots = sh->ndesc ? (size_t)sh->ndesc : 1;
    uint64_t _td_alloc = prof_start();
    VkDescriptorPool pool = batch_desc_pool();
    if (!pool) return;
    VkDescriptorSetAllocateInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &pv->setl;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(g_vk.device, &ai, &set) != VK_SUCCESS) return;
    VkCommandBuffer cb = rp_cb();
    if (!cb) return;
    // Grow-only scratch, as on the draw path: seven calloc/free pairs per
    // dispatch were part of the frame's CPU. vkUpdateDescriptorSets copies
    // the writes before the dispatch is recorded, and sub_free_hbuf copies
    // the upload block out of each hbuf, so nothing keeps these pointers.
    static void *scr_wr, *scr_bvs, *scr_hb, *scr_tbufs, *scr_bi, *scr_ii, *scr_images;
    static size_t cap_wr, cap_bvs, cap_hb, cap_tbufs, cap_bi, cap_ii, cap_images;
    size_t info_slots = desc_total ? desc_total : 1;
    #define DSCRACTH(var, cap, type, n) ((cap) >= (size_t)(n) ? (type *)(var) : ((void)((var) = realloc((var), ((cap) = (n)) * sizeof(type))), (type *)(var)))
    VkWriteDescriptorSet *wr = DSCRACTH(scr_wr, cap_wr, VkWriteDescriptorSet, write_slots);
    VkBufferView *bvs = DSCRACTH(scr_bvs, cap_bvs, VkBufferView, write_slots);
    hbuf *hb = DSCRACTH(scr_hb, cap_hb, hbuf, write_slots);
    VkBufferView *tbufs = DSCRACTH(scr_tbufs, cap_tbufs, VkBufferView, write_slots);
    VkDescriptorBufferInfo *bi = DSCRACTH(scr_bi, cap_bi, VkDescriptorBufferInfo, info_slots);
    VkDescriptorImageInfo *ii = DSCRACTH(scr_ii, cap_ii, VkDescriptorImageInfo, info_slots);
    nvn_image_use *images = DSCRACTH(scr_images, cap_images, nvn_image_use, info_slots);
    #undef DSCRACTH
    if (g_profile) g_prof_disp_alloc += nx_monotonic_ns() - _td_alloc;
    if (!wr || !bvs || !hb || !tbufs || !bi || !ii || !images) {
        rp_done(cb); return;
    }
    memset(wr, 0, write_slots * sizeof *wr);
    memset(hb, 0, write_slots * sizeof *hb);
    memset(tbufs, 0, write_slots * sizeof *tbufs);
    int ntbuf = 0;
    int nhb = 0, nw = 0, ok = 1, gmem_log_bound = 0; size_t buffer_info_at = 0, image_info_at = 0;
    ssbo_out outs[64]; int nout = 0;
    size_t nimg = 0;
    uint64_t _td_desc = prof_start();
    for (int k = 0; k < sh->ndesc && ok; k++) {
        nvn_desc_bind *db = &sh->desc[k];
        const nvn_refl_bind *r = db->refl >= 0 ? &sh->rb[db->refl] : NULL;
        VkBuffer buf = VK_NULL_HANDLE; VkDeviceSize offset = 0, range = VK_WHOLE_SIZE; VkImageView iv = VK_NULL_HANDLE; VkSampler sm = VK_NULL_HANDLE;
        int first_hbuf = nhb;
        int support = r ? !strcmp(r->kind, DMSH_KIND_SUPPORT) : !strcmp(db->name, "support_buffer");
        if (!r && !support) { LOG("[RED] [nvn/vk] compute binding %u (%s) has no reflection entry", db->binding, db->name); ok = 0; break; }
        if (support) {
            if (db->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || db->count > 1) {
                LOG("[RED] [nvn/vk] compute support buffer binding %u is not a single uniform buffer", db->binding); ok = 0; break;
            }
            buf = nvn_support_buffer(); range = 65536;
            if (!buf || add_write(wr, bi, ii, bvs, &nw, (int)write_slots, desc_total, set, db, &buffer_info_at, &image_info_at,
                                  buf, 0, range, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL) != 0) { ok = 0; break; }
            continue;
        }
        if (db->count > 1) {
            if (nw >= (int)write_slots) { LOG("[RED] [nvn/vk] descriptor write storage exhausted (%zu entries)", write_slots); ok = 0; break; }
            VkDescriptorImageInfo *array = &ii[image_info_at];
            for (uint32_t e = 0; e < db->count; e++) {
                tex_ent *te = NULL;
                if (nvn_direct_array_image(cb, 5, r, db, e, &array[e], &te, NULL) != 0) {
                    LOG("[RED] [nvn/vk] compute binding %u array kind '%s' is not a fixed direct texture/sampler array", db->binding, r->kind);
                    ok = 0; break;
                }
                if (te && nvn_image_use_add(images, &nimg, desc_total, te,
                                            db->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) != 0) {
                    LOG("[RED] [nvn/vk] compute image tracking capacity %u exceeded", desc_total);
                    ok = 0; break;
                }
            }
            if (!ok) break;
            if (add_write(wr, bi, ii, bvs, &nw, (int)write_slots, desc_total, set, db, &buffer_info_at, &image_info_at, buf, 0, range, iv, sm, VK_NULL_HANDLE, array) != 0) { ok = 0; break; }
            continue;
        }
        const char *kind = r->kind;
        if (!strcmp(kind, DMSH_KIND_C1)) {
            uint8_t zero[16] = {0};
            hbuf *b = &hb[nhb];
            if (hbuf_make(b, sh->c1_len ? sh->c1 : zero, sh->c1_len ? sh->c1_len : 16) != 0) { ok = 0; break; }
            nhb++; buf = b->buf;
        } else if (!strcmp(kind, DMSH_KIND_DRVCB)) {
            hbuf *b = &hb[nhb];
            if (hbuf_make(b, NULL, DMSH_DRV_SIZE) != 0) { ok = 0; break; }
            drv_fill(b->map, r->bank, 5, sh->key);
            nhb++; buf = b->buf;
        } else if (!strcmp(kind, DMSH_KIND_CBUF)) {
            int slot = r->reg;
            uint8_t zero[16] = {0};
            const void *src = (slot >= 0 && slot < 16 && g_st.ubo[5][slot].addr) ? (const void *)(uintptr_t)g_st.ubo[5][slot].addr : zero;
            size_t n = (slot >= 0 && slot < 16 && g_st.ubo[5][slot].size > 16) ? (size_t)g_st.ubo[5][slot].size : 16;
            hbuf *b = &hb[nhb];
            if (hbuf_make(b, src, n) != 0) { ok = 0; break; }
            nhb++; buf = b->buf;
        } else if (!strcmp(kind, DMSH_KIND_UBO_PTR)) {
            // The compute stage reads a uniform slot through its device pointer
            // (Maxwell's c0 address table): the shader's binding is that buffer.
            int slot = r->reg;
            if (slot < 0 || slot >= 16 || !g_st.ubo[5][slot].addr) { ok = 0; break; }
            size_t n = (size_t)(g_st.ubo[5][slot].size ? g_st.ubo[5][slot].size : 16);
            hbuf *b = &hb[nhb];
            if (hbuf_make(b, (const void *)(uintptr_t)g_st.ubo[5][slot].addr, n) != 0) { ok = 0; break; }
            nhb++; buf = b->buf;
        } else if (!strcmp(kind, DMSH_KIND_SBUF)) {
            int slot = r->reg;
            if (slot < 0 || slot >= 16 || !g_st.ssbo[5][slot].addr) { ok = 0; break; }
            size_t n = (size_t)g_st.ssbo[5][slot].size;
            if (g_draw_at_enabled && g_draw_at == g_present_count)
                LOG("[nvn/vk] compute %s storage slot %d %#llx+%zu %s", sh->key, slot,
                    (unsigned long long)g_st.ssbo[5][slot].addr, n, r->rw ? "write" : "read");
            uint64_t saddr = g_st.ssbo[5][slot].addr;
            VkDeviceSize salign = min_ssbo_align;
            if (!r->rw && n > 0 && salign && (saddr & (salign - 1)) == 0 &&
                !ub_dyn_overlaps(saddr, n) && !compute_write_overlaps(saddr, n) &&
                placed_pool_find(saddr, n, &buf, &offset)) {
                range = n;
            } else {
                hbuf *b = &hb[nhb];
                if (hbuf_make(b, (const void *)(uintptr_t)saddr, n) != 0) { ok = 0; break; }
                nhb++; buf = b->buf;
                if (r->rw && n) {
                    if (nout >= (int)(sizeof outs / sizeof *outs)) {
                        LOG("[RED] [nvn/vk] compute storage-buffer copyback capacity exceeded");
                        ok = 0; break;
                    }
                    outs[nout++] = (ssbo_out){b, saddr, n};
                }
            }
        } else if (!strcmp(kind, DMSH_KIND_SBUF_PUSH) || !strcmp(kind, DMSH_KIND_SBUF_UBO)) {
            uint64_t saddr = 0, ssize = 0;
            if (!strcmp(kind, DMSH_KIND_SBUF_PUSH)) {
                if (r->off >= 0 && (size_t)r->off + 8 <= sizeof g_st.push[1]) {
                    memcpy(&saddr, g_st.push[1] + r->off, 8);
                    if ((size_t)r->off + 12 <= sizeof g_st.push[1]) {
                        uint32_t sz32 = 0; memcpy(&sz32, g_st.push[1] + r->off + 8, 4);
                        ssize = sz32;
                    }
                }
            } else {
                int slot = r->reg;
                if (slot >= 0 && slot < 16 && g_st.ubo[5][slot].addr && r->off >= 0 &&
                    (uint64_t)r->off + 8 <= g_st.ubo[5][slot].size) {
                    memcpy(&saddr, (const uint8_t *)(uintptr_t)g_st.ubo[5][slot].addr + r->off, 8);
                    if ((uint64_t)r->off + 12 <= g_st.ubo[5][slot].size) {
                        uint32_t sz32 = 0; memcpy(&sz32, (const uint8_t *)(uintptr_t)g_st.ubo[5][slot].addr + r->off + 8, 4);
                        ssize = sz32;
                    }
                }
            }
            if (!saddr) {
                uint8_t zero[16] = {0}; hbuf *b = &hb[nhb];
                if (hbuf_make(b, zero, 16) != 0) { ok = 0; break; }
                nhb++; buf = b->buf;
            } else {
                VkDeviceSize salign = min_ssbo_align;
                uint64_t bind_sz = ssize ? ssize : 65536;
                if (salign && (saddr & (salign - 1)) == 0 && placed_pool_find(saddr, bind_sz, &buf, &offset)) {
                    range = ssize ? ssize : VK_WHOLE_SIZE;
                    if (r->rw) gmem_log_bound = 1; // ensure compute-to-graphics/host visibility barrier
                } else {
                    hbuf *b = &hb[nhb];
                    if (hbuf_make(b, (const void *)(uintptr_t)saddr, (size_t)bind_sz) != 0) { ok = 0; break; }
                    nhb++; buf = b->buf;
                    if (r->rw) {
                        if (nout >= (int)(sizeof outs / sizeof *outs)) { ok = 0; break; }
                        outs[nout++] = (ssbo_out){b, saddr, (size_t)bind_sz};
                    }
                }
            }
        } else if (!strcmp(kind, DMSH_KIND_CBSIZE)) {
            uint32_t sz[DMSH_CBSIZE_SLOTS] = {0};
            for (int q = 0; q < DMSH_CBSIZE_SLOTS; q++) {
                uint32_t s = (uint32_t)g_st.ubo[5][q].size;
                sz[q] = s ? ((s + 0xffu) & ~0xffu) : 0;
            }
            hbuf *b = &hb[nhb];
            if (hbuf_make(b, sz, sizeof sz) != 0) { ok = 0; break; }
            nhb++; buf = b->buf;
        } else if (!strcmp(kind, DMSH_KIND_SBLEN)) {
            uint32_t sz[DMSH_SBLEN_SLOTS * 2] = {0};
            for (int q = 0; q < DMSH_SBLEN_SLOTS && q < 16; q++) { sz[2*q] = (uint32_t)(g_st.ssbo[5][q].size / 4); sz[2*q+1] = sz[2*q]; }
            hbuf *b = &hb[nhb];
            if (hbuf_make(b, sz, sizeof sz) != 0) { ok = 0; break; }
            nhb++; buf = b->buf;
        } else if (!strcmp(kind, DMSH_KIND_GMEM_MAP) || !strcmp(kind, DMSH_KIND_GMEM_LOG)) {
            int is_map = !strcmp(kind, DMSH_KIND_GMEM_MAP);
            if (!is_map) gmem_log_bound = 1;
            buf = gmem_bind_buffer(is_map, 1, &ok);
            if (!ok) break;
        } else if (!strcmp(kind, DMSH_KIND_TBIAS) || !strcmp(kind, DMSH_KIND_SUPPORT) || !strcmp(kind, DMSH_KIND_BORDER) || !strcmp(kind, DMSH_KIND_GEOMETRY)) {
            uint8_t zero[2048] = {0};
            hbuf *b = &hb[nhb];
            if (hbuf_make(b, zero, sizeof zero) != 0) { ok = 0; break; }
            nhb++; buf = b->buf;
        } else if (!strcmp(kind, DMSH_KIND_TBUF)) {
            uint64_t h = (r->reg >= 0 && r->reg < 256) ? g_st.tex[5][r->reg] : 0;
            if (!h) { ok = 0; break; }
            int tid = (int)(h & 0xfffff) + g_st.tex_base;
            tex_id_ent *ti = tid_find(tid);
            if (!ti) { LOG("[RED] [nvn/vk] compute buffer texture id %d is not registered", tid); ok = 0; break; }
            size_t bpp = 0; VkFormat tf = VK_FORMAT_UNDEFINED;
            if (copy_format(&ti->t, &tf, &bpp) != 0) { ok = 0; break; }
            size_t bytes = (size_t)ti->t.d.width * bpp;
            hbuf *b = &hb[nhb];
            if (hbuf_make(b, ti->t.mem, bytes) != 0) { ok = 0; break; }
            nhb++; buf = b->buf;
            VkBufferViewCreateInfo bvi = {0};
            bvi.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
            bvi.buffer = b->buf; bvi.format = tf; bvi.offset = 0; bvi.range = bytes;
            VkBufferView tv = VK_NULL_HANDLE;
            if (vkCreateBufferView(g_vk.device, &bvi, NULL, &tv) != VK_SUCCESS) { ok = 0; break; }
            if (ntbuf < (int)write_slots) tbufs[ntbuf++] = tv; else { sub_free_bv(tv); ok = 0; break; }
        } else if (!strcmp(kind, DMSH_KIND_IMG_UBO)) {
            uint32_t h = 0;
            if (ubo_handle(5, r->reg, r->off, &h) != 0) { LOG("[RED] [nvn/vk] compute bindless image handle at c[%d]+%#x is not in a bound uniform buffer", r->reg, r->off); ok = 0; break; }
            int tid = (int)(h & 0xfffff) + g_st.tex_base;
            img_id_ent *im = imgid_find(tid);
            if (!im) { LOG("[RED] [nvn/vk] compute bindless image id %d is not registered", tid); ok = 0; break; }
            tex_ent *te = tex_ensure(&im->t);
            if (!te) { ok = 0; break; }
            defer_flush_for(te);
            if (tex_stale(te, &im->t)) upload_guest_texture(&im->t, te);
            iv = te->view;
            if (nvn_image_use_add(images, &nimg, desc_total, te,
                                  db->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) != 0) { ok = 0; break; }
        } else if (!strcmp(kind, DMSH_KIND_TBUF_UBO)) {
            uint32_t h = 0;
            if (ubo_handle(5, r->reg, r->off, &h) != 0) { LOG("[RED] [nvn/vk] compute bindless buffer texture handle at c[%d]+%#x is not in a bound uniform buffer", r->reg, r->off); ok = 0; break; }
            int tid = (int)(h & 0xfffff) + g_st.tex_base;
            tex_id_ent *ti = tid_find(tid);
            if (!ti) { LOG("[RED] [nvn/vk] compute bindless buffer texture id %d is not registered", tid); ok = 0; break; }
            size_t bpp = 0; VkFormat tf = VK_FORMAT_UNDEFINED;
            if (copy_format(&ti->t, &tf, &bpp) != 0) { ok = 0; break; }
            size_t bytes = (size_t)ti->t.d.width * bpp;
            hbuf *b = &hb[nhb];
            if (hbuf_make(b, ti->t.mem, bytes) != 0) { ok = 0; break; }
            nhb++; buf = b->buf;
            VkBufferViewCreateInfo bvi = {0};
            bvi.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
            bvi.buffer = b->buf; bvi.format = tf; bvi.offset = 0; bvi.range = bytes;
            VkBufferView tv = VK_NULL_HANDLE;
            if (vkCreateBufferView(g_vk.device, &bvi, NULL, &tv) != VK_SUCCESS) { ok = 0; break; }
            if (ntbuf < (int)write_slots) tbufs[ntbuf++] = tv; else { sub_free_bv(tv); ok = 0; break; }
        } else if (!strcmp(kind, DMSH_KIND_TEX_UBO)) {
            uint32_t h = 0;
            if (ubo_handle(5, r->reg, r->off, &h) != 0) { LOG("[RED] [nvn/vk] compute bindless texture handle at c[%d]+%#x is not in a bound uniform buffer", r->reg, r->off); ok = 0; break; }
            int tid = (int)(h & 0xfffff) + g_st.tex_base;
            if (db->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
                int sid = (int)(h >> 20) + g_st.samp_base;
                if (r->sreg != -1 && bindless_sampler(5, r->sreg, r->soff, &sid) != 0) {
                    LOG("[RED] [nvn/vk] compute bindless sampler beside texture id %d is not readable", tid);
                    ok = 0; break;
                }
                sm = sampler_get_for(sid, db);
            }
            tex_ent *te = texid_image(tid, db->view_type, &iv, NULL, NULL);
            if (!te) { LOG("[RED] [nvn/vk] compute bindless texture id %d is not registered", tid); ok = 0; break; }
            iv = dref_view_for(cb, te, db, db->view_type, iv, 0);
            if (nvn_image_use_add(images, &nimg, desc_total, te, 0) != 0) { ok = 0; break; }
        } else if (!strcmp(kind, DMSH_KIND_SAMP_UBO)) {
            uint32_t h = 0;
            if (ubo_handle(5, r->reg, r->off, &h) != 0) { LOG("[RED] [nvn/vk] compute bindless sampler handle at c[%d]+%#x is not in a bound uniform buffer", r->reg, r->off); ok = 0; break; }
            int sid = r->raw_id ? (int)h : (int)(h & 0xfffff) + g_st.samp_base;
            sm = sampler_get_for(sid, db);
        } else if (!strcmp(kind, DMSH_KIND_TEX) || !strcmp(kind, DMSH_KIND_SAMP_TEX)) {
            uint64_t h = (r->reg >= 0 && r->reg < 256) ? g_st.tex[5][r->reg] : 0;
            if (h) {
                int sid = (int)(h >> 20) + ((h >> 20) ? (r->reg >= NVN_SEPTEX_SLOT0 ? 0 : g_st.samp_base) : 0);
                if (db->type == VK_DESCRIPTOR_TYPE_SAMPLER || db->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
                    sm = sampler_get_for(sid, db);
                if (db->type != VK_DESCRIPTOR_TYPE_SAMPLER) {
                    int tid = (int)(h & 0xfffff) + g_st.tex_base;
                    tex_ent *te = texid_image(tid, db->view_type, &iv, NULL, NULL);
                    if (!te) { LOG("[RED] [nvn/vk] compute texture id %d is not registered", tid); ok = 0; break; }
                    iv = dref_view_for(cb, te, db, db->view_type, iv, 0);
                    if (nvn_image_use_add(images, &nimg, desc_total, te,
                                          db->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) != 0) {
                        LOG("[RED] [nvn/vk] compute image tracking capacity %u exceeded", desc_total);
                        ok = 0; break;
                    }
                }
            }
        } else if (!strcmp(kind, DMSH_KIND_SAMP)) {
            uint64_t h = (r->reg >= 0 && r->reg < 128) ? g_st.samp[5][r->reg] : 0;
            sm = sampler_get_for((int)(h & 0xfffff) + g_st.samp_base, db);
        } else if (!strcmp(kind, DMSH_KIND_IMG)) {
            uint64_t h = (r->reg >= 0 && r->reg < 32) ? g_st.img[5][r->reg] : 0;
            if (!h) { ok = 0; break; }
            img_id_ent *im = imgid_find((int)(h & 0xfffff) + g_st.tex_base);
            if (!im) { ok = 0; break; }
            tex_ent *te = tex_ensure(&im->t);
            if (!te) { ok = 0; break; }
            defer_flush_for(te);
            if (tex_stale(te, &im->t)) upload_guest_texture(&im->t, te);
            iv = te->view;
            if (nvn_image_use_add(images, &nimg, desc_total, te,
                                  db->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) != 0) {
                LOG("[RED] [nvn/vk] compute image tracking capacity %u exceeded", desc_total);
                ok = 0; break;
            }
        } else if (!strcmp(kind, DMSH_KIND_SAMP_ID)) {
            sm = sampler_get_for(r->reg, db);
        } else {
            LOG("[RED] [nvn/vk] compute binding kind '%s' is not replayed yet", kind);
            ok = 0; break;
        }
        if ((db->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || db->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) &&
            range == VK_WHOLE_SIZE && nhb > first_hbuf) {
            range = hb[first_hbuf].size;
            if (range > vk_limits->maxUniformBufferRange) {
                LOG("[RED] [nvn/vk] compute uniform binding %u exceeds maxUniformBufferRange", db->binding);
                ok = 0;
                break;
            }
        }
        VkBufferView tv = (ntbuf && (!strcmp(kind, DMSH_KIND_TBUF) || !strcmp(kind, DMSH_KIND_TBUF_UBO))) ? tbufs[ntbuf - 1] : VK_NULL_HANDLE;
        if (add_write(wr, bi, ii, bvs, &nw, (int)write_slots, desc_total, set, db, &buffer_info_at, &image_info_at, buf, offset, range, iv, sm, tv, NULL) != 0) { ok = 0; break; }
    }
    if (ok) for (size_t i = 0; i < nimg; i++)
        nvn_image_shader_barrier(cb, images[i].texture, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    if (g_profile) g_prof_disp_desc += nx_monotonic_ns() - _td_desc;
    if (ok && nw && g_debug) {
        for (int q = 0; q < nw; q++)
            LOG("[nvn/vk] desc %d: set %p binding %u type %d count %u img %p buf %p tbuf %p", q, (void *)wr[q].dstSet, wr[q].dstBinding,
                (int)wr[q].descriptorType, wr[q].descriptorCount, (void *)(wr[q].pImageInfo ? wr[q].pImageInfo->imageView : NULL),
                (void *)(wr[q].pBufferInfo ? wr[q].pBufferInfo->buffer : NULL), (void *)wr[q].pTexelBufferView);
    }
    if (ok && nw) vkUpdateDescriptorSets(g_vk.device, (uint32_t)nw, wr, 0, NULL);
    if (ok && g_draw_at_enabled && g_draw_at == g_present_count) {
        LOG("[nvn/vk] dispatch %s groups %u %u %u images:", sh->key, groups[0], groups[1], groups[2]);
        for (size_t i = 0; i < nimg; i++) {
            tex_ent *te = images[i].texture;
            LOG("[nvn/vk] dispatch image serial %llx %ux%u fmt %#x writable %d", (unsigned long long)te->serial,
                te->t.d.width, te->t.d.height, te->t.d.format, images[i].writable);
        }
    }
    if (ok) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pv->cpipe);
        if (nw) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pv->pl, 0, 1, &set, 0, NULL);
        if (sh->push_size) { vkCmdPushConstants(cb, pv->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 256, g_st.push[1]); g_cur_push_pl = VK_NULL_HANDLE; }
        vkCmdDispatch(cb, groups[0], groups[1], groups[2]);
        if (g_debug) LOG("[nvn/vk] %sdispatch %u %u %u, program %llu",
            d->ind ? "indirect " : "", groups[0], groups[1], groups[2], (unsigned long long)pv->serial);
    }
    rp_done(cb);
    uint64_t _td_out = prof_start();
    if (ok && (nout || gmem_log_bound)) {
        if (g_profile && nout) {
            g_compute_readbacks++;
            for (int i = 0; i < nout; i++) g_compute_readback_bytes += outs[i].size;
        }
        int deferred = nout ? compute_defer_outputs(outs, nout) : 1;
        VkMemoryBarrier barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        };
        VkPipelineStageFlags dst_stages = VK_PIPELINE_STAGE_HOST_BIT;
        if (deferred) {
            if (g_profile && nout) g_compute_deferred++;
            barrier.dstAccessMask |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
            dst_stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
        }
        if (gmem_log_bound) {
            barrier.dstAccessMask |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                     VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
            dst_stages |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                          VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dst_stages,
                             0, 1, &barrier, 0, NULL, 0, NULL);
        if (nout && !deferred && sub_flush() == 0) {
            for (int i = 0; i < nout; i++)
                memcpy((void *)(uintptr_t)outs[i].addr, outs[i].b->map, outs[i].size);
        }
    }
    if (ok) for (size_t i = 0; i < nimg; i++)
        if (images[i].writable) {
            images[i].texture->gpu_dirty = 1; images[i].texture->wgen++;
        }
    for (int i = 0; i < ntbuf; i++) sub_free_bv(tbufs[i]);
    for (int i = 0; i < nhb; i++) sub_free_hbuf(&hb[i]);
    if (g_profile) g_prof_disp_out += nx_monotonic_ns() - _td_out;
}

// ---------------------------------------------------------------------------
// Texture copies (buffer→texture, texture→buffer, texture→texture)
// ---------------------------------------------------------------------------
// The texture's Vulkan format with its texel block size and extent. A 1x1
// block is an ordinary texel; a larger one is a block-compressed format, whose
// transfers are counted in whole blocks.
static int copy_format_blocks(const tex_t *t, VkFormat *vf, size_t *bpp,
                              uint32_t *block_w, uint32_t *block_h) {
    int bw = 0, bh = 0, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (bpb <= 0 || bw <= 0 || bh <= 0) return -1;
    *vf = vkfmt(t->d.format);
    if (*vf == VK_FORMAT_UNDEFINED) return -1;
    *bpp = (size_t)bpb;
    if (block_w) *block_w = (uint32_t)bw;
    if (block_h) *block_h = (uint32_t)bh;
    return 0;
}
// Only the blit path needs plain texels: Vulkan blits cannot express a
// block-compressed format change, scaling or mirroring here.
static int copy_format(const tex_t *t, VkFormat *vf, size_t *bpp) {
    uint32_t bw = 0, bh = 0;
    if (copy_format_blocks(t, vf, bpp, &bw, &bh) != 0 || bw != 1 || bh != 1) return -1;
    return 0;
}
// Vulkan blits convert normalized / floating color formats through float and
// allow integer conversion only when both sides have the same signedness.
// Depth/stencil and block-compressed copies use separate semantics.
static int nvn_copy_numeric_class(int f) {
    switch (f) {
    case NVN_FORMAT_R8UI: case NVN_FORMAT_R16UI: case NVN_FORMAT_R32UI:
    case NVN_FORMAT_RG8UI: case NVN_FORMAT_RG16UI: case NVN_FORMAT_RG32UI:
    case NVN_FORMAT_RGB8UI: case NVN_FORMAT_RGB16UI: case NVN_FORMAT_RGB32UI:
    case NVN_FORMAT_RGBA8UI: case NVN_FORMAT_RGBA16UI: case NVN_FORMAT_RGBA32UI:
    case NVN_FORMAT_RGB10A2UI: case NVN_FORMAT_RGBX8UI: case NVN_FORMAT_RGBX16UI:
    case NVN_FORMAT_RGBX32UI: return 2;
    case NVN_FORMAT_R8I: case NVN_FORMAT_R16I: case NVN_FORMAT_R32I:
    case NVN_FORMAT_RG8I: case NVN_FORMAT_RG16I: case NVN_FORMAT_RG32I:
    case NVN_FORMAT_RGB8I: case NVN_FORMAT_RGB16I: case NVN_FORMAT_RGB32I:
    case NVN_FORMAT_RGBA8I: case NVN_FORMAT_RGBA16I: case NVN_FORMAT_RGBA32I:
    case NVN_FORMAT_RGB10A2I: case NVN_FORMAT_RGBX8I: case NVN_FORMAT_RGBX16I:
    case NVN_FORMAT_RGBX32I: return 3;
    case NVN_FORMAT_STENCIL8: case NVN_FORMAT_DEPTH16: case NVN_FORMAT_DEPTH24:
    case NVN_FORMAT_DEPTH32F: case NVN_FORMAT_DEPTH24_STENCIL8:
    case NVN_FORMAT_DEPTH32F_STENCIL8: return 0;
    default: return 1;
    }
}
static void copy_transition(VkCommandBuffer cb, tex_ent *e, VkImageLayout to, VkPipelineStageFlags stage, VkAccessFlags access) {
    nvkd_rp_close(RP_CLOSE_COPY);  // Transfer commands and their image barriers run outside the pass.
    VkImageMemoryBarrier b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = e->layout; b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = e->img; b.subresourceRange = tex_subresources(e);
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = access;
    tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, stage, e, &b);
    e->layout = to;
}

// Record a deferred clear now, in stream order, on the current command
// buffer. Bookkeeping (gpu_dirty/wgen) already happened at push time.
static void defer_flush_one(int i) {
    defer_ent d = g_defer_ents[i];
    g_defer_ents[i] = g_defer_ents[--g_defer_n];
    // tex_ensure resolves storage aliases to the owner entry, whose serial
    // is the identity pushed (ent serials are the owning tex_t serials).
    tex_ent *e = tex_ensure(&d.guest);
    if (!e || e->serial != d.serial) { g_def_dropped++; return; }
    VkCommandBuffer cb = rp_cb();
    if (!cb) return;
    VkImageSubresourceRange range = {d.aspects, d.mip, 1, d.base_layer, d.layers};
    copy_transition(cb, e, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (d.is_depth) vkCmdClearDepthStencilImage(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &d.value.depthStencil, 1, &range);
    else vkCmdClearColorImage(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &d.value.color, 1, &range);
    copy_transition(cb, e, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    rp_done(cb);
    g_def_flushed++;
}
static void defer_flush_for(const tex_ent *e) {
    if (!e) return;
    for (int i = g_defer_n - 1; i >= 0; i--)
        if (g_defer_ents[i].serial == e->serial) defer_flush_one(i);
}
static void defer_flush_for_guest(const tex_t *guest) {
    if (!guest) return;
    tex_ent *e = tex_ensure((tex_t *)guest);
    for (;;) {
        int found = -1;
        for (int i = g_defer_n - 1; i >= 0; i--)
            if (g_defer_ents[i].guest_serial == guest->serial || (e && g_defer_ents[i].serial == e->serial)) { found = i; break; }
        if (found < 0) return;
        defer_flush_one(found);
    }
}
static void defer_flush_all(void) {
    while (g_defer_n) defer_flush_one(g_defer_n - 1);
}

typedef struct {
    VkImageSubresourceLayers subresource;
    VkOffset3D offset;
    VkExtent3D extent;            // in texels
    uint32_t slices, rows;        // stage rows: texel rows, or blocks of a compressed format
    size_t row_bytes, tight_image_bytes, staging_bytes;
} nvn_copy_region;

static int nvn_copy_view_compatible(const tex_t *t, const view_t *view) {
    if (!view) return 1;
    // Transfer commands use the image's storage format and texture target;
    // they do not operate through a VkImageView. Reject reinterpretations
    // until NVN's view-format copy rules are implemented explicitly.
    if (view->set_format && view->format != t->d.format) return 0;
    if (view->set_target && view->target != t->d.target) return 0;
    return 1;
}

static int nvn_copy_region_make(const tex_t *t, tex_ent *e, const view_t *view,
                                const NVNcopyRegion *r, size_t bpp,
                                nvn_copy_region *out) {
    if (!t || !e || !r || !out || !bpp || e->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        r->xoffset < 0 || r->yoffset < 0 || r->zoffset < 0) return -1;
    uint32_t level = view && view->set_levels ? view->base_level : 0;
    uint32_t nlevels = (view && view->set_levels && view->nlevels) ? view->nlevels : (e->levels > level ? e->levels - level : 0);
    uint32_t base_layer = view && view->set_layers ? view->min_layer : 0;
    uint32_t nlayers = (view && view->set_layers && view->nlayers) ? view->nlayers : (e->layers > base_layer ? e->layers - base_layer : 0);
    if (level >= e->levels || !nlevels || nlevels > e->levels - level ||
        base_layer >= e->layers || !nlayers || nlayers > e->layers - base_layer) return -1;
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    if (is3d && view && view->set_layers) return -1;
    uint32_t tw = t->d.width >> level, th = t->d.height >> level;
    uint32_t td = is3d ? t->d.depth >> level : 1;
    if (!tw) tw = 1;
    if (!th) th = 1;
    if (!td) td = 1;
    uint32_t x = (uint32_t)r->xoffset, y = (uint32_t)r->yoffset, z = (uint32_t)r->zoffset;
    if (x >= tw || y >= th) return -1;
    uint32_t w = r->width > 0 ? (uint32_t)r->width : tw - x;
    uint32_t h = r->height > 0 ? (uint32_t)r->height : th - y;
    uint32_t depth = r->depth > 0 ? (uint32_t)r->depth : 1;
    if (!w || !h || !depth || w > tw - x || h > th - y) return -1;
    uint32_t first_layer = 0, layer_count = 1, image_depth = 1;
    if (is3d) {
        if (z >= td || depth > td - z) return -1;
        image_depth = depth;
    } else {
        if (z >= nlayers || depth > nlayers - z) return -1;
        first_layer = base_layer + z;
        layer_count = depth;
        if (t->d.target != NVN_TEXTURE_TARGET_2D_ARRAY &&
            t->d.target != NVN_TEXTURE_TARGET_CUBEMAP &&
            t->d.target != NVN_TEXTURE_TARGET_CUBEMAP_ARRAY && (z || depth != 1)) return -1;
    }
    int fbw = 0, fbh = 0;
    int fbpb = nvn_fmt_bpb(t->d.format, &fbw, &fbh);
    if (fbpb <= 0 || fbw <= 0 || fbh <= 0 || (size_t)fbpb != bpp) return -1;
    // A compressed copy moves whole blocks: its rows are block rows and every
    // block that the region touches is copied.
    if ((fbw > 1 || fbh > 1) && ((uint32_t)fbw > w || (uint32_t)fbh > h)) return -1;
    uint32_t blocks_x = (w + (uint32_t)fbw - 1) / (uint32_t)fbw;
    uint32_t rows = (h + (uint32_t)fbh - 1) / (uint32_t)fbh;
    if (blocks_x > SIZE_MAX / bpp) return -1;
    size_t row_bytes = (size_t)blocks_x * bpp;
    if ((size_t)rows > SIZE_MAX / row_bytes) return -1;
    size_t tight_image = row_bytes * (size_t)rows;
    uint32_t slices = is3d ? image_depth : layer_count;
    if ((size_t)slices > SIZE_MAX / tight_image) return -1;
    *out = (nvn_copy_region){
        .subresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, first_layer, layer_count},
        .offset = {(int32_t)x, (int32_t)y, is3d ? (int32_t)z : 0},
        .extent = {w, h, image_depth}, .slices = slices, .rows = rows,
        .row_bytes = row_bytes, .tight_image_bytes = tight_image,
        .staging_bytes = tight_image * (size_t)slices,
    };
    return 0;
}

static int nvn_copy_strides_get(const p_copy_strides *cs, const nvn_copy_region *r,
                                size_t *row_pitch, size_t *image_pitch) {
    if (cs && (cs->row < 0 || cs->image < 0)) return -1;
    *row_pitch = cs && cs->row > 0 ? (size_t)cs->row : r->row_bytes;
    if (!r->rows || *row_pitch < r->row_bytes || *row_pitch > SIZE_MAX / r->rows) return -1;
    size_t minimum_image = *row_pitch * r->rows;
    *image_pitch = cs && cs->image > 0 ? (size_t)cs->image : minimum_image;
    if (*image_pitch < minimum_image) return -1;
    return 0;
}

static int nvn_copy_staging_span(const nvn_copy_region *r, size_t row_pitch,
                                 size_t image_pitch, size_t *span) {
    if (!r || !span || !r->slices || !r->rows ||
        row_pitch < r->row_bytes || row_pitch > SIZE_MAX / r->rows)
        return -1;
    size_t minimum_image = row_pitch * (size_t)r->rows;
    if (image_pitch < minimum_image) return -1;
    size_t last_image = 0, last_row = 0;
    if ((size_t)(r->slices - 1) > SIZE_MAX / image_pitch ||
        (size_t)(r->rows - 1) > SIZE_MAX / row_pitch) return -1;
    last_image = (size_t)(r->slices - 1) * image_pitch;
    last_row = (size_t)(r->rows - 1) * row_pitch;
    if (last_image > SIZE_MAX - last_row || last_image + last_row > SIZE_MAX - r->row_bytes) return -1;
    *span = last_image + last_row + r->row_bytes;
    return 0;
}

static void copy_b2t(const p_copy_b2t *c, uint32_t rec_size) {
    if (c && c->tex) defer_flush_for_guest(c->tex);
    nvkd_rp_close(RP_CLOSE_COPY);   // these record outside a render pass
    if (!c || !c->tex || !c->src) return;
    size_t bpp = 0; VkFormat vf = VK_FORMAT_UNDEFINED;
    if (copy_format_blocks(c->tex, &vf, &bpp, NULL, NULL) != 0) { warn_once(&g_draw_warned, "NVN buffer-to-texture copy of an unmapped format"); return; }
    tex_ent *e = tex_ensure(c->tex);
    if (!e) return;
    nvn_copy_region region;
    const view_t *view = c->has_view ? &c->view : NULL;
    if (e->samples != 1 || !nvn_copy_view_compatible(c->tex, view) ||
        nvn_copy_region_make(c->tex, e, view, &c->r, bpp, &region) != 0) {
        LOG("[RED] [nvn/vk] buffer-to-texture copy has unsupported view, region, or sample count"); return;
    }
    if ((c->flags & ~NVN_COPY_FLAGS_ENGINE_2D_BIT) != 0) {
        warn_once(&g_draw_warned, "NVN buffer-to-texture copy flags"); return;
    }
    // A partial upload must preserve texels outside the copied region.
    if (tex_stale(e, c->tex)) {
        if (compute_write_overlaps((uintptr_t)c->tex->mem, c->tex->L.size)) sub_flush();
        if (upload_guest_texture(c->tex, e) != 0) return;
    }
    const p_copy_strides *cs = copy_strides(c, rec_size);
    size_t row_pitch = 0, image_pitch = 0;
    if (nvn_copy_strides_get(cs, &region, &row_pitch, &image_pitch) != 0) {
        LOG("[RED] [nvn/vk] invalid buffer-to-texture copy strides"); return;
    }
    size_t guest_span = 0;
    if (c->src > UINTPTR_MAX || nvn_copy_staging_span(&region, row_pitch, image_pitch, &guest_span) != 0 ||
        guest_span > UINTPTR_MAX - (uintptr_t)c->src || !nvn_host_readable(c->src, guest_span)) {
        LOG("[RED] [nvn/vk] buffer-to-texture source range is not host-readable"); return;
    }
    if (nvn_range_gpu_written(c->src, guest_span)) sub_flush();   // its source may be a buffer the GPU wrote
    hbuf staging;
    if (hbuf_make(&staging, NULL, region.staging_bytes) != 0) return;
    for (uint32_t z = 0; z < region.slices; z++) for (uint32_t y = 0; y < region.rows; y++)
        memcpy((uint8_t *)staging.map + (size_t)z * region.tight_image_bytes + (size_t)y * region.row_bytes,
               (const uint8_t *)(uintptr_t)c->src + (size_t)z * image_pitch + (size_t)y * row_pitch,
               region.row_bytes);
    VkCommandBuffer cb = rp_cb();
    if (!cb) { sub_free_hbuf(&staging); return; }
    copy_transition(cb, e, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy r = {0};
    r.imageSubresource = region.subresource;
    r.imageOffset = region.offset;
    r.imageExtent = region.extent;
    vkCmdCopyBufferToImage(cb, staging.buf, e->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    copy_transition(cb, e, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    rp_done(cb);
    sub_free_hbuf(&staging);
    e->gpu_dirty = 1; e->wgen++;
}

// ---------- Clears a load action cannot express: one triangle over the target ----------
// An NVN clear writes only the components its own mask names: a colour clear's
// channel mask and a depth-stencil clear's stencil write mask. A Vulkan load
// action, vkCmdClearColorImage and vkCmdClearAttachments all cover every
// component or bit, so those clears are drawn as one full-target triangle with
// the requested write mask (the same mechanism as the Metal host's
// dm/gfx/msl/clear.metal). Scissor rectangles and ClearTexture regions use the
// triangle too: its scissor is the clear's rectangle.
typedef struct {
    VkFormat color, depth;      // color for a colour clear, depth for a depth/stencil clear
    uint32_t samples, mask;     // colour write mask
    uint32_t stencil_mask;      // 0: no stencil test
    int has_depth, depth_write;
    int int_type;               // colour fragment variant: 0 float/normalized, 1 uint, 2 int
} clr_key;

static struct { clr_key k; VkRenderPass rp; VkPipeline pipe; } g_clr_pipes[48];
static int g_nclr_pipes;
static VkShaderModule g_clr_vs_mod, g_clr_fs_mod[3], g_clr_empty_mod;
static VkPipelineLayout g_clr_layout;
static int g_clr_ready;

static int clear_ready(void) {
    if (g_clr_ready) return g_clr_ready > 0;
    g_clr_vs_mod = nx_vk_shader_module(&g_vk, k_clear_vs_spv, sizeof k_clear_vs_spv);
    g_clr_fs_mod[0] = nx_vk_shader_module(&g_vk, k_clear_fs_float_spv, sizeof k_clear_fs_float_spv);
    g_clr_fs_mod[1] = nx_vk_shader_module(&g_vk, k_clear_fs_uint_spv, sizeof k_clear_fs_uint_spv);
    g_clr_fs_mod[2] = nx_vk_shader_module(&g_vk, k_clear_fs_int_spv, sizeof k_clear_fs_int_spv);
    g_clr_empty_mod = nx_vk_shader_module(&g_vk, k_clear_fs_empty_spv, sizeof k_clear_fs_empty_spv);
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pl = {0};
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pcr;
    if (!g_clr_vs_mod || !g_clr_fs_mod[0] || !g_clr_fs_mod[1] || !g_clr_fs_mod[2] || !g_clr_empty_mod ||
        vkCreatePipelineLayout(g_vk.device, &pl, NULL, &g_clr_layout) != VK_SUCCESS) {
        LOG("[RED] [nvn/vk] could not create the clear-triangle shaders or pipeline layout; masked clears are skipped");
        g_clr_ready = -1;
        return 0;
    }
    g_clr_ready = 1;
    return 1;
}

static VkPipeline clear_pipeline(const clr_key *k, VkRenderPass rp) {
    for (int i = 0; i < g_nclr_pipes; i++)
        if (g_clr_pipes[i].rp == rp && !memcmp(&g_clr_pipes[i].k, k, sizeof *k)) return g_clr_pipes[i].pipe;
    if (!clear_ready()) return VK_NULL_HANDLE;
    if (g_nclr_pipes == (int)(sizeof g_clr_pipes / sizeof *g_clr_pipes)) {
        LOG("[RED] [nvn/vk] clear-triangle pipeline cache is full");
        return VK_NULL_HANDLE;
    }
    VkPipelineShaderStageCreateInfo st[2] = {{0}};
    st[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = g_clr_vs_mod; st[0].pName = "main";
    st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = k->color != VK_FORMAT_UNDEFINED ? g_clr_fs_mod[k->int_type] : g_clr_empty_mod;
    st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = {0};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia = {0};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps = {0};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {0};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {0};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = (VkSampleCountFlagBits)(k->samples ? k->samples : 1);
    VkPipelineDepthStencilStateCreateInfo dss = {0};
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dss.depthTestEnable = (VkBool32)k->has_depth;
    dss.depthWriteEnable = (VkBool32)(k->depth_write && k->has_depth);
    dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    if (k->stencil_mask) {
        dss.stencilTestEnable = VK_TRUE;
        dss.front.compareOp = dss.back.compareOp = VK_COMPARE_OP_ALWAYS;
        dss.front.passOp = dss.back.passOp = VK_STENCIL_OP_REPLACE;
        dss.front.failOp = dss.back.failOp = VK_STENCIL_OP_KEEP;
        dss.front.depthFailOp = dss.back.depthFailOp = VK_STENCIL_OP_KEEP;
        dss.front.compareMask = dss.back.compareMask = 0xff;
        dss.front.writeMask = dss.back.writeMask = k->stencil_mask;
    }
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = (VkColorComponentFlags)k->mask;
    VkPipelineColorBlendStateCreateInfo cbs = {0};
    cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cbs.attachmentCount = k->color != VK_FORMAT_UNDEFINED ? 1u : 0u;
    cbs.pAttachments = cbs.attachmentCount ? &cba : NULL;
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo ds = {0};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 3; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    if (g_feedback_loop_on) {
        ci.flags |= VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT |
                    VK_PIPELINE_CREATE_DEPTH_STENCIL_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    }
    ci.stageCount = 2; ci.pStages = st;
    ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vps; ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms; ci.pDepthStencilState = &dss;
    ci.pColorBlendState = &cbs; ci.pDynamicState = &ds;
    ci.layout = g_clr_layout; ci.renderPass = rp; ci.subpass = 0;
    VkPipeline pipe = VK_NULL_HANDLE;
    uint64_t _pipe_t0 = nx_monotonic_ns();
    if (vkCreateGraphicsPipelines(g_vk.device, g_vk.pipeline_cache, 1, &ci, NULL, &pipe) != VK_SUCCESS) {
        LOG("[RED] [nvn/vk] could not create a clear-triangle pipeline (colour %d depth %d samples %u mask %#x stencil %#x)",
            (int)k->color, (int)k->depth, k->samples, k->mask, k->stencil_mask);
        return VK_NULL_HANDLE;
    }
    pipe_created_ns(_pipe_t0);
    g_pipeline_dirty = 1;
    g_clr_pipes[g_nclr_pipes].k = *k; g_clr_pipes[g_nclr_pipes].rp = rp; g_clr_pipes[g_nclr_pipes].pipe = pipe;
    g_nclr_pipes++;
    return pipe;
}

static void clear_tri_draw(VkCommandBuffer cb, VkPipeline pipe, uint32_t w, uint32_t h,
                           int32_t x, int32_t y, uint32_t rw, uint32_t rh,
                           const uint32_t value[4], float depth, uint32_t stencil_ref) {
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    VkRect2D sc = {{x, y}, {rw, rh}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_ref);
    struct { uint32_t c[4]; float z; } pc;
    memcpy(pc.c, value, sizeof pc.c);
    pc.z = depth;
    vkCmdPushConstants(cb, g_clr_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof pc, &pc);
    g_cur_push_pl = VK_NULL_HANDLE;
    vkCmdDraw(cb, 3, 1, 0, 0);
    nvkd_cb_state_reset();   // direct pipeline/state binds invalidated our caches
}

// NVN's float clear value converted to the attachment's numeric type, as a load
// action does it: unsigned saturates to [0, UINT32_MAX], signed rounds to
// [INT32_MIN, INT32_MAX] and NaN becomes 0.
static uint32_t clear_value_bits(float f, int cls) {
    uint32_t out;
    if (cls == 2) out = f > 0.0f ? (f < 4294967040.0f ? (uint32_t)f : 0xffffffffu) : 0u;
    else if (cls == 3) {
        int32_t si = !(f == f) ? 0 : f >= 2147483520.0f ? INT32_MAX : f <= -2147483648.0f ? INT32_MIN : (int32_t)f;
        memcpy(&out, &si, sizeof out);
    } else memcpy(&out, &f, sizeof out);
    return out;
}

static void clear_color_bits(const float rgba[4], int cls, uint32_t out[4]) {
    for (int i = 0; i < 4; i++) out[i] = clear_value_bits(rgba[i], cls);
}

// A ClearTexture value is either a float vector or integer components. An
// integer vector on an integer format keeps its bits; on a float format each
// component converts to float, as Metal's MTLClearColorMake receives it.
static void clear_tex_bits(const p_clear_tex *c, int cls, uint32_t out[4]) {
    for (int i = 0; i < 4; i++) {
        if (c->is_uint && (cls == 2 || cls == 3)) out[i] = c->c.u[i];
        else out[i] = clear_value_bits(c->is_uint ? (float)c->c.u[i] : c->c.f[i], cls);
    }
}

static void clear_color_record(const p_clear_color *c) {
    if (c && c->index >= 0 && c->index < g_rt.n && g_rt.color[c->index] && (c->mask & 0xf))
        g_clr_calls++;
    if (!c || c->index < 0 || c->index >= g_rt.n || !g_rt.color[c->index]) return;
    uint32_t mask = (uint32_t)c->mask & 0xf;
    if (!mask) return;
    if ((c->mask & ~0xf) != 0) {
        static int warned;
        if (!warned++) LOG("[nvn/vk] color clear mask %#x has bits outside NVN's four channels; ignoring them", c->mask);
    }
    tex_t *t = (tex_t *)g_rt.color[c->index];
    tex_ent *e = tex_ensure(t);
    if (!e || e->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return;
    const view_t *view = g_rt.has_cview[c->index] ? &g_rt.cview[c->index] : NULL;
    uint32_t mip = view && view->set_levels ? view->base_level : 0;
    int is_3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    uint32_t available = is_3d && mip < e->levels ? t->d.depth >> mip : e->layers;
    if (!available) available = 1;
    uint32_t base_layer = view && view->set_layers ? view->min_layer : 0;
    uint32_t layers = view && view->set_layers ? view->nlayers : 0;
    if (!layers && base_layer < available) layers = available - base_layer;
    if (mip >= e->levels || base_layer >= available || !layers || layers > available - base_layer) {
        static int warned;
        if (warned++ < 4) LOG("[RED] [nvn/vk] color clear attachment view is out of range: mip %u/%u layers %u+%u/%u texture %ux%u target %d view %d",
                              mip, e->levels, base_layer, layers, available, t->d.width, t->d.height, t->d.target, view != NULL);
        return;
    }
    uint32_t width = t->d.width >> mip, height = t->d.height >> mip;
    if (!width) width = 1;
    if (!height) height = 1;
    int64_t x0 = g_st.has_scissor ? g_st.sc_x : 0;
    int64_t y0 = g_st.has_scissor ? g_st.sc_y : 0;
    int64_t x1 = g_st.has_scissor ? x0 + g_st.sc_w : width;
    int64_t y1 = g_st.has_scissor ? y0 + g_st.sc_h : height;
    if (g_st.has_scissor && (g_st.sc_w < 0 || g_st.sc_h < 0)) {
        LOG("[RED] [nvn/vk] color clear has a negative scissor extent"); return;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > width) x1 = width;
    if (y1 > height) y1 = height;
    if (x1 <= x0 || y1 <= y0) return;
    int rectangular = x0 != 0 || y0 != 0 || x1 != width || y1 != height;
    int format = view && view->set_format ? view->format : t->d.format;
    VkFormat fmt = vkfmt(format);
    if (fmt == VK_FORMAT_UNDEFINED) return;
    int cls = nvn_copy_numeric_class(format);
    int int_type = cls == 2 ? 1 : cls == 3 ? 2 : 0;
    int integer = int_type != 0;
    uint32_t bits[4];
    clear_color_bits(c->rgba, cls, bits);
    VkClearColorValue value = {0};
    if (integer) memcpy(value.uint32, bits, sizeof value.uint32);
    else memcpy(value.float32, c->rgba, sizeof value.float32);
    defer_flush_for(e);
    if (defer_clear_enabled() && mask == 0xf && !rectangular && fmt == e->fmt && !is_3d &&
        mip == 0 && e->samples == 1 && !linear_tex_cpu_visible(e)) {
        VkClearValue cv = {0};
        cv.color = value;
        defer_push(e, t, mip, base_layer, layers, VK_IMAGE_ASPECT_COLOR_BIT, fmt, 0, &cv);
        g_def_c_push++;
        if (mip == 0 && e->levels == 1 && base_layer == 0 && layers == e->layers) e->recycled_dirty = 0;
        e->gpu_dirty = 1; e->wgen++;
        return;
    }
    nvkd_rp_close(RP_CLOSE_CLEAR);   // these record outside a render pass
    VkCommandBuffer cb = rp_cb();
    if (!cb) return;
    // Transfer clears address an entire 3D mip. A restricted depth slice
    // needs a 2D view even when its XY rectangle covers the whole attachment.
    if (mask == 0xf && !rectangular && fmt == e->fmt &&
        (!is_3d || (!base_layer && layers == available))) {
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1,
            is_3d ? 0 : base_layer, is_3d ? 1 : layers};
        copy_transition(cb, e, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdClearColorImage(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
        copy_transition(cb, e, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        if (linear_tex_cpu_visible(e))
            linear_tex_readback_record(cb, e, 0, 0, width, height);
        rp_done(cb);
        if (mip == 0 && e->levels == 1 && (is_3d || (base_layer == 0 && layers == e->layers))) e->recycled_dirty = 0;
        e->gpu_dirty = 1; e->wgen++;
        return;
    }
    if (is_3d && !g_vk.caps.image_2d_view_of_3d) {
        rp_done(cb);
        LOG("[RED] [nvn/vk] partial color clear of a 3D texture requires image2DViewOf3D"); return;
    }
    if (!e->can_attach) {
        static int warned;
        if (!warned++) LOG("[RED] [nvn/vk] colour clear target format %d cannot be a render target on this device; the clear is dropped", t->d.format);
        rp_done(cb);
        return;
    }
    VkRenderPass rp = rp_get(1, &fmt, VK_FORMAT_UNDEFINED, e->samples);
    if (!rp) { rp_done(cb); LOG("[RED] [nvn/vk] could not create color-clear render pass"); return; }
    int partial_mask = mask != 0xf;
    VkPipeline pipe = VK_NULL_HANDLE;
    if (partial_mask) {
        clr_key k = {0};
        k.color = fmt; k.samples = e->samples; k.mask = mask; k.int_type = int_type;
        pipe = clear_pipeline(&k, rp);
        if (!pipe) {
            rp_done(cb);
            LOG("[RED] [nvn/vk] masked color clear has no clear-triangle pipeline"); return;
        }
    }
    copy_transition(cb, e, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    uint32_t slices = (is_3d || partial_mask) ? layers : 1;
    // Clear-only passes are not part of the NVN samples-passed counter: a
    // partial mask is a clear triangle which would otherwise count.
    sample_end_active();
    for (uint32_t slice = 0; slice < slices; slice++) {
        // A clear triangle draws every fragment to layer 0: a partial mask over
        // an array target gets one single-layer pass per layer.
        uint32_t view_layers = is_3d ? 1 : (partial_mask ? 1 : layers);
        uint32_t view_layer = base_layer + slice;
        VkImageViewCreateInfo vi = {0};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO; vi.image = e->img;
        vi.viewType = view_layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, mip, 1,
            view_layer, view_layers};
        VkImageView iv = VK_NULL_HANDLE;
        if (vkCreateImageView(g_vk.device, &vi, NULL, &iv) != VK_SUCCESS) {
            rp_done(cb); LOG("[RED] [nvn/vk] could not create color-clear image view"); return;
        }
        VkFramebuffer fb = VK_NULL_HANDLE;
        VkFramebufferCreateInfo fi = {0};
        fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO; fi.renderPass = rp;
        fi.attachmentCount = 1; fi.pAttachments = &iv; fi.width = width; fi.height = height; fi.layers = view_layers;
        if (vkCreateFramebuffer(g_vk.device, &fi, NULL, &fb) != VK_SUCCESS) {
            sub_free_iv(iv); rp_done(cb);
            LOG("[RED] [nvn/vk] could not create color-clear framebuffer"); return;
        }
        VkRenderPassBeginInfo bi = {0};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; bi.renderPass = rp; bi.framebuffer = fb;
        bi.renderArea = (VkRect2D){{0, 0}, {width, height}};
        vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        prof_pass_aux(0, width, height);
        if (partial_mask) {
            clear_tri_draw(cb, pipe, width, height, (int32_t)x0, (int32_t)y0,
                           (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), bits, 0.0f, 0);
        } else {
            VkClearAttachment ca = {0}; ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            if (integer) memcpy(ca.clearValue.color.uint32, value.uint32, sizeof value.uint32);
            else memcpy(ca.clearValue.color.float32, value.float32, sizeof value.float32);
            VkClearRect cr = {{{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, 0, view_layers};
            vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
        }
        vkCmdEndRenderPass(cb);
        sub_free_fb(fb); sub_free_iv(iv);
    }
    e->layout = VK_IMAGE_LAYOUT_GENERAL;
    if (linear_tex_cpu_visible(e))
        linear_tex_readback_record(cb, e, x0, y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
    rp_done(cb);
    e->gpu_dirty = 1; e->wgen++;
}
// Mirror GPU writes to CPU-visible LINEAR / LINEAR_RENDER_TARGET textures back
// into their guest pool memory asynchronously when the batch retires. On unified
// Tegra memory (and Metal shared-buffer linear textures) the CPU can read t->mem
// directly after a fence wait (e.g. BotW's ksys::tera::Core::getHeight sampling
// 256x256 R16 terrain heightmaps for FootIK).
static void linear_tex_readback_record(VkCommandBuffer cb, tex_ent *e, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h) {
    if (!cb || !linear_tex_cpu_visible(e)) return;
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(e->t.d.format, &bw, &bh);
    if (!bpb || bw != 1 || bh != 1) return;
    uint32_t tw = e->t.d.width ? e->t.d.width : 1;
    uint32_t th = e->t.d.height ? e->t.d.height : 1;
    if (!w) w = tw;
    if (!h) h = th;
    if (x0 >= tw || y0 >= th || w > tw - x0 || h > th - y0) return;
    size_t dst_pitch = tex_linear_row(&e->t);
    size_t row_bytes = (size_t)w * (size_t)bpb;
    if ((size_t)x0 * (size_t)bpb + row_bytes > dst_pitch ||
        (size_t)(y0 + h) * dst_pitch > e->t.L.size ||
        !nvn_host_readable((uint64_t)(uintptr_t)e->t.mem, e->t.L.size))
        return;
    size_t staging_bytes = row_bytes * (size_t)h;
    hbuf staging;
    if (hbuf_make(&staging, NULL, staging_bytes) != 0) return;
    if (!staging.map) { sub_free_hbuf(&staging); return; }
    copy_transition(cb, e, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy r = {0};
    r.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageOffset = (VkOffset3D){(int32_t)x0, (int32_t)y0, 0};
    r.imageExtent = (VkExtent3D){w, h, 1};
    vkCmdCopyImageToBuffer(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buf, 1, &r);
    VkBufferMemoryBarrier bb = {0};
    bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = staging.buf;
    bb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &bb, 0, NULL);
    copy_transition(cb, e, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    uint8_t *dst = e->t.mem + (size_t)y0 * dst_pitch + (size_t)x0 * (size_t)bpb;
    linear_readback_push(dst, (const uint8_t *)staging.map, h, (uint32_t)row_bytes, (uint32_t)dst_pitch);
    sub_free_hbuf(&staging);
}

static void copy_t2b(const p_copy_b2t *c, uint32_t rec_size) {
    if (c && c->tex) defer_flush_for_guest(c->tex);
    nvkd_rp_close(RP_CLOSE_COPY);   // these record outside a render pass
    if (!c || !c->tex || !c->src) return;
    size_t bpp = 0; VkFormat vf = VK_FORMAT_UNDEFINED;
    if (copy_format_blocks(c->tex, &vf, &bpp, NULL, NULL) != 0) { warn_once(&g_draw_warned, "NVN texture-to-buffer copy of an unmapped format"); return; }
    tex_ent *e = tex_ensure(c->tex);
    if (!e) return;
    if (tex_stale(e, c->tex)) {
        if (compute_write_overlaps((uintptr_t)c->tex->mem, c->tex->L.size)) sub_flush();
        if (upload_guest_texture(c->tex, e) != 0) return;
    }
    nvn_copy_region region;
    const view_t *view = c->has_view ? &c->view : NULL;
    if (e->samples != 1 || !nvn_copy_view_compatible(c->tex, view) ||
        nvn_copy_region_make(c->tex, e, view, &c->r, bpp, &region) != 0) {
        LOG("[RED] [nvn/vk] texture-to-buffer copy has unsupported view, region, or sample count"); return;
    }
    if ((c->flags & ~NVN_COPY_FLAGS_ENGINE_2D_BIT) != 0) {
        warn_once(&g_draw_warned, "NVN texture-to-buffer copy flags"); return;
    }
    const p_copy_strides *cs = copy_strides(c, rec_size);
    size_t row_pitch = 0, image_pitch = 0;
    if (nvn_copy_strides_get(cs, &region, &row_pitch, &image_pitch) != 0) {
        LOG("[RED] [nvn/vk] invalid texture-to-buffer copy strides"); return;
    }
    size_t guest_span = 0;
    if (c->src > UINTPTR_MAX || nvn_copy_staging_span(&region, row_pitch, image_pitch, &guest_span) != 0 ||
        guest_span > UINTPTR_MAX - (uintptr_t)c->src || !nvn_host_readable(c->src, guest_span)) {
        LOG("[RED] [nvn/vk] texture-to-buffer destination range is not host-accessible"); return;
    }
    hbuf staging;
    if (hbuf_make(&staging, NULL, region.staging_bytes) != 0) return;
    VkCommandBuffer cb = rp_cb();
    if (!cb) { sub_free_hbuf(&staging); return; }
    copy_transition(cb, e, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy r = {0};
    r.imageSubresource = region.subresource;
    r.imageOffset = region.offset;
    r.imageExtent = region.extent;
    vkCmdCopyImageToBuffer(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buf, 1, &r);
    VkBufferMemoryBarrier bb = {0};
    bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = staging.buf; bb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &bb, 0, NULL);
    copy_transition(cb, e, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    rp_done(cb);
    if (staging.map) {
        sub_flush();   // the CPU reads what this copy wrote
        for (uint32_t z = 0; z < region.slices; z++) for (uint32_t y = 0; y < region.rows; y++)
            memcpy((uint8_t *)(uintptr_t)c->src + (size_t)z * image_pitch + (size_t)y * row_pitch,
                   (uint8_t *)staging.map + (size_t)z * region.tight_image_bytes + (size_t)y * region.row_bytes,
                   region.row_bytes);
    }
    sub_free_hbuf(&staging);
}
static void copy_t2t(const p_copy_t2t *c) {
    if (!c || !c->src || !c->dst) return;
    defer_flush_for_guest(c->src);
    defer_flush_for_guest(c->dst);
    size_t sbpp = 0, dbpp = 0; VkFormat sf = VK_FORMAT_UNDEFINED, df = VK_FORMAT_UNDEFINED;
    uint32_t sbw = 0, sbh = 0, dbw = 0, dbh = 0;
    if (copy_format_blocks(c->src, &sf, &sbpp, &sbw, &sbh) != 0 ||
        copy_format_blocks(c->dst, &df, &dbpp, &dbw, &dbh) != 0) {
        warn_once(&g_draw_warned, "NVN texture-to-texture copy of unmapped formats"); return;
    }
    int compressed = sbw > 1 || sbh > 1;
    if (compressed && (sf != df || sbw != dbw || sbh != dbh)) {
        warn_once(&g_draw_warned, "NVN texture-to-texture copy between different block-compressed formats"); return;
    }
    int format_convert = sf != df;
    int src_class = nvn_copy_numeric_class(c->src->d.format);
    int dst_class = nvn_copy_numeric_class(c->dst->d.format);
    if ((format_convert && (!src_class || src_class != dst_class)) ||
        (format_convert && (c->flags & DM_COPY_RESOLVE))) {
        warn_once(&g_draw_warned, "NVN texture-to-texture copy of incompatible numeric formats"); return;
    }
    tex_ent *s = tex_ensure(c->src), *d = tex_ensure(c->dst);
    if (!s || !d) return;
    int resolve = (c->flags & DM_COPY_RESOLVE) != 0;
    // NVN allows a copy whose regions overlap, including one texture onto
    // itself (a scroll). Vulkan copy commands forbid that, so it goes through
    // the staging snapshot below.
    int in_place = s == d;
    if (resolve ? (s->samples == 1 || d->samples != 1) : (s->samples != 1 || d->samples != 1)) {
        warn_once(&g_draw_warned, "NVN copy with unsupported multisample counts"); return;
    }
    int32_t allowed_flags = NVN_COPY_FLAGS_ENGINE_2D_BIT | NVN_COPY_FLAGS_LINEAR_FILTER_BIT |
        NVN_COPY_FLAGS_MIRROR_X_BIT | NVN_COPY_FLAGS_MIRROR_Y_BIT | NVN_COPY_FLAGS_MIRROR_Z_BIT;
    if ((c->flags & ~(allowed_flags | DM_COPY_RESOLVE)) != 0) {
        warn_once(&g_draw_warned, "NVN texture copy mirroring or unknown flags"); return;
    }
    const view_t *sv = c->has_sv ? &c->sv : NULL;
    const view_t *dv = c->has_dv ? &c->dv : NULL;
    nvn_copy_region sr, dr;
    if (!nvn_copy_view_compatible(c->src, sv) || !nvn_copy_view_compatible(c->dst, dv) ||
        nvn_copy_region_make(c->src, s, sv, &c->sr, sbpp, &sr) != 0 ||
        nvn_copy_region_make(c->dst, d, dv, &c->dr, dbpp, &dr) != 0 ||
        sr.subresource.layerCount != dr.subresource.layerCount ||
        (c->src->d.target == NVN_TEXTURE_TARGET_3D) != (c->dst->d.target == NVN_TEXTURE_TARGET_3D)) {
        LOG("[RED] [nvn/vk] texture-to-texture source/destination views or regions are incompatible"); return;
    }
    int blit = sr.extent.width != dr.extent.width || sr.extent.height != dr.extent.height ||
        sr.extent.depth != dr.extent.depth ||
        format_convert ||
        (c->flags & (NVN_COPY_FLAGS_MIRROR_X_BIT | NVN_COPY_FLAGS_MIRROR_Y_BIT |
                     NVN_COPY_FLAGS_MIRROR_Z_BIT)) != 0 ||
        (!resolve && (c->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT));
    int mirror_array_z = (c->flags & NVN_COPY_FLAGS_MIRROR_Z_BIT) &&
        c->src->d.target != NVN_TEXTURE_TARGET_3D;
    if (compressed && blit) {
        LOG("[RED] [nvn/vk] block-compressed texture copy cannot scale, mirror or change format"); return;
    }
    if (compressed && (sr.extent.width % sbw || sr.extent.height % sbh || sr.offset.x % (int32_t)sbw ||
                       sr.offset.y % (int32_t)sbh || dr.offset.x % (int32_t)dbw || dr.offset.y % (int32_t)dbh)) {
        LOG("[RED] [nvn/vk] block-compressed texture copy region is not block-aligned"); return;
    }
    if (resolve && blit) {
        LOG("[RED] [nvn/vk] multisample resolve cannot scale or mirror"); return;
    }
    if (in_place && (blit || resolve)) {
        LOG("[RED] [nvn/vk] in-place texture copy cannot scale, mirror, convert or resolve"); return;
    }
    if (blit && !resolve) {
        VkFormatProperties src_props, dst_props;
        vkGetPhysicalDeviceFormatProperties(g_vk.physical, sf, &src_props);
        vkGetPhysicalDeviceFormatProperties(g_vk.physical, df, &dst_props);
        if (!(src_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
            !(dst_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) ||
            ((c->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT) &&
             (!(src_props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) || src_class != 1))) {
            LOG("[RED] [nvn/vk] format conversion/blit %d to %d lacks compatible Vulkan format features", sf, df); return;
        }
    }
    int upload_src = tex_stale(s, c->src), upload_dst = !d->gpu_dirty;
    if ((upload_src && compute_write_overlaps((uintptr_t)c->src->mem, c->src->L.size)) ||
        (upload_dst && compute_write_overlaps((uintptr_t)c->dst->mem, c->dst->L.size))) sub_flush();
    if (upload_src && upload_guest_texture(c->src, s) != 0) return;
    if (upload_dst && upload_guest_texture(c->dst, d) != 0) return;
    if (in_place) {
        // Snapshot the source region into a staging buffer, then write it to
        // the destination region: the guest's overlap semantics (the whole
        // source is read before the destination is written).
        if (sr.row_bytes > SIZE_MAX / sr.rows || sr.row_bytes * sr.rows > SIZE_MAX / sr.slices) return;
        size_t bytes = sr.row_bytes * sr.rows * sr.slices;
        VkBuffer snap = VK_NULL_HANDLE; VkDeviceMemory smem = VK_NULL_HANDLE;
        if (nx_vk_create_buffer(&g_vk, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &snap, &smem, NULL) != 0) {
            LOG("[RED] [nvn/vk] in-place texture copy has no staging buffer"); return;
        }
        VkCommandBuffer cb = rp_cb();
        if (!cb) { nx_vk_destroy_buffer(&g_vk, snap, smem); return; }
        copy_transition(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy out = {0};
        out.imageSubresource = sr.subresource; out.imageOffset = sr.offset; out.imageExtent = sr.extent;
        vkCmdCopyImageToBuffer(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, snap, 1, &out);
        VkBufferMemoryBarrier bb = {0};
        bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; bb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = snap; bb.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &bb, 0, NULL);
        copy_transition(cb, d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy in = {0};
        in.imageSubresource = dr.subresource; in.imageOffset = dr.offset; in.imageExtent = dr.extent;
        vkCmdCopyBufferToImage(cb, snap, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &in);
        copy_transition(cb, d, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        if (linear_tex_cpu_visible(d))
            linear_tex_readback_record(cb, d, (uint32_t)dr.offset.x, (uint32_t)dr.offset.y, dr.extent.width, dr.extent.height);
        rp_done(cb);
        sub_free_buffer(snap, smem);
        d->gpu_dirty = 1; d->wgen++;
        return;
    }
    VkCommandBuffer cb = rp_cb();
    if (!cb) return;
    copy_transition(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    copy_transition(cb, d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (resolve) {
        VkImageResolve rr = {0};
        rr.srcSubresource = sr.subresource; rr.srcOffset = sr.offset;
        rr.dstSubresource = dr.subresource; rr.dstOffset = dr.offset;
        rr.extent = sr.extent;
        vkCmdResolveImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rr);
    } else if (blit) {
        VkFilter filter = (c->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        if (mirror_array_z) {
            // Array layers are not the Z extent of a Vulkan 2D image. Reverse
            // source-layer selection explicitly while blitting each matching
            // destination layer, preserving X/Y transforms and scaling.
            for (uint32_t layer = 0; layer < sr.subresource.layerCount; layer++) {
                VkImageBlit br = {0};
                br.srcSubresource = sr.subresource; br.dstSubresource = dr.subresource;
                br.srcSubresource.baseArrayLayer += sr.subresource.layerCount - 1 - layer;
                br.srcSubresource.layerCount = 1;
                br.dstSubresource.baseArrayLayer += layer;
                br.dstSubresource.layerCount = 1;
                br.srcOffsets[0] = sr.offset;
                br.srcOffsets[1] = (VkOffset3D){sr.offset.x + (int32_t)sr.extent.width,
                                                 sr.offset.y + (int32_t)sr.extent.height, 1};
                br.dstOffsets[0] = dr.offset;
                br.dstOffsets[1] = (VkOffset3D){dr.offset.x + (int32_t)dr.extent.width,
                                                 dr.offset.y + (int32_t)dr.extent.height, 1};
                if (c->flags & NVN_COPY_FLAGS_MIRROR_X_BIT) { int32_t x = br.srcOffsets[0].x; br.srcOffsets[0].x = br.srcOffsets[1].x; br.srcOffsets[1].x = x; }
                if (c->flags & NVN_COPY_FLAGS_MIRROR_Y_BIT) { int32_t y = br.srcOffsets[0].y; br.srcOffsets[0].y = br.srcOffsets[1].y; br.srcOffsets[1].y = y; }
                vkCmdBlitImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &br, filter);
            }
        } else {
            VkImageBlit br = {0};
            br.srcSubresource = sr.subresource; br.dstSubresource = dr.subresource;
            br.srcOffsets[0] = sr.offset;
            br.srcOffsets[1] = (VkOffset3D){sr.offset.x + (int32_t)sr.extent.width,
                                             sr.offset.y + (int32_t)sr.extent.height,
                                             sr.offset.z + (int32_t)sr.extent.depth};
            br.dstOffsets[0] = dr.offset;
            br.dstOffsets[1] = (VkOffset3D){dr.offset.x + (int32_t)dr.extent.width,
                                             dr.offset.y + (int32_t)dr.extent.height,
                                             dr.offset.z + (int32_t)dr.extent.depth};
            if (c->flags & NVN_COPY_FLAGS_MIRROR_X_BIT) { int32_t x = br.srcOffsets[0].x; br.srcOffsets[0].x = br.srcOffsets[1].x; br.srcOffsets[1].x = x; }
            if (c->flags & NVN_COPY_FLAGS_MIRROR_Y_BIT) { int32_t y = br.srcOffsets[0].y; br.srcOffsets[0].y = br.srcOffsets[1].y; br.srcOffsets[1].y = y; }
            if (c->flags & NVN_COPY_FLAGS_MIRROR_Z_BIT) { int32_t z = br.srcOffsets[0].z; br.srcOffsets[0].z = br.srcOffsets[1].z; br.srcOffsets[1].z = z; }
            vkCmdBlitImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &br, filter);
        }
    } else {
        VkImageCopy r = {0};
        r.srcSubresource = sr.subresource; r.srcOffset = sr.offset;
        r.dstSubresource = dr.subresource; r.dstOffset = dr.offset;
        r.extent = sr.extent;
        vkCmdCopyImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    }
    copy_transition(cb, s, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT);
    copy_transition(cb, d, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    if (linear_tex_cpu_visible(d))
        linear_tex_readback_record(cb, d, (uint32_t)dr.offset.x, (uint32_t)dr.offset.y, dr.extent.width, dr.extent.height);
    rp_done(cb);
    d->gpu_dirty = 1; d->wgen++;
}

// nvnCommandBufferClearTexture: use transfer clear for complete subresources
// and a small clear-only render pass for rectangular color regions. The latter
// preserves pixels outside the region; vkCmdClearColorImage cannot express a
// rectangle. A partial component mask is drawn as the same clear triangle a
// masked attachment clear uses. Depth/stencil formats still take the transfer
// clear and need a distinct implementation for regions or masks.
static void clear_tex_record(const p_clear_tex *c) {
    if (c && c->tex) defer_flush_for_guest(c->tex);
    nvkd_rp_close(RP_CLOSE_CLEAR);   // these record their own passes
    if (!c || !c->tex) return;
    tex_ent *e = tex_ensure(c->tex);
    if (!e) return;
    size_t bpp = 0; VkFormat fmt = VK_FORMAT_UNDEFINED;
    if (copy_format(c->tex, &fmt, &bpp) != 0 || e->samples != 1) {
        LOG("[RED] [nvn/vk] texture clear format or sample count is unsupported"); return;
    }
    const view_t *view = c->has_view ? &c->view : NULL;
    nvn_copy_region region;
    if (!nvn_copy_view_compatible(c->tex, view) ||
        nvn_copy_region_make(c->tex, e, view, &c->r, bpp, &region) != 0) {
        LOG("[RED] [nvn/vk] texture clear has an unsupported view or region"); return;
    }
    int mask = c->mask & 0xf;
    if (!mask) return;
    if ((c->mask & ~0xf) != 0) {
        static int warned;
        if (!warned++) LOG("[nvn/vk] texture clear mask %#x has bits outside NVN's four channels; ignoring them", c->mask);
    }
    int full_mask = mask == 0xf;
    int cls = nvn_copy_numeric_class(c->tex->d.format);
    int int_type = cls == 2 ? 1 : cls == 3 ? 2 : 0;
    uint32_t bits[4];
    clear_tex_bits(c, cls, bits);
    int partial = region.offset.x || region.offset.y || region.offset.z ||
        region.extent.width != (c->tex->d.width >> region.subresource.mipLevel) ||
        region.extent.height != (c->tex->d.height >> region.subresource.mipLevel) ||
        (c->tex->d.target == NVN_TEXTURE_TARGET_3D &&
         (region.offset.z || region.extent.depth != (c->tex->d.depth >> region.subresource.mipLevel)));
    VkCommandBuffer cb = rp_cb();
    if (!cb) return;
    if (full_mask && !partial && region.offset.z == 0 && region.subresource.baseArrayLayer == 0 &&
        region.subresource.layerCount == e->layers && region.subresource.mipLevel == 0 &&
        (c->tex->d.target != NVN_TEXTURE_TARGET_3D || region.extent.depth == c->tex->d.depth)) {
        copy_transition(cb, e, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, e->layers};
        VkClearColorValue v = {0};
        if (int_type) memcpy(v.uint32, bits, sizeof v.uint32);
        else memcpy(v.float32, bits, sizeof v.float32);
        vkCmdClearColorImage(cb, e->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        if (e->levels == 1) e->recycled_dirty = 0;
        copy_transition(cb, e, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        if (linear_tex_cpu_visible(e))
            linear_tex_readback_record(cb, e, (uint32_t)region.offset.x, (uint32_t)region.offset.y, region.extent.width, region.extent.height);
    } else {
        if (!e->can_attach) {
            static int warned;
            if (!warned++) LOG("[RED] [nvn/vk] texture clear target format %d cannot be a render target on this device", c->tex->d.format);
            rp_done(cb);
            return;
        }
        const int is_3d = c->tex->d.target == NVN_TEXTURE_TARGET_3D;
        if (is_3d && !g_vk.caps.image_2d_view_of_3d) {
            rp_done(cb);
            LOG("[RED] [nvn/vk] partial 3D clear requires Vulkan image2DViewOf3D support"); return;
        }
        VkRenderPass rp = rp_get(1, &fmt, VK_FORMAT_UNDEFINED, 1);
        uint32_t mip_w = c->tex->d.width >> region.subresource.mipLevel;
        uint32_t mip_h = c->tex->d.height >> region.subresource.mipLevel;
        if (!mip_w) mip_w = 1;
        if (!mip_h) mip_h = 1;
        if (rp == VK_NULL_HANDLE) {
            rp_done(cb);
            LOG("[RED] [nvn/vk] could not create partial-clear render pass"); return;
        }
        VkPipeline pipe = VK_NULL_HANDLE;
        if (!full_mask) {
            clr_key k = {0};
            k.color = fmt; k.samples = e->samples; k.mask = mask; k.int_type = int_type;
            pipe = clear_pipeline(&k, rp);
            if (!pipe) {
                rp_done(cb);
                LOG("[RED] [nvn/vk] masked texture clear has no clear-triangle pipeline"); return;
            }
        }
        copy_transition(cb, e, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        uint32_t slices = is_3d ? region.extent.depth
                                : (full_mask ? 1 : region.subresource.layerCount);
        // Clear-only passes are outside the samples-passed counter (masked
        // clears draw a clear triangle).
        sample_end_active();
        for (uint32_t slice = 0; slice < slices; slice++) {
            // A masked clear is a triangle, which reaches only layer 0 of a
            // layered framebuffer: use one single-layer pass per array layer.
            uint32_t layers = is_3d ? 1 : (full_mask ? region.subresource.layerCount : 1);
            uint32_t base_layer = is_3d ? region.offset.z + slice
                                        : (full_mask ? region.subresource.baseArrayLayer
                                                     : region.subresource.baseArrayLayer + slice);
            VkImageViewCreateInfo vi = {0};
            vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            vi.image = e->img;
            vi.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            vi.format = fmt;
            vi.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT,
                region.subresource.mipLevel, 1, base_layer, layers};
            VkImageView iv = VK_NULL_HANDLE;
            if (vkCreateImageView(g_vk.device, &vi, NULL, &iv) != VK_SUCCESS) {
                rp_done(cb);
                LOG("[RED] [nvn/vk] could not create partial-clear image view"); return;
            }
            VkFramebuffer fb = VK_NULL_HANDLE;
            VkFramebufferCreateInfo fi = {0};
            fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO; fi.renderPass = rp;
            fi.attachmentCount = 1; fi.pAttachments = &iv; fi.width = mip_w; fi.height = mip_h;
            fi.layers = layers;
            if (vkCreateFramebuffer(g_vk.device, &fi, NULL, &fb) != VK_SUCCESS) {
                sub_free_iv(iv); rp_done(cb);
                LOG("[RED] [nvn/vk] could not create partial-clear framebuffer"); return;
            }
            VkRenderPassBeginInfo bi = {0};
            bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; bi.renderPass = rp; bi.framebuffer = fb;
            bi.renderArea = (VkRect2D){{0, 0}, {mip_w, mip_h}};
            vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
            prof_pass_aux(1, mip_w, mip_h);
            if (full_mask) {
                VkClearAttachment ca = {0}; ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                if (int_type) memcpy(ca.clearValue.color.uint32, bits, sizeof bits);
                else memcpy(ca.clearValue.color.float32, bits, sizeof bits);
                VkClearRect cr = {{{region.offset.x, region.offset.y}, {region.extent.width, region.extent.height}}, 0, layers};
                vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
            } else {
                clear_tri_draw(cb, pipe, mip_w, mip_h, region.offset.x, region.offset.y,
                               region.extent.width, region.extent.height, bits, 0.0f, 0);
            }
            vkCmdEndRenderPass(cb);
            sub_free_fb(fb);
            sub_free_iv(iv);
        }
        e->layout = VK_IMAGE_LAYOUT_GENERAL;
        if (linear_tex_cpu_visible(e))
            linear_tex_readback_record(cb, e, (uint32_t)region.offset.x, (uint32_t)region.offset.y, region.extent.width, region.extent.height);
        rp_done(cb);
    }
    e->gpu_dirty = 1; e->wgen++;
}

// ---------- nvnCommandBufferDrawTexture: a textured rectangle ----------
// The source region of a texture (texels, through the handle's sampler) drawn
// into the destination region of each bound colour target (pixels), the same
// operation dm/gfx/msl/draw_tex.metal draws on the Metal host. The triangle
// covers the target and the fragment stage maps gl_FragCoord through the
// destination origin and scale, so a swapped destination rectangle mirrors
// through negative scale; the scissor is the destination rectangle clamped to
// the target, and the channel mask of each target is its pipeline's write mask.
// NVN's blend state is not applied (logged once when it is on), as on Metal.
typedef struct { VkRenderPass rp; uint32_t mask, samples; VkPipeline pipe; } dt_pipe_ent;
static dt_pipe_ent g_dt_pipes[32];
static int g_ndt_pipes;
static VkShaderModule g_dt_vs, g_dt_fs;
static VkDescriptorSetLayout g_dt_setl;
static VkPipelineLayout g_dt_pl;
static int g_dt_ready;

static int draw_tex_ready(void) {
    if (g_dt_ready) return g_dt_ready > 0;
    g_dt_vs = nx_vk_shader_module(&g_vk, k_drawtex_vs_spv, sizeof k_drawtex_vs_spv);
    g_dt_fs = nx_vk_shader_module(&g_vk, k_drawtex_fs_spv, sizeof k_drawtex_fs_spv);
    VkDescriptorSetLayoutBinding b = {0};
    b.binding = 0; b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1; b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo sl = {0};
    sl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    sl.bindingCount = 1; sl.pBindings = &b;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pl = {0};
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1; pl.pSetLayouts = &g_dt_setl;
    pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pcr;
    if (!g_dt_vs || !g_dt_fs ||
        vkCreateDescriptorSetLayout(g_vk.device, &sl, NULL, &g_dt_setl) != VK_SUCCESS ||
        vkCreatePipelineLayout(g_vk.device, &pl, NULL, &g_dt_pl) != VK_SUCCESS) {
        LOG("[RED] [nvn/vk] could not create the DrawTexture shaders or pipeline layout; DrawTexture is dropped");
        g_dt_ready = -1;
        return 0;
    }
    g_dt_ready = 1;
    return 1;
}

static VkPipeline draw_tex_pipeline(VkRenderPass rp, uint32_t mask, uint32_t samples) {
    for (int i = 0; i < g_ndt_pipes; i++)
        if (g_dt_pipes[i].rp == rp && g_dt_pipes[i].mask == mask &&
            g_dt_pipes[i].samples == samples) return g_dt_pipes[i].pipe;
    if (!draw_tex_ready()) return VK_NULL_HANDLE;
    if (g_ndt_pipes == (int)(sizeof g_dt_pipes / sizeof *g_dt_pipes)) {
        LOG("[RED] [nvn/vk] DrawTexture pipeline cache is full");
        return VK_NULL_HANDLE;
    }
    VkPipelineShaderStageCreateInfo st[2] = {{0}};
    st[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = g_dt_vs; st[0].pName = "main";
    st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = g_dt_fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = {0};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia = {0};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps = {0};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {0};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {0};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = (VkSampleCountFlagBits)(samples ? samples : 1);
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = (VkColorComponentFlags)mask;
    VkPipelineColorBlendStateCreateInfo cbs = {0};
    cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cbs.attachmentCount = 1; cbs.pAttachments = &cba;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {0};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo ci = {0};
    ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    if (g_feedback_loop_on) {
        ci.flags |= VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT |
                    VK_PIPELINE_CREATE_DEPTH_STENCIL_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    }
    ci.stageCount = 2; ci.pStages = st;
    ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vps; ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms; ci.pColorBlendState = &cbs; ci.pDynamicState = &ds;
    ci.layout = g_dt_pl; ci.renderPass = rp; ci.subpass = 0;
    VkPipeline pipe = VK_NULL_HANDLE;
    uint64_t _pipe_t0 = nx_monotonic_ns();
    if (vkCreateGraphicsPipelines(g_vk.device, g_vk.pipeline_cache, 1, &ci, NULL, &pipe) != VK_SUCCESS) {
        LOG("[RED] [nvn/vk] could not create a DrawTexture pipeline (render pass %p mask %#x)", (void *)rp, mask);
        return VK_NULL_HANDLE;
    }
    pipe_created_ns(_pipe_t0);
    g_pipeline_dirty = 1;
    g_dt_pipes[g_ndt_pipes].rp = rp; g_dt_pipes[g_ndt_pipes].mask = mask;
    g_dt_pipes[g_ndt_pipes].samples = samples; g_dt_pipes[g_ndt_pipes].pipe = pipe;
    g_ndt_pipes++;
    return pipe;
}

// ceil(v - 0.5) for a non-negative-or-small coordinate, without libm: the
// pixels whose centres lie at or after v (Metal's draw_tex uses the same rule).
static int64_t dt_ceil_half(double v) {
    double t = v - 0.5;
    int64_t i = (int64_t)t;
    if ((double)i < t) i++;
    return i;
}

static void draw_tex_record(const p_draw_tex *c) {
    nvkd_rp_close(RP_CLOSE_DRAW_TEX);   // these record their own passes
    if (!c) return;
    if (g_rt.n <= 0 || !g_rt.color[0]) { warn_once(&g_draw_warned, "NVN DrawTexture without a colour target"); return; }
    float dw = c->d.x1 - c->d.x0, dh = c->d.y1 - c->d.y0;
    if (dw == 0.0f || dh == 0.0f) return;
    int tid = (int)(c->h & 0xfffff) + g_st.tex_base;
    int sid = (c->h >> 20) ? (int)(c->h >> 20) + g_st.samp_base : 0;
    if ((g_compute_write_count || g_submitted_compute_batches || g_sample_reports_pending) && compute_texture_ranges_changed()) sub_flush();
    VkImageView src_view = VK_NULL_HANDLE;
    tex_ent *src = texid_image(tid, VK_IMAGE_VIEW_TYPE_2D, &src_view, NULL, NULL);
    if (!src) {
        LOG("[RED] [nvn/vk] DrawTexture: texture id %d (handle %#llx) is not registered",
            tid, (unsigned long long)c->h);
        return;
    }
    if (src->t.d.target != NVN_TEXTURE_TARGET_2D || nvn_copy_numeric_class(src->t.d.format) != 1 ||
        src->samples > 1 || !src_view) {
        static int warned;
        if (!warned++) LOG("[RED] [nvn/vk] DrawTexture: source id %d (target %d, format %d, %u samples) is not a single-sample 2D float/unorm texture; the command is dropped",
                           tid, src->t.d.target, src->t.d.format, src->samples);
        return;
    }
    // The source region is in texels of the level the handle's texture entry
    // samples from (a registered view may select a mip), and the shader
    // normalises by that level's size.
    tex_id_ent *sid_ent = tid_find(tid);
    uint32_t sbase = sid_ent && sid_ent->has_view && sid_ent->v.set_levels ? sid_ent->v.base_level : 0;
    if (sbase >= src->levels) sbase = 0;
    struct { float dst[4]; float src[4]; } pc;
    pc.dst[2] = (c->s.x1 - c->s.x0) / dw;
    pc.dst[3] = (c->s.y1 - c->s.y0) / dh;
    pc.src[0] = c->s.x0; pc.src[1] = c->s.y0;
    pc.src[2] = (float)((src->t.d.width >> sbase) ? (src->t.d.width >> sbase) : 1);
    pc.src[3] = (float)((src->t.d.height >> sbase) ? (src->t.d.height >> sbase) : 1);
    for (int k = 0; k < g_rt.n && k < 8; k++) {
        if (!g_rt.color[k]) break;
        uint32_t wm = (g_st.chmask.mask >> (4 * k)) & 0xf;
        if (!wm) continue;
        tex_ent *dst = tex_ensure(g_rt.color[k]);
        if (!dst) continue;
        defer_flush_for(dst);
        if (!dst->can_attach) { static int warned; if (!warned++) LOG("[RED] [nvn/vk] DrawTexture target format %d cannot be a render target on this device", g_rt.color[k]->d.format); continue; }
        int fmtn = g_rt.color[k]->d.format;
        if (g_rt.has_cview[k] && g_rt.cview[k].set_format) fmtn = g_rt.cview[k].format;
        if (nvn_copy_numeric_class(fmtn) != 1 || dst->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
            static int warned;
            if (!warned++) LOG("[RED] [nvn/vk] DrawTexture: target %d (format %d) is not a float/unorm colour target; it is skipped",
                               k, fmtn);
            continue;
        }
        if ((g_st.color.blend_en >> k) & 1) {
            static int warned;
            if (!warned++) LOG("[RED] [nvn/vk] DrawTexture with blending enabled on target %d: drawn without it", k);
        }
        uint32_t lv = g_rt.has_cview[k] && g_rt.cview[k].set_levels ? g_rt.cview[k].base_level : 0;
        uint32_t tw = g_rt.color[k]->d.width >> lv, th = g_rt.color[k]->d.height >> lv;
        if (!tw) tw = 1;
        if (!th) th = 1;
        uint32_t samples = dst->samples ? dst->samples : 1;
        VkFormat fmt = dst->fmt;
        view_t dv = {0};
        dv.set_levels = 1; dv.base_level = (uint8_t)lv; dv.nlevels = 1;
        dv.set_layers = 1; dv.nlayers = 1;
        dv.min_layer = g_rt.has_cview[k] && g_rt.cview[k].set_layers ? g_rt.cview[k].min_layer : 0;
        if (g_rt.has_cview[k] && g_rt.cview[k].set_format) { dv.set_format = 1; dv.format = g_rt.cview[k].format; }
        VkImageView dst_view = cached_view(dst, &dv, &fmt, 0, VK_IMAGE_VIEW_TYPE_MAX_ENUM);
        if (dst_view == VK_NULL_HANDLE) continue;
        VkRenderPass rp = rp_get(1, &fmt, VK_FORMAT_UNDEFINED, samples);
        if (!rp) { LOG("[RED] [nvn/vk] could not create a DrawTexture render pass"); continue; }
        VkPipeline pipe = draw_tex_pipeline(rp, wm, samples);
        if (!pipe) continue;

        // The destination rectangle (either corner order) within the target
        // and the scissor: the pixels whose centres it contains.
        double x0 = c->d.x0 < c->d.x1 ? c->d.x0 : c->d.x1, x1 = c->d.x0 < c->d.x1 ? c->d.x1 : c->d.x0;
        double y0 = c->d.y0 < c->d.y1 ? c->d.y0 : c->d.y1, y1 = c->d.y0 < c->d.y1 ? c->d.y1 : c->d.y0;
        if (g_st.has_scissor) {
            if (x0 < (double)g_st.sc_x) x0 = g_st.sc_x;
            if (y0 < (double)g_st.sc_y) y0 = g_st.sc_y;
            if (x1 > (double)g_st.sc_x + g_st.sc_w) x1 = (double)g_st.sc_x + g_st.sc_w;
            if (y1 > (double)g_st.sc_y + g_st.sc_h) y1 = (double)g_st.sc_y + g_st.sc_h;
        }
        if (x0 < 0.0) x0 = 0.0;
        if (y0 < 0.0) y0 = 0.0;
        if (x1 > (double)tw) x1 = tw;
        if (y1 > (double)th) y1 = th;
        int64_t sx = dt_ceil_half(x0), sy = dt_ceil_half(y0);
        int64_t ex = dt_ceil_half(x1), ey = dt_ceil_half(y1);
        if (ex <= sx || ey <= sy) continue;
        pc.dst[0] = c->d.x0;
        pc.dst[1] = c->d.y0;

        VkCommandBuffer cb = rp_cb();
        if (!cb) return;
        if (dst->layout != VK_IMAGE_LAYOUT_GENERAL) {
            VkImageMemoryBarrier b = {0};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.oldLayout = dst->layout; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = dst->img; b.subresourceRange = tex_subresources(dst);
            b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            tex_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, dst, &b);
            dst->layout = VK_IMAGE_LAYOUT_GENERAL;
        }
        nvn_image_shader_barrier(cb, src, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo pci = {0};
        pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pci.maxSets = 1; pci.poolSizeCount = 1; pci.pPoolSizes = &ps;
        VkDescriptorPool dpool = VK_NULL_HANDLE;
        VkDescriptorSet dset = VK_NULL_HANDLE;
        VkFramebuffer fb = fb_cache_get(rp, tw, th, 1, &dst_view);
        int started = fb != VK_NULL_HANDLE;
        if (started && vkCreateDescriptorPool(g_vk.device, &pci, NULL, &dpool) != VK_SUCCESS) started = 0;
        if (started) {
            VkDescriptorSetAllocateInfo ai = {0};
            ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            ai.descriptorPool = dpool; ai.descriptorSetCount = 1; ai.pSetLayouts = &g_dt_setl;
            if (vkAllocateDescriptorSets(g_vk.device, &ai, &dset) != VK_SUCCESS) started = 0;
        }
        if (!started) {
            if (dpool) sub_free_pool(dpool);
            rp_done(cb);
            LOG("[RED] [nvn/vk] could not create DrawTexture descriptors or its framebuffer");
            return;
        }
        VkDescriptorImageInfo di = {sampler_get_cached(sid, 1), src_view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr = {0};
        wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr.dstSet = dset; wr.dstBinding = 0; wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &di;
        vkUpdateDescriptorSets(g_vk.device, 1, &wr, 0, NULL);

        VkRenderPassBeginInfo bi = {0};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = rp; bi.framebuffer = fb;
        bi.renderArea = (VkRect2D){{0, 0}, {tw, th}};
        sample_ensure_active(cb);
        vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        prof_pass_aux(2, tw, th);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dt_pl, 0, 1, &dset, 0, NULL);
        VkViewport vp = {0.0f, 0.0f, (float)tw, (float)th, 0.0f, 1.0f};
        VkRect2D sc = {{(int32_t)sx, (int32_t)sy}, {(uint32_t)(ex - sx), (uint32_t)(ey - sy)}};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);
        vkCmdPushConstants(cb, g_dt_pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        g_cur_push_pl = VK_NULL_HANDLE;
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(cb);
        rp_done(cb);
        nvkd_cb_state_reset();   // direct pipeline/descriptor binds invalidated our caches
        sub_free_pool(dpool);
        dst->gpu_dirty = 1; dst->wgen++;
        if (g_debug)
            LOG("[nvn/vk] DrawTexture: texture id %d (sampler %d) → target %d region %g,%g..%g,%g from %g,%g..%g,%g (%gx%g texels)",
                tid, sid, k, c->d.x0, c->d.y0, c->d.x1, c->d.y1, c->s.x0, c->s.y0, c->s.x1, c->s.y1,
                pc.src[2], pc.src[3]);
        { static int once; if (!once++)
            LOG("[nvn/vk] DrawTexture: first case %gx%g texels → %gx%g pixels of target %d (%ux%u)",
                c->s.x1 - c->s.x0, c->s.y1 - c->s.y0, dw, dh, k, tw, th); }
    }
}

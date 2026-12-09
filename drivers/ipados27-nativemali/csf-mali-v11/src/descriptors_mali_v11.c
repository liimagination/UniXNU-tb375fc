/* SPDX-License-Identifier: MIT */
/* Mali-G615 Valhall v11 descriptor packing backed by Mesa 85fda3b36405 libpan-arch-v11. */
#define PAN_ARCH 11

#include "mali_v11_internal.h"

static inline uint32_t align_up_u32(uint32_t v, uint32_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

static inline uint64_t align_up_u64(uint64_t v, uint64_t a) {
    return (v + (a - 1ull)) & ~(a - 1ull);
}

enum pipe_format nm_mali_pixel_format_to_pipe(uint16_t nm_fmt) {
    switch (nm_fmt) {
    case NM_FMT_A8_UNORM:               return PIPE_FORMAT_A8_UNORM;
    case NM_FMT_R8_UNORM:               return PIPE_FORMAT_R8_UNORM;
    case NM_FMT_R8_UNORM_SRGB:          return PIPE_FORMAT_R8_SRGB;
    case NM_FMT_R8_SNORM:               return PIPE_FORMAT_R8_SNORM;
    case NM_FMT_R8_UINT:                return PIPE_FORMAT_R8_UINT;
    case NM_FMT_R8_SINT:                return PIPE_FORMAT_R8_SINT;
    case NM_FMT_R16_UNORM:              return PIPE_FORMAT_R16_UNORM;
    case NM_FMT_R16_SNORM:              return PIPE_FORMAT_R16_SNORM;
    case NM_FMT_R16_UINT:               return PIPE_FORMAT_R16_UINT;
    case NM_FMT_R16_SINT:               return PIPE_FORMAT_R16_SINT;
    case NM_FMT_R16_FLOAT:              return PIPE_FORMAT_R16_FLOAT;
    case NM_FMT_RG8_UNORM:              return PIPE_FORMAT_R8G8_UNORM;
    case NM_FMT_RG8_UNORM_SRGB:         return PIPE_FORMAT_R8G8_SRGB;
    case NM_FMT_RG8_SNORM:              return PIPE_FORMAT_R8G8_SNORM;
    case NM_FMT_RG8_UINT:               return PIPE_FORMAT_R8G8_UINT;
    case NM_FMT_RG8_SINT:               return PIPE_FORMAT_R8G8_SINT;
    case NM_FMT_B5G6R5_UNORM:           return PIPE_FORMAT_B5G6R5_UNORM;
    case NM_FMT_A1BGR5_UNORM:           return PIPE_FORMAT_A1B5G5R5_UNORM;
    case NM_FMT_ABGR4_UNORM:            return PIPE_FORMAT_A4B4G4R4_UNORM;
    case NM_FMT_BGR5A1_UNORM:           return PIPE_FORMAT_B5G5R5A1_UNORM;
    case NM_FMT_R32_UINT:               return PIPE_FORMAT_R32_UINT;
    case NM_FMT_R32_SINT:               return PIPE_FORMAT_R32_SINT;
    case NM_FMT_R32_FLOAT:              return PIPE_FORMAT_R32_FLOAT;
    case NM_FMT_RG16_UNORM:             return PIPE_FORMAT_R16G16_UNORM;
    case NM_FMT_RG16_SNORM:             return PIPE_FORMAT_R16G16_SNORM;
    case NM_FMT_RG16_UINT:              return PIPE_FORMAT_R16G16_UINT;
    case NM_FMT_RG16_SINT:              return PIPE_FORMAT_R16G16_SINT;
    case NM_FMT_RG16_FLOAT:             return PIPE_FORMAT_R16G16_FLOAT;
    case NM_FMT_RGBA8_UNORM:            return PIPE_FORMAT_R8G8B8A8_UNORM;
    case NM_FMT_RGBA8_UNORM_SRGB:       return PIPE_FORMAT_R8G8B8A8_SRGB;
    case NM_FMT_RGBA8_SNORM:            return PIPE_FORMAT_R8G8B8A8_SNORM;
    case NM_FMT_RGBA8_UINT:             return PIPE_FORMAT_R8G8B8A8_UINT;
    case NM_FMT_RGBA8_SINT:             return PIPE_FORMAT_R8G8B8A8_SINT;
    case NM_FMT_BGRA8_UNORM:            return PIPE_FORMAT_B8G8R8A8_UNORM;
    case NM_FMT_BGRA8_UNORM_SRGB:       return PIPE_FORMAT_B8G8R8A8_SRGB;
    case NM_FMT_RGB10A2_UNORM:          return PIPE_FORMAT_R10G10B10A2_UNORM;
    case NM_FMT_RGB10A2_UINT:           return PIPE_FORMAT_R10G10B10A2_UINT;
    case NM_FMT_RG11B10_FLOAT:          return PIPE_FORMAT_R11G11B10_FLOAT;
    case NM_FMT_RGB9E5_FLOAT:           return PIPE_FORMAT_R9G9B9E5_FLOAT;
    case NM_FMT_BGR10A2_UNORM:          return PIPE_FORMAT_B10G10R10A2_UNORM;
    case NM_FMT_RG32_UINT:              return PIPE_FORMAT_R32G32_UINT;
    case NM_FMT_RG32_SINT:              return PIPE_FORMAT_R32G32_SINT;
    case NM_FMT_RG32_FLOAT:             return PIPE_FORMAT_R32G32_FLOAT;
    case NM_FMT_RGBA16_UNORM:           return PIPE_FORMAT_R16G16B16A16_UNORM;
    case NM_FMT_RGBA16_SNORM:           return PIPE_FORMAT_R16G16B16A16_SNORM;
    case NM_FMT_RGBA16_UINT:            return PIPE_FORMAT_R16G16B16A16_UINT;
    case NM_FMT_RGBA16_SINT:            return PIPE_FORMAT_R16G16B16A16_SINT;
    case NM_FMT_RGBA16_FLOAT:           return PIPE_FORMAT_R16G16B16A16_FLOAT;
    case NM_FMT_RGBA32_UINT:            return PIPE_FORMAT_R32G32B32A32_UINT;
    case NM_FMT_RGBA32_SINT:            return PIPE_FORMAT_R32G32B32A32_SINT;
    case NM_FMT_RGBA32_FLOAT:           return PIPE_FORMAT_R32G32B32A32_FLOAT;
    case NM_FMT_BC1_RGBA:               return PIPE_FORMAT_DXT1_RGBA;
    case NM_FMT_BC1_RGBA_SRGB:          return PIPE_FORMAT_DXT1_SRGBA;
    case NM_FMT_BC2_RGBA:               return PIPE_FORMAT_DXT3_RGBA;
    case NM_FMT_BC2_RGBA_SRGB:          return PIPE_FORMAT_DXT3_SRGBA;
    case NM_FMT_BC3_RGBA:               return PIPE_FORMAT_DXT5_RGBA;
    case NM_FMT_BC3_RGBA_SRGB:          return PIPE_FORMAT_DXT5_SRGBA;
    case NM_FMT_BC4_R_UNORM:            return PIPE_FORMAT_RGTC1_UNORM;
    case NM_FMT_BC4_R_SNORM:            return PIPE_FORMAT_RGTC1_SNORM;
    case NM_FMT_BC5_RG_UNORM:           return PIPE_FORMAT_RGTC2_UNORM;
    case NM_FMT_BC5_RG_SNORM:           return PIPE_FORMAT_RGTC2_SNORM;
    case NM_FMT_BC6H_RGB_FLOAT:         return PIPE_FORMAT_BPTC_RGB_FLOAT;
    case NM_FMT_BC6H_RGB_UFLOAT:        return PIPE_FORMAT_BPTC_RGB_UFLOAT;
    case NM_FMT_BC7_RGBA_UNORM:         return PIPE_FORMAT_BPTC_RGBA_UNORM;
    case NM_FMT_BC7_RGBA_UNORM_SRGB:    return PIPE_FORMAT_BPTC_SRGBA;
    case NM_FMT_EAC_R11_UNORM:          return PIPE_FORMAT_ETC2_R11_UNORM;
    case NM_FMT_EAC_R11_SNORM:          return PIPE_FORMAT_ETC2_R11_SNORM;
    case NM_FMT_EAC_RG11_UNORM:         return PIPE_FORMAT_ETC2_RG11_UNORM;
    case NM_FMT_EAC_RG11_SNORM:         return PIPE_FORMAT_ETC2_RG11_SNORM;
    case NM_FMT_EAC_RGBA8:              return PIPE_FORMAT_ETC2_RGBA8;
    case NM_FMT_EAC_RGBA8_SRGB:         return PIPE_FORMAT_ETC2_SRGBA8;
    case NM_FMT_ETC2_RGB8:              return PIPE_FORMAT_ETC2_RGB8;
    case NM_FMT_ETC2_RGB8_SRGB:         return PIPE_FORMAT_ETC2_SRGB8;
    case NM_FMT_ETC2_RGB8A1:            return PIPE_FORMAT_ETC2_RGB8A1;
    case NM_FMT_ETC2_RGB8A1_SRGB:       return PIPE_FORMAT_ETC2_SRGB8A1;
    case NM_FMT_ASTC_4x4_SRGB:          return PIPE_FORMAT_ASTC_4x4_SRGB;
    case NM_FMT_ASTC_5x4_SRGB:          return PIPE_FORMAT_ASTC_5x4_SRGB;
    case NM_FMT_ASTC_5x5_SRGB:          return PIPE_FORMAT_ASTC_5x5_SRGB;
    case NM_FMT_ASTC_6x5_SRGB:          return PIPE_FORMAT_ASTC_6x5_SRGB;
    case NM_FMT_ASTC_6x6_SRGB:          return PIPE_FORMAT_ASTC_6x6_SRGB;
    case NM_FMT_ASTC_8x5_SRGB:          return PIPE_FORMAT_ASTC_8x5_SRGB;
    case NM_FMT_ASTC_8x6_SRGB:          return PIPE_FORMAT_ASTC_8x6_SRGB;
    case NM_FMT_ASTC_8x8_SRGB:          return PIPE_FORMAT_ASTC_8x8_SRGB;
    case NM_FMT_ASTC_10x5_SRGB:         return PIPE_FORMAT_ASTC_10x5_SRGB;
    case NM_FMT_ASTC_10x6_SRGB:         return PIPE_FORMAT_ASTC_10x6_SRGB;
    case NM_FMT_ASTC_10x8_SRGB:         return PIPE_FORMAT_ASTC_10x8_SRGB;
    case NM_FMT_ASTC_10x10_SRGB:        return PIPE_FORMAT_ASTC_10x10_SRGB;
    case NM_FMT_ASTC_12x10_SRGB:        return PIPE_FORMAT_ASTC_12x10_SRGB;
    case NM_FMT_ASTC_12x12_SRGB:        return PIPE_FORMAT_ASTC_12x12_SRGB;
    case NM_FMT_ASTC_4x4_LDR:           return PIPE_FORMAT_ASTC_4x4;
    case NM_FMT_ASTC_5x4_LDR:           return PIPE_FORMAT_ASTC_5x4;
    case NM_FMT_ASTC_5x5_LDR:           return PIPE_FORMAT_ASTC_5x5;
    case NM_FMT_ASTC_6x5_LDR:           return PIPE_FORMAT_ASTC_6x5;
    case NM_FMT_ASTC_6x6_LDR:           return PIPE_FORMAT_ASTC_6x6;
    case NM_FMT_ASTC_8x5_LDR:           return PIPE_FORMAT_ASTC_8x5;
    case NM_FMT_ASTC_8x6_LDR:           return PIPE_FORMAT_ASTC_8x6;
    case NM_FMT_ASTC_8x8_LDR:           return PIPE_FORMAT_ASTC_8x8;
    case NM_FMT_ASTC_10x5_LDR:          return PIPE_FORMAT_ASTC_10x5;
    case NM_FMT_ASTC_10x6_LDR:          return PIPE_FORMAT_ASTC_10x6;
    case NM_FMT_ASTC_10x8_LDR:          return PIPE_FORMAT_ASTC_10x8;
    case NM_FMT_ASTC_10x10_LDR:         return PIPE_FORMAT_ASTC_10x10;
    case NM_FMT_ASTC_12x10_LDR:         return PIPE_FORMAT_ASTC_12x10;
    case NM_FMT_ASTC_12x12_LDR:         return PIPE_FORMAT_ASTC_12x12;
    case NM_FMT_ASTC_4x4_HDR:           return PIPE_FORMAT_ASTC_4x4_FLOAT;
    case NM_FMT_ASTC_5x4_HDR:           return PIPE_FORMAT_ASTC_5x4_FLOAT;
    case NM_FMT_ASTC_5x5_HDR:           return PIPE_FORMAT_ASTC_5x5_FLOAT;
    case NM_FMT_ASTC_6x5_HDR:           return PIPE_FORMAT_ASTC_6x5_FLOAT;
    case NM_FMT_ASTC_6x6_HDR:           return PIPE_FORMAT_ASTC_6x6_FLOAT;
    case NM_FMT_ASTC_8x5_HDR:           return PIPE_FORMAT_ASTC_8x5_FLOAT;
    case NM_FMT_ASTC_8x6_HDR:           return PIPE_FORMAT_ASTC_8x6_FLOAT;
    case NM_FMT_ASTC_8x8_HDR:           return PIPE_FORMAT_ASTC_8x8_FLOAT;
    case NM_FMT_ASTC_10x5_HDR:          return PIPE_FORMAT_ASTC_10x5_FLOAT;
    case NM_FMT_ASTC_10x6_HDR:          return PIPE_FORMAT_ASTC_10x6_FLOAT;
    case NM_FMT_ASTC_10x8_HDR:          return PIPE_FORMAT_ASTC_10x8_FLOAT;
    case NM_FMT_ASTC_10x10_HDR:         return PIPE_FORMAT_ASTC_10x10_FLOAT;
    case NM_FMT_ASTC_12x10_HDR:         return PIPE_FORMAT_ASTC_12x10_FLOAT;
    case NM_FMT_ASTC_12x12_HDR:         return PIPE_FORMAT_ASTC_12x12_FLOAT;
    case NM_FMT_DEPTH16_UNORM:          return PIPE_FORMAT_Z16_UNORM;
    case NM_FMT_DEPTH32_FLOAT:          return PIPE_FORMAT_Z32_FLOAT;
    case NM_FMT_STENCIL8:               return PIPE_FORMAT_S8_UINT;
    /* Plane 0 of DEPTH32_FLOAT_STENCIL8 is separate Z32F (4 B/px); plane 1 is S8 (1 B/px). */
    case NM_FMT_DEPTH32_FLOAT_STENCIL8: return PIPE_FORMAT_Z32_FLOAT;
    case NM_FMT_YCBCR_420V:
    case NM_FMT_YCBCR_420F:             return PIPE_FORMAT_R8_G8B8_420_UNORM;
    case NM_FMT_YCBCR_P010:             return PIPE_FORMAT_P010;
    default:                            return PIPE_FORMAT_NONE;
    }
}

enum pipe_format nm_mali_vertex_format_to_pipe(uint32_t vtx_fmt) {
    switch (vtx_fmt) {
    case NM_VTX_FMT_FLOAT:             return PIPE_FORMAT_R32_FLOAT;
    case NM_VTX_FMT_FLOAT2:            return PIPE_FORMAT_R32G32_FLOAT;
    case NM_VTX_FMT_FLOAT3:            return PIPE_FORMAT_R32G32B32_FLOAT;
    case NM_VTX_FMT_FLOAT4:            return PIPE_FORMAT_R32G32B32A32_FLOAT;
    case NM_VTX_FMT_UCHAR4_NORM:       return PIPE_FORMAT_R8G8B8A8_UNORM;
    case NM_VTX_FMT_HALF:              return PIPE_FORMAT_R16_FLOAT;
    case NM_VTX_FMT_HALF2:             return PIPE_FORMAT_R16G16_FLOAT;
    case NM_VTX_FMT_HALF3:             return PIPE_FORMAT_R16G16B16_FLOAT;
    case NM_VTX_FMT_HALF4:             return PIPE_FORMAT_R16G16B16A16_FLOAT;
    case NM_VTX_FMT_UINT:              return PIPE_FORMAT_R32_UINT;
    case NM_VTX_FMT_UINT2:             return PIPE_FORMAT_R32G32_UINT;
    case NM_VTX_FMT_UINT3:             return PIPE_FORMAT_R32G32B32_UINT;
    case NM_VTX_FMT_UINT4:             return PIPE_FORMAT_R32G32B32A32_UINT;
    case NM_VTX_FMT_INT:               return PIPE_FORMAT_R32_SINT;
    case NM_VTX_FMT_INT2:              return PIPE_FORMAT_R32G32_SINT;
    case NM_VTX_FMT_INT3:              return PIPE_FORMAT_R32G32B32_SINT;
    case NM_VTX_FMT_INT4:              return PIPE_FORMAT_R32G32B32A32_SINT;
    case NM_VTX_FMT_UCHAR:             return PIPE_FORMAT_R8_UINT;
    case NM_VTX_FMT_UCHAR_NORM:        return PIPE_FORMAT_R8_UNORM;
    case NM_VTX_FMT_UCHAR2:            return PIPE_FORMAT_R8G8_UINT;
    case NM_VTX_FMT_UCHAR2_NORM:       return PIPE_FORMAT_R8G8_UNORM;
    case NM_VTX_FMT_UCHAR3:            return PIPE_FORMAT_R8G8B8_UINT;
    case NM_VTX_FMT_UCHAR3_NORM:       return PIPE_FORMAT_R8G8B8_UNORM;
    case NM_VTX_FMT_UCHAR4:            return PIPE_FORMAT_R8G8B8A8_UINT;
    case NM_VTX_FMT_CHAR:              return PIPE_FORMAT_R8_SINT;
    case NM_VTX_FMT_CHAR_NORM:         return PIPE_FORMAT_R8_SNORM;
    case NM_VTX_FMT_CHAR2:             return PIPE_FORMAT_R8G8_SINT;
    case NM_VTX_FMT_CHAR2_NORM:        return PIPE_FORMAT_R8G8_SNORM;
    case NM_VTX_FMT_CHAR3:             return PIPE_FORMAT_R8G8B8_SINT;
    case NM_VTX_FMT_CHAR3_NORM:        return PIPE_FORMAT_R8G8B8_SNORM;
    case NM_VTX_FMT_CHAR4:             return PIPE_FORMAT_R8G8B8A8_SINT;
    case NM_VTX_FMT_CHAR4_NORM:        return PIPE_FORMAT_R8G8B8A8_SNORM;
    case NM_VTX_FMT_USHORT:            return PIPE_FORMAT_R16_UINT;
    case NM_VTX_FMT_USHORT_NORM:       return PIPE_FORMAT_R16_UNORM;
    case NM_VTX_FMT_USHORT2:           return PIPE_FORMAT_R16G16_UINT;
    case NM_VTX_FMT_USHORT2_NORM:      return PIPE_FORMAT_R16G16_UNORM;
    case NM_VTX_FMT_USHORT3:           return PIPE_FORMAT_R16G16B16_UINT;
    case NM_VTX_FMT_USHORT3_NORM:      return PIPE_FORMAT_R16G16B16_UNORM;
    case NM_VTX_FMT_USHORT4:           return PIPE_FORMAT_R16G16B16A16_UINT;
    case NM_VTX_FMT_USHORT4_NORM:      return PIPE_FORMAT_R16G16B16A16_UNORM;
    case NM_VTX_FMT_SHORT:             return PIPE_FORMAT_R16_SINT;
    case NM_VTX_FMT_SHORT_NORM:        return PIPE_FORMAT_R16_SNORM;
    case NM_VTX_FMT_SHORT2:            return PIPE_FORMAT_R16G16_SINT;
    case NM_VTX_FMT_SHORT2_NORM:       return PIPE_FORMAT_R16G16_SNORM;
    case NM_VTX_FMT_SHORT3:            return PIPE_FORMAT_R16G16B16_SINT;
    case NM_VTX_FMT_SHORT3_NORM:       return PIPE_FORMAT_R16G16B16_SNORM;
    case NM_VTX_FMT_SHORT4:            return PIPE_FORMAT_R16G16B16A16_SINT;
    case NM_VTX_FMT_SHORT4_NORM:       return PIPE_FORMAT_R16G16B16A16_SNORM;
    case NM_VTX_FMT_UCHAR4_NORM_BGRA:  return PIPE_FORMAT_B8G8R8A8_UNORM;
    case NM_VTX_FMT_UINT1010102_NORM:  return PIPE_FORMAT_R10G10B10A2_UNORM;
    case NM_VTX_FMT_INT1010102_NORM:   return PIPE_FORMAT_R10G10B10A2_SNORM;
    default:                           return PIPE_FORMAT_NONE;
    }
}

enum mali_func nm_mali_compare_func(uint32_t nm_cmp) {
    switch (nm_cmp) {
    case NM_COMPARE_NEVER:         return MALI_FUNC_NEVER;
    case NM_COMPARE_LESS:          return MALI_FUNC_LESS;
    case NM_COMPARE_EQUAL:         return MALI_FUNC_EQUAL;
    case NM_COMPARE_LESS_EQUAL:    return MALI_FUNC_LEQUAL;
    case NM_COMPARE_GREATER:       return MALI_FUNC_GREATER;
    case NM_COMPARE_NOT_EQUAL:     return MALI_FUNC_NOT_EQUAL;
    case NM_COMPARE_GREATER_EQUAL: return MALI_FUNC_GEQUAL;
    case NM_COMPARE_ALWAYS:        return MALI_FUNC_ALWAYS;
    default:                       return MALI_FUNC_ALWAYS;
    }
}

enum mali_stencil_op nm_mali_stencil_op(uint32_t op_3bit) {
    /* Metal / schema 3-bit stencil op encoding matches Gallium/Vk order:
     * 0=KEEP, 1=ZERO, 2=REPLACE, 3=INCR_CLAMP, 4=DECR_CLAMP, 5=INVERT, 6=INCR_WRAP, 7=DECR_WRAP. */
    switch (op_3bit & 7u) {
    case 0: return MALI_STENCIL_OP_KEEP;
    case 1: return MALI_STENCIL_OP_ZERO;
    case 2: return MALI_STENCIL_OP_REPLACE;
    case 3: return MALI_STENCIL_OP_INCR_SAT;
    case 4: return MALI_STENCIL_OP_DECR_SAT;
    case 5: return MALI_STENCIL_OP_INVERT;
    case 6: return MALI_STENCIL_OP_INCR_WRAP;
    case 7: return MALI_STENCIL_OP_DECR_WRAP;
    default: return MALI_STENCIL_OP_KEEP;
    }
}

enum pipe_blendfactor nm_mali_blend_factor(uint32_t nm_bf) {
    switch (nm_bf) {
    case NM_BLEND_ZERO:                  return PIPE_BLENDFACTOR_ZERO;
    case NM_BLEND_ONE:                   return PIPE_BLENDFACTOR_ONE;
    case NM_BLEND_SRC_COLOR:             return PIPE_BLENDFACTOR_SRC_COLOR;
    case NM_BLEND_ONE_MINUS_SRC_COLOR:   return PIPE_BLENDFACTOR_INV_SRC_COLOR;
    case NM_BLEND_SRC_ALPHA:             return PIPE_BLENDFACTOR_SRC_ALPHA;
    case NM_BLEND_ONE_MINUS_SRC_ALPHA:   return PIPE_BLENDFACTOR_INV_SRC_ALPHA;
    case NM_BLEND_DST_COLOR:             return PIPE_BLENDFACTOR_DST_COLOR;
    case NM_BLEND_ONE_MINUS_DST_COLOR:   return PIPE_BLENDFACTOR_INV_DST_COLOR;
    case NM_BLEND_DST_ALPHA:             return PIPE_BLENDFACTOR_DST_ALPHA;
    case NM_BLEND_ONE_MINUS_DST_ALPHA:   return PIPE_BLENDFACTOR_INV_DST_ALPHA;
    case NM_BLEND_SRC_ALPHA_SATURATED:   return PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE;
    case NM_BLEND_BLEND_COLOR:           return PIPE_BLENDFACTOR_CONST_COLOR;
    case NM_BLEND_ONE_MINUS_BLEND_COLOR: return PIPE_BLENDFACTOR_INV_CONST_COLOR;
    case NM_BLEND_BLEND_ALPHA:           return PIPE_BLENDFACTOR_CONST_ALPHA;
    case NM_BLEND_ONE_MINUS_BLEND_ALPHA: return PIPE_BLENDFACTOR_INV_CONST_ALPHA;
    case NM_BLEND_SRC1_COLOR:            return PIPE_BLENDFACTOR_SRC1_COLOR;
    case NM_BLEND_ONE_MINUS_SRC1_COLOR:  return PIPE_BLENDFACTOR_INV_SRC1_COLOR;
    case NM_BLEND_SRC1_ALPHA:            return PIPE_BLENDFACTOR_SRC1_ALPHA;
    case NM_BLEND_ONE_MINUS_SRC1_ALPHA:  return PIPE_BLENDFACTOR_INV_SRC1_ALPHA;
    default:                             return PIPE_BLENDFACTOR_ONE;
    }
}

enum pipe_blend_func nm_mali_blend_op(uint32_t nm_op) {
    switch (nm_op) {
    case NM_BLEND_OP_ADD:              return PIPE_BLEND_ADD;
    case NM_BLEND_OP_SUBTRACT:         return PIPE_BLEND_SUBTRACT;
    case NM_BLEND_OP_REVERSE_SUBTRACT: return PIPE_BLEND_REVERSE_SUBTRACT;
    case NM_BLEND_OP_MIN:              return PIPE_BLEND_MIN;
    case NM_BLEND_OP_MAX:              return PIPE_BLEND_MAX;
    default:                           return PIPE_BLEND_ADD;
    }
}

uint32_t nm_mali_v11_format_bpp(uint16_t pixel_format) {
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(pixel_format);
    if (pf == PIPE_FORMAT_NONE) return 0u;
    if (pixel_format == NM_FMT_YCBCR_420V || pixel_format == NM_FMT_YCBCR_420F) return 1u;
    if (pixel_format == NM_FMT_YCBCR_P010) return 2u;
    return (uint32_t)util_format_get_blocksize(pf);
}

uint64_t nm_mali_v11_afbc_modifier_for_format(uint16_t pixel_format) {
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(pixel_format);
    if (pf == PIPE_FORMAT_NONE) return 0ull;
    if (util_format_is_depth_or_stencil(pf) || util_format_is_compressed(pf)) return 0ull;
    if (util_format_get_num_planes(pf) != 1u) return 0ull;
    const struct pan_format *pfmt = GENX(pan_format_from_pipe_format)(pf);
    if (!pfmt || !pfmt->hw) return 0ull;
    enum pan_afbc_mode mode = pan_afbc_format(11, pf, 0);
    if (mode == PAN_AFBC_MODE_INVALID) return 0ull;
    /* Canonical linear format for YTR so UNORM and sRGB views compute the exact same modifier. */
    enum pipe_format lin_pf = util_format_linear(pf);
    bool use_ytr = pan_afbc_can_ytr(lin_pf) &&
                   !util_format_is_float(lin_pf) &&
                   !util_format_is_pure_integer(lin_pf);
    uint64_t mod = DRM_FORMAT_MOD_ARM_AFBC(
        AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 |
        AFBC_FORMAT_MOD_SPARSE |
        AFBC_FORMAT_MOD_TILED |
        (use_ytr ? AFBC_FORMAT_MOD_YTR : 0ull));
    if (!pan_afbc_check_params(mode, mod)) return 0ull;
    if (!GENX(pan_mod_get_handler)(mod)) return 0ull;
    return mod;
}

NmEmitStatus nm_mali_v11_compute_image_mip_layout(uint32_t width0, uint32_t height0,
                                                  uint16_t pixel_format, uint32_t mip_levels,
                                                  uint32_t array_layers, uint16_t layout,
                                                  NmMaliImageMipLayout *out_layout) {
    if (!out_layout || width0 == 0u || height0 == 0u || mip_levels == 0u ||
        mip_levels > NM_MALI_MAX_MIP_LEVELS || array_layers == 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    memset(out_layout, 0, sizeof(*out_layout));
    if (layout == NM_LAYOUT_LINEAR || layout == NM_LAYOUT_SCANOUT_LINEAR) {
        NmMaliLinearMipLayout lin;
        NmEmitStatus st = nm_mali_v11_compute_linear_mip_layout_ex(
            width0, height0, pixel_format, mip_levels, array_layers, 0u, &lin);
        if (st != NM_EMIT_OK) return st;
        out_layout->width0 = lin.width0;
        out_layout->height0 = lin.height0;
        out_layout->mip_levels = lin.mip_levels;
        out_layout->array_layers = lin.array_layers;
        out_layout->cpp = lin.cpp;
        out_layout->layout = layout;
        for (uint32_t lv = 0u; lv < mip_levels; ++lv) {
            out_layout->level_offset[lv] = lin.level_offset[lv];
            out_layout->level_pitch[lv] = lin.level_pitch[lv];
            out_layout->level_size[lv] = lin.level_size[lv];
            out_layout->level_header_size[lv] = 0u;
        }
        out_layout->layer_size_bytes = lin.layer_size_bytes;
        out_layout->total_bo_bytes = lin.total_bo_bytes;
        return NM_EMIT_OK;
    }
    if (array_layers != 1u || (layout != NM_LAYOUT_TILED_6_3 && layout != NM_LAYOUT_UBWC_4)) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    NmMaliTextureDescParams p;
    memset(&p, 0, sizeof(p));
    p.gpu_va = 0x100000ull; /* synthetic aligned base for layout calculation */
    p.width = width0;
    p.height = height0;
    p.depth_or_layers = 1u;
    p.mip_levels = mip_levels;
    p.sample_count = 1u;
    p.pixel_format = pixel_format;
    p.layout = layout;
    p.tex_type = NM_MALI_TEX_2D;
    NmMaliImageStorage img;
    if (!nm_mali_init_image_from_params(&p, NULL, 0.0f, &img)) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    const bool is_afbc = drm_is_afbc(img.image.props.modifier);
    const bool is_tiled = (img.image.props.modifier == DRM_FORMAT_MOD_ARM_16X16_BLOCK_U_INTERLEAVED);
    if ((layout == NM_LAYOUT_UBWC_4 && !is_afbc) || (layout == NM_LAYOUT_TILED_6_3 && !is_tiled)) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    out_layout->width0 = width0;
    out_layout->height0 = height0;
    out_layout->mip_levels = mip_levels;
    out_layout->array_layers = 1u;
    out_layout->cpp = nm_mali_v11_format_bpp(pixel_format);
    out_layout->layout = layout;
    for (uint32_t lv = 0u; lv < mip_levels; ++lv) {
        const struct pan_image_slice_layout *sl = &img.plane0.layout.slices[lv];
        if (sl->offset_B > UINT32_MAX || sl->size_B > UINT32_MAX) {
            return NM_EMIT_ERR_BOUNDS_OVERFLOW;
        }
        uint32_t lw = (width0 >> lv) ? (width0 >> lv) : 1u;
        out_layout->level_offset[lv] = (uint32_t)sl->offset_B;
        out_layout->level_size[lv] = (uint32_t)sl->size_B;
        out_layout->level_pitch[lv] = align_up_u32(align_up_u32(lw, 16u) * out_layout->cpp, 64u);
        out_layout->level_header_size[lv] = is_afbc ? sl->afbc.header.surface_size_B : 0u;
    }
    out_layout->layer_size_bytes =
        (img.plane0.layout.array_stride_B <= UINT32_MAX) ? (uint32_t)img.plane0.layout.array_stride_B : 0u;
    out_layout->total_bo_bytes = align_up_u64(img.plane0.layout.data_size_B, 4096ull);
    return NM_EMIT_OK;
}

static unsigned char translate_swizzle_ch(uint8_t s, unsigned char identity) {
    switch (s) {
    case NM_MALI_SWIZ_DEFAULT: return identity;
    case NM_MALI_SWIZ_ZERO:    return PIPE_SWIZZLE_0;
    case NM_MALI_SWIZ_ONE:     return PIPE_SWIZZLE_1;
    case NM_MALI_SWIZ_RED:     return PIPE_SWIZZLE_X;
    case NM_MALI_SWIZ_GREEN:   return PIPE_SWIZZLE_Y;
    case NM_MALI_SWIZ_BLUE:    return PIPE_SWIZZLE_Z;
    case NM_MALI_SWIZ_ALPHA:   return PIPE_SWIZZLE_W;
    default:                   return identity;
    }
}

static enum mali_texture_dimension translate_tex_dim(uint32_t tex_type) {
    switch (tex_type) {
    case NM_MALI_TEX_1D:       return MALI_TEXTURE_DIMENSION_1D;
    case NM_MALI_TEX_CUBE:     return MALI_TEXTURE_DIMENSION_CUBE;
    case NM_MALI_TEX_3D:       return MALI_TEXTURE_DIMENSION_3D;
    case NM_MALI_TEX_2D:
    case NM_MALI_TEX_2D_ARRAY:
    case NM_MALI_TEX_2D_MS:
    default:                   return MALI_TEXTURE_DIMENSION_2D;
    }
}

NmEmitStatus nm_mali_v11_pack_buffer_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                                uint32_t out_dwords[16]) {
    if (!out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    memset(out_dwords, 0, 16u * sizeof(uint32_t));
    if (gpu_va == 0ull || size_bytes == 0ull) {
        return NM_EMIT_OK;
    }
    struct mali_buffer_packed *buf = (struct mali_buffer_packed *)out_dwords;
    pan_pack(buf, BUFFER, cfg) {
        cfg.type = MALI_DESCRIPTOR_TYPE_BUFFER;
        cfg.buffer_type = MALI_BUFFER_TYPE_SIMPLE;
        cfg.address = gpu_va;
        cfg.size = (size_bytes > UINT32_MAX) ? UINT32_MAX : (uint32_t)size_bytes;
    }
    return NM_EMIT_OK;
}

NmEmitStatus nm_mali_v11_compute_linear_mip_layout_ex(uint32_t width0, uint32_t height0,
                                                      uint16_t pixel_format, uint32_t mip_levels,
                                                      uint32_t array_layers, uint32_t pitch0_override,
                                                      NmMaliLinearMipLayout *out_layout) {
    if (!out_layout || width0 == 0u || height0 == 0u || mip_levels == 0u ||
        mip_levels > NM_MALI_MAX_MIP_LEVELS || array_layers == 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(pixel_format);
    if (pf == PIPE_FORMAT_NONE) return NM_EMIT_ERR_UNSUPPORTED_FEATURE;

    uint32_t bw = (uint32_t)util_format_get_blockwidth(pf);
    uint32_t bh = (uint32_t)util_format_get_blockheight(pf);
    uint32_t cpp = nm_mali_v11_format_bpp(pixel_format);
    if (cpp == 0u) return NM_EMIT_ERR_UNSUPPORTED_FEATURE;

    memset(out_layout, 0, sizeof(*out_layout));
    out_layout->width0 = width0;
    out_layout->height0 = height0;
    out_layout->mip_levels = mip_levels;
    out_layout->array_layers = array_layers;
    out_layout->cpp = cpp;
    out_layout->pitchalign_shift = 6u; /* 64B row alignment */

    uint32_t cursor = 0u;
    for (uint32_t lv = 0u; lv < mip_levels; ++lv) {
        uint32_t w = (width0 >> lv) ? (width0 >> lv) : 1u;
        uint32_t h = (height0 >> lv) ? (height0 >> lv) : 1u;
        uint32_t blocks_x = (w + bw - 1u) / bw;
        uint32_t blocks_y = (h + bh - 1u) / bh;
        uint32_t min_pitch = blocks_x * cpp;
        uint32_t pitch = (lv == 0u && pitch0_override != 0u)
                             ? pitch0_override
                             : align_up_u32(min_pitch, 64u);
        if (pitch < min_pitch) return NM_EMIT_ERR_INVALID_ALIGNMENT;
        cursor = align_up_u32(cursor, 64u);
        uint32_t lv_sz = pitch * blocks_y;
        out_layout->level_offset[lv] = cursor;
        out_layout->level_pitch[lv] = pitch;
        out_layout->level_size[lv] = lv_sz;
        cursor += lv_sz;
    }

    out_layout->layer_size_bytes = align_up_u32(cursor, 4096u);
    out_layout->total_bo_bytes = (uint64_t)out_layout->layer_size_bytes * (uint64_t)array_layers;
    return NM_EMIT_OK;
}

NmEmitStatus nm_mali_v11_compute_linear_mip_layout(uint32_t width0, uint32_t height0,
                                                   uint16_t pixel_format, uint32_t mip_levels,
                                                   uint32_t array_layers,
                                                   NmMaliLinearMipLayout *out_layout) {
    return nm_mali_v11_compute_linear_mip_layout_ex(width0, height0, pixel_format,
                                                    mip_levels, array_layers, 0u, out_layout);
}

bool nm_mali_init_image_from_params(const NmMaliTextureDescParams *params,
                                    const uint8_t swizzle_rgba[4],
                                    float min_lod_clamp,
                                    NmMaliImageStorage *out) {
    if (!params || !out || params->width == 0u || params->height == 0u) return false;
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(params->pixel_format);
    if (pf == PIPE_FORMAT_NONE) return false;

    const struct pan_format *pfmt = GENX(pan_format_from_pipe_format)(pf);
    if (!pfmt || !pfmt->hw) return false;

    memset(out, 0, sizeof(*out));
    uint32_t mip_levels = params->mip_levels ? params->mip_levels : 1u;
    if (mip_levels > NM_MALI_MAX_MIP_LEVELS) mip_levels = NM_MALI_MAX_MIP_LEVELS;
    uint32_t depth_or_layers = params->depth_or_layers ? params->depth_or_layers : 1u;
    uint32_t samples = params->sample_count ? params->sample_count : 1u;
    enum mali_texture_dimension dim = translate_tex_dim(params->tex_type);

    uint32_t bw = (uint32_t)util_format_get_blockwidth(pf);
    uint32_t bh = (uint32_t)util_format_get_blockheight(pf);
    uint32_t cpp = nm_mali_v11_format_bpp(params->pixel_format);

    bool is_biplanar = (params->pixel_format == NM_FMT_YCBCR_420V ||
                        params->pixel_format == NM_FMT_YCBCR_420F ||
                        params->pixel_format == NM_FMT_YCBCR_P010);
    uint64_t afbc_mod = (params->layout == NM_LAYOUT_UBWC_4 &&
                         dim == MALI_TEXTURE_DIMENSION_2D &&
                         depth_or_layers == 1u && samples == 1u && !is_biplanar)
                            ? nm_mali_v11_afbc_modifier_for_format(params->pixel_format)
                            : 0ull;
    bool use_afbc = (afbc_mod != 0ull);
    bool use_u_tiled = (!use_afbc &&
                        params->layout == NM_LAYOUT_TILED_6_3 &&
                        dim == MALI_TEXTURE_DIMENSION_2D &&
                        depth_or_layers == 1u && samples == 1u &&
                        !is_biplanar && !util_format_is_compressed(pf));

    out->image.props.modifier = use_afbc
                                    ? afbc_mod
                                    : (use_u_tiled ? DRM_FORMAT_MOD_ARM_16X16_BLOCK_U_INTERLEAVED
                                                   : DRM_FORMAT_MOD_LINEAR);
    out->image.props.format = pf;
    out->image.props.extent_px.width = params->width;
    out->image.props.extent_px.height = params->height;
    out->image.props.extent_px.depth = (dim == MALI_TEXTURE_DIMENSION_3D) ? depth_or_layers : 1u;
    out->image.props.nr_samples = samples;
    out->image.props.dim = dim;
    out->image.props.nr_slices = mip_levels;
    out->image.props.array_size = (dim == MALI_TEXTURE_DIMENSION_3D) ? 1u : depth_or_layers;
    out->image.props.crc = false;
    out->image.mod_handler = GENX(pan_mod_get_handler)(out->image.props.modifier);
    if (!out->image.mod_handler) return false;

    /* Plane 0 layout */
    out->plane0.base = params->gpu_va;
    out->image.planes[0] = &out->plane0;
    if (use_afbc || use_u_tiled) {
        if (!pan_image_layout_init(11, &out->image, 0, NULL)) {
            return false;
        }
    } else {
        uint64_t cursor = 0ull;
        for (uint32_t lv = 0u; lv < mip_levels; ++lv) {
            uint32_t w = (params->width >> lv) ? (params->width >> lv) : 1u;
            uint32_t h = (params->height >> lv) ? (params->height >> lv) : 1u;
            uint32_t d = (dim == MALI_TEXTURE_DIMENSION_3D)
                             ? ((depth_or_layers >> lv) ? (depth_or_layers >> lv) : 1u)
                             : 1u;
            uint32_t bx = (w + bw - 1u) / bw;
            uint32_t by = (h + bh - 1u) / bh;
            uint32_t pitch;
            if (lv == 0u && params->stride_bytes != 0u) {
                if (samples > 1u &&
                    (params->stride_bytes % samples) == 0u &&
                    (params->stride_bytes / samples) >= bx * cpp) {
                    /* NativeMetal linear MSAA BOs allocate bpr = single_sample_pitch * samples
                     * and BO_SIZE = bpr * height. Mali Valhall stores linear MSAA as `samples`
                     * separate 2D planes: sample s at base + s * surface_stride_B + y * row_stride_B.
                     * Using row_stride_B = bpr / samples and surface_stride_B = row_stride_B * by
                     * keeps samples * surface_stride_B == bpr * by <= BO_SIZE with zero overrun! */
                    pitch = params->stride_bytes / samples;
                } else {
                    pitch = params->stride_bytes;
                }
            } else {
                pitch = align_up_u32(bx * cpp, 64u);
            }
            uint64_t surf_stride = (uint64_t)pitch * (uint64_t)by;
            if (lv == 0u && params->array_pitch_bytes != 0u &&
                dim == MALI_TEXTURE_DIMENSION_3D) {
                surf_stride = params->array_pitch_bytes;
            }
            cursor = align_up_u64(cursor, 64ull);
            out->plane0.layout.slices[lv].offset_B = cursor;
            out->plane0.layout.slices[lv].tiled_or_linear.row_stride_B = pitch;
            out->plane0.layout.slices[lv].tiled_or_linear.surface_stride_B = surf_stride;
            out->plane0.layout.slices[lv].size_B = surf_stride * (uint64_t)d * (uint64_t)samples;
            cursor += out->plane0.layout.slices[lv].size_B;
        }
        uint64_t arr_stride = (dim != MALI_TEXTURE_DIMENSION_3D &&
                               params->array_pitch_bytes != 0u &&
                               (uint64_t)params->array_pitch_bytes >= cursor)
                                  ? (uint64_t)params->array_pitch_bytes
                                  : align_up_u64(cursor, 4096ull);
        out->plane0.layout.array_stride_B = arr_stride;
        out->plane0.layout.data_size_B = arr_stride * (uint64_t)out->image.props.array_size;
    }

    /* Optional Plane 1 (bi-planar YCbCr UV plane) */
    if (is_biplanar && params->plane1_gpu_va != 0ull) {
        uint32_t uv_w = (params->width + 1u) >> 1;
        uint32_t uv_h = (params->height + 1u) >> 1;
        uint32_t uv_cpp = (params->pixel_format == NM_FMT_YCBCR_P010) ? 4u : 2u;
        uint32_t uv_pitch = params->plane1_stride_bytes
                                ? params->plane1_stride_bytes
                                : align_up_u32(uv_w * uv_cpp, 64u);
        out->plane1.base = params->plane1_gpu_va;
        out->plane1.layout.slices[0].offset_B = 0ull;
        out->plane1.layout.slices[0].tiled_or_linear.row_stride_B = uv_pitch;
        out->plane1.layout.slices[0].tiled_or_linear.surface_stride_B =
            (uint64_t)uv_pitch * (uint64_t)uv_h;
        out->plane1.layout.slices[0].size_B = (uint64_t)uv_pitch * (uint64_t)uv_h;
        out->plane1.layout.array_stride_B = align_up_u64(out->plane1.layout.slices[0].size_B, 4096ull);
        out->plane1.layout.data_size_B = out->plane1.layout.array_stride_B;
        out->image.planes[1] = &out->plane1;
    }

    out->view.format = pf;
    out->view.dim = dim;
    out->view.first_level = 0u;
    out->view.last_level = mip_levels - 1u;
    out->view.first_layer_or_z_slice = 0u;
    out->view.last_layer_or_z_slice = depth_or_layers - 1u;
    out->view.min_lod = min_lod_clamp;
    out->view.nr_samples = samples;

    if (swizzle_rgba) {
        out->view.swizzle[0] = translate_swizzle_ch(swizzle_rgba[0], PIPE_SWIZZLE_X);
        out->view.swizzle[1] = translate_swizzle_ch(swizzle_rgba[1], PIPE_SWIZZLE_Y);
        out->view.swizzle[2] = translate_swizzle_ch(swizzle_rgba[2], PIPE_SWIZZLE_Z);
        out->view.swizzle[3] = translate_swizzle_ch(swizzle_rgba[3], PIPE_SWIZZLE_W);
    } else {
        /* PIPE_FORMAT_A8_UNORM already applies 000R in pan_format.c; identity view swizzle preserves it. */
        out->view.swizzle[0] = PIPE_SWIZZLE_X;
        out->view.swizzle[1] = PIPE_SWIZZLE_Y;
        out->view.swizzle[2] = PIPE_SWIZZLE_Z;
        out->view.swizzle[3] = PIPE_SWIZZLE_W;
    }

    out->view.planes[0].image = &out->image;
    out->view.planes[0].plane_idx = 0u;
    if (out->image.planes[1]) {
        out->view.planes[1].image = &out->image;
        out->view.planes[1].plane_idx = 1u;
    }
    return true;
}

bool nm_mali_init_rt_image(uint64_t va, uint32_t width, uint32_t height,
                           uint32_t stride_bytes, uint32_t array_pitch_bytes,
                           uint16_t pixel_format, uint16_t layout, uint32_t sample_count,
                           bool is_stencil_plane_of_d32s8,
                           NmMaliImageStorage *out) {
    NmMaliTextureDescParams p;
    memset(&p, 0, sizeof(p));
    p.gpu_va = va;
    p.width = width;
    p.height = height;
    p.depth_or_layers = 1u;
    p.mip_levels = 1u;
    p.sample_count = sample_count ? sample_count : 1u;
    p.tex_type = (p.sample_count > 1u) ? NM_MALI_TEX_2D_MS : NM_MALI_TEX_2D;
    if (layout == NM_LAYOUT_UBWC_4 && !is_stencil_plane_of_d32s8 && p.sample_count == 1u &&
        nm_mali_v11_afbc_modifier_for_format(pixel_format) != 0ull) {
        p.layout = NM_LAYOUT_UBWC_4;
    } else if (layout == NM_LAYOUT_TILED_6_3 && !is_stencil_plane_of_d32s8 && p.sample_count == 1u) {
        p.layout = NM_LAYOUT_TILED_6_3;
    } else {
        p.layout = NM_LAYOUT_LINEAR;
    }

    if (is_stencil_plane_of_d32s8) {
        /* Separate S8 plane immediately following the Z32F plane inside a D32F_S8 BO.
         * Must match nm_mali_compute_linear_depth_layout(): per-sample row aligned to 64B first,
         * then multiplied by sample_count, and z_bytes = align4k(z_pitch_total * height).
         * Never use array_pitch_bytes here: for D32F_S8, array_pitch_bytes is dl.layer_size
         * (z_plane + s_plane), which would point past the end of the BO! */
        uint32_t z_pitch_total = stride_bytes
                                     ? stride_bytes
                                     : (align_up_u32(width * 4u, 64u) * p.sample_count);
        uint64_t z_bytes = align_up_u64((uint64_t)z_pitch_total * (uint64_t)height, 4096ull);
        p.gpu_va = va + z_bytes;
        p.pixel_format = NM_FMT_STENCIL8;
        p.stride_bytes = align_up_u32(width, 64u) * p.sample_count;
        p.array_pitch_bytes = 0u;
    } else {
        p.pixel_format = pixel_format;
        p.stride_bytes = stride_bytes;
        p.array_pitch_bytes = array_pitch_bytes;
    }

    return nm_mali_init_image_from_params(&p, NULL, 0.0f, out);
}

uint32_t nm_mali_v11_texture_planes_bytes(const NmMaliTextureDescParams *params) {
    NmMaliImageStorage img;
    if (!nm_mali_init_image_from_params(params, NULL, 0.0f, &img)) return 0u;
    return GENX(pan_texture_estimate_payload_size)(&img.view);
}

NmEmitStatus nm_mali_v11_pack_texture_descriptor_ex(const NmMaliTextureDescParams *params,
                                                    uint64_t slot_gpu_va,
                                                    void *ext_planes_cpu,
                                                    uint64_t ext_planes_gpu_va,
                                                    uint32_t ext_planes_bytes,
                                                    const uint8_t swizzle_rgba[4],
                                                    float min_lod_clamp,
                                                    int is_storage,
                                                    uint32_t out_dwords[16]) {
    if (!params || !out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    memset(out_dwords, 0, 16u * sizeof(uint32_t));

    if (params->tex_type == NM_MALI_TEX_BUFFER) {
        /* Texture buffer uses MALI_BUFFER descriptor in slot+0. */
        uint64_t sz = (uint64_t)params->stride_bytes;
        if (sz == 0ull) sz = (uint64_t)params->width * (uint64_t)nm_mali_v11_format_bpp(params->pixel_format);
        return nm_mali_v11_pack_buffer_descriptor(params->gpu_va, sz, out_dwords);
    }

    NmMaliImageStorage img;
    if (!nm_mali_init_image_from_params(params, swizzle_rgba, min_lod_clamp, &img)) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }

    uint32_t need_bytes = GENX(pan_texture_estimate_payload_size)(&img.view);
    struct pan_ptr payload;
    if (ext_planes_cpu && ext_planes_gpu_va != 0ull) {
        if (ext_planes_bytes < need_bytes) return NM_EMIT_ERR_OUT_OF_CAPACITY;
        payload.cpu = ext_planes_cpu;
        payload.gpu = ext_planes_gpu_va;
    } else {
        if (need_bytes > 32u || slot_gpu_va == 0ull) {
            return NM_EMIT_ERR_OUT_OF_CAPACITY;
        }
        /* Single MALI_PLANE fits inline in the second 32B half of the 64B bindless slot! */
        payload.cpu = (void *)(out_dwords + 8);
        payload.gpu = slot_gpu_va + 32ull;
    }

    struct mali_texture_packed *tex = (struct mali_texture_packed *)out_dwords;
    if (is_storage && !util_format_is_compressed(img.view.format)) {
        GENX(pan_storage_texture_emit)(&img.view, tex, &payload);
    } else {
        GENX(pan_sampled_texture_emit)(&img.view, tex, &payload);
    }
    return NM_EMIT_OK;
}

NmEmitStatus nm_mali_v11_pack_texture_descriptor(const NmMaliTextureDescParams *params,
                                                 uint64_t slot_gpu_va,
                                                 uint32_t out_dwords[16]) {
    return nm_mali_v11_pack_texture_descriptor_ex(params, slot_gpu_va, NULL, 0ull, 0u,
                                                  NULL, 0.0f, 0, out_dwords);
}

static enum mali_wrap_mode translate_wrap_mode(uint32_t mode) {
    switch (mode) {
    case NM_MALI_ADDR_CLAMP_TO_EDGE:   return MALI_WRAP_MODE_CLAMP_TO_EDGE;
    case NM_MALI_ADDR_REPEAT:          return MALI_WRAP_MODE_REPEAT;
    case NM_MALI_ADDR_MIRROR_REPEAT:   return MALI_WRAP_MODE_MIRRORED_REPEAT;
    case NM_MALI_ADDR_CLAMP_TO_BORDER: return MALI_WRAP_MODE_CLAMP_TO_BORDER;
    case NM_MALI_ADDR_MIRROR_CLAMP:    return MALI_WRAP_MODE_MIRRORED_CLAMP_TO_EDGE;
    default:                           return MALI_WRAP_MODE_CLAMP_TO_EDGE;
    }
}

NmEmitStatus nm_mali_v11_pack_sampler_descriptor(const NmMaliSamplerDescParams *params,
                                                 uint32_t out_dwords[16]) {
    if (!params || !out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    memset(out_dwords, 0, 16u * sizeof(uint32_t));

    bool use_aniso = (params->max_anisotropy > 1u);
    uint32_t border[4] = {0u, 0u, 0u, 0u};
    const uint32_t f_one = 0x3f800000u;
    if (params->border_color == NM_MALI_BORDER_OPAQUE_BLACK) {
        border[3] = f_one;
    } else if (params->border_color == NM_MALI_BORDER_OPAQUE_WHITE) {
        border[0] = border[1] = border[2] = border[3] = f_one;
    }

    struct mali_sampler_packed *samp = (struct mali_sampler_packed *)out_dwords;
    pan_pack(samp, SAMPLER, cfg) {
        cfg.magnify_nearest = (params->mag_filter == NM_MALI_FILTER_NEAREST);
        cfg.minify_nearest = (params->min_filter == NM_MALI_FILTER_NEAREST);
        if (params->mip_filter == NM_MALI_MIP_LINEAR) {
            cfg.mipmap_mode = use_aniso ? MALI_MIPMAP_MODE_PERFORMANCE_TRILINEAR
                                        : MALI_MIPMAP_MODE_TRILINEAR;
        } else {
            cfg.mipmap_mode = MALI_MIPMAP_MODE_NEAREST;
        }
        cfg.normalized_coordinates = (params->unnormalized_coords == 0u);
        cfg.clamp_integer_array_indices = false;
        if (cfg.minify_nearest && cfg.magnify_nearest) {
            cfg.round_to_nearest_even = false;
        }
        cfg.lod_bias = params->lod_bias;
        cfg.minimum_lod = (params->mip_filter == NM_MALI_MIP_NONE) ? 0.0f : params->lod_min_clamp;
        cfg.maximum_lod = (params->mip_filter == NM_MALI_MIP_NONE) ? 0.0f : params->lod_max_clamp;
        cfg.wrap_mode_s = translate_wrap_mode(params->addr_s);
        cfg.wrap_mode_t = translate_wrap_mode(params->addr_t);
        cfg.wrap_mode_r = params->unnormalized_coords
                              ? MALI_WRAP_MODE_CLAMP_TO_EDGE
                              : translate_wrap_mode(params->addr_r);
        cfg.seamless_cube_map = true;
        cfg.compare_function = params->compare_enable
                                   ? pan_flip_compare_func(nm_mali_compare_func(params->compare_func))
                                   : MALI_FUNC_NEVER;
        cfg.border_color_r = border[0];
        cfg.border_color_g = border[1];
        cfg.border_color_b = border[2];
        cfg.border_color_a = border[3];
        if (use_aniso) {
            cfg.maximum_anisotropy = (params->max_anisotropy > 16u) ? 16u : params->max_anisotropy;
            cfg.lod_algorithm = MALI_LOD_ALGORITHM_ANISOTROPIC;
        }
        cfg.reduction_mode = MALI_REDUCTION_MODE_AVERAGE;
    }
    return NM_EMIT_OK;
}

void nm_mali_v11_pack_dummy_sampler(uint32_t out_dwords[8]) {
    if (!out_dwords) return;
    memset(out_dwords, 0, 8u * sizeof(uint32_t));
    struct mali_sampler_packed *samp = (struct mali_sampler_packed *)out_dwords;
    pan_pack(samp, SAMPLER, cfg) {
        cfg.clamp_integer_array_indices = false;
        cfg.normalized_coordinates = false;
        cfg.minify_nearest = true;
        cfg.magnify_nearest = true;
    }
}

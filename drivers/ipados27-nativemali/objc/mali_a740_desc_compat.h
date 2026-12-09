/* SPDX-License-Identifier: MIT */
/* Mali-G615 Valhall v11 descriptor compatibility layer for NativeMaliMetalV2.mm.
 * Maps all 64-byte bindless slot constants and buffer/sampler/texture packers directly to
 * native Mali-G615 Valhall v11 descriptors (`descriptors_mali_v11.h`) — zero Adreno PM4/UBWC code. */
#ifndef NATIVE_METAL_MALI_A740_DESC_COMPAT_H
#define NATIVE_METAL_MALI_A740_DESC_COMPAT_H

#include "csf_mali_v11/descriptors_mali_v11.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NM_A740_BINDLESS_DESC_DWORDS         NM_MALI_BINDLESS_DESC_DWORDS
#define NM_A740_BINDLESS_DESC_BYTES          NM_MALI_BINDLESS_DESC_BYTES
#define NM_A740_BINDLESS_SLOT_COUNT          UINT32_C(200)
#define NM_A740_BINDLESS_TABLE_BYTES         UINT32_C(16384)
#define NM_A740_SLOT_ARGBUF_BASE             NM_MALI_SLOT_ARGBUF_BASE
#define NM_A740_SLOT_ARGBUF_STRIDE           UINT32_C(32)
#define NM_A740_BINDLESS_ARGBUF_SLOT_COUNT   NM_MALI_BINDLESS_ARGBUF_SLOT_COUNT
#define NM_A740_BINDLESS_ARGBUF_TABLE_BYTES  NM_MALI_BINDLESS_ARGBUF_TABLE_BYTES

#define NM_A740_SLOT_BUFFER_BASE             NM_MALI_SLOT_BUFFER_BASE
#define NM_A740_SLOT_BUFFER_MAX              NM_MALI_SLOT_BUFFER_MAX
#define NM_A740_SLOT_BUF_VA_TABLE            NM_MALI_SLOT_BUF_VA_TABLE
#define NM_A740_SLOT_TEXTURE_BASE            NM_MALI_SLOT_TEXTURE_BASE
#define NM_A740_SLOT_TEXTURE_MAX             NM_MALI_SLOT_TEXTURE_MAX
#define NM_A740_SLOT_SAMPLER_BASE            NM_MALI_SLOT_SAMPLER_BASE
#define NM_A740_SLOT_SAMPLER_MAX             NM_MALI_SLOT_SAMPLER_MAX
#define NM_A740_SLOT_INLINE_SAMP_BASE        NM_MALI_SLOT_INLINE_SAMP_BASE
#define NM_A740_SLOT_INLINE_SAMP_MAX         NM_MALI_SLOT_INLINE_SAMP_MAX
#define NM_A740_SLOT_FB_FETCH_BASE           NM_MALI_SLOT_FB_FETCH_BASE
#define NM_A740_SLOT_FB_FETCH_MAX            NM_MALI_SLOT_FB_FETCH_MAX

#define NM_A740_TEX_1D                       NM_MALI_TEX_1D
#define NM_A740_TEX_2D                       NM_MALI_TEX_2D
#define NM_A740_TEX_CUBE                     NM_MALI_TEX_CUBE
#define NM_A740_TEX_3D                       NM_MALI_TEX_3D
#define NM_A740_TEX_BUFFER                   NM_MALI_TEX_BUFFER
#define NM_A740_TEX_2D_ARRAY                 NM_MALI_TEX_2D_ARRAY
#define NM_A740_TEX_2D_MS                    NM_MALI_TEX_2D_MS

#define NM_A740_FILTER_NEAREST               NM_MALI_FILTER_NEAREST
#define NM_A740_FILTER_LINEAR                NM_MALI_FILTER_LINEAR

#define NM_A740_MIP_NONE                     NM_MALI_MIP_NONE
#define NM_A740_MIP_NEAREST                  NM_MALI_MIP_NEAREST
#define NM_A740_MIP_LINEAR                   NM_MALI_MIP_LINEAR

#define NM_A740_ADDR_CLAMP_TO_EDGE           NM_MALI_ADDR_CLAMP_TO_EDGE
#define NM_A740_ADDR_REPEAT                  NM_MALI_ADDR_REPEAT
#define NM_A740_ADDR_MIRROR_REPEAT           NM_MALI_ADDR_MIRROR_REPEAT
#define NM_A740_ADDR_CLAMP_TO_BORDER         NM_MALI_ADDR_CLAMP_TO_BORDER
#define NM_A740_ADDR_MIRROR_CLAMP            NM_MALI_ADDR_MIRROR_CLAMP

#define NM_A740_BORDER_TRANSPARENT_BLACK     NM_MALI_BORDER_TRANSPARENT_BLACK
#define NM_A740_BORDER_OPAQUE_BLACK          NM_MALI_BORDER_OPAQUE_BLACK
#define NM_A740_BORDER_OPAQUE_WHITE          NM_MALI_BORDER_OPAQUE_WHITE

#define NM_A740_SWIZ_DEFAULT                 NM_MALI_SWIZ_DEFAULT
#define NM_A740_SWIZ_ZERO                    NM_MALI_SWIZ_ZERO
#define NM_A740_SWIZ_ONE                     NM_MALI_SWIZ_ONE
#define NM_A740_SWIZ_RED                     NM_MALI_SWIZ_RED
#define NM_A740_SWIZ_GREEN                   NM_MALI_SWIZ_GREEN
#define NM_A740_SWIZ_BLUE                    NM_MALI_SWIZ_BLUE
#define NM_A740_SWIZ_ALPHA                   NM_MALI_SWIZ_ALPHA

#define NM_A740_MAX_MIP_LEVELS               NM_MALI_MAX_MIP_LEVELS
#define NM_A740_UBWC_MIN_WIDTH               UINT32_C(0x7FFFFFFF) /* UBWC disabled on Mali */

typedef NmMaliTextureDescParams  NmA740TextureDescParams;
typedef NmMaliSamplerDescParams  NmA740SamplerDescParams;
typedef NmMaliLinearMipLayout    NmA740LinearMipLayout;

static inline NmEmitStatus nm_a740_pack_buffer_descriptor(uint64_t va, uint64_t size_bytes, uint32_t out_dwords[16]) {
    return nm_mali_v11_pack_buffer_descriptor(va, size_bytes, out_dwords);
}

static inline NmEmitStatus nm_a740_pack_ubo_descriptor(uint64_t va, uint64_t size_bytes, uint32_t out_dwords[16]) {
    return nm_mali_v11_pack_buffer_descriptor(va, size_bytes, out_dwords);
}

static inline NmEmitStatus nm_a740_pack_sampler_descriptor(const NmA740SamplerDescParams *params, uint32_t out_dwords[16]) {
    return nm_mali_v11_pack_sampler_descriptor(params, out_dwords);
}

/* Native Mali-G615 linear depth/stencil layout (matches csf_mali_v11.c separate Z32F + S8 planes!). */
typedef struct NmMaliLinearDepthLayout {
    uint32_t z_pitch;
    uint32_t s_pitch;
    uint64_t z_plane_bytes;
    uint64_t s_plane_bytes;
    uint64_t layer_size;
    uint64_t total_bo_bytes;
} NmMaliLinearDepthLayout;

static inline NmEmitStatus nm_mali_compute_linear_depth_layout(uint32_t width,
                                                               uint32_t height,
                                                               uint16_t pixel_format,
                                                               uint32_t sample_count,
                                                               uint32_t layers,
                                                               NmMaliLinearDepthLayout *out) {
    if (!out || width == 0u || height == 0u || layers == 0u) return NM_EMIT_ERR_INVALID_ARGUMENT;
    uint32_t sc = sample_count ? sample_count : 1u;
    if (sc != 1u && sc != 2u && sc != 4u) return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    uint32_t z_bpp = 0u;
    bool has_sep_s8 = false;
    switch (pixel_format) {
        case NM_FMT_DEPTH32_FLOAT:          z_bpp = 4u; break;
        case NM_FMT_DEPTH16_UNORM:          z_bpp = 2u; break;
        case NM_FMT_STENCIL8:               z_bpp = 1u; break;
        case NM_FMT_DEPTH32_FLOAT_STENCIL8: z_bpp = 4u; has_sep_s8 = true; break;
        default: return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    /* Mali-G615 Valhall stores linear MSAA as `sc` separate 2D sample planes.
     * Align each per-sample row to 64B first, then multiply by `sc` so `z_pitch / sc`
     * and `s_pitch / sc` are exact 64B-aligned single-sample row strides and
     * `z_plane` / `s_plane` fit all `sc` planes with zero overrun. */
    uint64_t z_sample_row = ((uint64_t)width * (uint64_t)z_bpp + 63ull) & ~63ull;
    uint32_t z_pitch = (uint32_t)(z_sample_row * (uint64_t)sc);
    uint64_t z_plane = (((uint64_t)z_pitch * (uint64_t)height) + 4095ull) & ~4095ull;
    uint32_t s_pitch = 0u;
    uint64_t s_plane = 0ull;
    if (has_sep_s8) {
        uint64_t s_sample_row = ((uint64_t)width + 63ull) & ~63ull;
        s_pitch = (uint32_t)(s_sample_row * (uint64_t)sc);
        s_plane = (((uint64_t)s_pitch * (uint64_t)height) + 4095ull) & ~4095ull;
    }
    out->z_pitch = z_pitch;
    out->s_pitch = s_pitch;
    out->z_plane_bytes = z_plane;
    out->s_plane_bytes = s_plane;
    out->layer_size = z_plane + s_plane;
    out->total_bo_bytes = out->layer_size * (uint64_t)layers;
    return NM_EMIT_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* NATIVE_METAL_MALI_A740_DESC_COMPAT_H */

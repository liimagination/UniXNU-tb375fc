/* SPDX-License-Identifier: MIT */
/* Mali-G615 Valhall v11 (0xb8a31030) 64-byte Bindless Descriptor Packer (C11/C++/ObjC++ ABI).
 * Uses Mesa 85fda3b36405 generated v11_pack.h + libpan-arch-v11 + libpan-format-v11 exclusively.
 * Matches air-to-valhall Table 1 deterministic 64-byte slot map (mali_idx = slot * 2):
 *   0..30     : [[buffer(0..30)]]          (32B MALI_BUFFER @ +0)
 *   31        : internal 32x u64 buf VA    (32B MALI_BUFFER @ +0)
 *   32..159   : [[texture(0..127)]]        (32B MALI_TEXTURE @ +0, inline 32B MALI_PLANE @ +32)
 *   160..175  : [[sampler(0..15)]]         (32B MALI_SAMPLER @ +0)
 *   176..191  : inline constexpr samplers  (32B MALI_SAMPLER @ +0)
 *   192..199  : framebuffer fetch color0-7 (32B MALI_TEXTURE @ +0, inline 32B MALI_PLANE @ +32)
 *   256+B*32+F: argument buffer fields     (slots 256..1279)
 */
#ifndef NATIVE_METAL_DESCRIPTORS_MALI_V11_H
#define NATIVE_METAL_DESCRIPTORS_MALI_V11_H

#include <stddef.h>
#include <stdint.h>

#include "native_metal/command_batch.h"
#include "native_metal/resource_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NM_MALI_BINDLESS_DESC_DWORDS         UINT32_C(16)
#define NM_MALI_BINDLESS_DESC_BYTES          UINT32_C(64)
#define NM_MALI_BINDLESS_SLOT_COUNT          UINT32_C(200)
#define NM_MALI_BINDLESS_TABLE_BYTES         UINT32_C(16384)
#define NM_MALI_SLOT_ARGBUF_BASE             UINT32_C(256)
#define NM_MALI_SLOT_ARGBUF_STRIDE           UINT32_C(32)
#define NM_MALI_BINDLESS_ARGBUF_SLOT_COUNT   UINT32_C(1280)
#define NM_MALI_BINDLESS_ARGBUF_TABLE_BYTES  UINT32_C(81920)

#define NM_MALI_SLOT_BUFFER_BASE             UINT32_C(0)
#define NM_MALI_SLOT_BUFFER_MAX              UINT32_C(31)
#define NM_MALI_SLOT_BUF_VA_TABLE            UINT32_C(31)
#define NM_MALI_SLOT_TEXTURE_BASE            UINT32_C(32)
#define NM_MALI_SLOT_TEXTURE_MAX             UINT32_C(128)
#define NM_MALI_SLOT_SAMPLER_BASE            UINT32_C(160)
#define NM_MALI_SLOT_SAMPLER_MAX             UINT32_C(16)
#define NM_MALI_SLOT_INLINE_SAMP_BASE        UINT32_C(176)
#define NM_MALI_SLOT_INLINE_SAMP_MAX         UINT32_C(16)
#define NM_MALI_SLOT_FB_FETCH_BASE           UINT32_C(192)
#define NM_MALI_SLOT_FB_FETCH_MAX            UINT32_C(8)

enum NmMaliTexType {
    NM_MALI_TEX_1D       = 0,
    NM_MALI_TEX_2D       = 1,
    NM_MALI_TEX_CUBE     = 2,
    NM_MALI_TEX_3D       = 3,
    NM_MALI_TEX_BUFFER   = 4,
    NM_MALI_TEX_2D_ARRAY = 5,
    NM_MALI_TEX_2D_MS    = 6,
};

enum NmMaliTexFilter {
    NM_MALI_FILTER_NEAREST = 0,
    NM_MALI_FILTER_LINEAR  = 1,
};

enum NmMaliMipFilter {
    NM_MALI_MIP_NONE    = 0,
    NM_MALI_MIP_NEAREST = 1,
    NM_MALI_MIP_LINEAR  = 2,
};

enum NmMaliAddressMode {
    NM_MALI_ADDR_CLAMP_TO_EDGE   = 0,
    NM_MALI_ADDR_REPEAT          = 1,
    NM_MALI_ADDR_MIRROR_REPEAT   = 2,
    NM_MALI_ADDR_CLAMP_TO_BORDER = 3,
    NM_MALI_ADDR_MIRROR_CLAMP    = 4,
};

enum NmMaliBorderColor {
    NM_MALI_BORDER_TRANSPARENT_BLACK = 0,
    NM_MALI_BORDER_OPAQUE_BLACK      = 1,
    NM_MALI_BORDER_OPAQUE_WHITE      = 2,
};

enum NmMaliTexSwizzle {
    NM_MALI_SWIZ_DEFAULT = 0,
    NM_MALI_SWIZ_ZERO    = 1,
    NM_MALI_SWIZ_ONE     = 2,
    NM_MALI_SWIZ_RED     = 3,
    NM_MALI_SWIZ_GREEN   = 4,
    NM_MALI_SWIZ_BLUE    = 5,
    NM_MALI_SWIZ_ALPHA   = 6,
};

#define NM_MALI_MAX_MIP_LEVELS UINT32_C(15)

typedef struct NmMaliLinearMipLayout {
    uint32_t width0;
    uint32_t height0;
    uint32_t mip_levels;
    uint32_t array_layers;
    uint32_t cpp;
    uint32_t pitchalign_shift; /* 6 => 64-byte alignment */
    uint32_t level_offset[NM_MALI_MAX_MIP_LEVELS];
    uint32_t level_pitch[NM_MALI_MAX_MIP_LEVELS];
    uint32_t level_size[NM_MALI_MAX_MIP_LEVELS];
    uint32_t layer_size_bytes;
    uint64_t total_bo_bytes;
} NmMaliLinearMipLayout;

typedef struct NmMaliImageMipLayout {
    uint32_t width0;
    uint32_t height0;
    uint32_t mip_levels;
    uint32_t array_layers;
    uint32_t cpp;
    uint16_t layout;
    uint16_t reserved;
    uint32_t level_offset[NM_MALI_MAX_MIP_LEVELS];
    uint32_t level_pitch[NM_MALI_MAX_MIP_LEVELS];
    uint32_t level_size[NM_MALI_MAX_MIP_LEVELS];
    uint32_t level_header_size[NM_MALI_MAX_MIP_LEVELS]; /* AFBC header bytes per mip (0 for non-AFBC) */
    uint32_t layer_size_bytes;
    uint64_t total_bo_bytes;
} NmMaliImageMipLayout;

typedef struct NmMaliTextureDescParams {
    uint64_t gpu_va;
    uint64_t plane1_gpu_va;      /* Non-zero for bi-planar YCbCr (420v/420f/P010) */
    uint32_t width;
    uint32_t height;
    uint32_t depth_or_layers;    /* >= 1 (for CUBE, divisible by 6) */
    uint32_t stride_bytes;       /* Plane 0 row pitch in bytes */
    uint32_t plane1_stride_bytes;/* Plane 1 UV row pitch for bi-planar YCbCr */
    uint32_t array_pitch_bytes;  /* Layer/slice stride in bytes (0 => height * stride_bytes) */
    uint32_t mip_levels;         /* >= 1 */
    uint32_t sample_count;       /* 1, 2, 4, or 8 */
    uint16_t pixel_format;       /* NmPixelFormat */
    uint16_t layout;             /* NmImageLayout (NM_LAYOUT_LINEAR / NM_LAYOUT_SCANOUT_LINEAR) */
    uint32_t tex_type;           /* NmMaliTexType */
    uint32_t chroma_midpoint_x;
    uint32_t chroma_midpoint_y;
} NmMaliTextureDescParams;

typedef struct NmMaliSamplerDescParams {
    uint32_t min_filter;           /* NmMaliTexFilter */
    uint32_t mag_filter;           /* NmMaliTexFilter */
    uint32_t mip_filter;           /* NmMaliMipFilter */
    uint32_t max_anisotropy;       /* 1..16 */
    uint32_t addr_s;               /* NmMaliAddressMode */
    uint32_t addr_t;               /* NmMaliAddressMode */
    uint32_t addr_r;               /* NmMaliAddressMode */
    uint32_t compare_enable;       /* 0 or 1 */
    uint32_t compare_func;         /* NmCompareFunc */
    uint32_t unnormalized_coords;  /* 0 or 1 */
    uint32_t border_color;         /* NmMaliBorderColor */
    uint32_t chroma_linear;        /* 0 or 1 */
    float    lod_min_clamp;
    float    lod_max_clamp;
    float    lod_bias;
} NmMaliSamplerDescParams;

/* Bytes per pixel (or per 4x4 block for BCn) for an NmPixelFormat. Returns 0 if unknown. */
uint32_t nm_mali_v11_format_bpp(uint16_t pixel_format);

/* Optimal Mali-G615 Valhall v11 AFBC 16x16 DRM modifier for a color format (0 if unsupported).
 * Uses canonical linear-equivalent format for YTR selection so UNORM and sRGB views match bit-for-bit. */
uint64_t nm_mali_v11_afbc_modifier_for_format(uint16_t pixel_format);

/* Compute exact Mali-G615 Valhall v11 mipmap layout for LINEAR, TILED_6_3 (16x16 U-interleaved),
 * or UBWC_4 (AFBC 16x16 SPARSE|TILED[|YTR]). */
NmEmitStatus nm_mali_v11_compute_image_mip_layout(uint32_t width0, uint32_t height0,
                                                  uint16_t pixel_format, uint32_t mip_levels,
                                                  uint32_t array_layers, uint16_t layout,
                                                  NmMaliImageMipLayout *out_layout);

/* Pack a 32B MALI_BUFFER descriptor into the first 8 dwords of a 64B bindless slot (words 8..15 zeroed). */
NmEmitStatus nm_mali_v11_pack_buffer_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                                uint32_t out_dwords[16]);

/* Compute exact Mali Valhall linear mipmap + array-layer layout. */
NmEmitStatus nm_mali_v11_compute_linear_mip_layout(uint32_t width0, uint32_t height0,
                                                   uint16_t pixel_format, uint32_t mip_levels,
                                                   uint32_t array_layers,
                                                   NmMaliLinearMipLayout *out_layout);

NmEmitStatus nm_mali_v11_compute_linear_mip_layout_ex(uint32_t width0, uint32_t height0,
                                                      uint16_t pixel_format, uint32_t mip_levels,
                                                      uint32_t array_layers, uint32_t pitch0_override,
                                                      NmMaliLinearMipLayout *out_layout);

/* Query required MALI_PLANE payload size in bytes for a texture.
 * If <= 32 bytes (single mip, single layer/slice, single plane), the MALI_PLANE fits inline
 * at out_dwords[8..15] (slot_gpu_va + 32) and no external plane buffer is needed! */
uint32_t nm_mali_v11_texture_planes_bytes(const NmMaliTextureDescParams *params);

/* Pack a Mali v11 MALI_TEXTURE descriptor into out_dwords[0..7].
 * - For single-plane textures (planes_bytes <= 32): packs MALI_PLANE inline into out_dwords[8..15]
 *   and sets MALI_TEXTURE.surfaces = slot_gpu_va + 32 (if ext_planes_cpu == NULL).
 * - For multi-mip / array / cube / 3D / YCbCr textures (planes_bytes > 32): caller MUST provide
 *   ext_planes_cpu, ext_planes_gpu_va (64B aligned), and ext_planes_bytes >= planes_bytes.
 * - swizzle_rgba[4] of NmMaliTexSwizzle (NULL => identity).
 * - is_storage != 0 emits a storage-compatible MALI_TEXTURE (clamped to mip 0, identity swizzle). */
NmEmitStatus nm_mali_v11_pack_texture_descriptor_ex(const NmMaliTextureDescParams *params,
                                                    uint64_t slot_gpu_va,
                                                    void *ext_planes_cpu,
                                                    uint64_t ext_planes_gpu_va,
                                                    uint32_t ext_planes_bytes,
                                                    const uint8_t swizzle_rgba[4],
                                                    float min_lod_clamp,
                                                    int is_storage,
                                                    uint32_t out_dwords[16]);

/* Convenience wrapper for single-mip/single-slice inline texture descriptor. */
NmEmitStatus nm_mali_v11_pack_texture_descriptor(const NmMaliTextureDescParams *params,
                                                 uint64_t slot_gpu_va,
                                                 uint32_t out_dwords[16]);

/* Pack a 32B MALI_SAMPLER descriptor into the first 8 dwords of a 64B bindless slot (words 8..15 zeroed). */
NmEmitStatus nm_mali_v11_pack_sampler_descriptor(const NmMaliSamplerDescParams *params,
                                                 uint32_t out_dwords[16]);

/* Pack a 32B dummy MALI_SAMPLER descriptor (used in Driver Table 0 for txf/txs). */
void nm_mali_v11_pack_dummy_sampler(uint32_t out_dwords[8]);

#ifdef __cplusplus
}
#endif

#endif /* NATIVE_METAL_DESCRIPTORS_MALI_V11_H */

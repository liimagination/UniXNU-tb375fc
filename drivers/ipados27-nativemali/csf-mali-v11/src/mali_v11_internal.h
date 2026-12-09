/* SPDX-License-Identifier: MIT */
/* Internal shared helpers for Mali-G615 Valhall v11 descriptors & CSF emitter (C11, PAN_ARCH=11). */
#ifndef NATIVE_METAL_MALI_V11_INTERNAL_H
#define NATIVE_METAL_MALI_V11_INTERNAL_H

#ifndef PAN_ARCH
#define PAN_ARCH 11
#endif

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "drm-uapi/drm_fourcc.h"
#include "genxml/gen_macros.h"
#include "genxml/cs_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/lib/pan_afbc.h"
#include "panfrost/lib/pan_blend.h"
#include "panfrost/lib/pan_desc.h"
#include "panfrost/lib/pan_earlyzs.h"
#include "panfrost/lib/pan_encoder.h"
#include "panfrost/lib/pan_fb.h"
#include "panfrost/lib/pan_format.h"
#include "panfrost/lib/pan_image.h"
#include "panfrost/lib/pan_layout.h"
#include "panfrost/lib/pan_mod.h"
#include "panfrost/lib/pan_props.h"
#include "panfrost/lib/pan_samples.h"
#include "panfrost/lib/pan_shader.h"
#include "panfrost/lib/pan_texture.h"
#include "util/blend.h"
#include "util/format/u_format.h"

#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/mali_valhall_meta.h"
#include "csf_mali_v11/descriptors_mali_v11.h"

enum pipe_format nm_mali_pixel_format_to_pipe(uint16_t nm_fmt);
enum pipe_format nm_mali_vertex_format_to_pipe(uint32_t vtx_fmt);
enum mali_func nm_mali_compare_func(uint32_t nm_cmp);
enum mali_stencil_op nm_mali_stencil_op(uint32_t op_3bit);
enum pipe_blendfactor nm_mali_blend_factor(uint32_t nm_bf);
enum pipe_blend_func nm_mali_blend_op(uint32_t nm_op);

/* Populate pan_image + pan_image_plane + pan_image_view for a linear 2D/array/3D/cube/MS texture. */
typedef struct NmMaliImageStorage {
    struct pan_image image;
    struct pan_image_plane plane0;
    struct pan_image_plane plane1;
    struct pan_image_view view;
} NmMaliImageStorage;

bool nm_mali_init_image_from_params(const NmMaliTextureDescParams *params,
                                    const uint8_t swizzle_rgba[4],
                                    float min_lod_clamp,
                                    NmMaliImageStorage *out);

bool nm_mali_init_rt_image(uint64_t va, uint32_t width, uint32_t height,
                           uint32_t stride_bytes, uint32_t array_pitch_bytes,
                           uint16_t pixel_format, uint16_t layout, uint32_t sample_count,
                           bool is_stencil_plane_of_d32s8,
                           NmMaliImageStorage *out);

#endif /* NATIVE_METAL_MALI_V11_INTERNAL_H */

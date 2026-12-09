/* SPDX-License-Identifier: MIT */
/* Private context structures shared across csf-mali-v11 translation units. */
#ifndef NATIVE_METAL_CSF_MALI_V11_CTX_H
#define NATIVE_METAL_CSF_MALI_V11_CTX_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "mali_v11_internal.h"
#include "csf_mali_v11/csf_mali_v11_cabi.h"

/* Static BO fixed layout offsets:
 *   0x00000 .. 0x00FFF : MALI_TILER_HEAP descriptor (64B @ +0)
 *   0x01000 .. 0x10FFF : 64 KiB tiler geometry buffer
 *   0x11000 .. 0x11FFF : sample positions table (pan_upload_sample_positions)
 *   0x12000 .. 0x12FFF : dummy sampler (32B @ +0) + zero page
 *   0x13000 .. end     : bump-allocated internal Valhall shader binaries (128B aligned)
 */
#define NM_STATIC_OFF_TILER_HEAP_DESC   UINT64_C(0x00000)
#define NM_STATIC_OFF_GEOM_BUF          UINT64_C(0x01000)
#define NM_STATIC_GEOM_BUF_BYTES        UINT32_C(65536)
#define NM_STATIC_OFF_SAMPLE_POSITIONS  UINT64_C(0x11000)
#define NM_STATIC_OFF_DUMMY_SAMPLER     UINT64_C(0x12000)
#define NM_STATIC_OFF_SHADER_POOL       UINT64_C(0x13000)

typedef struct NmMaliBuiltinShader {
    uint64_t code_va;
    uint32_t code_bytes;
    uint32_t local_size[3];
    uint32_t fau_count; /* 64-bit FAU words */
    uint32_t tls_size;
    uint32_t wls_size;
    struct mali_shader_program_packed spd;
    bool valid;
} NmMaliBuiltinShader;

typedef struct NmMaliShaderEntry {
    uint64_t shader_gpu_va;
    NmMaliShaderMeta meta;
    struct mali_shader_program_packed spd;           /* CS, FS, or VS pos_points */
    struct mali_shader_program_packed spd_no_psiz;   /* VS pos_triangles */
    struct mali_shader_program_packed spd_secondary; /* VS IDVS varying shader */
    char name[24];
    bool occupied;
} NmMaliShaderEntry;

typedef struct NmMaliBlendCacheEntry {
    struct pan_blend_shader_key key;
    uint64_t code_va;
    uint32_t code_bytes;
} NmMaliBlendCacheEntry;

typedef struct NmMaliFbShaderKey {
    uint32_t is_zs_preload;
    struct pan_fb_shader_key fb_key;
} NmMaliFbShaderKey;

typedef struct NmMaliFbShaderCacheEntry {
    NmMaliFbShaderKey key;
    uint64_t code_va;
    uint32_t code_bytes;
    uint32_t work_reg_count;
    uint64_t preload;
    bool sample_shading;
    struct mali_shader_program_packed spd;
} NmMaliFbShaderCacheEntry;

/* FAU layout passed to GENX(pan_get_fb_shader) preload shaders (16B = 2 FAU64). */
typedef struct NmMaliFbPreloadSysvals {
    struct pan_fb_bbox render_area_px; /* 8B */
    float clear_depth;                 /* 4B */
    uint8_t clear_stencil;             /* 1B */
    uint8_t pad0;
    uint16_t layer_id;                 /* 2B */
} NmMaliFbPreloadSysvals;

struct NmMaliV11Context {
    pthread_mutex_t lock;

    uint32_t gpu_id;
    uint32_t gpu_variant;
    uint64_t shader_present;
    uint32_t tiler_features;
    uint32_t cs_reg_count;
    uint32_t unpreserved_cs_reg_count;
    uint32_t tiler_chunk_size;
    uint32_t max_threads_per_core;

    uint64_t tiler_heap_ctx_va;
    uint64_t tiler_first_chunk_va;
    uint64_t tls_scratch_va;
    uint64_t tls_scratch_size;

    uint8_t *static_bo_cpu;
    uint64_t static_bo_gpu_va;
    uint64_t static_bo_size;
    uint64_t static_bo_bump;

    /* Built-in Valhall v11 Blit compute shaders */
    NmMaliBuiltinShader blit_fill_u32;
    NmMaliBuiltinShader blit_copy_u32;
    NmMaliBuiltinShader blit_copy_u8;
    NmMaliBuiltinShader blit_rect_copy_u32;
    NmMaliBuiltinShader blit_rect_copy_u8;
    NmMaliBuiltinShader blit_clear_2d;
    NmMaliBuiltinShader blit_mipgen_rgba8;
    NmMaliBuiltinShader blit_u16_copy;
    NmMaliBuiltinShader blit_mipgen_tbdr;

    /* User shader metadata registry (open-addressed / dynamic array) */
    NmMaliShaderEntry *shaders;
    size_t shader_cap;
    size_t shader_count;
    size_t shader_hint_idx[4];
    uint32_t shader_hint_rr;

    /* Blend shader cache */
    NmMaliBlendCacheEntry *blend_cache;
    size_t blend_cap;
    size_t blend_count;

    /* Pre-frame load shader cache */
    NmMaliFbShaderCacheEntry *fb_cache;
    size_t fb_cap;
    size_t fb_count;

    /* Optional per-batch hardware profiler trace (caller holds device lock). */
    NmMaliProfTrace *prof_trace;
};

/* Bump-allocate executable Valhall binary inside ctx->static_bo (128B aligned). Caller holds ctx->lock. */
uint64_t nm_mali_ctx_upload_exec_locked(NmMaliV11Context *ctx, const void *code, size_t size);

/* Pack a MALI_SHADER_PROGRAM descriptor from raw Valhall metadata. */
void nm_mali_pack_spd(uint32_t stage, uint64_t binary_va, uint32_t work_reg_count,
                      uint64_t preload, uint32_t ftz_mode, bool contains_barrier,
                      bool is_secondary_vs, struct mali_shader_program_packed *out);

/* Compile all built-in blit compute shaders at context creation. */
bool nm_mali_ctx_compile_builtin_blits(NmMaliV11Context *ctx);

/* Lookup or compile + cache a programmable Mali v11 blend shader. Returns 0 on failure. */
uint64_t nm_mali_ctx_get_blend_shader(NmMaliV11Context *ctx,
                                      const struct pan_blend_state *state,
                                      nir_alu_type src0_type,
                                      nir_alu_type src1_type,
                                      unsigned rt);

/* Lookup or compile + cache a Mali v11 pre-frame load shader (MTLLoadActionLoad). */
const NmMaliFbShaderCacheEntry *nm_mali_ctx_get_fb_load_shader(NmMaliV11Context *ctx,
                                                               const NmMaliFbShaderKey *key);

#endif /* NATIVE_METAL_CSF_MALI_V11_CTX_H */

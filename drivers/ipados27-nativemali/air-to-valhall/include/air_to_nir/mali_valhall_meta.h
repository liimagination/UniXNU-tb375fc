/* SPDX-License-Identifier: MIT */
/* Mali-G615 (Arch 11.8 Valhall CSF v11) shader reflection, FAU sysval layout,
 * and bindless resource table contract shared between air-to-valhall,
 * csf-mali-v11, rust/backend-xnu-mali, and NativeMaliMetalV2.mm.
 * Safe for C11, C++20, ObjC++, and Rust FFI. */
#ifndef NATIVE_METAL_MALI_VALHALL_META_H
#define NATIVE_METAL_MALI_VALHALL_META_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* TB375FC / MT6897 Mali-G615 MC5 Arch 11.8 (Valhall CSF v11). */
#define NM_AIR_CHIP_MALI_G615_V11       UINT32_C(0xb8a31030)
#define NM_MALI_DEFAULT_SHADER_PRESENT  UINT64_C(0x0000000000130011)

/* Valhall Shader Resource Table (SRT) layout per stage:
 *   Table 0 : Stage Driver Table
 *               VS : [0..15] MALI_ATTRIBUTE (vertex attrs)
 *                    [16]    MALI_SAMPLER   (dummy sampler for txf/txs)
 *                    [17..32] MALI_BUFFER   (vertex buffers 0..15)
 *               FS : [0]     MALI_SAMPLER   (dummy sampler)
 *                    [1..32] MALI_ATTRIBUTE (varying attrs if fs_uses_ld_var != 0)
 *               CS : [0]     MALI_SAMPLER   (dummy sampler)
 *   Table 1 : Stage Bindless Descriptor Pool (64 bytes = 2x 32B Mali descriptors per Metal slot S):
 *               S = 0..30         : MALI_BUFFER  at idx = S*2
 *               S = 31            : MALI_BUFFER  at idx = 62 (64-bit buffer VA table)
 *               S = 32..159       : MALI_TEXTURE at idx = S*2 (+ inline MALI_PLANE at idx = S*2+1)
 *               S = 160..175      : MALI_SAMPLER at idx = S*2
 *               S = 176..191      : MALI_SAMPLER at idx = S*2 (inline constexpr samplers)
 *               S = 192..199      : MALI_TEXTURE at idx = S*2 (optional FB fetch fallback)
 *               S = 256 + B*32+F  : argument buffer field descriptors at idx = S*2
 *   Table 2 : Tier-2 global texture table (desc_set == 2), idx = S*2
 *   Table 3 : Tier-2 global sampler table (desc_set == 3), idx = S*2
 */
#define NM_MALI_SRT_DRIVER_TABLE        UINT32_C(0)
#define NM_MALI_SRT_BINDLESS_TABLE      UINT32_C(1)
#define NM_MALI_SRT_TIER2_TEX_TABLE     UINT32_C(2)
#define NM_MALI_SRT_TIER2_SMP_TABLE     UINT32_C(3)
#define NM_MALI_SRT_MAX_TABLES          UINT32_C(4)
/* High flag bits packed in NmMaliShaderMeta.srt_table_mask (ABI-preserving):
 * bit 16 set if shader issues any texture/image sample or load (used by CSF
 * dual-scoreboard emitter to detect potential VS RAW hazards on prior RT). */
#define NM_MALI_SRT_FLAG_READS_TEXTURE  (UINT32_C(1) << 16)

#define NM_MALI_MAX_VS_ATTRIBS          UINT32_C(16)
#define NM_MALI_VS_DUMMY_SAMPLER_IDX    UINT32_C(16)
#define NM_MALI_VS_VB_BASE_IDX          UINT32_C(17)
#define NM_MALI_FS_DUMMY_SAMPLER_IDX    UINT32_C(0)
#define NM_MALI_FS_VARYING_BASE_IDX     UINT32_C(1)
#define NM_MALI_CS_DUMMY_SAMPLER_IDX    UINT32_C(0)

#define NM_MALI_FAU_MAX_SLOTS           UINT32_C(64)   /* 64 x 64-bit FAU words = 512 bytes */
#define NM_MALI_FAU_MAX_U32S            UINT32_C(128)
#define NM_MALI_MAX_FAU_UBO_RANGES      UINT32_C(8)
#define NM_MALI_MAX_VARYING_SLOTS       UINT32_C(40)

/* GPU-side CSF push-constant descriptor: copies count_u32 32-bit words from
 * bindless Table 1 Metal buffer `slot` (0..30) at `src_u32*4` into the stage's
 * FAU buffer at `fau_sysval_count*8 + dst_u32*4`. */
typedef struct NmMaliFauUboRange {
    uint16_t slot;       /* Metal buffer slot in Table 1 (0..30) */
    uint16_t src_u32;    /* Source offset in 32-bit words (< 256) */
    uint16_t dst_u32;    /* Destination offset in 32-bit words relative to sysval end */
    uint16_t count_u32;  /* Number of consecutive 32-bit words (1..48) */
} NmMaliFauUboRange;

/* Fixed per-stage FAU sysval blocks (all 8-byte aligned so fau_consts start cleanly after).
 * Compute FAU sysvals: 48 bytes = 6 FAU64 words. */
typedef struct NmMaliComputeSysvals {
    uint32_t num_work_groups[3];   /* byte 0..11  */
    uint32_t pad0;                 /* byte 12..15 */
    uint32_t local_group_size[3];  /* byte 16..27 */
    uint32_t pad1;                 /* byte 28..31 */
    uint32_t base_workgroup_id[3]; /* byte 32..43 (exact Metal dispatchThreads for [[threads_per_grid]]) */
    uint32_t pad2;                 /* byte 44..47 */
} NmMaliComputeSysvals;

#define NM_MALI_CS_FAU_SYSVAL_SLOTS UINT32_C(6) /* sizeof(NmMaliComputeSysvals) / 8 */

/* Vertex FAU sysvals: 40 bytes = 5 FAU64 words. */
typedef struct NmMaliVertexSysvals {
    float    viewport_scale[3];        /* byte 0..11  */
    uint32_t noperspective_varyings;   /* byte 12..15 */
    float    viewport_offset[3];       /* byte 16..27 */
    uint32_t first_vertex;             /* byte 28..31 */
    uint32_t base_instance;            /* byte 32..35 */
    uint32_t pad0;                     /* byte 36..39 */
} NmMaliVertexSysvals;

#define NM_MALI_VS_FAU_SYSVAL_SLOTS UINT32_C(5) /* sizeof(NmMaliVertexSysvals) / 8 */

/* Fragment FAU sysvals: blend_constants MUST be at byte 0..15 for Mesa pan_blend shaders!
 * Followed by up to 8 x uint64_t blend_descs (bytes 16..79) and 8 x uint32_t rt_conv (bytes 80..111)
 * for on-chip TBDR LD_TILE ([[color(0..7)]] Metal programmable blending / framebuffer fetch).
 * Total fixed FS sysvals = 112 bytes = 14 FAU64 words (leaving 50 FAU64 = 100 u32s for fau_consts). */
typedef struct NmMaliFragmentSysvals {
    float    blend_constants[4];   /* byte 0..15   (FAU 0..1, required by Mesa blend shaders) */
    uint64_t blend_descs[8];       /* byte 16..79  (FAU 2..9, load_blend_descriptor_pan(0..7)) */
    uint32_t rt_conv[8];           /* byte 80..111 (FAU 10..13, load_input_attachment_conv_pan(0..7)) */
} NmMaliFragmentSysvals;

#define NM_MALI_FS_FAU_SYSVAL_SLOTS UINT32_C(14) /* sizeof(NmMaliFragmentSysvals) / 8 */

/* Serialized pan_varying_slot (matches Mesa pan_compiler.h). */
typedef struct NmMaliVaryingSlot {
    uint16_t location;    /* gl_varying_slot */
    uint16_t alu_type;    /* nir_alu_type */
    uint8_t  ncomps;      /* 1..4 */
    uint8_t  section;     /* pan_varying_section: 0=pos,1=attribs,2=special,3=generic */
    int16_t  offset;      /* byte offset in section (-1 if unknown) */
    char     io_tag[64];  /* optional Metal user(...)/generated(...) tag for exact name linking */
} NmMaliVaryingSlot;

typedef struct NmMaliVaryingLayout {
    uint32_t          count;
    uint32_t          known;           /* pan_varying_knowledge bitmask */
    uint32_t          generic_size_B;
    uint32_t          noperspective_mask;
    NmMaliVaryingSlot slots[NM_MALI_MAX_VARYING_SLOTS];
} NmMaliVaryingLayout;

/* Flush-to-zero mode (matches MALI_FLUSH_TO_ZERO_MODE_* in v11_pack.h). */
typedef enum NmMaliFtzMode {
    NM_MALI_FTZ_PRESERVE_SUBNORMALS = 0,
    NM_MALI_FTZ_DX11                = 1,
    NM_MALI_FTZ_ALWAYS              = 2,
} NmMaliFtzMode;

/* Complete Mali Valhall v11 compiled shader metadata. */
typedef struct NmMaliShaderMeta {
    uint32_t valid;                      /* 1 if compiled for Mali Valhall v11 */
    uint32_t gpu_id;                     /* 0xb8a31030 */
    uint32_t stage;                      /* NmAirShaderStage */
    uint32_t work_reg_count;             /* info.work_reg_count (for pan_register_allocation) */
    uint64_t preload;                    /* info.preload (preload.r48_r63 = preload >> 48) */
    uint32_t ftz_mode;                   /* NmMaliFtzMode */
    uint32_t tls_size;                   /* Per-thread stack bytes (info.tls_size) */
    uint32_t wls_size;                   /* Workgroup shared memory bytes (info.wls_size) */
    uint32_t contains_barrier;           /* 1 if barrier / helper threads needed */
    uint32_t writes_global;              /* 1 if writes memory */

    /* FAU (Fast Access Uniforms) layout:
     *   [0 .. fau_sysval_count-1]                          : fixed per-stage sysvals
     *   [fau_sysval_count .. fau_sysval_count+push-1]      : pushed constant-buffer UBOs (CSF loaded)
     *   [fau_sysval_count+push .. fau_total_count-1]       : compiler-inlined constants */
    uint32_t fau_sysval_count;           /* In 64-bit FAU slots */
    uint32_t fau_ubo_push_slots;         /* In 64-bit FAU slots (0 if none) */
    uint32_t fau_ubo_range_count;        /* <= NM_MALI_MAX_FAU_UBO_RANGES */
    uint32_t fau_consts_count;           /* In 32-bit words (<= 128) */
    uint32_t fau_total_count;            /* Total 64-bit FAU slots (<= 64) */
    NmMaliFauUboRange fau_ubo_ranges[NM_MALI_MAX_FAU_UBO_RANGES];
    uint32_t fau_consts[NM_MALI_FAU_MAX_U32S];

    /* Resource table usage bitmask: bit N => SRT table N is referenced. */
    uint32_t srt_table_mask;
    uint32_t uses_dummy_sampler;

    /* Vertex / IDVS metadata */
    uint32_t vs_idvs;
    uint32_t vs_no_psiz_offset;          /* Byte offset into binary for triangles/no-psiz entry */
    uint32_t vs_secondary_enable;
    uint32_t vs_secondary_offset;        /* Byte offset into binary for IDVS varying shader */
    uint32_t vs_secondary_work_reg_count;
    uint32_t vs_writes_point_size;
    uint64_t vs_secondary_preload;
    uint32_t vs_attributes_read_mask;    /* Generic vertex attributes [0..15] bitmask */
    uint32_t vs_needs_extended_fifo;

    /* Fragment metadata */
    uint8_t  fs_earlyzs_lut[96];         /* raw bytes of struct pan_earlyzs_lut (2x2x2x3 x 4B) */
    uint32_t fs_blend_type[8];           /* info.bifrost.blend[i].type (nir_alu_type) */
    uint32_t fs_blend_return_offset[8];  /* info.bifrost.blend[i].return_offset */
    uint32_t fs_blend_src1_type;         /* info.bifrost.blend_src1_type */
    uint32_t fs_uses_flat_shading;       /* info.bifrost.uses_flat_shading */
    uint32_t fs_can_discard;
    uint32_t fs_writes_depth;
    uint32_t fs_writes_stencil;
    uint32_t fs_writes_coverage;
    uint32_t fs_reads_frag_coord;
    uint32_t fs_reads_face;
    uint32_t fs_reads_point_coord;
    uint32_t fs_reads_primitive_id;
    uint32_t fs_sample_shading;
    uint32_t fs_uses_ld_var;             /* 1 if FS needs Table 0 varying attribute descriptors */
    uint32_t fs_fb_fetch_mask;           /* Bitmask of [[color(0..7)]] tile loads */
    uint32_t fs_mrt_written_mask;        /* Bitmask of written color attachments 0..7 */
    uint32_t fs_mrt_count;               /* max written RT index + 1 (or 0) */
    uint32_t fs_noperspective_varyings;

    /* Compute metadata */
    uint32_t cs_local_size[3];           /* 0 if variable/dynamic */
    uint32_t cs_allow_merging_workgroups;
    uint32_t cs_uses_dynamic_local_size;

    /* Varying layout (for VS: produced layout; for FS: consumed format/layout). */
    NmMaliVaryingLayout varyings;
} NmMaliShaderMeta;

#ifdef __cplusplus
}
#endif

#endif /* NATIVE_METAL_MALI_VALHALL_META_H */

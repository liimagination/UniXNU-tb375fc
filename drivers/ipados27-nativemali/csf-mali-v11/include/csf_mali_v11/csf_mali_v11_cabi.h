/* SPDX-License-Identifier: MIT */
/* Coarse-grained C ABI boundary for Mali-G615 Valhall CSF v11 CommandBatch Emitter. */
#ifndef NATIVE_METAL_CSF_MALI_V11_CABI_H
#define NATIVE_METAL_CSF_MALI_V11_CABI_H

#include <stddef.h>
#include <stdint.h>

#include "air_to_nir/mali_valhall_meta.h"
#include "native_metal/command_batch.h"
#include "native_metal/fence_contract.h"
#include "native_metal/resource_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Minimum recommended size of the device-lifetime static EXEC+RW BO passed to nm_mali_v11_ctx_create.
 * Must reside in the SAME 4 GiB VA window as all user Fragment shaders so Valhall 32-bit blend-shader
 * PC offsets ((blend_va >> 32) == (fs_va >> 32)) always hold. */
#define NM_MALI_V11_STATIC_BO_MIN_BYTES UINT32_C(2 * 1024 * 1024)

typedef struct NmMaliV11Context NmMaliV11Context;

typedef struct NmMaliV11ContextConfig {
    uint32_t gpu_id;                  /* 0 defaults to 0xb8a31030 (Mali-G615 MC5 Arch 11.8) */
    uint32_t gpu_variant;             /* 0 */
    uint64_t shader_present;          /* 0 defaults to 0x130011 */
    uint32_t tiler_features;          /* 0 defaults to 0x809 */
    uint32_t cs_reg_count;            /* 0 defaults to 96 */
    uint32_t unpreserved_cs_reg_count;/* 0 defaults to 4 */
    uint32_t tiler_chunk_size;        /* 0 defaults to 2 MiB */
    uint64_t tiler_heap_ctx_va;       /* GPU VA returned by MALI_SEL_TILER_HEAP_CREATE */
    uint64_t tiler_first_chunk_va;    /* First heap chunk GPU VA returned by TILER_HEAP_CREATE */
    uint64_t tls_scratch_va;          /* Persistent GPU RW TLS scratch BO VA */
    uint64_t tls_scratch_size;        /* Bytes of tls_scratch_va (e.g. 1 MiB) */
    uint8_t *static_bo_cpu;           /* CPU-mapped EXEC+RW static device BO (>= 2 MiB) */
    uint64_t static_bo_gpu_va;        /* GPU VA of static_bo_cpu (same 4G region as user shaders) */
    uint64_t static_bo_size;          /* Byte capacity of static_bo */
    uint32_t max_threads_per_core;    /* 0 defaults to 2048 (Mali-G615 GPU_THREAD_MAX_THREADS) */
    uint32_t pad_cfg;
} NmMaliV11ContextConfig;

typedef struct NmCsfMaliEmitResult {
    uint64_t stream_gpu_va;           /* Root CSF command stream GPU VA inside slab */
    uint32_t stream_size_bytes;       /* Root CSF chunk size in bytes (multiple of 8) */
    uint32_t slab_used_bytes;         /* Total bytes consumed from slab (CS chunks + descriptors) */
    uint32_t compute_dispatches;
    uint32_t blit_ops;
    uint32_t render_passes;
    uint32_t draw_calls;
    uint64_t required_tls_bytes;      /* Non-zero on OUT_OF_CAPACITY when TLS/WLS scratch BO must grow */
} NmCsfMaliEmitResult;

/* Create a device-lifetime Mali-G615 Valhall v11 CSF emitter context.
 * Initializes MALI_TILER_HEAP, sample positions, dummy sampler, and built-in Blit Valhall shaders
 * inside static_bo_cpu/static_bo_gpu_va. Caller must flush static_bo CPU cache after creation if non-coherent. */
NmMaliV11Context *nm_mali_v11_ctx_create(const NmMaliV11ContextConfig *cfg);
void nm_mali_v11_ctx_destroy(NmMaliV11Context *ctx);

/* Update TLS/WLS scratch BO backing after dynamically growing it on demand. */
void nm_mali_v11_ctx_update_tls(NmMaliV11Context *ctx, uint64_t tls_va, uint64_t tls_size);

/* Optional per-batch hardware cycle/timestamp profiler (used only for WindowServer diagnostics). */
#define NM_MALI_PROF_MAX_OPS 48u

typedef struct NmMaliProfOp {
    uint8_t  kind;         /* 1=RP, 2=COMPUTE, 3=BLIT */
    uint8_t  layout;       /* color0 layout: 0=LIN, 1=TILE */
    uint8_t  load_action;  /* 0=DONT_CARE, 1=LOAD, 2=CLEAR */
    uint8_t  store_action; /* 0=DONT_CARE, 1=STORE, 2=RESOLVE, 3=STORE+RESOLVE */
    uint16_t width;
    uint16_t height;
    uint16_t fmt;          /* NmPixelFormat */
    uint16_t draws;        /* draw count or wg count */
    uint16_t bbox_w;       /* effective tiling_area_px width */
    uint16_t bbox_h;       /* effective tiling_area_px height */
    uint8_t  fs_regs;      /* max FS work_reg_count in pass */
    uint8_t  fs_tls;       /* max TLS / 16 (clamped 255) */
    uint8_t  color_count;
    uint8_t  flags;        /* bit0=has_zs, bit1=wrote_storage, bit2=preload, bit3=blend_sh */
    uint32_t ts_idx_start; /* u64 idx in ts buffer (CYCLE_COUNT at op start) */
    uint32_t ts_idx_mid;   /* u64 idx in ts buffer (CYCLE_COUNT after VT, or same as start) */
    uint32_t ts_idx_end;   /* u64 idx in ts buffer (CYCLE_COUNT after FRAG/CS/BLIT+flush) */
    uint32_t draw_stats;   /* bits[0..11]=fpk_draws, bits[12..23]=blend_draws, bits[24..31]=discard_draws */
    char     fs_name[24];  /* short name of heaviest/last FS in pass (NUL-terminated) */
} NmMaliProfOp;

typedef struct NmMaliProfTrace {
    uint64_t ts_gpu_va;          /* IN: GPU VA of u64 buffer (e.g. 160 x u64 = 1280 B), 0=off */
    uint32_t ts_capacity_u64;    /* IN: number of u64 entries available */
    uint32_t op_count;           /* OUT: number of ops recorded (<= NM_MALI_PROF_MAX_OPS) */
    uint32_t ts_used_u64;        /* OUT: number of u64 entries written */
    uint32_t ts_idx_batch_start; /* OUT: u64 idx of TIMESTAMP at batch start */
    uint32_t ts_idx_batch_end;   /* OUT: u64 idx of TIMESTAMP at batch end */
    uint32_t ts_idx_cyc_start;   /* OUT: u64 idx of CYCLE_COUNT at batch start */
    uint32_t ts_idx_cyc_end;     /* OUT: u64 idx of CYCLE_COUNT at batch end */
    uint32_t total_ops;          /* OUT: total ops in batch (even if > NM_MALI_PROF_MAX_OPS) */
    NmMaliProfOp ops[NM_MALI_PROF_MAX_OPS];
} NmMaliProfTrace;

/* Attach or clear an optional profiler trace target for the next nm_csf_mali_v11_emit_batch call. */
void nm_mali_v11_ctx_set_prof_trace(NmMaliV11Context *ctx, NmMaliProfTrace *trace);

/* Optional diagnostic short name for an already-registered shader GPU VA. */
void nm_mali_v11_ctx_set_shader_name(NmMaliV11Context *ctx, uint64_t shader_gpu_va, const char *name);

/* Flush range (offset 0..nm_mali_v11_ctx_static_bo_used(ctx)) after on-demand shader compiles. */
uint64_t nm_mali_v11_ctx_static_bo_used(const NmMaliV11Context *ctx);

/* Register/unregister Valhall shader metadata (from air-to-valhall) keyed by shader binary GPU VA. */
NmEmitStatus nm_mali_v11_ctx_register_shader(NmMaliV11Context *ctx,
                                             uint64_t shader_gpu_va,
                                             const NmMaliShaderMeta *meta);
void nm_mali_v11_ctx_unregister_shader(NmMaliV11Context *ctx, uint64_t shader_gpu_va);

/* Emit an immutable validated CommandBatch directly into a caller-supplied CSF slab slice.
 * - verify_checksum != 0 runs full IEEE CRC32 verification; pass 0 for trusted in-process commits.
 * - On NM_EMIT_ERR_OUT_OF_CAPACITY, caller should reserve a larger slab slice and retry. */
NmEmitStatus nm_csf_mali_v11_emit_batch(NmMaliV11Context *ctx,
                                        const uint8_t *batch_bytes,
                                        size_t batch_len,
                                        uint64_t expected_as_generation,
                                        int verify_checksum,
                                        uint8_t *slab_cpu,
                                        uint64_t slab_gpu_va,
                                        size_t slab_capacity,
                                        NmCsfMaliEmitResult *out_result);

/* Thread-local failure site diagnostic matching nm_pm4_a740_take_last_failure. */
int nm_csf_mali_v11_take_last_failure(char *site_out,
                                      size_t site_cap,
                                      uint32_t *cmd_index_out,
                                      uint32_t *opcode_out);

#ifdef __cplusplus
}
#endif

#endif /* NATIVE_METAL_CSF_MALI_V11_CABI_H */

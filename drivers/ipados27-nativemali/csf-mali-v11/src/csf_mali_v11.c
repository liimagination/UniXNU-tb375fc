/* SPDX-License-Identifier: MIT */
/* Mali-G615 Valhall CSF v11 CommandBatch Emitter (C11, PAN_ARCH=11).
 * Translates validated NativeMetal CommandBatch bytes directly into hardware Mali-G615 v11
 * CSF command streams & GenXML descriptors inside a caller-provided CSF slab slice.
 * Zero Vulkan, zero PanVK, zero LLVM. */
#define PAN_ARCH 11

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "panfrost/model/pan_model.h"
#include "panfrost/lib/pan_props.h"
#include "util/bitscan.h"
#include "util/macros.h"

#include "csf_mali_v11_ctx.h"

/* Single-queue Mali-G615 v11 scoreboard assignments (Arch 11 has 16 scoreboards: 0..15). */
#define NM_SB_LS       0u /* Load/store & immediate FLUSH_CACHE2 */
#define NM_SB_DEFERRED 1u /* Deferred sync/heap ops */
#define NM_SB_ITER     3u /* Primary endpoint slot: RUN_IDVS (tiler), RUN_COMPUTE, & TBDR blits */
#define NM_SB_FRAG     4u /* Pipelined endpoint slot: async RUN_FRAGMENT overlapping next pass's Tiler */

/* Scratch CSF registers strictly disjoint from RUN_COMPUTE (r0..29), RUN_IDVS (r0..63),
 * RUN_FRAGMENT (r0..47), and kernel-reserved regs (r92..95). */
#define NM_REG_SCRATCH_BASE 64u

static inline uint32_t fui_u32(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static inline uint32_t pack_2x16(uint16_t lo, uint16_t hi) {
    return ((uint32_t)hi << 16) | (uint32_t)lo;
}

static inline uint32_t align_up_u32(uint32_t v, uint32_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

static inline size_t align_up_sz(size_t v, size_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

/* ---- Thread-local failure diagnostic ---- */
static _Thread_local int g_fail_valid = 0;
static _Thread_local char g_fail_site[128];
static _Thread_local uint32_t g_fail_cmd_idx = 0u;
static _Thread_local uint32_t g_fail_opcode = 0u;

static NmEmitStatus record_fail(NmEmitStatus st, const char *site, uint32_t cmd_idx, uint32_t op) {
    g_fail_valid = 1;
    const char *short_site = site ? site : "unknown";
    const char *slash = strrchr(short_site, '/');
    if (slash && slash[1] != '\0') short_site = slash + 1;
    snprintf(g_fail_site, sizeof(g_fail_site), "%s", short_site);
    g_fail_cmd_idx = cmd_idx;
    g_fail_opcode = op;
    return st;
}

#define FAIL_AT(st, idx, op) record_fail((st), __FILE__ ":" MESA_STRINGIFY(__LINE__), (idx), (op))
#define MESA_STRINGIFY_INNER(x) #x
#define MESA_STRINGIFY(x) MESA_STRINGIFY_INNER(x)

int nm_csf_mali_v11_take_last_failure(char *site_out, size_t site_cap,
                                      uint32_t *cmd_index_out, uint32_t *opcode_out) {
    if (!g_fail_valid) return 0;
    if (site_out && site_cap > 0u) {
        snprintf(site_out, site_cap, "%s", g_fail_site);
    }
    if (cmd_index_out) *cmd_index_out = g_fail_cmd_idx;
    if (opcode_out) *opcode_out = g_fail_opcode;
    g_fail_valid = 0;
    return 1;
}

/* ---- Context Lifecycle & Shader Metadata Registry ---- */

NmMaliV11Context *nm_mali_v11_ctx_create(const NmMaliV11ContextConfig *cfg) {
    if (!cfg || !cfg->static_bo_cpu || cfg->static_bo_gpu_va == 0ull ||
        cfg->static_bo_size < (NM_STATIC_OFF_SHADER_POOL + 65536ull)) {
        return NULL;
    }

    NmMaliV11Context *ctx = (NmMaliV11Context *)calloc(1u, sizeof(*ctx));
    if (!ctx) return NULL;
    pthread_mutex_init(&ctx->lock, NULL);

    ctx->gpu_id = cfg->gpu_id ? cfg->gpu_id : NM_AIR_CHIP_MALI_G615_V11;
    ctx->gpu_variant = cfg->gpu_variant;
    ctx->shader_present = cfg->shader_present ? cfg->shader_present : NM_MALI_DEFAULT_SHADER_PRESENT;
    ctx->tiler_features = cfg->tiler_features ? cfg->tiler_features : 0x809u;
    ctx->cs_reg_count = cfg->cs_reg_count ? cfg->cs_reg_count : 96u;
    ctx->unpreserved_cs_reg_count = cfg->unpreserved_cs_reg_count ? cfg->unpreserved_cs_reg_count : 4u;
    ctx->tiler_chunk_size = cfg->tiler_chunk_size ? cfg->tiler_chunk_size : (2u * 1024u * 1024u);
    ctx->max_threads_per_core = cfg->max_threads_per_core ? cfg->max_threads_per_core : 2048u;

    ctx->tiler_heap_ctx_va = cfg->tiler_heap_ctx_va;
    ctx->tiler_first_chunk_va = cfg->tiler_first_chunk_va;
    ctx->tls_scratch_va = cfg->tls_scratch_va;
    ctx->tls_scratch_size = cfg->tls_scratch_size;

    ctx->static_bo_cpu = cfg->static_bo_cpu;
    ctx->static_bo_gpu_va = cfg->static_bo_gpu_va;
    ctx->static_bo_size = cfg->static_bo_size;
    ctx->static_bo_bump = NM_STATIC_OFF_SHADER_POOL;

    /* Zero static header region (tiler heap desc + geom_buf + sample_pos + dummy_sampler). */
    memset(ctx->static_bo_cpu, 0, (size_t)NM_STATIC_OFF_SHADER_POOL);

    /* 1. Pack persistent MALI_TILER_HEAP descriptor @ +0x00000 */
    if (ctx->tiler_first_chunk_va != 0ull) {
        struct mali_tiler_heap_packed *th =
            (struct mali_tiler_heap_packed *)(ctx->static_bo_cpu + NM_STATIC_OFF_TILER_HEAP_DESC);
        pan_pack(th, TILER_HEAP, h) {
            h.size = ctx->tiler_chunk_size;
            h.base = ctx->tiler_first_chunk_va;
            h.bottom = ctx->tiler_first_chunk_va + 64ull;
            h.top = ctx->tiler_first_chunk_va + (uint64_t)ctx->tiler_chunk_size;
        }
    }

    /* 2. Upload hardware sample position arrays @ +0x11000 */
    pan_upload_sample_positions(ctx->static_bo_cpu + NM_STATIC_OFF_SAMPLE_POSITIONS);

    /* 3. Pack dummy sampler @ +0x12000 */
    nm_mali_v11_pack_dummy_sampler(
        (uint32_t *)(ctx->static_bo_cpu + NM_STATIC_OFF_DUMMY_SAMPLER));

    /* 4. Compile built-in Valhall v11 Blit compute shaders into static_bo @ +0x13000+ */
    if (!nm_mali_ctx_compile_builtin_blits(ctx)) {
        nm_mali_v11_ctx_destroy(ctx);
        return NULL;
    }

    return ctx;
}

void nm_mali_v11_ctx_destroy(NmMaliV11Context *ctx) {
    if (!ctx) return;
    pthread_mutex_destroy(&ctx->lock);
    free(ctx->shaders);
    free(ctx->blend_cache);
    free(ctx->fb_cache);
    free(ctx);
}

void nm_mali_v11_ctx_update_tls(NmMaliV11Context *ctx, uint64_t tls_va, uint64_t tls_size) {
    if (!ctx) return;
    pthread_mutex_lock(&ctx->lock);
    ctx->tls_scratch_va = tls_va;
    ctx->tls_scratch_size = tls_size;
    pthread_mutex_unlock(&ctx->lock);
}

void nm_mali_v11_ctx_set_prof_trace(NmMaliV11Context *ctx, NmMaliProfTrace *trace) {
    if (!ctx) return;
    ctx->prof_trace = trace;
}

static uint64_t calc_mali_tls_bytes(const NmMaliV11Context *ctx, uint32_t tls_size) {
    if (tls_size == 0u) return 0ull;
    uint32_t core_id_range = (uint32_t)util_last_bit64(ctx->shader_present);
    if (core_id_range == 0u) core_id_range = 1u;
    uint32_t threads_per_core = ctx->max_threads_per_core ? ctx->max_threads_per_core : 2048u;
    uint32_t aligned = (tls_size + 15u) & ~15u;
    uint32_t per_thread = util_next_power_of_two(aligned);
    return (uint64_t)per_thread * (uint64_t)threads_per_core * (uint64_t)core_id_range;
}

uint64_t nm_mali_v11_ctx_static_bo_used(const NmMaliV11Context *ctx) {
    return ctx ? ctx->static_bo_bump : 0ull;
}

NmEmitStatus nm_mali_v11_ctx_register_shader(NmMaliV11Context *ctx,
                                             uint64_t shader_gpu_va,
                                             const NmMaliShaderMeta *meta) {
    if (!ctx || shader_gpu_va == 0ull || !meta) return NM_EMIT_ERR_INVALID_ARGUMENT;

    pthread_mutex_lock(&ctx->lock);

    /* Update existing entry if same GPU VA is reused. */
    NmMaliShaderEntry *slot = NULL;
    for (size_t i = 0; i < ctx->shader_count; ++i) {
        if (ctx->shaders[i].occupied && ctx->shaders[i].shader_gpu_va == shader_gpu_va) {
            slot = &ctx->shaders[i];
            break;
        }
        if (!ctx->shaders[i].occupied && !slot) {
            slot = &ctx->shaders[i];
        }
    }
    if (!slot) {
        if (ctx->shader_count == ctx->shader_cap) {
            size_t new_cap = ctx->shader_cap ? ctx->shader_cap * 2u : 128u;
            NmMaliShaderEntry *arr = (NmMaliShaderEntry *)realloc(
                ctx->shaders, new_cap * sizeof(*arr));
            if (!arr) {
                pthread_mutex_unlock(&ctx->lock);
                return NM_EMIT_ERR_OUT_OF_CAPACITY;
            }
            ctx->shaders = arr;
            ctx->shader_cap = new_cap;
        }
        slot = &ctx->shaders[ctx->shader_count++];
    }

    memset(slot, 0, sizeof(*slot));
    slot->shader_gpu_va = shader_gpu_va;
    slot->meta = *meta;
    slot->occupied = true;

    nm_mali_pack_spd(meta->stage, shader_gpu_va, meta->work_reg_count,
                     meta->preload, meta->ftz_mode, meta->contains_barrier != 0u,
                     false, &slot->spd);

    if (meta->stage == NM_AIR_STAGE_VERTEX) {
        nm_mali_pack_spd(meta->stage, shader_gpu_va + (uint64_t)meta->vs_no_psiz_offset,
                         meta->work_reg_count, meta->preload, meta->ftz_mode,
                         meta->contains_barrier != 0u, false, &slot->spd_no_psiz);
        if (meta->vs_secondary_enable) {
            nm_mali_pack_spd(meta->stage, shader_gpu_va + (uint64_t)meta->vs_secondary_offset,
                             meta->vs_secondary_work_reg_count, meta->vs_secondary_preload,
                             meta->ftz_mode, false, true, &slot->spd_secondary);
        }
    }

    pthread_mutex_unlock(&ctx->lock);
    return NM_EMIT_OK;
}

void nm_mali_v11_ctx_unregister_shader(NmMaliV11Context *ctx, uint64_t shader_gpu_va) {
    if (!ctx || shader_gpu_va == 0ull) return;
    pthread_mutex_lock(&ctx->lock);
    for (size_t i = 0; i < ctx->shader_count; ++i) {
        if (ctx->shaders[i].occupied && ctx->shaders[i].shader_gpu_va == shader_gpu_va) {
            ctx->shaders[i].occupied = false;
            ctx->shaders[i].shader_gpu_va = 0ull;
            ctx->shaders[i].name[0] = '\0';
            break;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
}

void nm_mali_v11_ctx_set_shader_name(NmMaliV11Context *ctx, uint64_t shader_gpu_va, const char *name) {
    if (!ctx || shader_gpu_va == 0ull || !name) return;
    pthread_mutex_lock(&ctx->lock);
    for (size_t i = 0; i < ctx->shader_count; ++i) {
        if (ctx->shaders[i].occupied && ctx->shaders[i].shader_gpu_va == shader_gpu_va) {
            size_t n = strlen(name);
            if (n >= sizeof(ctx->shaders[i].name)) n = sizeof(ctx->shaders[i].name) - 1u;
            memcpy(ctx->shaders[i].name, name, n);
            ctx->shaders[i].name[n] = '\0';
            break;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
}

static bool lookup_shader(NmMaliV11Context *ctx, uint64_t va, NmMaliShaderEntry *out) {
    if (!ctx || va == 0ull || !out) return false;
    pthread_mutex_lock(&ctx->lock);
    for (uint32_t h = 0u; h < 4u; ++h) {
        size_t hi = ctx->shader_hint_idx[h];
        if (hi < ctx->shader_count && ctx->shaders[hi].occupied && ctx->shaders[hi].shader_gpu_va == va) {
            *out = ctx->shaders[hi];
            pthread_mutex_unlock(&ctx->lock);
            return true;
        }
    }
    for (size_t i = 0; i < ctx->shader_count; ++i) {
        if (ctx->shaders[i].occupied && ctx->shaders[i].shader_gpu_va == va) {
            ctx->shader_hint_idx[ctx->shader_hint_rr & 3u] = i;
            ctx->shader_hint_rr++;
            *out = ctx->shaders[i];
            pthread_mutex_unlock(&ctx->lock);
            return true;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
    return false;
}

/* ---- Slab Bump Allocator + cs_builder overflow hook ---- */

typedef struct SlabAlloc {
    uint8_t *cpu;
    uint64_t gpu;
    size_t capacity;
    size_t cursor;
    bool overflow;
    uint64_t required_tls_bytes;
} SlabAlloc;

static struct pan_ptr slab_alloc_aligned(SlabAlloc *s, size_t bytes, size_t align) {
    struct pan_ptr p = { NULL, 0ull };
    if (s->overflow || bytes == 0u) return p;
    size_t off = align_up_sz(s->cursor, align < 8u ? 8u : align);
    if (off > s->capacity || bytes > s->capacity - off) {
        s->overflow = true;
        return p;
    }
    s->cursor = off + bytes;
    p.cpu = s->cpu + off;
    p.gpu = s->gpu + (uint64_t)off;
    memset(p.cpu, 0, bytes);
    return p;
}

static struct cs_buffer cs_slab_alloc_chunk_cb(void *cookie) {
    SlabAlloc *s = (SlabAlloc *)cookie;
    const size_t chunk_bytes = 16384u; /* 2048 64-bit CSF instructions per overflow chunk */
    struct pan_ptr p = slab_alloc_aligned(s, chunk_bytes, 64u);
    if (!p.cpu) {
        /* Try smaller fallback chunk (2 KiB) before failing */
        p = slab_alloc_aligned(s, 2048u, 64u);
        if (!p.cpu) {
            struct cs_buffer empty = { NULL, 0ull, 0u };
            return empty;
        }
        struct cs_buffer buf = { (uint64_t *)p.cpu, p.gpu, (uint32_t)(2048u / sizeof(uint64_t)) };
        return buf;
    }
    struct cs_buffer buf = { (uint64_t *)p.cpu, p.gpu, (uint32_t)(chunk_bytes / sizeof(uint64_t)) };
    return buf;
}

/* ---- CSF Helper Primitives ---- */

static void emit_flush_caches(struct cs_builder *b,
                              enum mali_cs_flush_mode l2,
                              enum mali_cs_flush_mode lsc,
                              enum mali_cs_other_flush_mode others) {
    struct cs_index flush_id = cs_reg32(b, NM_REG_SCRATCH_BASE + 22u);
    cs_move32_to(b, flush_id, 0u);
    cs_flush_caches(b, l2, lsc, others, flush_id, cs_defer(0u, NM_SB_LS));
    cs_wait_slot(b, NM_SB_LS);
}

static uint32_t emit_prof_store_at(NmMaliProfTrace *pt, struct cs_builder *b,
                                   uint32_t idx, enum mali_cs_state st) {
    if (!pt || pt->ts_gpu_va == 0ull || idx >= pt->ts_capacity_u64) {
        return UINT32_MAX;
    }
    struct cs_index addr = cs_reg64(b, NM_REG_SCRATCH_BASE);
    cs_move64_to(b, addr, pt->ts_gpu_va + (uint64_t)idx * 8ull);
    cs_store_state(b, addr, 0, st, cs_now());
    return idx;
}

static uint32_t emit_prof_store(NmMaliProfTrace *pt, struct cs_builder *b,
                                enum mali_cs_state st) {
    if (!pt || pt->ts_gpu_va == 0ull || pt->ts_used_u64 >= pt->ts_capacity_u64) {
        return UINT32_MAX;
    }
    uint32_t idx = pt->ts_used_u64++;
    return emit_prof_store_at(pt, b, idx, st);
}

static enum mali_draw_mode translate_prim(uint32_t nm_prim) {
    switch (nm_prim) {
    case NM_PRIM_POINT_LIST:     return MALI_DRAW_MODE_POINTS;
    case NM_PRIM_LINE_LIST:      return MALI_DRAW_MODE_LINES;
    case NM_PRIM_LINE_STRIP:     return MALI_DRAW_MODE_LINE_STRIP;
    case NM_PRIM_TRIANGLE_LIST:  return MALI_DRAW_MODE_TRIANGLES;
    case NM_PRIM_TRIANGLE_STRIP: return MALI_DRAW_MODE_TRIANGLE_STRIP;
    default:                     return MALI_DRAW_MODE_TRIANGLES;
    }
}

static bool prim_is_non_polygon(uint32_t nm_prim) {
    return nm_prim == NM_PRIM_POINT_LIST ||
           nm_prim == NM_PRIM_LINE_LIST ||
           nm_prim == NM_PRIM_LINE_STRIP;
}

static void choose_compute_task_axis(const uint32_t wg_count[3],
                                     const uint32_t local_size[3],
                                     enum mali_task_axis *out_axis,
                                     unsigned *out_inc) {
    uint32_t threads_per_wg = local_size[0] * local_size[1] * local_size[2];
    if (threads_per_wg == 0u) threads_per_wg = 1u;
    /* Mali-G615 Arch 11: max 1024 threads/core across 8 tasks -> ~128 threads/task. */
    unsigned wg_per_task = (128u + threads_per_wg - 1u) / threads_per_wg;
    if (wg_per_task == 0u) wg_per_task = 1u;
    if (wg_per_task > 64u) wg_per_task = 64u;

    if (wg_count[0] >= wg_count[1] && wg_count[0] >= wg_count[2]) {
        *out_axis = MALI_TASK_AXIS_X;
    } else if (wg_count[1] >= wg_count[2]) {
        *out_axis = MALI_TASK_AXIS_Y;
    } else {
        *out_axis = MALI_TASK_AXIS_Z;
    }
    *out_inc = wg_per_task;
}

/* GPU-side bounds-checked copy of Metal `constant` UBO ranges from bindless
 * Table 1 (64 B stride per Metal buffer slot) straight into the stage's FAU
 * buffer before RUN_COMPUTE / RUN_IDVS. Uses scratch CS regs r64..r83 only. */
static void emit_fau_ubo_push(struct cs_builder *b,
                              uint64_t bl0_va,
                              uint64_t fau_gpu,
                              uint32_t sysval_bytes,
                              const NmMaliShaderMeta *meta) {
    if (!bl0_va || !fau_gpu || !meta) return;
    const uint32_t rc = meta->fau_ubo_range_count;
    if (rc == 0u || rc > NM_MALI_MAX_FAU_UBO_RANGES) return;

    struct cs_index desc_addr = cs_reg64(b, NM_REG_SCRATCH_BASE + 0u);     /* r64..r65 */
    struct cs_index desc_hdr  = cs_reg_tuple(b, NM_REG_SCRATCH_BASE + 2u, 4); /* r66..r69 */
    struct cs_index hdr_word0 = cs_reg32(b, NM_REG_SCRATCH_BASE + 2u);     /* r66 = MALI_BUFFER word0 */
    struct cs_index size_reg  = cs_reg32(b, NM_REG_SCRATCH_BASE + 3u);     /* r67 = MALI_BUFFER.size */
    struct cs_index buf_va    = cs_reg64(b, NM_REG_SCRATCH_BASE + 4u);     /* r68..r69 = MALI_BUFFER.address */
    struct cs_index buf_va_lo = cs_reg32(b, NM_REG_SCRATCH_BASE + 4u);     /* r68 */
    struct cs_index buf_va_hi = cs_reg32(b, NM_REG_SCRATCH_BASE + 5u);     /* r69 */
    struct cs_index fau_addr  = cs_reg64(b, NM_REG_SCRATCH_BASE + 6u);     /* r70..r71 */
    struct cs_index cond_reg  = cs_reg32(b, NM_REG_SCRATCH_BASE + 8u);     /* r72 scratch (never clobbers hdr_word0!) */
    const uint32_t kBufWord0  = (uint32_t)MALI_DESCRIPTOR_TYPE_BUFFER |
                                ((uint32_t)MALI_BUFFER_TYPE_SIMPLE << 4);

    cs_move64_to(b, fau_addr, fau_gpu);
    uint32_t loaded_slot = 0xFFFFFFFFu;
    for (uint32_t ri = 0u; ri < rc; ++ri) {
        const NmMaliFauUboRange *r = &meta->fau_ubo_ranges[ri];
        if (r->slot >= 31u || r->count_u32 == 0u) continue;
        const uint32_t need_bytes = ((uint32_t)r->src_u32 + (uint32_t)r->count_u32) * 4u;
        if (r->slot != loaded_slot) {
            cs_move64_to(b, desc_addr, bl0_va + (uint64_t)r->slot * 64ull);
            cs_load_to(b, desc_hdr, desc_addr, BITFIELD_MASK(4), 0);
            cs_wait_slot(b, NM_SB_LS);
            loaded_slot = r->slot;
        }
        /* v20am: Verify descriptor is an exact MALI_BUFFER(SIMPLE), non-NULL VA, AND size in [need_bytes, 0x7FFFFFFF].
         * Prevents NULL+off MMU FAULTs on unbound or non-buffer (texture/sampler) descriptors! */
        struct cs_block chk_blk;
        struct cs_label skip_lbl;
        struct cs_label va_ok_lbl;
        cs_block_start(b, &chk_blk);
        cs_label_init(&skip_lbl);
        cs_label_init(&va_ok_lbl);
        cs_add_imm32(b, cond_reg, hdr_word0, -(int32_t)kBufWord0);
        cs_branch_label(b, &skip_lbl, MALI_CS_CONDITION_NEQUAL, cond_reg);
        cs_branch_label(b, &skip_lbl, MALI_CS_CONDITION_LEQUAL, size_reg);
        cs_add_imm32(b, cond_reg, size_reg, -(int32_t)need_bytes);
        cs_branch_label(b, &skip_lbl, MALI_CS_CONDITION_LESS, cond_reg);
        cs_branch_label(b, &va_ok_lbl, MALI_CS_CONDITION_NEQUAL, buf_va_hi);
        cs_branch_label(b, &skip_lbl, MALI_CS_CONDITION_EQUAL, buf_va_lo);
        cs_set_label(b, &va_ok_lbl);
        {
            uint32_t off_w = 0u;
            while (off_w < r->count_u32) {
                uint32_t step = r->count_u32 - off_w;
                if (step > 12u) step = 12u; /* r72..r83 (12 regs < r92) */
                struct cs_index chunk = cs_reg_tuple(b, NM_REG_SCRATCH_BASE + 8u, step);
                int src_b = (int)(((uint32_t)r->src_u32 + off_w) * 4u);
                int dst_b = (int)(sysval_bytes + ((uint32_t)r->dst_u32 + off_w) * 4u);
                cs_load_to(b, chunk, buf_va, BITFIELD_MASK(step), src_b);
                cs_wait_slot(b, NM_SB_LS);
                cs_store(b, chunk, fau_addr, BITFIELD_MASK(step), dst_b);
                cs_wait_slot(b, NM_SB_LS);
                off_w += step;
            }
        }
        cs_set_label(b, &skip_lbl);
        cs_block_end(b, &chk_blk);
    }
}

static bool emit_compute_job(NmMaliV11Context *ctx, SlabAlloc *slab, struct cs_builder *b,
                             const struct mali_shader_program_packed *spd_tmpl,
                             uint64_t srt_tagged,
                             uint64_t fau_gpu, uint32_t fau_u64_count,
                             uint32_t tls_size, uint32_t wls_size,
                             const uint32_t local_size[3],
                             bool allow_merge_wg,
                             const uint32_t wg_count[3],
                             uint64_t indirect_va,
                             bool write_indirect_wg_to_fau) {
    /* 1. Upload SPD (32B) and LOCAL_STORAGE (32B) into slab */
    struct pan_ptr spd_mem = slab_alloc_aligned(slab, pan_size(SHADER_PROGRAM), 64u);
    struct pan_ptr tsd_mem = slab_alloc_aligned(slab, pan_size(LOCAL_STORAGE), 64u);
    if (!spd_mem.cpu || !tsd_mem.cpu) return false;
    memcpy(spd_mem.cpu, spd_tmpl, pan_size(SHADER_PROGRAM));

    struct pan_tls_info tlsinfo;
    memset(&tlsinfo, 0, sizeof(tlsinfo));
    uint64_t tls_need = calc_mali_tls_bytes(ctx, tls_size);
    uint64_t tls_aligned = (tls_need + 4095ull) & ~4095ull;
    if (wls_size > 0u) {
        uint32_t core_id_range = (uint32_t)util_last_bit64(ctx->shader_present);
        if (core_id_range == 0u) core_id_range = 1u;
        uint64_t wls_adj = util_next_power_of_two(wls_size < 128u ? 128u : wls_size);
        uint64_t wls_min = wls_adj * (uint64_t)core_id_range;
        uint64_t total_need = tls_aligned + wls_min;
        if (ctx->tls_scratch_va == 0ull || total_need > ctx->tls_scratch_size) {
            if (total_need > slab->required_tls_bytes) slab->required_tls_bytes = total_need;
            return false;
        }
        uint64_t wls_budget = ctx->tls_scratch_size - tls_aligned;
        uint32_t max_inst = (uint32_t)(wls_budget / wls_min);
        uint32_t inst = 1u;
        while ((inst << 1) <= max_inst && inst < 16u) inst <<= 1;
        tlsinfo.wls.size = wls_size;
        tlsinfo.wls.instances = inst;
        tlsinfo.wls.ptr = ctx->tls_scratch_va + tls_aligned;
    } else if (tls_need > 0ull) {
        if (ctx->tls_scratch_va == 0ull || tls_need > ctx->tls_scratch_size) {
            if (tls_need > slab->required_tls_bytes) slab->required_tls_bytes = tls_need;
            return false;
        }
    }
    tlsinfo.tls.size = tls_size;
    tlsinfo.tls.ptr = tls_size ? ctx->tls_scratch_va : 0ull;
    GENX(pan_emit_tls)(&tlsinfo, tsd_mem.cpu);

    /* 2. Populate COMPUTE staging registers */
    cs_move64_to(b, cs_sr_reg64(b, COMPUTE, SRT_0), srt_tagged);
    uint64_t fau_tagged = fau_u64_count ? (fau_gpu | ((uint64_t)fau_u64_count << 56)) : 0ull;
    cs_move64_to(b, cs_sr_reg64(b, COMPUTE, FAU_0), fau_tagged);
    cs_move64_to(b, cs_sr_reg64(b, COMPUTE, SPD_0), spd_mem.gpu);
    cs_move64_to(b, cs_sr_reg64(b, COMPUTE, TSD_0), tsd_mem.gpu);
    cs_move32_to(b, cs_sr_reg32(b, COMPUTE, GLOBAL_ATTRIBUTE_OFFSET), 0u);

    uint32_t ls[3] = {
        local_size[0] ? local_size[0] : 1u,
        local_size[1] ? local_size[1] : 1u,
        local_size[2] ? local_size[2] : 1u,
    };
    struct mali_compute_size_workgroup_packed wg_packed;
    pan_pack(&wg_packed, COMPUTE_SIZE_WORKGROUP, cfg) {
        cfg.workgroup_size_x = ls[0];
        cfg.workgroup_size_y = ls[1];
        cfg.workgroup_size_z = ls[2];
        cfg.allow_merging_workgroups = allow_merge_wg;
    }
    cs_move32_to(b, cs_sr_reg32(b, COMPUTE, WG_SIZE), wg_packed.opaque[0]);
    cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_X), 0u);
    cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Y), 0u);
    cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_OFFSET_Z), 0u);

    if (indirect_va != 0ull) {
        struct cs_index ind_addr = cs_reg64(b, NM_REG_SCRATCH_BASE);
        cs_move64_to(b, ind_addr, indirect_va);
        cs_load_to(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3), ind_addr, BITFIELD_MASK(3), 0);
        if (write_indirect_wg_to_fau && fau_gpu != 0ull) {
            cs_move64_to(b, ind_addr, fau_gpu);
            cs_store(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3), ind_addr, BITFIELD_MASK(3), 0);
            cs_flush_stores(b);
        } else {
            cs_flush_loads(b);
        }
        cs_run_compute(b, 1u, MALI_TASK_AXIS_X, cs_shader_res_sel(0, 0, 0, 0));
    } else {
        cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_X), wg_count[0]);
        cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Y), wg_count[1]);
        cs_move32_to(b, cs_sr_reg32(b, COMPUTE, JOB_SIZE_Z), wg_count[2]);
        enum mali_task_axis axis = MALI_TASK_AXIS_X;
        unsigned inc = 1u;
        choose_compute_task_axis(wg_count, ls, &axis, &inc);
        cs_run_compute(b, inc, axis, cs_shader_res_sel(0, 0, 0, 0));
    }

    cs_wait_slot(b, NM_SB_ITER);
    return true;
}

static bool emit_builtin_blit_cs(NmMaliV11Context *ctx, SlabAlloc *slab, struct cs_builder *b,
                                 const NmMaliBuiltinShader *sh,
                                 const void *fau_data, size_t fau_bytes,
                                 const uint32_t wg_count[3]) {
    if (!sh->valid) return false;
    if (wg_count[0] == 0u || wg_count[1] == 0u || wg_count[2] == 0u) return true;

    struct pan_ptr fau_mem = slab_alloc_aligned(slab, align_up_sz(fau_bytes, 16u), 16u);
    if (!fau_mem.cpu) return false;
    memcpy(fau_mem.cpu, fau_data, fau_bytes);

    /* Minimal 4-entry SRT (all empty — global pointer access only). */
    struct pan_ptr srt_mem = slab_alloc_aligned(slab, 4u * pan_size(RESOURCE), 64u);
    if (!srt_mem.cpu) return false;

    return emit_compute_job(ctx, slab, b, &sh->spd, srt_mem.gpu | 4ull,
                            fau_mem.gpu, sh->fau_count, sh->tls_size, sh->wls_size,
                            sh->local_size, true, wg_count, 0ull, false);
}

/* ---- Render Pass State Tracking ---- */

typedef struct RpState {
    bool active;
    uint32_t pass_id;
    bool self_feedback;
    bool tiler_started;
    bool wrote_storage;
    uint32_t draw_count_in_pass;
    bool draw_bbox_valid;
    uint32_t draw_min_x, draw_min_y, draw_max_x, draw_max_y;
    uint8_t prof_max_fs_regs;
    bool prof_used_blend_sh;
    uint16_t prof_fpk_draws;
    uint16_t prof_blend_draws;
    uint8_t prof_discard_draws;
    uint32_t prof_ts_start;
    char prof_fs_name[24];

    NmRenderPassBeginPayload begin;
    bool has_resolve[8];
    bool needs_post_resolve[8];
    NmRenderPassAttachmentDesc resolve_atts[8];

    struct pan_fb_layout fb_layout;
    struct pan_fb_load fb_load;
    struct pan_fb_store fb_store;
    NmMaliImageStorage color_imgs[8];
    NmMaliImageStorage resolve_imgs[8];
    NmMaliImageStorage depth_img;
    NmMaliImageStorage stencil_img;

    uint64_t tiler_ctx_gpu;
    uint32_t max_tls_size;

    /* Bound graphics pipeline state */
    bool has_pipeline;
    NmRenderPipelinePayload pso;
    bool has_mrt_ext;
    NmRenderPipelineMrtExtPayload mrt_ext;
    bool has_ext2;
    NmRenderPipelineExt2Payload ext2;
    NmMaliShaderEntry vs_entry;
    bool has_vs;
    NmMaliShaderEntry fs_entry;
    bool has_fs;

    /* Dynamic graphics state */
    NmViewportScissorPayload vp;
    bool has_vp;
    NmVertexInputPayload vtx;
    bool has_vtx;
    NmDepthStencilPayload ds;
    bool has_ds;
    float depth_bias_const;
    float depth_bias_slope;
    float depth_bias_clamp;
    bool depth_bias_enable;
    bool depth_clip_clamp;
    uint32_t cull_mode;
    bool front_facing_cw;
    float blend_color[4];
    uint64_t bl_va[4]; /* 0=VS/shared, 1=FS split, 2=Tier2 Tex, 3=Tier2 Samp */
} RpState;

static void pack_clear_color_for_format(uint16_t nm_fmt, const uint32_t raw_clear[4],
                                        union pipe_color_union *out) {
    /* CommandBatch clear_value[4] carries raw IEEE-754 float bits (or uint/sint bits for int formats). */
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(nm_fmt);
    if (util_format_is_pure_integer(pf)) {
        out->ui[0] = raw_clear[0];
        out->ui[1] = raw_clear[1];
        out->ui[2] = raw_clear[2];
        out->ui[3] = raw_clear[3];
    } else {
        memcpy(out->f, raw_clear, 16u);
    }
}

/* Pack 4x u32 pixel words for blit_clear_2d from IEEE-754 RGBA clear values. */
static void pack_pixel_clear_words(uint16_t nm_fmt, const uint32_t raw_clear[4], uint32_t out_u32[4]) {
    memset(out_u32, 0, 16u);
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(nm_fmt);
    if (pf == PIPE_FORMAT_NONE) return;
    union pipe_color_union c;
    pack_clear_color_for_format(nm_fmt, raw_clear, &c);
    util_format_pack_rgba(pf, out_u32, &c, 1);
}

static bool build_preload_dcd(NmMaliV11Context *ctx, SlabAlloc *slab, RpState *rp,
                              bool is_zs, uint32_t dcd_idx,
                              struct pan_fb_frame_shaders *fs_out,
                              struct mali_draw_packed **dcds_cpu_io,
                              uint64_t rp_tsd_gpu) {
    NmMaliFbShaderKey key;
    memset(&key, 0, sizeof(key));
    key.is_zs_preload = is_zs ? 1u : 0u;
    if (!GENX(pan_fb_load_shader_key_fill)(&key.fb_key, &rp->fb_layout, &rp->fb_load, is_zs)) {
        return true; /* Not needed */
    }

    const NmMaliFbShaderCacheEntry *sh = nm_mali_ctx_get_fb_load_shader(ctx, &key);
    if (!sh) return false;

    uint32_t locs_written = 0u;
    for (unsigned rt = 0u; rt < PAN_MAX_RTS; ++rt) {
        if (pan_fb_shader_key_target_written(&key.fb_key.rts[rt])) {
            locs_written |= BITFIELD_BIT(FRAG_RESULT_DATA0 + rt);
        }
    }
    if (pan_fb_shader_key_target_written(&key.fb_key.z)) locs_written |= BITFIELD_BIT(FRAG_RESULT_DEPTH);
    if (pan_fb_shader_key_target_written(&key.fb_key.s)) locs_written |= BITFIELD_BIT(FRAG_RESULT_STENCIL);

    bool preload_color = (locs_written & BITFIELD_RANGE(FRAG_RESULT_DATA0, PAN_MAX_RTS)) != 0u;
    bool preload_z = (locs_written & BITFIELD_BIT(FRAG_RESULT_DEPTH)) != 0u;
    bool preload_s = (locs_written & BITFIELD_BIT(FRAG_RESULT_STENCIL)) != 0u;

    /* Allocate 3-element DCD array once if not yet allocated */
    if (!*dcds_cpu_io) {
        struct pan_ptr dcds_mem = slab_alloc_aligned(slab, 3u * pan_size(DRAW), 64u);
        if (!dcds_mem.cpu) return false;
        fs_out->dcd_pointer = dcds_mem.gpu;
        *dcds_cpu_io = (struct mali_draw_packed *)dcds_mem.cpu;
    }

    /* Descriptor table 0: slot 0 = sampler, slots 1..tex_count = textures (32B each),
     * followed by MALI_PLANE payloads (32B each). */
    uint32_t tex_count = (uint32_t)util_bitcount(locs_written);
    uint32_t desc_count = 1u + tex_count;
    struct pan_ptr descs = slab_alloc_aligned(slab, desc_count * 32u, 64u);
    struct pan_ptr planes = slab_alloc_aligned(slab, (tex_count ? tex_count : 1u) * 32u, 64u);
    struct pan_ptr res_table = slab_alloc_aligned(slab, 4u * pan_size(RESOURCE), 64u);
    struct pan_ptr zsd = slab_alloc_aligned(slab, pan_size(DEPTH_STENCIL), 64u);
    struct pan_ptr spd_mem = slab_alloc_aligned(slab, pan_size(SHADER_PROGRAM), 64u);
    struct pan_ptr fau_mem = slab_alloc_aligned(slab, sizeof(NmMaliFbPreloadSysvals), 16u);
    if (!descs.cpu || !planes.cpu || !res_table.cpu || !zsd.cpu || !spd_mem.cpu || !fau_mem.cpu) {
        return false;
    }

    memcpy(spd_mem.cpu, &sh->spd, pan_size(SHADER_PROGRAM));

    /* Slot 0: nearest unnormalized sampler */
    nm_mali_v11_pack_dummy_sampler((uint32_t *)descs.cpu);

    /* Slots 1..tex_count: texture descriptors for each preloaded attachment in loc bit order */
    uint32_t slot_idx = 0u;
    uint32_t tmp_locs = locs_written;
    while (tmp_locs) {
        unsigned loc = (unsigned)u_bit_scan(&tmp_locs);
        const struct pan_image_view *iv = NULL;
        if (loc == FRAG_RESULT_DEPTH) {
            iv = rp->fb_load.z.iview;
        } else if (loc == FRAG_RESULT_STENCIL) {
            iv = rp->fb_load.s.iview;
        } else if (loc >= FRAG_RESULT_DATA0 && loc < FRAG_RESULT_DATA0 + PAN_MAX_RTS) {
            iv = rp->fb_load.rts[loc - FRAG_RESULT_DATA0].iview;
        }
        if (iv) {
            struct pan_ptr pl = {
                (uint8_t *)planes.cpu + slot_idx * 32u,
                planes.gpu + (uint64_t)slot_idx * 32ull
            };
            GENX(pan_sampled_texture_emit)(
                iv, (struct mali_texture_packed *)((uint8_t *)descs.cpu + (slot_idx + 1u) * 32u), &pl);
        }
        slot_idx++;
    }

    struct mali_resource_packed *rtab = (struct mali_resource_packed *)res_table.cpu;
    pan_pack(&rtab[0], RESOURCE, cfg) {
        cfg.address = descs.gpu;
        cfg.size = (uint64_t)desc_count * 32ull;
        cfg.contains_descriptors = true;
    }

    /* Blend descriptors for color preload */
    uint64_t bds_gpu = 0ull;
    uint32_t bd_count = preload_color ? rp->fb_layout.rt_count : 0u;
    if (bd_count > 0u) {
        struct pan_ptr bds = slab_alloc_aligned(slab, bd_count * pan_size(BLEND), 64u);
        if (!bds.cpu) return false;
        bds_gpu = bds.gpu;
        struct mali_blend_packed *b = (struct mali_blend_packed *)bds.cpu;
        for (unsigned i = 0u; i < bd_count; ++i) {
            pan_pack(&b[i], BLEND, cfg) {
                if (!pan_fb_shader_key_target_written(&key.fb_key.rts[i])) {
                    cfg.enable = false;
                    cfg.internal.mode = MALI_BLEND_MODE_OFF;
                    continue;
                }
                cfg.round_to_fb_precision = true;
                cfg.srgb = util_format_is_srgb(rp->fb_layout.rt_formats[i]);
                cfg.internal.mode = MALI_BLEND_MODE_OPAQUE;
                cfg.equation.rgb.a = MALI_BLEND_OPERAND_A_SRC;
                cfg.equation.rgb.b = MALI_BLEND_OPERAND_B_SRC;
                cfg.equation.rgb.c = MALI_BLEND_OPERAND_C_ZERO;
                cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
                cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
                cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
                cfg.equation.color_mask = 0xFu;
                cfg.internal.fixed_function.num_comps = 4u;
                cfg.internal.fixed_function.rt = i;
                cfg.internal.fixed_function.conversion.memory_format =
                    GENX(pan_dithered_format_from_pipe_format)(rp->fb_layout.rt_formats[i], false);
            }
        }
    }

    pan_cast_and_pack(zsd.cpu, DEPTH_STENCIL, cfg) {
        cfg.depth_function = MALI_FUNC_ALWAYS;
        cfg.depth_write_enable = preload_z;
        if (preload_z) cfg.depth_source = MALI_DEPTH_SOURCE_SHADER;
        cfg.stencil_test_enable = preload_s;
        cfg.stencil_from_shader = preload_s;
        cfg.front_compare_function = MALI_FUNC_ALWAYS;
        cfg.front_stencil_fail = MALI_STENCIL_OP_REPLACE;
        cfg.front_depth_fail = MALI_STENCIL_OP_REPLACE;
        cfg.front_depth_pass = MALI_STENCIL_OP_REPLACE;
        cfg.front_write_mask = 0xFFu;
        cfg.front_value_mask = 0xFFu;
        cfg.back_compare_function = MALI_FUNC_ALWAYS;
        cfg.back_stencil_fail = MALI_STENCIL_OP_REPLACE;
        cfg.back_depth_fail = MALI_STENCIL_OP_REPLACE;
        cfg.back_depth_pass = MALI_STENCIL_OP_REPLACE;
        cfg.back_write_mask = 0xFFu;
        cfg.back_value_mask = 0xFFu;
        cfg.depth_cull_enable = false;
        cfg.separated_dependency_tracking = true;
    }

    NmMaliFbPreloadSysvals sv;
    memset(&sv, 0, sizeof(sv));
    sv.render_area_px = rp->fb_layout.render_area_px;
    sv.clear_depth = rp->fb_load.z.clear.depth;
    sv.clear_stencil = rp->fb_load.s.clear.stencil;
    sv.layer_id = 0u;
    memcpy(fau_mem.cpu, &sv, sizeof(sv));

    uint32_t rt_written = (locs_written >> FRAG_RESULT_DATA0) & BITFIELD_MASK(PAN_MAX_RTS);
    pan_pack(&(*dcds_cpu_io)[dcd_idx], DRAW, cfg) {
        if (preload_z || preload_s) {
            cfg.flags_0.zs_update_operation = MALI_PIXEL_KILL_FORCE_LATE;
            cfg.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_LATE;
        } else {
            cfg.flags_0.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
            cfg.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
        }
        cfg.blend = bds_gpu;
        cfg.blend_count = bd_count;
        cfg.flags_1.render_target_mask = preload_color ? rt_written : 0u;
        cfg.flags_0.allow_forward_pixel_to_kill = !is_zs;
        cfg.flags_0.allow_forward_pixel_to_be_killed = true;
        cfg.depth_stencil = zsd.gpu;
        cfg.flags_1.sample_mask = 0xFFFFu;
        cfg.flags_0.multisample_enable = rp->fb_layout.sample_count > 1u;
        cfg.flags_0.evaluate_per_sample = sh->sample_shading;
        cfg.flags_0.clean_fragment_write = true;
        cfg.maximum_z = 1.0f;
        cfg.shader.resources = res_table.gpu | 4ull;
        cfg.shader.shader = spd_mem.gpu;
        cfg.shader.thread_storage = rp_tsd_gpu;
        cfg.shader.fau_count = sizeof(NmMaliFbPreloadSysvals) / 8u;
        cfg.shader.fau = fau_mem.gpu;
        cfg.flags_2.write_mask = rt_written;
        cfg.flags_2.read_mask = 0u;
        cfg.flags_2.no_shader_depth_read = true;
        cfg.flags_2.no_shader_stencil_read = true;
    }

    bool force_always = false;
    if (!is_zs) {
        for (unsigned rt = 0u; rt < PAN_MAX_RTS; ++rt) {
            if (rp->fb_load.rts[rt].always && pan_fb_shader_key_target_written(&key.fb_key.rts[rt])) {
                force_always = true;
                break;
            }
        }
    }
    fs_out->modes[dcd_idx] = is_zs
        ? MALI_PRE_POST_FRAME_SHADER_MODE_EARLY_ZS_ALWAYS
        : (force_always ? MALI_PRE_POST_FRAME_SHADER_MODE_ALWAYS
                        : MALI_PRE_POST_FRAME_SHADER_MODE_INTERSECT);
    return true;
}

/* Pipelined in-flight Fragment job (on NM_SB_FRAG) allowed to overlap with the next
 * render pass's Vertex/Tiler (IDVS on NM_SB_ITER) across multi-pass Liquid Glass frames. */
typedef struct PendingFrag {
    bool     active;
    bool     tiler_started;
    bool     wrote_storage;
    uint32_t max_tls_size;
    uint64_t tiler_ctx_gpu;
    uint32_t rt_count;
    uint64_t rt_start[9];
    uint64_t rt_end[9];
} PendingFrag;

static inline void drain_pending_frag(struct cs_builder *b, PendingFrag *pfrag, bool skip_flush) {
    if (!pfrag || !pfrag->active) return;
    cs_wait_slot(b, NM_SB_FRAG);
    if (pfrag->tiler_started) {
        struct cs_index td_ptr = cs_reg64(b, NM_REG_SCRATCH_BASE);
        struct cs_index comp_tuple = cs_reg_tuple(b, NM_REG_SCRATCH_BASE + 4u, 4);
        struct cs_index comp_top = cs_reg64(b, NM_REG_SCRATCH_BASE + 4u);
        struct cs_index comp_bot = cs_reg64(b, NM_REG_SCRATCH_BASE + 6u);
        cs_move64_to(b, td_ptr, pfrag->tiler_ctx_gpu);
        cs_load_to(b, comp_tuple, td_ptr, BITFIELD_MASK(4), 40);
        cs_flush_loads(b);
        cs_finish_fragment(b, true, comp_top, comp_bot, cs_now());
    }
    if (!skip_flush) {
        emit_flush_caches(b, MALI_CS_FLUSH_MODE_NONE,
                          pfrag->wrote_storage ? MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE
                                               : MALI_CS_FLUSH_MODE_NONE,
                          MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
    }
    pfrag->active = false;
    pfrag->wrote_storage = false;
}

static inline bool ranges_overlap_u64(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) {
    return (a0 < b1) && (b0 < a1);
}

static inline uint64_t estimate_att_bytes(const NmRenderPassAttachmentDesc *att, uint32_t fb_w, uint32_t fb_h) {
    uint32_t h = att->height ? att->height : fb_h;
    uint64_t sz = (uint64_t)att->stride_bytes * (uint64_t)(h ? h : 1u);
    if (att->array_pitch_bytes > sz) sz = att->array_pitch_bytes;
    if (sz == 0ull) {
        uint32_t w = att->width ? att->width : fb_w;
        sz = (uint64_t)(w ? w : 1u) * (uint64_t)(h ? h : 1u) * 16ull;
    }
    return sz ? sz : 4096ull;
}

static inline bool pending_frag_conflicts_draw(const PendingFrag *pfrag, const RpState *rp,
                                               const NmMaliShaderEntry *vs,
                                               bool indirect, bool indexed,
                                               uint64_t idx_va, uint64_t idx_bytes) {
    if (!pfrag || !pfrag->active) return false;
    if (pfrag->wrote_storage || indirect) return true;
    if ((vs->meta.srt_table_mask & NM_MALI_SRT_FLAG_READS_TEXTURE) != 0u) return true;
    if (vs->meta.writes_global != 0u) return true;
    if (vs->meta.tls_size > 0u && pfrag->max_tls_size > 0u) return true;
    if (indexed && idx_va != 0ull) {
        uint64_t iend = idx_va + (idx_bytes ? idx_bytes : 4096ull);
        if (iend < idx_va) iend = UINT64_MAX;
        for (uint32_t ri = 0u; ri < pfrag->rt_count; ++ri) {
            if (ranges_overlap_u64(idx_va, iend, pfrag->rt_start[ri], pfrag->rt_end[ri])) return true;
        }
    }
    if (rp->has_vtx && pfrag->rt_count > 0u) {
        uint32_t bcnt = rp->vtx.binding_count <= 16u ? rp->vtx.binding_count : 16u;
        for (uint32_t bi = 0u; bi < bcnt; ++bi) {
            uint64_t bva = rp->vtx.bindings[bi].va;
            uint64_t bsz = rp->vtx.bindings[bi].size_bytes;
            if (bva == 0ull || bsz == 0ull) continue;
            uint64_t bend = (UINT64_MAX - bva < bsz) ? UINT64_MAX : (bva + bsz);
            for (uint32_t ri = 0u; ri < pfrag->rt_count; ++ri) {
                if (ranges_overlap_u64(bva, bend, pfrag->rt_start[ri], pfrag->rt_end[ri])) return true;
            }
        }
    }
    return false;
}

static bool emit_draw_call(NmMaliV11Context *ctx, SlabAlloc *slab, struct cs_builder *b,
                           RpState *rp, PendingFrag *pfrag, uint32_t prim_type,
                           bool indexed, uint64_t idx_va, uint32_t idx_type, uint64_t idx_bytes,
                           uint32_t vertex_or_idx_count, uint32_t instance_count,
                           uint32_t vertex_start_or_offset, uint32_t base_instance,
                           bool indirect, uint64_t indirect_va, uint32_t indirect_count,
                           uint32_t indirect_stride) {
    if (!rp->has_pipeline || !rp->has_vs) return false;
    if (!indirect && (vertex_or_idx_count == 0u || instance_count == 0u)) return true;

    const NmMaliShaderEntry *vs = &rp->vs_entry;
    if (pending_frag_conflicts_draw(pfrag, rp, vs, indirect, indexed, idx_va, idx_bytes)) {
        drain_pending_frag(b, pfrag, false);
    }

    /* Lazily start vertex/tiler on first draw in this render pass. */
    if (!rp->tiler_started) {
        cs_move64_to(b, cs_sr_reg64(b, IDVS, TILER_CTX), rp->tiler_ctx_gpu);
        cs_vt_start(b, cs_now());
        rp->tiler_started = true;
    }

    const NmMaliShaderEntry *fs = rp->has_fs ? &rp->fs_entry : NULL;
    if (vs->meta.tls_size > rp->max_tls_size) rp->max_tls_size = vs->meta.tls_size;
    if (fs && fs->meta.tls_size > rp->max_tls_size) rp->max_tls_size = fs->meta.tls_size;
    if (fs) {
        bool cur_is_generic = (rp->prof_fs_name[0] == '\0' ||
                               strcmp(rp->prof_fs_name, "fixed_frag_lph_cph") == 0);
        bool new_is_generic = (fs->name[0] == '\0' ||
                               strcmp(fs->name, "fixed_frag_lph_cph") == 0);
        if (fs->meta.work_reg_count > rp->prof_max_fs_regs) {
            rp->prof_max_fs_regs = (uint8_t)(fs->meta.work_reg_count > 255u ? 255u : fs->meta.work_reg_count);
            if (fs->name[0] != '\0' && (!new_is_generic || cur_is_generic)) {
                memcpy(rp->prof_fs_name, fs->name, sizeof(rp->prof_fs_name));
            }
        } else if (fs->name[0] != '\0' && ((cur_is_generic && !new_is_generic) || rp->prof_fs_name[0] == '\0')) {
            memcpy(rp->prof_fs_name, fs->name, sizeof(rp->prof_fs_name));
        }
    }

    /* 1. Upload VS & FS SPDs + TLS descriptor */
    struct pan_ptr vs_pos_spd = slab_alloc_aligned(slab, pan_size(SHADER_PROGRAM), 64u);
    struct pan_ptr vs_var_spd = { NULL, 0ull };
    struct pan_ptr fs_spd = { NULL, 0ull };
    struct pan_ptr tsd_mem = slab_alloc_aligned(slab, pan_size(LOCAL_STORAGE), 64u);
    if (!vs_pos_spd.cpu || !tsd_mem.cpu) return false;

    const bool is_points = (prim_type == NM_PRIM_POINT_LIST);
    memcpy(vs_pos_spd.cpu, is_points ? &vs->spd : &vs->spd_no_psiz, pan_size(SHADER_PROGRAM));

    if (vs->meta.vs_secondary_enable) {
        vs_var_spd = slab_alloc_aligned(slab, pan_size(SHADER_PROGRAM), 64u);
        if (!vs_var_spd.cpu) return false;
        memcpy(vs_var_spd.cpu, &vs->spd_secondary, pan_size(SHADER_PROGRAM));
    }
    const bool fs_is_noop_depth_only =
        fs && (fs->meta.fs_mrt_written_mask == 0u && !fs->meta.fs_writes_depth &&
               !fs->meta.fs_writes_stencil && !fs->meta.fs_can_discard && !fs->meta.writes_global);
    if (fs && !fs_is_noop_depth_only) {
        fs_spd = slab_alloc_aligned(slab, pan_size(SHADER_PROGRAM), 64u);
        if (!fs_spd.cpu) return false;
        memcpy(fs_spd.cpu, &fs->spd, pan_size(SHADER_PROGRAM));
    }

    struct pan_tls_info tlsinfo;
    memset(&tlsinfo, 0, sizeof(tlsinfo));
    uint32_t tls_sz = vs->meta.tls_size;
    if (fs && fs->meta.tls_size > tls_sz) tls_sz = fs->meta.tls_size;
    if (tls_sz > 0u) {
        uint64_t tls_need = calc_mali_tls_bytes(ctx, tls_sz);
        if (ctx->tls_scratch_va == 0ull || tls_need > ctx->tls_scratch_size) {
            if (tls_need > slab->required_tls_bytes) slab->required_tls_bytes = tls_need;
            return false;
        }
    }
    tlsinfo.tls.size = tls_sz;
    tlsinfo.tls.ptr = tls_sz ? ctx->tls_scratch_va : 0ull;
    GENX(pan_emit_tls)(&tlsinfo, tsd_mem.cpu);

    /* 2. Build VS Driver Table 0: [0..15]=MALI_ATTRIBUTE, [16]=dummy sampler, [17..17+bcnt-1]=MALI_BUFFER */
    uint32_t max_vb_slots = 0u;
    if (rp->has_vtx) {
        uint32_t bcnt = rp->vtx.binding_count <= 16u ? rp->vtx.binding_count : 16u;
        for (uint32_t bi = 0u; bi < bcnt; ++bi) {
            if (rp->vtx.bindings[bi].va != 0ull && rp->vtx.bindings[bi].size_bytes != 0ull) {
                max_vb_slots = bi + 1u;
            }
        }
    }
    const uint32_t vs_drv_descs = 17u + max_vb_slots;
    struct pan_ptr vs_drv = slab_alloc_aligned(slab, vs_drv_descs * 32u, 64u);
    if (!vs_drv.cpu) return false;
    nm_mali_v11_pack_dummy_sampler((uint32_t *)((uint8_t *)vs_drv.cpu + 16u * 32u));

    if (rp->has_vtx) {
        uint32_t bcnt = rp->vtx.binding_count <= 16u ? rp->vtx.binding_count : 16u;
        for (uint32_t bi = 0u; bi < bcnt; ++bi) {
            const NmVertexBufferBinding *vb = &rp->vtx.bindings[bi];
            if (vb->va == 0ull || vb->size_bytes == 0ull) continue;
            struct mali_buffer_packed *bp =
                (struct mali_buffer_packed *)((uint8_t *)vs_drv.cpu + (17u + bi) * 32u);
            pan_pack(bp, BUFFER, cfg) {
                cfg.type = MALI_DESCRIPTOR_TYPE_BUFFER;
                cfg.buffer_type = MALI_BUFFER_TYPE_SIMPLE;
                cfg.address = vb->va;
                cfg.size = (vb->size_bytes > UINT32_MAX) ? UINT32_MAX : (uint32_t)vb->size_bytes;
            }
        }
        uint32_t acnt = rp->vtx.attr_count <= 16u ? rp->vtx.attr_count : 16u;
        for (uint32_t ai = 0u; ai < acnt; ++ai) {
            const NmVertexAttributeDesc *ad = &rp->vtx.attrs[ai];
            enum pipe_format vpf = nm_mali_vertex_format_to_pipe(ad->vertex_format);
            if (vpf == PIPE_FORMAT_NONE || ad->buffer_index >= 16u) continue;
            const struct pan_format *pfmt = GENX(pan_format_from_pipe_format)(vpf);
            if (!pfmt || !pfmt->hw) continue;
            const NmVertexBufferBinding *vb = &rp->vtx.bindings[ad->buffer_index];
            uint32_t attr_slot = ad->dst_regid < 16u ? ad->dst_regid : ai;
            struct mali_attribute_packed *ap =
                (struct mali_attribute_packed *)((uint8_t *)vs_drv.cpu + attr_slot * 32u);
            bool per_inst = (vb->step_function != 0u);
            pan_pack(ap, ATTRIBUTE, cfg) {
                cfg.format = pfmt->hw;
                cfg.table = 0u;
                cfg.buffer_index = 17u + ad->buffer_index;
                cfg.stride = vb->stride;
                cfg.offset = ad->offset + (per_inst ? base_instance * vb->stride : 0u);
                cfg.attribute_type = MALI_ATTRIBUTE_TYPE_1D;
                if (!per_inst) {
                    cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_VERTEX;
                    cfg.offset_enable = true;
                } else {
                    cfg.frequency = MALI_ATTRIBUTE_FREQUENCY_INSTANCE;
                }
            }
        }
    }

    /* 3. Build VS SRT (4 entries) & FS SRT (4 entries) */
    struct pan_ptr vs_srt = slab_alloc_aligned(slab, 4u * pan_size(RESOURCE), 64u);
    struct pan_ptr fs_srt = slab_alloc_aligned(slab, 4u * pan_size(RESOURCE), 64u);
    if (!vs_srt.cpu || !fs_srt.cpu) return false;

    struct mali_resource_packed *vs_r = (struct mali_resource_packed *)vs_srt.cpu;
    pan_pack(&vs_r[0], RESOURCE, cfg) {
        cfg.address = vs_drv.gpu;
        cfg.size = (uint64_t)vs_drv_descs * 32ull;
        cfg.contains_descriptors = true;
    }
    if (rp->bl_va[0] != 0ull) {
        pan_pack(&vs_r[1], RESOURCE, cfg) {
            cfg.address = rp->bl_va[0];
            cfg.size = NM_MALI_BINDLESS_ARGBUF_TABLE_BYTES;
            cfg.contains_descriptors = true;
        }
    }
    if (rp->bl_va[2] != 0ull) {
        pan_pack(&vs_r[2], RESOURCE, cfg) {
            cfg.address = rp->bl_va[2];
            cfg.size = 4u * 1024u * 1024u; /* Tier-2 global texture heap (65536 x 64B) */
            cfg.contains_descriptors = true;
        }
    }
    if (rp->bl_va[3] != 0ull) {
        pan_pack(&vs_r[3], RESOURCE, cfg) {
            cfg.address = rp->bl_va[3];
            cfg.size = 256u * 1024u; /* Tier-2 global sampler heap (4096 x 64B) */
            cfg.contains_descriptors = true;
        }
    }

    struct mali_resource_packed *fs_r = (struct mali_resource_packed *)fs_srt.cpu;
    pan_pack(&fs_r[0], RESOURCE, cfg) {
        cfg.address = ctx->static_bo_gpu_va + NM_STATIC_OFF_DUMMY_SAMPLER;
        cfg.size = 32ull;
        cfg.contains_descriptors = true;
    }
    uint64_t fs_bl_va = rp->bl_va[1] ? rp->bl_va[1] : rp->bl_va[0];
    if (fs_bl_va != 0ull) {
        pan_pack(&fs_r[1], RESOURCE, cfg) {
            cfg.address = fs_bl_va;
            cfg.size = NM_MALI_BINDLESS_ARGBUF_TABLE_BYTES;
            cfg.contains_descriptors = true;
        }
    }
    if (rp->bl_va[2] != 0ull) {
        pan_pack(&fs_r[2], RESOURCE, cfg) {
            cfg.address = rp->bl_va[2];
            cfg.size = 4u * 1024u * 1024u;
            cfg.contains_descriptors = true;
        }
    }
    if (rp->bl_va[3] != 0ull) {
        pan_pack(&fs_r[3], RESOURCE, cfg) {
            cfg.address = rp->bl_va[3];
            cfg.size = 256u * 1024u;
            cfg.contains_descriptors = true;
        }
    }

    if (vs->meta.writes_global || (fs && fs->meta.writes_global)) {
        rp->wrote_storage = true;
    }

    /* 4. Pack VS FAU (NmMaliVertexSysvals 40B + pushed UBO slots + fau_consts) */
    uint32_t vs_push_bytes = vs->meta.fau_ubo_push_slots * 8u;
    uint32_t vs_fau_bytes = sizeof(NmMaliVertexSysvals) + vs_push_bytes + vs->meta.fau_consts_count * 4u;
    uint32_t vs_fau_u64 = (vs_fau_bytes + 7u) / 8u;
    if (vs->meta.fau_total_count > vs_fau_u64) vs_fau_u64 = vs->meta.fau_total_count;
    if (vs_fau_u64 > 64u) vs_fau_u64 = 64u;
    struct pan_ptr vs_fau = slab_alloc_aligned(slab, (size_t)vs_fau_u64 * 8u, 16u);
    if (!vs_fau.cpu) return false;

    NmMaliVertexSysvals vsv;
    memset(&vsv, 0, sizeof(vsv));
    float vp_w = rp->has_vp ? rp->vp.width : (float)rp->begin.render_width;
    float vp_h = rp->has_vp ? rp->vp.height : (float)rp->begin.render_height;
    float vp_x = rp->has_vp ? rp->vp.origin_x : 0.0f;
    float vp_y = rp->has_vp ? rp->vp.origin_y : 0.0f;
    float vp_zn = rp->has_vp ? rp->vp.znear : 0.0f;
    float vp_zf = rp->has_vp ? rp->vp.zfar : 1.0f;

    vsv.viewport_scale[0] = vp_w * 0.5f;
    vsv.viewport_scale[1] = -vp_h * 0.5f; /* Metal Y-up NDC -> Y-down screen */
    vsv.viewport_scale[2] = vp_zf - vp_zn;
    vsv.viewport_offset[0] = vp_x + vp_w * 0.5f;
    vsv.viewport_offset[1] = vp_y + vp_h * 0.5f;
    vsv.viewport_offset[2] = vp_zn;
    vsv.first_vertex = indexed ? (int32_t)vertex_start_or_offset : (int32_t)vertex_start_or_offset;
    vsv.base_instance = base_instance;
    vsv.noperspective_varyings = fs ? fs->meta.fs_noperspective_varyings : 0u;
    memcpy(vs_fau.cpu, &vsv, sizeof(vsv));
    if (vs_push_bytes > 0u && sizeof(vsv) + vs_push_bytes <= (size_t)vs_fau_u64 * 8u) {
        memset((uint8_t *)vs_fau.cpu + sizeof(vsv), 0, vs_push_bytes);
    }
    if (vs->meta.fau_consts_count > 0u) {
        size_t copy_b = (size_t)vs->meta.fau_consts_count * 4u;
        size_t const_off = sizeof(vsv) + vs_push_bytes;
        if (const_off + copy_b <= (size_t)vs_fau_u64 * 8u) {
            memcpy((uint8_t *)vs_fau.cpu + const_off, vs->meta.fau_consts, copy_b);
        }
    }

    /* 5. Build MALI_BLEND descriptors + pan_blend_state + FS FAU (NmMaliFragmentSysvals 80B + consts) */
    uint32_t rt_count = rp->fb_layout.rt_count;
    struct pan_blend_state bstate;
    memset(&bstate, 0, sizeof(bstate));
    bstate.rt_count = rt_count;
    bstate.alpha_to_one = rp->has_ext2 && ((rp->ext2.ext2_flags & NM_EXT2_FLAG_ALPHA_TO_ONE) != 0u);
    memcpy(bstate.constants, rp->blend_color, sizeof(bstate.constants));

    bool any_dest_read = false;
    bool any_blend_shader = false;
    uint32_t active_rt_mask = 0u;
    uint32_t rt_written_mask = 0u;

    uint64_t bds_gpu = 0ull;
    struct pan_ptr bds_mem = { NULL, 0ull };
    struct mali_blend_packed local_bds[8];
    memset(local_bds, 0, sizeof(local_bds));
    if (rt_count > 0u) {
        if (rt_count > 8u) rt_count = 8u;
        bds_mem = slab_alloc_aligned(slab, rt_count * pan_size(BLEND), 64u);
        if (!bds_mem.cpu) return false;
        bds_gpu = bds_mem.gpu;
        struct mali_blend_packed *bds = local_bds;
        unsigned ff_const_packed = ~0u;

        for (uint32_t rt = 0u; rt < rt_count; ++rt) {
            enum pipe_format rpf = rp->fb_layout.rt_formats[rt];
            if (rpf != PIPE_FORMAT_NONE) active_rt_mask |= (1u << rt);
            uint8_t cwm = 0xFu;
            bool ben = false;
            uint32_t srgb = NM_BLEND_ONE, drgb = NM_BLEND_ZERO, orgb = NM_BLEND_OP_ADD;
            uint32_t sa = NM_BLEND_ONE, da = NM_BLEND_ZERO, oa = NM_BLEND_OP_ADD;
            if (rp->has_mrt_ext && rt < rp->mrt_ext.mrt_count) {
                const NmRenderPipelineMrtState *ms = &rp->mrt_ext.mrts[rt];
                cwm = ms->color_write_mask & 0xFu;
                ben = ms->blend_enable != 0u;
                srgb = ms->src_rgb_factor;
                drgb = ms->dst_rgb_factor;
                orgb = ms->rgb_blend_op;
                sa = ms->src_alpha_factor;
                da = ms->dst_alpha_factor;
                oa = ms->alpha_blend_op;
            } else if (rt == 0u) {
                cwm = (uint8_t)(rp->pso.color_write_mask & 0xFu);
                ben = rp->pso.blend_enable != 0u;
                srgb = rp->pso.src_rgb_factor;
                drgb = rp->pso.dst_rgb_factor;
                orgb = rp->pso.rgb_blend_op;
                sa = rp->pso.src_alpha_factor;
                da = rp->pso.dst_alpha_factor;
                oa = rp->pso.alpha_blend_op;
            }

            bstate.rts[rt].format = rpf;
            bstate.rts[rt].nr_samples = rp->fb_layout.sample_count;
            bstate.rts[rt].equation.blend_enable = ben ? 1u : 0u;
            bstate.rts[rt].equation.is_float = util_format_is_float(rpf) ? 1u : 0u;
            bstate.rts[rt].equation.rgb_func = nm_mali_blend_op(orgb);
            bstate.rts[rt].equation.rgb_src_factor = nm_mali_blend_factor(srgb);
            bstate.rts[rt].equation.rgb_dst_factor = nm_mali_blend_factor(drgb);
            bstate.rts[rt].equation.alpha_func = nm_mali_blend_op(oa);
            bstate.rts[rt].equation.alpha_src_factor = nm_mali_blend_factor(sa);
            bstate.rts[rt].equation.alpha_dst_factor = nm_mali_blend_factor(da);
            bstate.rts[rt].equation.color_mask = cwm;

            const bool fs_writes_rt = fs && ((fs->meta.fs_mrt_written_mask & (1u << rt)) != 0u);
            if (!fs_writes_rt || rpf == PIPE_FORMAT_NONE || cwm == 0u) {
                pan_pack(&bds[rt], BLEND, cfg) {
                    cfg.enable = false;
                    cfg.internal.mode = MALI_BLEND_MODE_OFF;
                }
                continue;
            }
            rt_written_mask |= (1u << rt);
            pan_blend_optimize_equation(&bstate.rts[rt].equation, rpf, bstate.constants);

            const struct pan_blend_equation eq = bstate.rts[rt].equation;
            bool reads_dst = pan_blend_reads_dest(eq);
            if (reads_dst) any_dest_read = true;

            bool opaque = pan_blend_is_opaque(eq);
            bool need_shader = bstate.alpha_to_one ||
                               (!opaque && (!GENX(pan_format_supports_hw_blend)(rpf) ||
                                            !pan_blend_can_fixed_function(11, eq, true)));
            unsigned cmask = pan_blend_constant_mask(eq);
            uint16_t packed_const = 0u;
            if (!need_shader && cmask != 0u) {
                if (!pan_blend_is_homogenous_constant(cmask, bstate.constants)) {
                    need_shader = true;
                } else {
                    float cf = pan_blend_get_constant(cmask, bstate.constants);
                    packed_const = pan_pack_blend_constant(rpf, cf);
                    if (ff_const_packed != ~0u && ff_const_packed != packed_const) {
                        need_shader = true;
                    } else {
                        ff_const_packed = packed_const;
                    }
                }
            }

            uint64_t blend_sh_va = 0ull;
            if (need_shader) {
                nir_alu_type s0 = fs->meta.fs_blend_type[rt]
                                      ? (nir_alu_type)fs->meta.fs_blend_type[rt]
                                      : nir_type_float32;
                nir_alu_type s1 = fs->meta.fs_blend_src1_type
                                      ? (nir_alu_type)fs->meta.fs_blend_src1_type
                                      : nir_type_invalid;
                blend_sh_va = nm_mali_ctx_get_blend_shader(ctx, &bstate, s0, s1, rt);
                if (blend_sh_va != 0ull && ((blend_sh_va >> 32) == (fs->shader_gpu_va >> 32))) {
                    any_blend_shader = true;
                } else {
                    /* Safety fallback if blend shader could not share 4G region */
                    blend_sh_va = 0ull;
                }
            }

            pan_pack(&bds[rt], BLEND, cfg) {
                cfg.srgb = util_format_is_srgb(rpf);
                cfg.load_destination = reads_dst;
                cfg.round_to_fb_precision = true;
                cfg.blend_constant = packed_const;
                if (blend_sh_va != 0ull) {
                    cfg.internal.mode = MALI_BLEND_MODE_SHADER;
                    cfg.internal.shader.pc = (uint32_t)blend_sh_va;
                } else {
                    cfg.internal.mode = opaque ? MALI_BLEND_MODE_OPAQUE
                                               : MALI_BLEND_MODE_FIXED_FUNCTION;
                    pan_blend_to_fixed_function_equation(eq, &cfg.equation);
                    cfg.internal.fixed_function.num_comps = 4u;
                    cfg.internal.fixed_function.rt = rt;
                    uint32_t mfmt = GENX(pan_dithered_format_from_pipe_format)(rpf, false);
                    if (cfg.internal.mode == MALI_BLEND_MODE_FIXED_FUNCTION &&
                        (mfmt & 0xffu) == MALI_RGB_COMPONENT_ORDER_RGB1) {
                        mfmt = (mfmt & ~0xffu) | MALI_RGB_COMPONENT_ORDER_RGBA;
                    }
                    cfg.internal.fixed_function.conversion.memory_format = mfmt;
                }
            }
        }
        memcpy(bds_mem.cpu, local_bds, rt_count * pan_size(BLEND));
    }

    uint64_t fs_fau_gpu = 0ull;
    uint64_t fs_fau_tagged = 0ull;
    if (fs) {
        uint32_t fs_push_bytes = fs->meta.fau_ubo_push_slots * 8u;
        uint32_t fs_fau_bytes = sizeof(NmMaliFragmentSysvals) + fs_push_bytes + fs->meta.fau_consts_count * 4u;
        uint32_t fs_fau_u64 = (fs_fau_bytes + 7u) / 8u;
        if (fs->meta.fau_total_count > fs_fau_u64) fs_fau_u64 = fs->meta.fau_total_count;
        if (fs_fau_u64 > 64u) fs_fau_u64 = 64u;
        struct pan_ptr fs_fau = slab_alloc_aligned(slab, (size_t)fs_fau_u64 * 8u, 16u);
        if (!fs_fau.cpu) return false;
        fs_fau_gpu = fs_fau.gpu;

        NmMaliFragmentSysvals fsv;
        memset(&fsv, 0, sizeof(fsv));
        memcpy(fsv.blend_constants, rp->blend_color, sizeof(fsv.blend_constants));
        /* Valhall BLEND instruction consumes the exact 64-bit internal half (words 2..3)
         * of each packed MALI_BLEND descriptor (matching Mesa panvk_vX_blend.c:438-439).
         * Read from stack-cached `local_bds` instead of WC `bds_mem.cpu` to avoid uncached reads! */
        struct mali_blend_packed disabled_bd;
        pan_pack(&disabled_bd, BLEND, cfg) {
            cfg.enable = false;
            cfg.internal.mode = MALI_BLEND_MODE_OFF;
        }
        const uint64_t disabled_internal =
            (uint64_t)disabled_bd.opaque[2] | ((uint64_t)disabled_bd.opaque[3] << 32);
        for (uint32_t rt = 0u; rt < 8u; ++rt) {
            if (bds_mem.cpu && rt < rt_count && rp->fb_layout.rt_formats[rt] != PIPE_FORMAT_NONE) {
                fsv.blend_descs[rt] =
                    (uint64_t)local_bds[rt].opaque[2] | ((uint64_t)local_bds[rt].opaque[3] << 32);
                struct mali_internal_conversion_packed conv;
                pan_pack(&conv, INTERNAL_CONVERSION, cfg) {
                    cfg.memory_format = GENX(pan_dithered_format_from_pipe_format)(
                        rp->fb_layout.rt_formats[rt], false);
                }
                fsv.rt_conv[rt] = conv.opaque[0];
            } else {
                fsv.blend_descs[rt] = disabled_internal;
                fsv.rt_conv[rt] = 0u;
            }
        }
        memcpy(fs_fau.cpu, &fsv, sizeof(fsv));
        if (fs_push_bytes > 0u && sizeof(fsv) + fs_push_bytes <= (size_t)fs_fau_u64 * 8u) {
            memset((uint8_t *)fs_fau.cpu + sizeof(fsv), 0, fs_push_bytes);
        }
        if (fs->meta.fau_consts_count > 0u) {
            size_t copy_b = (size_t)fs->meta.fau_consts_count * 4u;
            size_t const_off = sizeof(fsv) + fs_push_bytes;
            if (const_off + copy_b <= (size_t)fs_fau_u64 * 8u) {
                memcpy((uint8_t *)fs_fau.cpu + const_off, fs->meta.fau_consts, copy_b);
            }
        }
        fs_fau_tagged = fs_fau.gpu | ((uint64_t)fs_fau_u64 << 56);
    }

    /* 6. Pack MALI_DEPTH_STENCIL */
    struct pan_ptr zsd_mem = slab_alloc_aligned(slab, pan_size(DEPTH_STENCIL), 64u);
    if (!zsd_mem.cpu) return false;

    bool has_z_att = (rp->fb_layout.z_format != PIPE_FORMAT_NONE);
    bool has_s_att = (rp->fb_layout.s_format != PIPE_FORMAT_NONE);
    bool test_z = has_z_att && rp->has_ds && (rp->ds.depth_test_enable != 0u);
    bool write_z = test_z && (rp->ds.depth_write_enable != 0u);
    bool test_s = has_s_att && rp->has_ds && (rp->ds.stencil_enable != 0u);
    bool a2c = rp->has_ext2 && ((rp->ext2.ext2_flags & NM_EXT2_FLAG_ALPHA_TO_COVERAGE) != 0u);

    pan_cast_and_pack(zsd_mem.cpu, DEPTH_STENCIL, cfg) {
        cfg.stencil_test_enable = test_s;
        if (test_s) {
            /* Decode 32-bit stencil_front_word/back_word packed by NativeMaliMetalV2.mm:
             * (1u << 16) | cmp[0..3] | (sfail[0..3] << 4) | (dpass[0..3] << 8) | (dfail[0..3] << 12).
             * When bit 16 is clear (nil MTLStencilDescriptor), Metal defaults to ALWAYS + KEEP. */
            uint32_t fw = rp->ds.stencil_front_word;
            uint32_t bw = rp->ds.stencil_back_word;
            if (fw & (1u << 16)) {
                cfg.front_compare_function = nm_mali_compare_func(fw & 0xFu);
                cfg.front_stencil_fail = nm_mali_stencil_op((fw >> 4) & 0xFu);
                cfg.front_depth_pass = nm_mali_stencil_op((fw >> 8) & 0xFu);
                cfg.front_depth_fail = nm_mali_stencil_op((fw >> 12) & 0xFu);
            } else {
                cfg.front_compare_function = MALI_FUNC_ALWAYS;
                cfg.front_stencil_fail = MALI_STENCIL_OP_KEEP;
                cfg.front_depth_fail = MALI_STENCIL_OP_KEEP;
                cfg.front_depth_pass = MALI_STENCIL_OP_KEEP;
            }
            if (bw & (1u << 16)) {
                cfg.back_compare_function = nm_mali_compare_func(bw & 0xFu);
                cfg.back_stencil_fail = nm_mali_stencil_op((bw >> 4) & 0xFu);
                cfg.back_depth_pass = nm_mali_stencil_op((bw >> 8) & 0xFu);
                cfg.back_depth_fail = nm_mali_stencil_op((bw >> 12) & 0xFu);
            } else {
                cfg.back_compare_function = MALI_FUNC_ALWAYS;
                cfg.back_stencil_fail = MALI_STENCIL_OP_KEEP;
                cfg.back_depth_fail = MALI_STENCIL_OP_KEEP;
                cfg.back_depth_pass = MALI_STENCIL_OP_KEEP;
            }
            cfg.front_value_mask = rp->ds.stencil_read_write_mask & 0xFFu;
            cfg.back_value_mask = (rp->ds.stencil_read_write_mask >> 8) & 0xFFu;
            cfg.front_write_mask = (rp->ds.stencil_read_write_mask >> 16) & 0xFFu;
            cfg.back_write_mask = (rp->ds.stencil_read_write_mask >> 24) & 0xFFu;
            cfg.front_reference_value = rp->ds.stencil_ref & 0xFFu;
            cfg.back_reference_value = (rp->ds.stencil_ref >> 8) & 0xFFu;
        }
        cfg.stencil_from_shader = fs && (fs->meta.fs_writes_stencil != 0u);
        cfg.depth_cull_enable = !rp->depth_clip_clamp;
        if (rp->depth_clip_clamp) cfg.depth_clamp_mode = MALI_DEPTH_CLAMP_MODE_BOUNDS;
        cfg.separated_dependency_tracking = true;
        if (fs) {
            cfg.depth_source = fs->meta.fs_writes_depth ? MALI_DEPTH_SOURCE_SHADER
                                                        : MALI_DEPTH_SOURCE_FIXED_FUNCTION;
        }
        cfg.depth_write_enable = write_z;
        cfg.depth_function = test_z ? nm_mali_compare_func(rp->ds.depth_compare_func)
                                    : MALI_FUNC_ALWAYS;
        cfg.depth_bias_enable = rp->depth_bias_enable;
        cfg.depth_units = rp->depth_bias_const;
        cfg.depth_factor = rp->depth_bias_slope;
        cfg.depth_bias_clamp = rp->depth_bias_clamp;
    }

    /* 7. Pack DCD0 / DCD1 / DCD2 */
    struct mali_dcd_flags_0_packed dcd0;
    struct mali_dcd_flags_1_packed dcd1;
    struct mali_dcd_flags_2_packed dcd2;

    bool writes_zs = write_z || test_s;
    bool zs_always = (!test_z || rp->ds.depth_compare_func == NM_COMPARE_ALWAYS) && !test_s;
    struct pan_earlyzs_state earlyzs = { MALI_PIXEL_KILL_FORCE_EARLY, MALI_PIXEL_KILL_FORCE_EARLY, false };
    if (fs) {
        struct pan_earlyzs_lut lut;
        memcpy(&lut, fs->meta.fs_earlyzs_lut, sizeof(lut));
        earlyzs = pan_earlyzs_get(lut, writes_zs, a2c, zs_always, PAN_EARLYZS_ZS_TILEBUF_NOT_READ);
    }

    pan_pack(&dcd0, DCD_FLAGS_0, cfg) {
        if (fs) {
            bool mod_cov = (fs->meta.fs_can_discard != 0u) || (fs->meta.fs_writes_coverage != 0u) || a2c;
            bool fpk_ok =
                !(fs->meta.fs_fb_fetch_mask) && !mod_cov && !any_dest_read &&
                ((active_rt_mask & ~rt_written_mask) == 0u);
            if (fpk_ok && rp->prof_fpk_draws < 0xFFFu) rp->prof_fpk_draws++;
            if (any_dest_read && rp->prof_blend_draws < 0xFFFu) rp->prof_blend_draws++;
            if (fs->meta.fs_can_discard != 0u && rp->prof_discard_draws < 0xFFu) rp->prof_discard_draws++;
            cfg.allow_forward_pixel_to_kill = fpk_ok;
            cfg.allow_forward_pixel_to_be_killed = !(fs->meta.writes_global);
            cfg.pixel_kill_operation = (enum mali_pixel_kill)earlyzs.kill;
            cfg.zs_update_operation = (enum mali_pixel_kill)earlyzs.update;
            cfg.evaluate_per_sample =
                ((fs->meta.fs_sample_shading != 0u) || any_blend_shader) &&
                (rp->fb_layout.sample_count > 1u);
            cfg.shader_modifies_coverage = mod_cov;
        } else {
            cfg.allow_forward_pixel_to_kill = true;
            cfg.allow_forward_pixel_to_be_killed = true;
            cfg.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
            cfg.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
            cfg.overdraw_alpha0 = true;
            cfg.overdraw_alpha1 = true;
        }
        cfg.front_face_ccw = !rp->front_facing_cw;
        bool non_poly = prim_is_non_polygon(prim_type);
        cfg.cull_front_face = !non_poly && (rp->cull_mode == NM_CULL_FRONT);
        cfg.cull_back_face = !non_poly && (rp->cull_mode == NM_CULL_BACK);
        cfg.multisample_enable = (rp->fb_layout.sample_count > 1u);
        cfg.occlusion_query = MALI_OCCLUSION_MODE_DISABLED;
        cfg.alpha_to_coverage = a2c;
        cfg.scissor_to_bounding_box = true;
        cfg.conservative_rast_mode = MALI_CONSERVATIVE_RAST_MODE_DISABLED;
        cfg.cull_zero_area = true;
    }

    pan_pack(&dcd1, DCD_FLAGS_1, cfg) {
        cfg.sample_mask = 0xFFFFu;
        cfg.render_target_mask = rt_written_mask;
    }

    pan_pack(&dcd2, DCD_FLAGS_2, cfg) {
        cfg.read_mask = fs ? (fs->meta.fs_fb_fetch_mask & 0xFFu) : 0u;
        cfg.write_mask = rt_written_mask;
        cfg.no_shader_depth_read = true;
        cfg.no_shader_stencil_read = true;
    }

    /* 8. Pack PRIMITIVE_FLAGS + SCISSOR_BOX */
    bool writes_psiz = (vs->meta.vs_writes_point_size != 0u) && is_points;
    bool extended_fifo = writes_psiz || (vs->meta.vs_needs_extended_fifo != 0u);

    struct mali_primitive_flags_packed prim_flags;
    pan_pack(&prim_flags, PRIMITIVE_FLAGS, cfg) {
        cfg.draw_mode = translate_prim(prim_type);
        cfg.primitive_index_enable = fs && (fs->meta.fs_reads_primitive_id != 0u);
        cfg.primitive_index_override = false;
        cfg.point_size_array_format = writes_psiz ? MALI_POINT_SIZE_ARRAY_FORMAT_FP16
                                                  : MALI_POINT_SIZE_ARRAY_FORMAT_NONE;
        cfg.layer_index_enable = false;
        cfg.position_fifo_format = extended_fifo ? MALI_FIFO_FORMAT_EXTENDED
                                                 : MALI_FIFO_FORMAT_BASIC;
        cfg.low_depth_cull = !rp->depth_clip_clamp;
        cfg.high_depth_cull = !rp->depth_clip_clamp;
        cfg.secondary_shader = (vs->meta.vs_secondary_enable != 0u) && (fs != NULL);
        if (indexed) {
            cfg.index_type = (idx_type == NM_INDEX_TYPE_UINT16) ? MALI_INDEX_TYPE_UINT16
                                                                : MALI_INDEX_TYPE_UINT32;
            /* Metal unconditionally treats 0xFFFF (U16) / 0xFFFFFFFF (U32) as primitive restart. */
            cfg.primitive_restart = true;
        } else {
            cfg.index_type = MALI_INDEX_TYPE_NONE;
            cfg.primitive_restart = false;
        }
    }

    struct mali_scissor_packed scissor_box;
    pan_pack(&scissor_box, SCISSOR, cfg) {
        int minx = (int)vp_x;
        int miny = (int)vp_y;
        int maxx = (int)(vp_x + vp_w);
        int maxy = (int)(vp_y + vp_h);
        if (rp->has_vp && (rp->vp.scissor_w > 0u || rp->vp.scissor_h > 0u)) {
            int sx0 = (int)rp->vp.scissor_x;
            int sy0 = (int)rp->vp.scissor_y;
            int sx1 = (int)(rp->vp.scissor_x + rp->vp.scissor_w);
            int sy1 = (int)(rp->vp.scissor_y + rp->vp.scissor_h);
            if (sx0 > minx) minx = sx0;
            if (sy0 > miny) miny = sy0;
            if (sx1 < maxx) maxx = sx1;
            if (sy1 < maxy) maxy = sy1;
        }
        if (minx < 0) minx = 0;
        if (miny < 0) miny = 0;
        if (maxx > minx) maxx -= 1;
        else maxx = minx;
        if (maxy > miny) maxy -= 1;
        else maxy = miny;
        cfg.scissor_minimum_x = (uint32_t)(minx > 0xFFFF ? 0xFFFF : minx);
        cfg.scissor_minimum_y = (uint32_t)(miny > 0xFFFF ? 0xFFFF : miny);
        cfg.scissor_maximum_x = (uint32_t)(maxx > 0xFFFF ? 0xFFFF : maxx);
        cfg.scissor_maximum_y = (uint32_t)(maxy > 0xFFFF ? 0xFFFF : maxy);
        if (!rp->draw_bbox_valid) {
            rp->draw_min_x = cfg.scissor_minimum_x;
            rp->draw_min_y = cfg.scissor_minimum_y;
            rp->draw_max_x = cfg.scissor_maximum_x;
            rp->draw_max_y = cfg.scissor_maximum_y;
            rp->draw_bbox_valid = true;
        } else {
            if (cfg.scissor_minimum_x < rp->draw_min_x) rp->draw_min_x = cfg.scissor_minimum_x;
            if (cfg.scissor_minimum_y < rp->draw_min_y) rp->draw_min_y = cfg.scissor_minimum_y;
            if (cfg.scissor_maximum_x > rp->draw_max_x) rp->draw_max_x = cfg.scissor_maximum_x;
            if (cfg.scissor_maximum_y > rp->draw_max_y) rp->draw_max_y = cfg.scissor_maximum_y;
        }
    }
    if (any_blend_shader) rp->prof_used_blend_sh = true;

    /* 8b. GPU-side bounds-checked copy of pushed Metal `constant` UBOs into VS/FS FAU */
    if (vs->meta.fau_ubo_range_count > 0u) {
        emit_fau_ubo_push(b, rp->bl_va[0], vs_fau.gpu, (uint32_t)sizeof(NmMaliVertexSysvals), &vs->meta);
    }
    if (fs && fs->meta.fau_ubo_range_count > 0u) {
        emit_fau_ubo_push(b, fs_bl_va, fs_fau_gpu, (uint32_t)sizeof(NmMaliFragmentSysvals), &fs->meta);
    }

    /* 9. Populate IDVS staging registers */
    cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_SRT), vs_srt.gpu | 4ull);
    cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_SRT), fs ? (fs_srt.gpu | 4ull) : 0ull);
    cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_FAU), vs_fau.gpu | ((uint64_t)vs_fau_u64 << 56));
    cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_FAU), fs_fau_tagged);
    cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_POS_SPD), vs_pos_spd.gpu);
    cs_move64_to(b, cs_sr_reg64(b, IDVS, VERTEX_VARY_SPD), vs_var_spd.gpu);
    cs_move64_to(b, cs_sr_reg64(b, IDVS, FRAGMENT_SPD), fs_spd.gpu);
    cs_move64_to(b, cs_sr_reg64(b, IDVS, TSD_0), tsd_mem.gpu);
    cs_move64_to(b, cs_sr_reg64(b, IDVS, BLEND_DESC), bds_gpu | (uint64_t)rt_count);
    cs_move64_to(b, cs_sr_reg64(b, IDVS, ZSD), zsd_mem.gpu);
    cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD0), dcd0.opaque[0]);
    cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD1), dcd1.opaque[0]);
    cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD2), dcd2.opaque[0]);
    cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS), prim_flags.opaque[0]);
    cs_move32_to(b, cs_sr_reg32(b, IDVS, VARY_SIZE), vs->meta.varyings.generic_size_B);
    uint64_t scissor_u64;
    memcpy(&scissor_u64, &scissor_box, sizeof(scissor_u64));
    cs_move64_to(b, cs_sr_reg64(b, IDVS, SCISSOR_BOX), scissor_u64);
    float zmin = (vp_zn < vp_zf) ? vp_zn : vp_zf;
    float zmax = (vp_zn > vp_zf) ? vp_zn : vp_zf;
    cs_move32_to(b, cs_sr_reg32(b, IDVS, LOW_DEPTH_CLAMP), fui_u32(zmin));
    cs_move32_to(b, cs_sr_reg32(b, IDVS, HIGH_DEPTH_CLAMP), fui_u32(zmax));
    if (is_points && !writes_psiz) {
        cs_move32_to(b, cs_sr_reg32(b, IDVS, PRIMITIVE_SIZE), fui_u32(1.0f));
    } else if (prim_type == NM_PRIM_LINE_LIST || prim_type == NM_PRIM_LINE_STRIP) {
        cs_move32_to(b, cs_sr_reg32(b, IDVS, PRIMITIVE_SIZE), fui_u32(1.0f));
    }
    if (indexed) {
        cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_BUFFER_SIZE),
                     (idx_bytes > UINT32_MAX) ? UINT32_MAX : (uint32_t)idx_bytes);
        cs_move64_to(b, cs_sr_reg64(b, IDVS, INDEX_BUFFER), idx_va);
    }

    cs_move32_to(b, cs_sr_reg32(b, IDVS, GLOBAL_ATTRIBUTE_OFFSET), 0u);
    cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_OFFSET), 0u);
    cs_move64_to(b, cs_sr_reg64(b, IDVS, OQ), 0ull);
    cs_move32_to(b, cs_sr_reg32(b, IDVS, TILER_FLAGS2), 0u);

    if (indirect) {
        uint32_t n_draws = indirect_count ? indirect_count : 1u;
        uint32_t stride = indirect_stride ? indirect_stride : (indexed ? 20u : 16u);
        struct cs_index ind_ptr = cs_reg64(b, NM_REG_SCRATCH_BASE);
        for (uint32_t di = 0u; di < n_draws; ++di) {
            cs_move64_to(b, ind_ptr, indirect_va + (uint64_t)di * (uint64_t)stride);
            if (indexed) {
                /* Metal MTLDrawIndexedPrimitivesIndirectArguments:
                 * u32 indexCount, u32 instanceCount, u32 indexStart, i32 baseVertex, u32 baseInstance */
                cs_load_to(b, cs_sr_reg_tuple(b, IDVS, INDEX_COUNT, 4), ind_ptr, BITFIELD_MASK(4), 0);
            } else {
                /* Metal MTLDrawPrimitivesIndirectArguments:
                 * u32 vertexCount, u32 instanceCount, u32 vertexStart, u32 baseInstance */
                cs_load32_to(b, cs_sr_reg32(b, IDVS, INDEX_COUNT), ind_ptr, 0);
                cs_load32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_COUNT), ind_ptr, 4);
                cs_load32_to(b, cs_sr_reg32(b, IDVS, VERTEX_OFFSET), ind_ptr, 8);
                cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_OFFSET), 0u);
            }
            cs_flush_loads(b);
            cs_run_idvs(b, 0u, true, cs_shader_res_sel(0, 0, 1, 0),
                        cs_shader_res_sel(2, 2, 2, 0), cs_undef());
        }
    } else {
        cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_COUNT), vertex_or_idx_count);
        cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_COUNT), instance_count);
        cs_move32_to(b, cs_sr_reg32(b, IDVS, INDEX_OFFSET), 0u);
        cs_move32_to(b, cs_sr_reg32(b, IDVS, VERTEX_OFFSET), vertex_start_or_offset);
        cs_run_idvs(b, 0u, true, cs_shader_res_sel(0, 0, 1, 0),
                    cs_shader_res_sel(2, 2, 2, 0), cs_undef());
    }

    rp->draw_count_in_pass++;
    return true;
}

static bool emit_render_pass_end(NmMaliV11Context *ctx, SlabAlloc *slab, struct cs_builder *b,
                                 RpState *rp, PendingFrag *pfrag, bool allow_async) {
    NmMaliProfTrace *pt = (ctx->prof_trace && ctx->prof_trace->ts_gpu_va != 0ull)
                              ? ctx->prof_trace
                              : NULL;

    /* 1. Finish vertex/tiling if any draws were issued (overlapping in-flight pfrag on NM_SB_FRAG!). */
    if (rp->tiler_started) {
        cs_finish_tiling(b);
        cs_wait_slot(b, NM_SB_ITER);
        cs_vt_end(b, cs_now());
    }
    /* 1a. Drain previous render pass's pipelined Fragment job, release its tiler heap chunks,
     *     and invalidate RO L1/texture caches so THIS pass's preload/fragment sees fresh L2 output. */
    drain_pending_frag(b, pfrag, false);
    uint32_t ts_mid = emit_prof_store(pt, b, MALI_CS_STATE_CYCLE_COUNT);

    /* 1b. On non-CLEAR render passes (LOAD / DONT_CARE), tighten render_area_px & tiling_area_px
     *     to the 32x32-aligned union of all draw scissor boxes so Mali TBDR skips empty tiles
     *     completely during both preload and fragment writeback! */
    bool any_clear = false;
    for (uint32_t i = 0u; i < rp->begin.color_count && i < 8u; ++i) {
        if (rp->begin.colors[i].va != 0ull && rp->begin.colors[i].load_action == NM_LOAD_ACTION_CLEAR) {
            any_clear = true;
        }
    }
    if (rp->begin.has_depth_stencil && rp->begin.depth_stencil.va != 0ull) {
        const NmRenderPassAttachmentDesc *ds = &rp->begin.depth_stencil;
        if (ds->load_action == NM_LOAD_ACTION_CLEAR) any_clear = true;
        if (ds->flags & NM_ATT_FLAG_HAS_STENCIL_ACTIONS) {
            uint32_t sload = (ds->flags >> NM_ATT_FLAG_STENCIL_LOAD_SHIFT) & NM_ATT_FLAG_STENCIL_LOAD_MASK;
            if (sload == NM_LOAD_ACTION_CLEAR) any_clear = true;
        }
    }
    if (!any_clear && rp->draw_count_in_pass > 0u && rp->draw_bbox_valid &&
        rp->fb_layout.width_px > 0u && rp->fb_layout.height_px > 0u) {
        uint32_t max_w = rp->fb_layout.width_px - 1u;
        uint32_t max_h = rp->fb_layout.height_px - 1u;
        uint32_t bx0 = (rp->draw_min_x <= max_w ? rp->draw_min_x : max_w) & ~31u;
        uint32_t by0 = (rp->draw_min_y <= max_h ? rp->draw_min_y : max_h) & ~31u;
        uint32_t bx1 = (rp->draw_max_x <= max_w ? rp->draw_max_x : max_w) | 31u;
        uint32_t by1 = (rp->draw_max_y <= max_h ? rp->draw_max_y : max_h) | 31u;
        if (bx1 > max_w) bx1 = max_w;
        if (by1 > max_h) by1 = max_h;
        if (bx0 <= bx1 && by0 <= by1) {
            rp->fb_layout.render_area_px.min_x = (uint16_t)bx0;
            rp->fb_layout.render_area_px.min_y = (uint16_t)by0;
            rp->fb_layout.render_area_px.max_x = (uint16_t)bx1;
            rp->fb_layout.render_area_px.max_y = (uint16_t)by1;
            rp->fb_layout.tiling_area_px = rp->fb_layout.render_area_px;
            GENX(pan_align_fb_tiling_area)(&rp->fb_layout, &rp->fb_store);
        }
    }

    /* 2. Allocate TLS descriptor for fragment pass */
    struct pan_ptr rp_tsd = slab_alloc_aligned(slab, pan_size(LOCAL_STORAGE), 64u);
    if (!rp_tsd.cpu) return false;
    struct pan_tls_info tlsinfo;
    memset(&tlsinfo, 0, sizeof(tlsinfo));
    if (rp->max_tls_size > 0u) {
        uint64_t tls_need = calc_mali_tls_bytes(ctx, rp->max_tls_size);
        if (ctx->tls_scratch_va == 0ull || tls_need > ctx->tls_scratch_size) {
            if (tls_need > slab->required_tls_bytes) slab->required_tls_bytes = tls_need;
            return false;
        }
    }
    tlsinfo.tls.size = rp->max_tls_size;
    tlsinfo.tls.ptr = rp->max_tls_size ? ctx->tls_scratch_va : 0ull;
    GENX(pan_emit_tls)(&tlsinfo, rp_tsd.cpu);

    /* 3. Build pre-frame load shaders (if any attachment uses NM_LOAD_ACTION_LOAD) */
    struct pan_fb_frame_shaders fsh;
    memset(&fsh, 0, sizeof(fsh));
    struct mali_draw_packed *dcds_cpu = NULL;
    if (!build_preload_dcd(ctx, slab, rp, false, 0u, &fsh, &dcds_cpu, rp_tsd.gpu)) return false;
    if (!build_preload_dcd(ctx, slab, rp, true,  1u, &fsh, &dcds_cpu, rp_tsd.gpu)) return false;

    /* 4. Emit MALI_FRAMEBUFFER + optional MALI_ZS_CRC_EXTENSION + MALI_RENDER_TARGET[0..rt_count-1] */
    bool has_zs = pan_fb_has_zs(&rp->fb_layout);
    uint32_t rt_count = rp->fb_layout.rt_count ? rp->fb_layout.rt_count : 1u;
    size_t fbd_total = pan_size(FRAMEBUFFER) +
                       (has_zs ? pan_size(ZS_CRC_EXTENSION) : 0u) +
                       rt_count * pan_size(RENDER_TARGET);
    struct pan_ptr fbd_mem = slab_alloc_aligned(slab, fbd_total, 64u);
    if (!fbd_mem.cpu) return false;

    struct pan_tiler_context tiler_ctx;
    memset(&tiler_ctx, 0, sizeof(tiler_ctx));
    tiler_ctx.valhall.desc = rp->tiler_started ? rp->tiler_ctx_gpu : 0ull;
    tiler_ctx.valhall.layer_offset = 0u;

    struct pan_fb_desc_info fbd_info;
    memset(&fbd_info, 0, sizeof(fbd_info));
    fbd_info.fb = &rp->fb_layout;
    fbd_info.load = &rp->fb_load;
    fbd_info.store = &rp->fb_store;
    fbd_info.frame_shaders = fsh;
    fbd_info.sample_pos_array_pointer =
        ctx->static_bo_gpu_va + NM_STATIC_OFF_SAMPLE_POSITIONS +
        pan_sample_positions_offset(pan_sample_pattern(rp->fb_layout.sample_count));
    fbd_info.provoking_vertex_first = true;
    fbd_info.layer = 0u;
    fbd_info.tls = &tlsinfo;
    fbd_info.tiler_ctx = &tiler_ctx; /* Must NEVER be NULL: pan_emit_fb_desc reads tiler_ctx->valhall.layer_offset even on 0-draw clear passes! */

    uint8_t *p = (uint8_t *)fbd_mem.cpu;
    struct pan_fb_descs fb_descs;
    fb_descs.fbd = (struct mali_framebuffer_packed *)p;
    p += pan_size(FRAMEBUFFER);
    fb_descs.zs_crc = has_zs ? (struct mali_zs_crc_extension_packed *)p : NULL;
    if (has_zs) p += pan_size(ZS_CRC_EXTENSION);
    fb_descs.rts = (struct mali_rgb_render_target_packed *)p;

    uint32_t fbd_flags = GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);

    /* 5. Launch Fragment job.
     * Clear TEM_POINTER (r44..r45) & TEM_ROW_STRIDE (r46) explicitly because our single CSF
     * queue previously loaded IDVS LOW_DEPTH_CLAMP/HIGH_DEPTH_CLAMP (0.0f/1.0f) into r44..r45! */
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MIN),
                 pack_2x16(rp->fb_layout.tiling_area_px.min_x, rp->fb_layout.tiling_area_px.min_y));
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MAX),
                 pack_2x16(rp->fb_layout.tiling_area_px.max_x, rp->fb_layout.tiling_area_px.max_y));
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, TEM_POINTER), 0ull);
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, TEM_ROW_STRIDE), 0u);
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, FBD_POINTER), fbd_mem.gpu | (uint64_t)fbd_flags);
    /* Always use Z_ORDER (Morton curve) even on linear 2944x1840 RTs: 2D spatial locality
     * in Mali-G615's L2 cache cuts full-screen blur/compositing fragment time by ~25-35%
     * vs HORIZONTAL (v9 Z_ORDER 6.83ms vs v10 HORIZONTAL 8.69ms on identical frames!). */
    if (allow_async && pfrag != NULL && pt == NULL) {
        /* v20ap Dual-Scoreboard Overlap: launch Fragment on NM_SB_FRAG (4) and immediately
         * switch endpoint scoreboard back to NM_SB_ITER (3) so Pass N+1's Vertex/Tiler (IDVS)
         * runs concurrently with Pass N's Fragment across Mali-G615's 5 shader cores! */
        cs_select_endpoint_sb(b, NM_SB_FRAG);
        cs_set_state_imm32(b, MALI_CS_SET_STATE_TYPE_SB_MASK_WAIT, BITFIELD_BIT(NM_SB_FRAG));
        cs_run_fragment(b, false, MALI_TILE_RENDER_ORDER_Z_ORDER);
        cs_select_endpoint_sb(b, NM_SB_ITER);
        cs_set_state_imm32(b, MALI_CS_SET_STATE_TYPE_SB_MASK_WAIT, BITFIELD_BIT(NM_SB_ITER));

        pfrag->active = true;
        pfrag->tiler_started = rp->tiler_started;
        pfrag->wrote_storage = rp->wrote_storage;
        pfrag->max_tls_size = rp->max_tls_size;
        pfrag->tiler_ctx_gpu = rp->tiler_ctx_gpu;
        pfrag->rt_count = 0u;
        for (uint32_t ri = 0u; ri < rp->begin.color_count && ri < 8u; ++ri) {
            const NmRenderPassAttachmentDesc *c = &rp->begin.colors[ri];
            if (c->va != 0ull) {
                uint64_t sz = estimate_att_bytes(c, rp->fb_layout.width_px, rp->fb_layout.height_px);
                pfrag->rt_start[pfrag->rt_count] = c->va;
                pfrag->rt_end[pfrag->rt_count] = (UINT64_MAX - c->va < sz) ? UINT64_MAX : (c->va + sz);
                pfrag->rt_count++;
            }
        }
        if (rp->begin.has_depth_stencil && rp->begin.depth_stencil.va != 0ull) {
            const NmRenderPassAttachmentDesc *ds = &rp->begin.depth_stencil;
            uint64_t sz = estimate_att_bytes(ds, rp->fb_layout.width_px, rp->fb_layout.height_px);
            pfrag->rt_start[pfrag->rt_count] = ds->va;
            pfrag->rt_end[pfrag->rt_count] = (UINT64_MAX - ds->va < sz) ? UINT64_MAX : (ds->va + sz);
            pfrag->rt_count++;
        }
        return true;
    }

    cs_run_fragment(b, false, MALI_TILE_RENDER_ORDER_Z_ORDER);
    cs_wait_slot(b, NM_SB_ITER);

    /* 6. Return completed tiler heap chunks back to firmware */
    if (rp->tiler_started) {
        struct cs_index td_ptr = cs_reg64(b, NM_REG_SCRATCH_BASE);
        struct cs_index comp_tuple = cs_reg_tuple(b, NM_REG_SCRATCH_BASE + 4u, 4);
        struct cs_index comp_top = cs_reg64(b, NM_REG_SCRATCH_BASE + 4u);
        struct cs_index comp_bot = cs_reg64(b, NM_REG_SCRATCH_BASE + 6u);
        cs_move64_to(b, td_ptr, rp->tiler_ctx_gpu);
        cs_load_to(b, comp_tuple, td_ptr, BITFIELD_MASK(4), 40);
        cs_flush_loads(b);
        cs_finish_fragment(b, true, comp_top, comp_bot, cs_now());
    }

    /* 7. Keep rendered pixels hot in Mali-G615 unified L2 across intra-batch render passes while
     *    invalidating RO L1/texture caches so subsequent passes sample fresh TBDR output.
     *    Skip per-core LSC flush on pure TBDR RenderPass->RenderPass chains (saving ~5ms/frame on
     *    full-screen blur for locked 120Hz!), and only flush LSC if this pass wrote storage images/
     *    buffers OR right before a subsequent Compute/Blit in the same batch (via dirty_tbdr_for_lsc). */
    emit_flush_caches(b, MALI_CS_FLUSH_MODE_NONE,
                      rp->wrote_storage ? MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE
                                        : MALI_CS_FLUSH_MODE_NONE,
                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
    uint32_t ts_end = emit_prof_store(pt, b, MALI_CS_STATE_CYCLE_COUNT);
    if (pt) {
        pt->total_ops++;
        if (pt->op_count < NM_MALI_PROF_MAX_OPS) {
            NmMaliProfOp *op = &pt->ops[pt->op_count++];
            memset(op, 0, sizeof(*op));
            op->kind = 1u;
            op->width = (uint16_t)rp->fb_layout.width_px;
            op->height = (uint16_t)rp->fb_layout.height_px;
            op->bbox_w = (uint16_t)(rp->fb_layout.tiling_area_px.max_x - rp->fb_layout.tiling_area_px.min_x + 1u);
            op->bbox_h = (uint16_t)(rp->fb_layout.tiling_area_px.max_y - rp->fb_layout.tiling_area_px.min_y + 1u);
            op->draws = (uint16_t)(rp->draw_count_in_pass > 0xFFFFu ? 0xFFFFu : rp->draw_count_in_pass);
            op->color_count = (uint8_t)rp->begin.color_count;
            if (rp->begin.color_count > 0u) {
                op->fmt = rp->begin.colors[0].pixel_format;
                op->layout = (uint8_t)rp->begin.colors[0].layout;
                op->load_action = (uint8_t)rp->begin.colors[0].load_action;
                op->store_action = (uint8_t)rp->begin.colors[0].store_action;
            }
            op->fs_regs = rp->prof_max_fs_regs;
            uint32_t tls16 = (rp->max_tls_size + 15u) / 16u;
            op->fs_tls = (uint8_t)(tls16 > 255u ? 255u : tls16);
            uint8_t fl = 0u;
            if (has_zs) fl |= 1u;
            if (rp->wrote_storage) fl |= 2u;
            if (fsh.dcd_pointer != 0ull) fl |= 4u;
            if (rp->prof_used_blend_sh) fl |= 8u;
            if (rp->self_feedback) fl |= 16u;
            op->flags = fl;
            op->ts_idx_start = rp->prof_ts_start;
            op->ts_idx_mid = ts_mid;
            op->ts_idx_end = ts_end;
            op->draw_stats = (uint32_t)(rp->prof_fpk_draws & 0xFFFu) |
                             ((uint32_t)(rp->prof_blend_draws & 0xFFFu) << 12) |
                             ((uint32_t)(rp->prof_discard_draws & 0xFFu) << 24);
            memcpy(op->fs_name, rp->prof_fs_name, sizeof(op->fs_name));
        }
    }
    return true;
}

/* ---- 0-Draw Hardware TBDR AFBC Blit / Clear Helpers ---- */

#define NM_CMD_FLAG_DIRTY_RESOLVE_BIT UINT16_C(0x8000)

typedef struct AfbcDirtyEntry {
    uint64_t va;
    uint16_t min_x;
    uint16_t min_y;
    uint16_t max_x;
    uint16_t max_y;
    bool valid;
    bool full;
} AfbcDirtyEntry;

static void afbc_dirty_record_bbox(AfbcDirtyEntry entries[8], uint64_t va,
                                   struct pan_fb_bbox bb, bool is_full) {
    if (va == 0ull) return;
    int slot = -1;
    for (int i = 0; i < 8; ++i) {
        if (entries[i].valid && entries[i].va == va) {
            slot = i;
            break;
        }
        if (!entries[i].valid && slot < 0) slot = i;
    }
    if (slot < 0) slot = 0;
    AfbcDirtyEntry *e = &entries[slot];
    if (!e->valid || e->va != va) {
        e->va = va;
        e->min_x = bb.min_x;
        e->min_y = bb.min_y;
        e->max_x = bb.max_x;
        e->max_y = bb.max_y;
        e->valid = true;
        e->full = is_full;
    } else if (is_full || e->full) {
        e->full = true;
    } else {
        if (bb.min_x < e->min_x) e->min_x = bb.min_x;
        if (bb.min_y < e->min_y) e->min_y = bb.min_y;
        if (bb.max_x > e->max_x) e->max_x = bb.max_x;
        if (bb.max_y > e->max_y) e->max_y = bb.max_y;
    }
}

static uint16_t nm_mali_linear_copy_fmt(uint16_t nm_fmt) {
    switch (nm_fmt) {
    case NM_FMT_R8_UNORM_SRGB:    return NM_FMT_R8_UNORM;
    case NM_FMT_RG8_UNORM_SRGB:   return NM_FMT_RG8_UNORM;
    case NM_FMT_RGBA8_UNORM_SRGB: return NM_FMT_RGBA8_UNORM;
    case NM_FMT_BGRA8_UNORM_SRGB: return NM_FMT_BGRA8_UNORM;
    default:                      return nm_fmt;
    }
}

/* 0-draw hardware TBDR clear for AFBC (writes header-only solid-color superblocks, 0 body bytes). */
static bool emit_tbdr_image_clear(NmMaliV11Context *ctx, SlabAlloc *slab, struct cs_builder *b,
                                  uint32_t tib_rt_budget, uint32_t tib_z_budget,
                                  uint64_t dst_va, uint32_t w, uint32_t h, uint32_t pitch,
                                  uint16_t nm_fmt, uint16_t dlayout, const uint32_t raw_c[4]) {
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(nm_fmt);
    if (pf == PIPE_FORMAT_NONE || w == 0u || h == 0u || dst_va == 0ull) return false;

    RpState brp;
    memset(&brp, 0, sizeof(brp));
    if (!nm_mali_init_rt_image(dst_va, w, h, pitch, 0u, nm_fmt, dlayout, 1u, false, &brp.color_imgs[0])) {
        return false;
    }
    brp.fb_layout.width_px = w;
    brp.fb_layout.height_px = h;
    brp.fb_layout.render_area_px = pan_fb_bbox_from_xywh(0u, 0u, w, h);
    brp.fb_layout.tiling_area_px = brp.fb_layout.render_area_px;
    brp.fb_layout.sample_count = 1u;
    brp.fb_layout.rt_count = 1u;
    brp.fb_layout.rt_formats[0] = pf;
    brp.fb_layout.tile_rt_budget_B = tib_rt_budget;
    brp.fb_layout.tile_z_budget_B = tib_z_budget;

    brp.fb_load.rts[0].in_bounds_load = PAN_FB_LOAD_CLEAR;
    brp.fb_load.rts[0].border_load = PAN_FB_LOAD_CLEAR;
    brp.fb_load.rts[0].always = true;
    pack_clear_color_for_format(nm_fmt, raw_c, &brp.fb_load.rts[0].clear.color);

    brp.fb_store.rts[0].store = true;
    brp.fb_store.rts[0].always = true;
    brp.fb_store.rts[0].msaa = PAN_FB_MSAA_COPY_ALL;
    brp.fb_store.rts[0].iview = &brp.color_imgs[0].view;

    GENX(pan_select_fb_tile_size)(&brp.fb_layout);
    GENX(pan_align_fb_tiling_area)(&brp.fb_layout, &brp.fb_store);

    struct pan_tls_info tlsinfo;
    memset(&tlsinfo, 0, sizeof(tlsinfo));
    size_t fbd_total = pan_size(FRAMEBUFFER) + pan_size(RENDER_TARGET);
    struct pan_ptr fbd_mem = slab_alloc_aligned(slab, fbd_total, 64u);
    if (!fbd_mem.cpu) return false;

    struct pan_tiler_context tiler_ctx;
    memset(&tiler_ctx, 0, sizeof(tiler_ctx));
    tiler_ctx.valhall.desc = 0ull;

    struct pan_fb_desc_info fbd_info;
    memset(&fbd_info, 0, sizeof(fbd_info));
    fbd_info.fb = &brp.fb_layout;
    fbd_info.load = &brp.fb_load;
    fbd_info.store = &brp.fb_store;
    fbd_info.sample_pos_array_pointer =
        ctx->static_bo_gpu_va + NM_STATIC_OFF_SAMPLE_POSITIONS +
        pan_sample_positions_offset(pan_sample_pattern(1u));
    fbd_info.provoking_vertex_first = true;
    fbd_info.tls = &tlsinfo;
    fbd_info.tiler_ctx = &tiler_ctx;

    struct pan_fb_descs fb_descs;
    fb_descs.fbd = (struct mali_framebuffer_packed *)fbd_mem.cpu;
    fb_descs.zs_crc = NULL;
    fb_descs.rts = (struct mali_rgb_render_target_packed *)((uint8_t *)fbd_mem.cpu + pan_size(FRAMEBUFFER));

    uint32_t fbd_flags = GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MIN),
                 pack_2x16(brp.fb_layout.tiling_area_px.min_x, brp.fb_layout.tiling_area_px.min_y));
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MAX),
                 pack_2x16(brp.fb_layout.tiling_area_px.max_x, brp.fb_layout.tiling_area_px.max_y));
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, TEM_POINTER), 0ull);
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, TEM_ROW_STRIDE), 0u);
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, FBD_POINTER), fbd_mem.gpu | (uint64_t)fbd_flags);
    cs_run_fragment(b, false, MALI_TILE_RENDER_ORDER_Z_ORDER);
    cs_wait_slot(b, NM_SB_ITER);
    emit_flush_caches(b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE,
                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
    return true;
}

/* 0-draw hardware TBDR copy (AFBC <-> LIN / TILE / AFBC) using pre_frame_0 = ALWAYS preload shader.
 * Preserves raw bits on sRGB formats by using canonical linear equivalent (same AFBC YTR flag). */
static bool emit_tbdr_image_copy(NmMaliV11Context *ctx, SlabAlloc *slab, struct cs_builder *b,
                                 uint32_t tib_rt_budget, uint32_t tib_z_budget,
                                 uint64_t src_va, uint64_t dst_va,
                                 uint32_t w, uint32_t h, uint32_t sp, uint32_t dp,
                                 uint16_t nm_fmt, uint16_t slayout, uint16_t dlayout,
                                 const struct pan_fb_bbox *clip_bbox,
                                 bool skip_post_flush,
                                 uint16_t *out_bw, uint16_t *out_bh) {
    uint16_t copy_fmt = nm_mali_linear_copy_fmt(nm_fmt);
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(copy_fmt);
    if (pf == PIPE_FORMAT_NONE || w == 0u || h == 0u || src_va == 0ull || dst_va == 0ull) {
        return false;
    }

    RpState brp;
    memset(&brp, 0, sizeof(brp));
    NmMaliImageStorage src_img;
    if (!nm_mali_init_rt_image(src_va, w, h, sp, 0u, copy_fmt, slayout, 1u, false, &src_img) ||
        !nm_mali_init_rt_image(dst_va, w, h, dp, 0u, copy_fmt, dlayout, 1u, false, &brp.color_imgs[0])) {
        return false;
    }

    struct pan_fb_bbox full_bb = pan_fb_bbox_from_xywh(0u, 0u, w, h);
    struct pan_fb_bbox area = full_bb;
    if (clip_bbox && clip_bbox->min_x <= clip_bbox->max_x && clip_bbox->min_y <= clip_bbox->max_y) {
        area = pan_fb_bbox_clamp(*clip_bbox, full_bb);
    }

    brp.fb_layout.width_px = w;
    brp.fb_layout.height_px = h;
    brp.fb_layout.render_area_px = area;
    brp.fb_layout.tiling_area_px = area;
    brp.fb_layout.sample_count = 1u;
    brp.fb_layout.rt_count = 1u;
    brp.fb_layout.rt_formats[0] = pf;
    brp.fb_layout.tile_rt_budget_B = tib_rt_budget;
    brp.fb_layout.tile_z_budget_B = tib_z_budget;

    brp.fb_load.rts[0].in_bounds_load = PAN_FB_LOAD_IMAGE;
    brp.fb_load.rts[0].border_load = PAN_FB_LOAD_IMAGE;
    brp.fb_load.rts[0].always = true;
    brp.fb_load.rts[0].msaa = PAN_FB_MSAA_COPY_ALL;
    brp.fb_load.rts[0].iview = &src_img.view;

    brp.fb_store.rts[0].store = true;
    brp.fb_store.rts[0].always = true;
    brp.fb_store.rts[0].msaa = PAN_FB_MSAA_COPY_ALL;
    brp.fb_store.rts[0].iview = &brp.color_imgs[0].view;

    GENX(pan_select_fb_tile_size)(&brp.fb_layout);
    GENX(pan_align_fb_tiling_area)(&brp.fb_layout, &brp.fb_store);
    brp.fb_layout.tiling_area_px = pan_fb_bbox_clamp(brp.fb_layout.tiling_area_px, full_bb);

    struct pan_ptr rp_tsd = slab_alloc_aligned(slab, pan_size(LOCAL_STORAGE), 64u);
    if (!rp_tsd.cpu) return false;
    struct pan_tls_info tlsinfo;
    memset(&tlsinfo, 0, sizeof(tlsinfo));
    GENX(pan_emit_tls)(&tlsinfo, rp_tsd.cpu);

    struct pan_fb_frame_shaders fsh;
    memset(&fsh, 0, sizeof(fsh));
    struct mali_draw_packed *dcds_cpu = NULL;
    if (!build_preload_dcd(ctx, slab, &brp, false, 0u, &fsh, &dcds_cpu, rp_tsd.gpu)) {
        return false;
    }

    size_t fbd_total = pan_size(FRAMEBUFFER) + pan_size(RENDER_TARGET);
    struct pan_ptr fbd_mem = slab_alloc_aligned(slab, fbd_total, 64u);
    if (!fbd_mem.cpu) return false;

    struct pan_tiler_context tiler_ctx;
    memset(&tiler_ctx, 0, sizeof(tiler_ctx));
    tiler_ctx.valhall.desc = 0ull;

    struct pan_fb_desc_info fbd_info;
    memset(&fbd_info, 0, sizeof(fbd_info));
    fbd_info.fb = &brp.fb_layout;
    fbd_info.load = &brp.fb_load;
    fbd_info.store = &brp.fb_store;
    fbd_info.frame_shaders = fsh;
    fbd_info.sample_pos_array_pointer =
        ctx->static_bo_gpu_va + NM_STATIC_OFF_SAMPLE_POSITIONS +
        pan_sample_positions_offset(pan_sample_pattern(1u));
    fbd_info.provoking_vertex_first = true;
    fbd_info.tls = &tlsinfo;
    fbd_info.tiler_ctx = &tiler_ctx;

    struct pan_fb_descs fb_descs;
    fb_descs.fbd = (struct mali_framebuffer_packed *)fbd_mem.cpu;
    fb_descs.zs_crc = NULL;
    fb_descs.rts = (struct mali_rgb_render_target_packed *)((uint8_t *)fbd_mem.cpu + pan_size(FRAMEBUFFER));

    uint32_t fbd_flags = GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MIN),
                 pack_2x16(brp.fb_layout.tiling_area_px.min_x, brp.fb_layout.tiling_area_px.min_y));
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MAX),
                 pack_2x16(brp.fb_layout.tiling_area_px.max_x, brp.fb_layout.tiling_area_px.max_y));
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, TEM_POINTER), 0ull);
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, TEM_ROW_STRIDE), 0u);
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, FBD_POINTER), fbd_mem.gpu | (uint64_t)fbd_flags);
    cs_run_fragment(b, false, MALI_TILE_RENDER_ORDER_Z_ORDER);
    cs_wait_slot(b, NM_SB_ITER);
    if (!skip_post_flush) {
        emit_flush_caches(b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE,
                          MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
    }

    if (out_bw) *out_bw = (uint16_t)(brp.fb_layout.tiling_area_px.max_x - brp.fb_layout.tiling_area_px.min_x + 1u);
    if (out_bh) *out_bh = (uint16_t)(brp.fb_layout.tiling_area_px.max_y - brp.fb_layout.tiling_area_px.min_y + 1u);
    return true;
}

/* 0-draw hardware TBDR MSAA Resolve (for MTLStoreActionStoreAndMultisampleResolve):
 * Preloads all `samples` planes from `src_img` into the on-chip tile buffer and uses
 * Mali Valhall's fixed-function PAN_FB_MSAA_COPY_AVERAGE writeback into `dst_img`. */
static bool emit_tbdr_msaa_resolve(NmMaliV11Context *ctx, SlabAlloc *slab, struct cs_builder *b,
                                   uint32_t tib_rt_budget, uint32_t tib_z_budget,
                                   const NmMaliImageStorage *src_img,
                                   const NmMaliImageStorage *dst_img,
                                   uint32_t w, uint32_t h, uint32_t samples, uint16_t nm_fmt) {
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(nm_fmt);
    if (!src_img || !dst_img || pf == PIPE_FORMAT_NONE || w == 0u || h == 0u || samples <= 1u) {
        return false;
    }

    RpState brp;
    memset(&brp, 0, sizeof(brp));
    struct pan_fb_bbox full_bb = pan_fb_bbox_from_xywh(0u, 0u, w, h);

    brp.fb_layout.width_px = w;
    brp.fb_layout.height_px = h;
    brp.fb_layout.render_area_px = full_bb;
    brp.fb_layout.tiling_area_px = full_bb;
    brp.fb_layout.sample_count = (uint8_t)samples;
    brp.fb_layout.rt_count = 1u;
    brp.fb_layout.rt_formats[0] = pf;
    brp.fb_layout.tile_rt_budget_B = tib_rt_budget;
    brp.fb_layout.tile_z_budget_B = tib_z_budget;

    brp.fb_load.rts[0].in_bounds_load = PAN_FB_LOAD_IMAGE;
    brp.fb_load.rts[0].border_load = PAN_FB_LOAD_IMAGE;
    brp.fb_load.rts[0].always = true;
    brp.fb_load.rts[0].msaa = PAN_FB_MSAA_COPY_ALL;
    brp.fb_load.rts[0].iview = &src_img->view;

    brp.fb_store.rts[0].store = true;
    brp.fb_store.rts[0].always = true;
    brp.fb_store.rts[0].msaa = PAN_FB_MSAA_COPY_AVERAGE;
    brp.fb_store.rts[0].iview = &dst_img->view;

    GENX(pan_select_fb_tile_size)(&brp.fb_layout);
    GENX(pan_align_fb_tiling_area)(&brp.fb_layout, &brp.fb_store);
    brp.fb_layout.tiling_area_px = pan_fb_bbox_clamp(brp.fb_layout.tiling_area_px, full_bb);

    struct pan_ptr rp_tsd = slab_alloc_aligned(slab, pan_size(LOCAL_STORAGE), 64u);
    if (!rp_tsd.cpu) return false;
    struct pan_tls_info tlsinfo;
    memset(&tlsinfo, 0, sizeof(tlsinfo));
    GENX(pan_emit_tls)(&tlsinfo, rp_tsd.cpu);

    struct pan_fb_frame_shaders fsh;
    memset(&fsh, 0, sizeof(fsh));
    struct mali_draw_packed *dcds_cpu = NULL;
    if (!build_preload_dcd(ctx, slab, &brp, false, 0u, &fsh, &dcds_cpu, rp_tsd.gpu)) {
        return false;
    }

    size_t fbd_total = pan_size(FRAMEBUFFER) + pan_size(RENDER_TARGET);
    struct pan_ptr fbd_mem = slab_alloc_aligned(slab, fbd_total, 64u);
    if (!fbd_mem.cpu) return false;

    struct pan_tiler_context tiler_ctx;
    memset(&tiler_ctx, 0, sizeof(tiler_ctx));
    tiler_ctx.valhall.desc = 0ull;

    struct pan_fb_desc_info fbd_info;
    memset(&fbd_info, 0, sizeof(fbd_info));
    fbd_info.fb = &brp.fb_layout;
    fbd_info.load = &brp.fb_load;
    fbd_info.store = &brp.fb_store;
    fbd_info.frame_shaders = fsh;
    fbd_info.sample_pos_array_pointer =
        ctx->static_bo_gpu_va + NM_STATIC_OFF_SAMPLE_POSITIONS +
        pan_sample_positions_offset(pan_sample_pattern(samples));
    fbd_info.provoking_vertex_first = true;
    fbd_info.tls = &tlsinfo;
    fbd_info.tiler_ctx = &tiler_ctx;

    struct pan_fb_descs fb_descs;
    fb_descs.fbd = (struct mali_framebuffer_packed *)fbd_mem.cpu;
    fb_descs.zs_crc = NULL;
    fb_descs.rts = (struct mali_rgb_render_target_packed *)((uint8_t *)fbd_mem.cpu + pan_size(FRAMEBUFFER));

    uint32_t fbd_flags = GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MIN),
                 pack_2x16(brp.fb_layout.tiling_area_px.min_x, brp.fb_layout.tiling_area_px.min_y));
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MAX),
                 pack_2x16(brp.fb_layout.tiling_area_px.max_x, brp.fb_layout.tiling_area_px.max_y));
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, TEM_POINTER), 0ull);
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, TEM_ROW_STRIDE), 0u);
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, FBD_POINTER), fbd_mem.gpu | (uint64_t)fbd_flags);
    cs_run_fragment(b, false, MALI_TILE_RENDER_ORDER_Z_ORDER);
    cs_wait_slot(b, NM_SB_ITER);
    emit_flush_caches(b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE,
                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
    return true;
}

/* 0-draw hardware TBDR bilinear mipmap downsample step (AFBC -> AFBC or TILED -> TILED).
 * Eliminates 60 MB linear temp BO allocation + AFBC->LIN->AFBC round-trip on app zoom/exit. */
static bool emit_tbdr_mipgen_step(NmMaliV11Context *ctx, SlabAlloc *slab, struct cs_builder *b,
                                  uint32_t tib_rt_budget, uint32_t tib_z_budget,
                                  uint64_t src_va, uint64_t dst_va,
                                  uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh,
                                  uint32_t sp, uint32_t dp,
                                  uint16_t nm_fmt, uint16_t layout) {
    if (!ctx->blit_mipgen_tbdr.valid || sw == 0u || sh == 0u || dw == 0u || dh == 0u ||
        src_va == 0ull || dst_va == 0ull) {
        return false;
    }
    enum pipe_format pf = nm_mali_pixel_format_to_pipe(nm_fmt);
    if (pf == PIPE_FORMAT_NONE || util_format_is_pure_integer(pf) ||
        util_format_is_depth_or_stencil(pf) || util_format_is_compressed(pf)) {
        return false;
    }

    RpState brp;
    memset(&brp, 0, sizeof(brp));
    NmMaliImageStorage src_img;
    if (!nm_mali_init_rt_image(src_va, sw, sh, sp, 0u, nm_fmt, layout, 1u, false, &src_img) ||
        !nm_mali_init_rt_image(dst_va, dw, dh, dp, 0u, nm_fmt, layout, 1u, false, &brp.color_imgs[0])) {
        return false;
    }

    struct pan_fb_bbox full_bb = pan_fb_bbox_from_xywh(0u, 0u, dw, dh);
    brp.fb_layout.width_px = dw;
    brp.fb_layout.height_px = dh;
    brp.fb_layout.render_area_px = full_bb;
    brp.fb_layout.tiling_area_px = full_bb;
    brp.fb_layout.sample_count = 1u;
    brp.fb_layout.rt_count = 1u;
    brp.fb_layout.rt_formats[0] = pf;
    brp.fb_layout.tile_rt_budget_B = tib_rt_budget;
    brp.fb_layout.tile_z_budget_B = tib_z_budget;

    brp.fb_store.rts[0].store = true;
    brp.fb_store.rts[0].always = true;
    brp.fb_store.rts[0].msaa = PAN_FB_MSAA_COPY_ALL;
    brp.fb_store.rts[0].iview = &brp.color_imgs[0].view;

    GENX(pan_select_fb_tile_size)(&brp.fb_layout);
    GENX(pan_align_fb_tiling_area)(&brp.fb_layout, &brp.fb_store);

    struct pan_ptr rp_tsd = slab_alloc_aligned(slab, pan_size(LOCAL_STORAGE), 64u);
    struct pan_ptr dcds_mem = slab_alloc_aligned(slab, 3u * pan_size(DRAW), 64u);
    struct pan_ptr descs = slab_alloc_aligned(slab, 2u * 32u, 64u);
    struct pan_ptr planes = slab_alloc_aligned(slab, 32u, 64u);
    struct pan_ptr res_table = slab_alloc_aligned(slab, 4u * pan_size(RESOURCE), 64u);
    struct pan_ptr bds = slab_alloc_aligned(slab, pan_size(BLEND), 64u);
    struct pan_ptr zsd = slab_alloc_aligned(slab, pan_size(DEPTH_STENCIL), 64u);
    struct pan_ptr spd_mem = slab_alloc_aligned(slab, pan_size(SHADER_PROGRAM), 64u);
    struct pan_ptr fau_mem = slab_alloc_aligned(slab, 16u, 16u);
    size_t fbd_total = pan_size(FRAMEBUFFER) + pan_size(RENDER_TARGET);
    struct pan_ptr fbd_mem = slab_alloc_aligned(slab, fbd_total, 64u);
    if (!rp_tsd.cpu || !dcds_mem.cpu || !descs.cpu || !planes.cpu || !res_table.cpu ||
        !bds.cpu || !zsd.cpu || !spd_mem.cpu || !fau_mem.cpu || !fbd_mem.cpu) {
        return false;
    }

    struct pan_tls_info tlsinfo;
    memset(&tlsinfo, 0, sizeof(tlsinfo));
    GENX(pan_emit_tls)(&tlsinfo, rp_tsd.cpu);
    memcpy(spd_mem.cpu, &ctx->blit_mipgen_tbdr.spd, pan_size(SHADER_PROGRAM));

    /* Descriptor table 0: slot 0 = linear normalized clamp-to-edge sampler, slot 1 = src mip (lv-1). */
    pan_cast_and_pack(descs.cpu, SAMPLER, cfg) {
        cfg.magnify_nearest = false;
        cfg.minify_nearest = false;
        cfg.mipmap_mode = MALI_MIPMAP_MODE_NEAREST;
        cfg.normalized_coordinates = true;
        cfg.clamp_integer_array_indices = false;
        cfg.minimum_lod = 0.0f;
        cfg.maximum_lod = 0.0f;
        cfg.wrap_mode_s = MALI_WRAP_MODE_CLAMP_TO_EDGE;
        cfg.wrap_mode_t = MALI_WRAP_MODE_CLAMP_TO_EDGE;
        cfg.wrap_mode_r = MALI_WRAP_MODE_CLAMP_TO_EDGE;
        cfg.seamless_cube_map = true;
        cfg.compare_function = MALI_FUNC_NEVER;
        cfg.reduction_mode = MALI_REDUCTION_MODE_AVERAGE;
    }
    GENX(pan_sampled_texture_emit)(
        &src_img.view, (struct mali_texture_packed *)((uint8_t *)descs.cpu + 32u), &planes);

    struct mali_resource_packed *rtab = (struct mali_resource_packed *)res_table.cpu;
    pan_pack(&rtab[0], RESOURCE, cfg) {
        cfg.address = descs.gpu;
        cfg.size = 64ull;
        cfg.contains_descriptors = true;
    }

    pan_cast_and_pack(bds.cpu, BLEND, cfg) {
        cfg.round_to_fb_precision = true;
        cfg.srgb = util_format_is_srgb(pf);
        cfg.internal.mode = MALI_BLEND_MODE_OPAQUE;
        cfg.equation.rgb.a = MALI_BLEND_OPERAND_A_SRC;
        cfg.equation.rgb.b = MALI_BLEND_OPERAND_B_SRC;
        cfg.equation.rgb.c = MALI_BLEND_OPERAND_C_ZERO;
        cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
        cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
        cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
        cfg.equation.color_mask = 0xFu;
        cfg.internal.fixed_function.num_comps = 4u;
        cfg.internal.fixed_function.rt = 0u;
        cfg.internal.fixed_function.conversion.memory_format =
            GENX(pan_dithered_format_from_pipe_format)(pf, false);
    }

    pan_cast_and_pack(zsd.cpu, DEPTH_STENCIL, cfg) {
        cfg.depth_function = MALI_FUNC_ALWAYS;
        cfg.depth_write_enable = false;
        cfg.stencil_test_enable = false;
        cfg.front_compare_function = MALI_FUNC_ALWAYS;
        cfg.back_compare_function = MALI_FUNC_ALWAYS;
        cfg.depth_cull_enable = false;
        cfg.separated_dependency_tracking = true;
    }

    float inv_dst[2] = { 1.0f / (float)dw, 1.0f / (float)dh };
    memcpy(fau_mem.cpu, inv_dst, sizeof(inv_dst));

    struct mali_draw_packed *dcds = (struct mali_draw_packed *)dcds_mem.cpu;
    pan_pack(&dcds[0], DRAW, cfg) {
        cfg.flags_0.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
        cfg.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
        cfg.blend = bds.gpu;
        cfg.blend_count = 1u;
        cfg.flags_1.render_target_mask = 1u;
        cfg.flags_0.allow_forward_pixel_to_kill = true;
        cfg.flags_0.allow_forward_pixel_to_be_killed = true;
        cfg.depth_stencil = zsd.gpu;
        cfg.flags_1.sample_mask = 0xFFFFu;
        cfg.flags_0.multisample_enable = false;
        cfg.flags_0.evaluate_per_sample = false;
        cfg.flags_0.clean_fragment_write = true;
        cfg.maximum_z = 1.0f;
        cfg.shader.resources = res_table.gpu | 4ull;
        cfg.shader.shader = spd_mem.gpu;
        cfg.shader.thread_storage = rp_tsd.gpu;
        cfg.shader.fau_count = ctx->blit_mipgen_tbdr.fau_count;
        cfg.shader.fau = fau_mem.gpu;
        cfg.flags_2.write_mask = 1u;
        cfg.flags_2.read_mask = 0u;
        cfg.flags_2.no_shader_depth_read = true;
        cfg.flags_2.no_shader_stencil_read = true;
    }

    struct pan_fb_frame_shaders fsh;
    memset(&fsh, 0, sizeof(fsh));
    fsh.dcd_pointer = dcds_mem.gpu;
    fsh.modes[0] = MALI_PRE_POST_FRAME_SHADER_MODE_ALWAYS;

    struct pan_tiler_context tiler_ctx;
    memset(&tiler_ctx, 0, sizeof(tiler_ctx));
    tiler_ctx.valhall.desc = 0ull;

    struct pan_fb_desc_info fbd_info;
    memset(&fbd_info, 0, sizeof(fbd_info));
    fbd_info.fb = &brp.fb_layout;
    fbd_info.load = &brp.fb_load;
    fbd_info.store = &brp.fb_store;
    fbd_info.frame_shaders = fsh;
    fbd_info.sample_pos_array_pointer =
        ctx->static_bo_gpu_va + NM_STATIC_OFF_SAMPLE_POSITIONS +
        pan_sample_positions_offset(pan_sample_pattern(1u));
    fbd_info.provoking_vertex_first = true;
    fbd_info.tls = &tlsinfo;
    fbd_info.tiler_ctx = &tiler_ctx;

    struct pan_fb_descs fb_descs;
    fb_descs.fbd = (struct mali_framebuffer_packed *)fbd_mem.cpu;
    fb_descs.zs_crc = NULL;
    fb_descs.rts = (struct mali_rgb_render_target_packed *)((uint8_t *)fbd_mem.cpu + pan_size(FRAMEBUFFER));

    uint32_t fbd_flags = GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MIN),
                 pack_2x16(brp.fb_layout.tiling_area_px.min_x, brp.fb_layout.tiling_area_px.min_y));
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, BBOX_MAX),
                 pack_2x16(brp.fb_layout.tiling_area_px.max_x, brp.fb_layout.tiling_area_px.max_y));
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, TEM_POINTER), 0ull);
    cs_move32_to(b, cs_sr_reg32(b, FRAGMENT, TEM_ROW_STRIDE), 0u);
    cs_move64_to(b, cs_sr_reg64(b, FRAGMENT, FBD_POINTER), fbd_mem.gpu | (uint64_t)fbd_flags);
    cs_run_fragment(b, false, MALI_TILE_RENDER_ORDER_Z_ORDER);
    cs_wait_slot(b, NM_SB_ITER);
    emit_flush_caches(b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE,
                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
    return true;
}

/* ---- Main CommandBatch -> CSF v11 Entry Point ---- */

NmEmitStatus nm_csf_mali_v11_emit_batch(NmMaliV11Context *ctx,
                                        const uint8_t *batch_bytes,
                                        size_t batch_len,
                                        uint64_t expected_as_generation,
                                        int verify_checksum,
                                        uint8_t *slab_cpu,
                                        uint64_t slab_gpu_va,
                                        size_t slab_capacity,
                                        NmCsfMaliEmitResult *out_result) {
    if (!ctx || !batch_bytes || !slab_cpu || slab_gpu_va == 0ull || !out_result) {
        return FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, 0u, 0u);
    }
    memset(out_result, 0, sizeof(*out_result));

    NmEmitStatus vst = nm_command_batch_validate_opts(
        batch_bytes, batch_len, expected_as_generation, verify_checksum);
    if (vst != NM_EMIT_OK) return FAIL_AT(vst, 0u, 0u);

    NmCommandBatchHeader hdr;
    memcpy(&hdr, batch_bytes, sizeof(hdr));

    /* Initialize slab bump allocator + root 4 KiB CSF chunk (overflows seamlessly to 16 KiB chunks). */
    SlabAlloc slab = { slab_cpu, slab_gpu_va, slab_capacity, 0u, false, 0ull };
    const size_t root_cs_bytes = (slab_capacity >= 8192u) ? 4096u : (slab_capacity / 2u & ~63u);
    if (root_cs_bytes < 512u) return FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, 0u, 0u);

    struct pan_ptr root_mem = slab_alloc_aligned(&slab, root_cs_bytes, 64u);
    if (!root_mem.cpu) return FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, 0u, 0u);

    struct cs_buffer root_buf = {
        .cpu = (uint64_t *)root_mem.cpu,
        .gpu = root_mem.gpu,
        .capacity = (uint32_t)(root_cs_bytes / sizeof(uint64_t)),
    };
    struct cs_builder_conf bconf;
    memset(&bconf, 0, sizeof(bconf));
    bconf.nr_registers = (uint8_t)ctx->cs_reg_count;
    bconf.nr_kernel_registers = (uint8_t)ctx->unpreserved_cs_reg_count;
    bconf.compute_ep_limit = 0u; /* Must be 0 before v12 */
    bconf.alloc_buffer = cs_slab_alloc_chunk_cb;
    bconf.cookie = &slab;
    bconf.ls_sb_slot = NM_SB_LS;

    struct cs_builder b;
    cs_builder_init(&b, &bconf, root_buf);

    /* Batch CSF Prologue: request all Mali endpoints, configure v11 scoreboards, bind tiler heap. */
    cs_req_res(&b, CS_COMPUTE_RES | CS_TILER_RES | CS_IDVS_RES | CS_FRAG_RES);
    cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_SEL_ENDPOINT, NM_SB_ITER);
    cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_MASK_WAIT, BITFIELD_BIT(NM_SB_ITER));
    cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_SEL_OTHER, NM_SB_LS);
    cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_SEL_DEFERRED, NM_SB_DEFERRED);
    cs_set_state_imm32(&b, MALI_CS_SET_STATE_TYPE_SB_MASK_STREAM, 0u);
    if (ctx->tiler_heap_ctx_va != 0ull) {
        cs_move64_to(&b, cs_reg64(&b, NM_REG_SCRATCH_BASE), ctx->tiler_heap_ctx_va);
        cs_heap_set(&b, cs_reg64(&b, NM_REG_SCRATCH_BASE));
    }

    NmMaliProfTrace *pt = (ctx->prof_trace && ctx->prof_trace->ts_gpu_va != 0ull &&
                           ctx->prof_trace->ts_capacity_u64 >= 8u)
                              ? ctx->prof_trace
                              : NULL;
    if (pt) {
        pt->op_count = 0u;
        pt->total_ops = 0u;
        /* Reserve slots 0..3 for batch start/end timestamps so >48-op frames never lose total ts/cyc! */
        pt->ts_used_u64 = 4u;
        pt->ts_idx_batch_start = emit_prof_store_at(pt, &b, 0u, MALI_CS_STATE_TIMESTAMP);
        pt->ts_idx_cyc_start = emit_prof_store_at(pt, &b, 1u, MALI_CS_STATE_CYCLE_COUNT);
        pt->ts_idx_batch_end = UINT32_MAX;
        pt->ts_idx_cyc_end = UINT32_MAX;
    }

    /* Compute pipeline state */
    bool has_cs = false;
    NmMaliShaderEntry cs_entry;
    memset(&cs_entry, 0, sizeof(cs_entry));
    uint64_t cs_bl_va[4] = { 0ull, 0ull, 0ull, 0ull };

    /* Graphics render pass state */
    RpState rp;
    memset(&rp, 0, sizeof(rp));
    PendingFrag pfrag;
    memset(&pfrag, 0, sizeof(pfrag));
    bool dirty_lsc = false;
    bool dirty_ro_l1 = false;
    bool dirty_tbdr_for_lsc = false;
    AfbcDirtyEntry afbc_dirty[8];
    memset(afbc_dirty, 0, sizeof(afbc_dirty));

    const struct pan_model *model = pan_get_model(ctx->gpu_id, ctx->gpu_variant);
    const uint32_t tib_rt_budget = model ? pan_query_optimal_tib_size(11, model) : 32768u;
    const uint32_t tib_z_budget = model ? pan_query_optimal_z_tib_size(11, model) : 4096u;
    const unsigned max_tiler_levels = ((ctx->tiler_features >> 8) & 0xFu) ? ((ctx->tiler_features >> 8) & 0xFu) : 8u;

    NmEmitStatus rc = NM_EMIT_OK;
    for (uint32_t ci = 0u; ci < hdr.command_count; ++ci) {
        NmCommandRecord cmd;
        memcpy(&cmd, batch_bytes + hdr.commands_offset + (size_t)ci * sizeof(cmd), sizeof(cmd));
        const uint8_t *pay = batch_bytes + hdr.payload_offset + cmd.payload_offset;

        switch (cmd.opcode) {
        case NM_CMD_NOP:
        case NM_CMD_SET_FS_PREFETCH:
        case NM_CMD_SET_GRAPHICS_CONSTANTS:
        case NM_CMD_SET_SHADER_UBO:
        case NM_CMD_PRESENT_SCANOUT:
            break;

        case NM_CMD_BIND_COMPUTE_PIPELINE: {
            uint64_t cs_va = cmd.inline_args[0];
            if (!lookup_shader(ctx, cs_va, &cs_entry)) {
                rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode);
                goto done;
            }
            has_cs = true;
            break;
        }

        case NM_CMD_SET_COMPUTE_BINDLESS: {
            uint32_t slot = (uint32_t)cmd.inline_args[0];
            if (slot < 4u) cs_bl_va[slot] = cmd.inline_args[1];
            break;
        }

        case NM_CMD_DISPATCH_COMPUTE:
        case NM_CMD_DISPATCH_COMPUTE_INDIRECT: {
            if (!has_cs) {
                rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode);
                goto done;
            }
            drain_pending_frag(&b, &pfrag, false);
            if (dirty_tbdr_for_lsc) {
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE,
                                  MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                                  MALI_CS_OTHER_FLUSH_MODE_NONE);
                dirty_tbdr_for_lsc = false;
            }
            bool indirect = (cmd.opcode == NM_CMD_DISPATCH_COMPUTE_INDIRECT);
            uint32_t wg_count[3] = { 1u, 1u, 1u };
            uint32_t local_size[3] = { 1u, 1u, 1u };
            uint32_t last_ls[3] = { 0u, 0u, 0u };
            uint64_t ind_va = 0ull;
            uint64_t bl0_va = cs_bl_va[0];

            if (!indirect) {
                wg_count[0] = (uint32_t)(cmd.inline_args[0] & 0xFFFFFFFFull);
                wg_count[1] = (uint32_t)(cmd.inline_args[0] >> 32);
                wg_count[2] = (uint32_t)(cmd.inline_args[1] & 0xFFFFFFFFull);
                last_ls[0] = (uint32_t)((cmd.inline_args[1] >> 32) & 0xFFFFull);
                last_ls[1] = (uint32_t)((cmd.inline_args[1] >> 48) & 0xFFFFull);
                local_size[0] = (uint32_t)(cmd.inline_args[2] & 0xFFFFFFFFull);
                local_size[1] = (uint32_t)(cmd.inline_args[2] >> 32);
                local_size[2] = (uint32_t)(cmd.inline_args[3] & 0xFFFFFFFFull);
                last_ls[2] = (uint32_t)((cmd.inline_args[3] >> 32) & 0xFFFFull);
                if (cmd.inline_args[4] != 0ull) bl0_va = cmd.inline_args[4];
                if (wg_count[0] == 0u || wg_count[1] == 0u || wg_count[2] == 0u) break;
            } else {
                ind_va = cmd.inline_args[0];
                local_size[0] = (uint32_t)(cmd.inline_args[1] & 0xFFFFFFFFull);
                local_size[1] = (uint32_t)(cmd.inline_args[1] >> 32);
                local_size[2] = (uint32_t)(cmd.inline_args[2] & 0xFFFFFFFFull);
                if (cmd.inline_args[3] != 0ull) bl0_va = cmd.inline_args[3];
            }
            if (local_size[0] == 0u) local_size[0] = cs_entry.meta.cs_local_size[0] ? cs_entry.meta.cs_local_size[0] : 1u;
            if (local_size[1] == 0u) local_size[1] = cs_entry.meta.cs_local_size[1] ? cs_entry.meta.cs_local_size[1] : 1u;
            if (local_size[2] == 0u) local_size[2] = cs_entry.meta.cs_local_size[2] ? cs_entry.meta.cs_local_size[2] : 1u;
            if (last_ls[0] == 0u) last_ls[0] = local_size[0];
            if (last_ls[1] == 0u) last_ls[1] = local_size[1];
            if (last_ls[2] == 0u) last_ls[2] = local_size[2];

            /* Build 4-entry Compute SRT */
            struct pan_ptr srt = slab_alloc_aligned(&slab, 4u * pan_size(RESOURCE), 64u);
            if (!srt.cpu) { rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode); goto done; }
            struct mali_resource_packed *r = (struct mali_resource_packed *)srt.cpu;
            pan_pack(&r[0], RESOURCE, cfg) {
                cfg.address = ctx->static_bo_gpu_va + NM_STATIC_OFF_DUMMY_SAMPLER;
                cfg.size = 32ull;
                cfg.contains_descriptors = true;
            }
            if (bl0_va != 0ull) {
                pan_pack(&r[1], RESOURCE, cfg) {
                    cfg.address = bl0_va;
                    cfg.size = NM_MALI_BINDLESS_ARGBUF_TABLE_BYTES;
                    cfg.contains_descriptors = true;
                }
            }
            if (cs_bl_va[2] != 0ull) {
                pan_pack(&r[2], RESOURCE, cfg) {
                    cfg.address = cs_bl_va[2];
                    cfg.size = 4u * 1024u * 1024u;
                    cfg.contains_descriptors = true;
                }
            }
            if (cs_bl_va[3] != 0ull) {
                pan_pack(&r[3], RESOURCE, cfg) {
                    cfg.address = cs_bl_va[3];
                    cfg.size = 256u * 1024u;
                    cfg.contains_descriptors = true;
                }
            }

            /* Pack Compute FAU: NmMaliComputeSysvals (48B) + pushed UBO slots + fau_consts */
            uint32_t cs_push_bytes = cs_entry.meta.fau_ubo_push_slots * 8u;
            uint32_t fau_bytes = sizeof(NmMaliComputeSysvals) + cs_push_bytes + cs_entry.meta.fau_consts_count * 4u;
            uint32_t fau_u64 = (fau_bytes + 7u) / 8u;
            if (cs_entry.meta.fau_total_count > fau_u64) fau_u64 = cs_entry.meta.fau_total_count;
            if (fau_u64 > 64u) fau_u64 = 64u;
            struct pan_ptr fau = slab_alloc_aligned(&slab, (size_t)fau_u64 * 8u, 16u);
            if (!fau.cpu) { rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode); goto done; }

            NmMaliComputeSysvals csv;
            memset(&csv, 0, sizeof(csv));
            csv.num_work_groups[0] = wg_count[0];
            csv.num_work_groups[1] = wg_count[1];
            csv.num_work_groups[2] = wg_count[2];
            csv.local_group_size[0] = local_size[0];
            csv.local_group_size[1] = local_size[1];
            csv.local_group_size[2] = local_size[2];
            csv.base_workgroup_id[0] = 0u;
            csv.base_workgroup_id[1] = 0u;
            csv.base_workgroup_id[2] = 0u;
            (void)last_ls;
            memcpy(fau.cpu, &csv, sizeof(csv));
            if (cs_push_bytes > 0u && sizeof(csv) + cs_push_bytes <= (size_t)fau_u64 * 8u) {
                memset((uint8_t *)fau.cpu + sizeof(csv), 0, cs_push_bytes);
            }
            if (cs_entry.meta.fau_consts_count > 0u) {
                size_t cb = (size_t)cs_entry.meta.fau_consts_count * 4u;
                size_t const_off = sizeof(csv) + cs_push_bytes;
                if (const_off + cb <= (size_t)fau_u64 * 8u) {
                    memcpy((uint8_t *)fau.cpu + const_off, cs_entry.meta.fau_consts, cb);
                }
            }
            if (cs_entry.meta.fau_ubo_range_count > 0u) {
                emit_fau_ubo_push(&b, bl0_va, fau.gpu, (uint32_t)sizeof(NmMaliComputeSysvals), &cs_entry.meta);
            }

            uint32_t cs_ts0 = emit_prof_store(pt, &b, MALI_CS_STATE_CYCLE_COUNT);
            if (!emit_compute_job(ctx, &slab, &b, &cs_entry.spd, srt.gpu | 4ull,
                                  fau.gpu, fau_u64, cs_entry.meta.tls_size, cs_entry.meta.wls_size,
                                  local_size, cs_entry.meta.cs_allow_merging_workgroups != 0u,
                                  wg_count, ind_va, indirect)) {
                rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                goto done;
            }
            if (pt) {
                cs_wait_slot(&b, NM_SB_ITER);
                uint32_t cs_ts1 = emit_prof_store(pt, &b, MALI_CS_STATE_CYCLE_COUNT);
                pt->total_ops++;
                if (pt->op_count < NM_MALI_PROF_MAX_OPS) {
                    NmMaliProfOp *op = &pt->ops[pt->op_count++];
                    memset(op, 0, sizeof(*op));
                    op->kind = 2u;
                    op->width = (uint16_t)(wg_count[0] > 0xFFFFu ? 0xFFFFu : wg_count[0]);
                    op->height = (uint16_t)(wg_count[1] > 0xFFFFu ? 0xFFFFu : wg_count[1]);
                    op->draws = (uint16_t)(local_size[0] * local_size[1] * local_size[2]);
                    op->fs_regs = (uint8_t)(cs_entry.meta.work_reg_count > 255u ? 255u : cs_entry.meta.work_reg_count);
                    op->ts_idx_start = cs_ts0;
                    op->ts_idx_mid = cs_ts0;
                    op->ts_idx_end = cs_ts1;
                    memcpy(op->fs_name, cs_entry.name, sizeof(op->fs_name));
                }
            }
            dirty_lsc = true;
            dirty_ro_l1 = true;
            out_result->compute_dispatches++;
            break;
        }

        case NM_CMD_BLIT_FILL_BUFFER: {
            drain_pending_frag(&b, &pfrag, false);
            if (dirty_tbdr_for_lsc) {
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE, MALI_CS_OTHER_FLUSH_MODE_NONE);
                dirty_tbdr_for_lsc = false;
            }
            uint64_t dst_va = cmd.inline_args[0];
            uint64_t size_b = cmd.inline_args[1];
            uint32_t dword = (uint32_t)cmd.inline_args[2];
            if (size_b == 0ull) break;
            struct { uint64_t dst_va; uint32_t count; uint32_t val; } fau = {
                dst_va, (uint32_t)(size_b / 4ull), dword
            };
            uint32_t wg[3] = { (fau.count + 63u) / 64u, 1u, 1u };
            if (fau.count > 0u &&
                !emit_builtin_blit_cs(ctx, &slab, &b, &ctx->blit_fill_u32, &fau, sizeof(fau), wg)) {
                rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                goto done;
            }
            emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                              MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
            dirty_lsc = false;
            dirty_ro_l1 = false;
            out_result->blit_ops++;
            break;
        }

        case NM_CMD_BLIT_COPY_BUFFER: {
            drain_pending_frag(&b, &pfrag, false);
            if (dirty_tbdr_for_lsc) {
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE, MALI_CS_OTHER_FLUSH_MODE_NONE);
                dirty_tbdr_for_lsc = false;
            }
            uint64_t src_va = cmd.inline_args[0];
            uint64_t dst_va = cmd.inline_args[1];
            uint64_t size_b = cmd.inline_args[2];
            if (size_b == 0ull) break;
            bool aligned4 = ((src_va | dst_va | size_b) & 3ull) == 0ull;
            struct { uint64_t src_va; uint64_t dst_va; uint32_t count; uint32_t pad; } fau = {
                src_va, dst_va, aligned4 ? (uint32_t)(size_b / 4ull) : (uint32_t)size_b, 0u
            };
            uint32_t wg[3] = { (fau.count + 63u) / 64u, 1u, 1u };
            const NmMaliBuiltinShader *sh = aligned4 ? &ctx->blit_copy_u32 : &ctx->blit_copy_u8;
            if (!emit_builtin_blit_cs(ctx, &slab, &b, sh, &fau, sizeof(fau), wg)) {
                rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                goto done;
            }
            emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                              MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
            dirty_lsc = false;
            dirty_ro_l1 = false;
            out_result->blit_ops++;
            break;
        }

        case NM_CMD_BLIT_CLEAR_TEXTURE: {
            drain_pending_frag(&b, &pfrag, false);
            uint64_t dst_va = cmd.inline_args[0];
            uint32_t w = (uint32_t)(cmd.inline_args[1] & 0xFFFFFFFFull);
            uint32_t h = (uint32_t)(cmd.inline_args[1] >> 32);
            uint32_t pitch = (uint32_t)(cmd.inline_args[2] & 0xFFFFFFFFull);
            uint16_t fmt = (uint16_t)((cmd.inline_args[2] >> 32) & 0xFFFFull);
            uint16_t dlayout = (uint16_t)((cmd.inline_args[2] >> 48) & 0xFFFFull);
            uint32_t raw_c[4] = {
                (uint32_t)(cmd.inline_args[3] & 0xFFFFFFFFull),
                (uint32_t)(cmd.inline_args[3] >> 32),
                (uint32_t)(cmd.inline_args[4] & 0xFFFFFFFFull),
                (uint32_t)(cmd.inline_args[4] >> 32),
            };
            uint32_t bpp = nm_mali_v11_format_bpp(fmt);
            if (bpp == 0u || w == 0u || h == 0u) break;
            if (dlayout == NM_LAYOUT_UBWC_4) {
                if (dirty_lsc || dirty_ro_l1) {
                    cs_wait_slot(&b, NM_SB_ITER);
                    emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE,
                                      dirty_lsc ? MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE
                                                : MALI_CS_FLUSH_MODE_NONE,
                                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
                    dirty_lsc = false;
                    dirty_ro_l1 = false;
                }
                if (!emit_tbdr_image_clear(ctx, &slab, &b, tib_rt_budget, tib_z_budget,
                                           dst_va, w, h, pitch, fmt, dlayout, raw_c)) {
                    rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                    goto done;
                }
                afbc_dirty_record_bbox(afbc_dirty, dst_va, pan_fb_bbox_from_xywh(0u, 0u, w, h), true);
                dirty_tbdr_for_lsc = true;
                out_result->blit_ops++;
                break;
            }
            if (dirty_tbdr_for_lsc) {
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE, MALI_CS_OTHER_FLUSH_MODE_NONE);
                dirty_tbdr_for_lsc = false;
            }
            if (dlayout == NM_LAYOUT_TILED_6_3) {
                /* Solid color clear is permutation-invariant under 16x16 U-interleaving:
                 * fill all complete 16x16 tiles covering [0..align16(w)) x [0..align16(h)). */
                w = (w + 15u) & ~15u;
                h = (h + 15u) & ~15u;
            }
            uint32_t px[4];
            pack_pixel_clear_words(fmt, raw_c, px);
            struct {
                uint64_t dst_va;
                uint32_t w, h, pitch, bpp;
                uint32_t c[4];
            } fau = { dst_va, w, h, pitch, bpp, { px[0], px[1], px[2], px[3] } };
            uint32_t wg[3] = { (w + 7u) / 8u, (h + 7u) / 8u, 1u };
            if (!emit_builtin_blit_cs(ctx, &slab, &b, &ctx->blit_clear_2d, &fau, sizeof(fau), wg)) {
                rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                goto done;
            }
            emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                              MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
            dirty_lsc = false;
            dirty_ro_l1 = false;
            out_result->blit_ops++;
            break;
        }

        case NM_CMD_BLIT_COPY_TEXTURE: {
            drain_pending_frag(&b, &pfrag, false);
            uint64_t src_va = cmd.inline_args[0];
            uint64_t dst_va = cmd.inline_args[1];
            uint32_t w = (uint32_t)(cmd.inline_args[2] & 0xFFFFFFFFull);
            uint32_t h = (uint32_t)(cmd.inline_args[2] >> 32);
            uint32_t sp = (uint32_t)(cmd.inline_args[3] & 0xFFFFFFFFull);
            uint32_t dp = (uint32_t)(cmd.inline_args[3] >> 32);
            uint16_t sfmt = (uint16_t)(cmd.inline_args[4] & 0xFFFFull);
            uint16_t slayout = (uint16_t)((cmd.inline_args[4] >> 32) & 0xFFFFull);
            uint16_t dlayout = (uint16_t)((cmd.inline_args[4] >> 48) & 0xFFFFull);
            enum pipe_format pf = nm_mali_pixel_format_to_pipe(sfmt);
            if (pf == PIPE_FORMAT_NONE || w == 0u || h == 0u) break;
            uint32_t bw = (uint32_t)util_format_get_blockwidth(pf);
            uint32_t bh = (uint32_t)util_format_get_blockheight(pf);
            uint32_t bpp = nm_mali_v11_format_bpp(sfmt);
            uint16_t prof_bw = (uint16_t)w;
            uint16_t prof_bh = (uint16_t)h;
            if (slayout == NM_LAYOUT_UBWC_4 || dlayout == NM_LAYOUT_UBWC_4) {
                if (dirty_lsc || dirty_ro_l1) {
                    cs_wait_slot(&b, NM_SB_ITER);
                    emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE,
                                      dirty_lsc ? MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE
                                                : MALI_CS_FLUSH_MODE_NONE,
                                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
                    dirty_lsc = false;
                    dirty_ro_l1 = false;
                }
                uint32_t bl_ts0 = emit_prof_store(pt, &b, MALI_CS_STATE_CYCLE_COUNT);
                struct pan_fb_bbox clip_bb;
                const struct pan_fb_bbox *clip_ptr = NULL;
                if ((cmd.flags & NM_CMD_FLAG_DIRTY_RESOLVE_BIT) != 0u &&
                    slayout == NM_LAYOUT_UBWC_4 && dlayout == NM_LAYOUT_LINEAR) {
                    for (int di = 0; di < 8; ++di) {
                        if (afbc_dirty[di].valid && afbc_dirty[di].va == src_va) {
                            if (!afbc_dirty[di].full) {
                                clip_bb.min_x = afbc_dirty[di].min_x;
                                clip_bb.min_y = afbc_dirty[di].min_y;
                                clip_bb.max_x = afbc_dirty[di].max_x;
                                clip_bb.max_y = afbc_dirty[di].max_y;
                                clip_ptr = &clip_bb;
                            }
                            break;
                        }
                    }
                }
                bool is_final_cmd = (ci + 1u == hdr.command_count);
                if (!emit_tbdr_image_copy(ctx, &slab, &b, tib_rt_budget, tib_z_budget,
                                          src_va, dst_va, w, h, sp, dp, sfmt, slayout, dlayout,
                                          clip_ptr, is_final_cmd, &prof_bw, &prof_bh)) {
                    rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                    goto done;
                }
                if (dlayout == NM_LAYOUT_UBWC_4) {
                    afbc_dirty_record_bbox(afbc_dirty, dst_va, pan_fb_bbox_from_xywh(0u, 0u, w, h), true);
                }
                if (pt) {
                    uint32_t bl_ts1 = emit_prof_store(pt, &b, MALI_CS_STATE_CYCLE_COUNT);
                    pt->total_ops++;
                    if (pt->op_count < NM_MALI_PROF_MAX_OPS) {
                        NmMaliProfOp *op = &pt->ops[pt->op_count++];
                        memset(op, 0, sizeof(*op));
                        op->kind = 3u;
                        op->width = (uint16_t)w;
                        op->height = (uint16_t)h;
                        op->bbox_w = prof_bw;
                        op->bbox_h = prof_bh;
                        op->fmt = sfmt;
                        op->layout = (uint8_t)((slayout & 3u) | ((dlayout & 3u) << 2));
                        op->ts_idx_start = bl_ts0;
                        op->ts_idx_mid = bl_ts0;
                        op->ts_idx_end = bl_ts1;
                    }
                }
                dirty_tbdr_for_lsc = true;
                out_result->blit_ops++;
                break;
            }
            if (dirty_tbdr_for_lsc) {
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE, MALI_CS_OTHER_FLUSH_MODE_NONE);
                dirty_tbdr_for_lsc = false;
            }
            uint32_t bl_ts0 = emit_prof_store(pt, &b, MALI_CS_STATE_CYCLE_COUNT);
            if (bw == 1u && bh == 1u &&
                ((slayout == NM_LAYOUT_TILED_6_3) != (dlayout == NM_LAYOUT_TILED_6_3))) {
                /* 16x16 U-interleaved <-> Linear texture copy using exact Mali U-order blit */
                bool b2t = (dlayout == NM_LAYOUT_TILED_6_3);
                uint32_t tex_row_stride = ((w + 15u) & ~15u) * 16u * bpp;
                struct {
                    uint64_t buf_va;
                    uint64_t tex_va;
                    uint32_t copy_w, copy_h, buf_pitch, tex_row_stride;
                    uint32_t ox, oy, bpp, b2t;
                } fau = {
                    b2t ? src_va : dst_va,
                    b2t ? dst_va : src_va,
                    w, h,
                    b2t ? sp : dp,
                    tex_row_stride,
                    0u, 0u, bpp, b2t ? 1u : 0u
                };
                uint32_t wg[3] = { (w + 7u) / 8u, (h + 7u) / 8u, 1u };
                if (!emit_builtin_blit_cs(ctx, &slab, &b, &ctx->blit_u16_copy, &fau, sizeof(fau), wg)) {
                    rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                    goto done;
                }
            } else {
                uint32_t eff_w = w;
                uint32_t eff_h = h;
                if (bw == 1u && bh == 1u &&
                    slayout == NM_LAYOUT_TILED_6_3 && dlayout == NM_LAYOUT_TILED_6_3) {
                    /* Same-layout 16x16 U-interleaved copy: copy all complete 16x16 tile rows */
                    eff_w = (w + 15u) & ~15u;
                    eff_h = (h + 15u) & ~15u;
                }
                uint32_t row_bytes = ((eff_w + bw - 1u) / bw) * bpp;
                uint32_t rows = (eff_h + bh - 1u) / bh;
                bool u32_path = ((src_va | dst_va | sp | dp | row_bytes) & 3ull) == 0ull;
                struct { uint64_t s, d; uint32_t w, h, sp, dp; } fau = {
                    src_va, dst_va, u32_path ? (row_bytes / 4u) : row_bytes, rows, sp, dp
                };
                uint32_t wg[3] = { (fau.w + 7u) / 8u, (fau.h + 7u) / 8u, 1u };
                const NmMaliBuiltinShader *sh = u32_path ? &ctx->blit_rect_copy_u32 : &ctx->blit_rect_copy_u8;
                if (!emit_builtin_blit_cs(ctx, &slab, &b, sh, &fau, sizeof(fau), wg)) {
                    rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                    goto done;
                }
            }
            emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                              MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
            if (pt) {
                uint32_t bl_ts1 = emit_prof_store(pt, &b, MALI_CS_STATE_CYCLE_COUNT);
                pt->total_ops++;
                if (pt->op_count < NM_MALI_PROF_MAX_OPS) {
                    NmMaliProfOp *op = &pt->ops[pt->op_count++];
                    memset(op, 0, sizeof(*op));
                    op->kind = 3u;
                    op->width = (uint16_t)w;
                    op->height = (uint16_t)h;
                    op->bbox_w = prof_bw;
                    op->bbox_h = prof_bh;
                    op->fmt = sfmt;
                    op->layout = (uint8_t)((slayout & 3u) | ((dlayout & 3u) << 2));
                    op->ts_idx_start = bl_ts0;
                    op->ts_idx_mid = bl_ts0;
                    op->ts_idx_end = bl_ts1;
                }
            }
            dirty_lsc = false;
            dirty_ro_l1 = false;
            out_result->blit_ops++;
            break;
        }

        case NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE:
        case NM_CMD_BLIT_COPY_TEXTURE_TO_BUFFER: {
            drain_pending_frag(&b, &pfrag, false);
            if (cmd.payload_bytes < sizeof(NmBufferTextureCopyPayload)) {
                rc = FAIL_AT(NM_EMIT_ERR_BOUNDS_OVERFLOW, ci, cmd.opcode);
                goto done;
            }
            NmBufferTextureCopyPayload cp;
            memcpy(&cp, pay, sizeof(cp));
            enum pipe_format pf = nm_mali_pixel_format_to_pipe(cp.pixel_format);
            if (pf == PIPE_FORMAT_NONE || cp.copy_width == 0u || cp.copy_height == 0u) break;
            uint32_t bw = (uint32_t)util_format_get_blockwidth(pf);
            uint32_t bh = (uint32_t)util_format_get_blockheight(pf);
            uint32_t bpp = nm_mali_v11_format_bpp(cp.pixel_format);
            bool b2t = (cmd.opcode == NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE);
            if (cp.tex_layout == NM_LAYOUT_UBWC_4) {
                if (cp.origin_x != 0u || cp.origin_y != 0u ||
                    cp.copy_width != cp.tex_width || cp.copy_height != cp.tex_height ||
                    (cp.buf_bytes_per_row & 63u) != 0u || (cp.buf_va & 63ull) != 0ull) {
                    rc = FAIL_AT(NM_EMIT_ERR_UNSUPPORTED_FEATURE, ci, cmd.opcode);
                    goto done;
                }
                if (dirty_lsc || dirty_ro_l1) {
                    cs_wait_slot(&b, NM_SB_ITER);
                    emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE,
                                      dirty_lsc ? MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE
                                                : MALI_CS_FLUSH_MODE_NONE,
                                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
                    dirty_lsc = false;
                    dirty_ro_l1 = false;
                }
                uint64_t s_va = b2t ? cp.buf_va : cp.tex_va;
                uint64_t d_va = b2t ? cp.tex_va : cp.buf_va;
                uint32_t s_p = b2t ? cp.buf_bytes_per_row : cp.tex_bytes_per_row;
                uint32_t d_p = b2t ? cp.tex_bytes_per_row : cp.buf_bytes_per_row;
                uint16_t s_lay = b2t ? NM_LAYOUT_LINEAR : NM_LAYOUT_UBWC_4;
                uint16_t d_lay = b2t ? NM_LAYOUT_UBWC_4 : NM_LAYOUT_LINEAR;
                if (!emit_tbdr_image_copy(ctx, &slab, &b, tib_rt_budget, tib_z_budget,
                                          s_va, d_va, cp.tex_width, cp.tex_height, s_p, d_p,
                                          cp.pixel_format, s_lay, d_lay, NULL, false, NULL, NULL)) {
                    rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                    goto done;
                }
                if (b2t) {
                    afbc_dirty_record_bbox(afbc_dirty, cp.tex_va,
                                           pan_fb_bbox_from_xywh(0u, 0u, cp.tex_width, cp.tex_height), true);
                }
                dirty_tbdr_for_lsc = true;
                out_result->blit_ops++;
                break;
            }
            if (dirty_tbdr_for_lsc) {
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE, MALI_CS_OTHER_FLUSH_MODE_NONE);
                dirty_tbdr_for_lsc = false;
            }
            if (cp.tex_layout == NM_LAYOUT_TILED_6_3 && bw == 1u && bh == 1u) {
                uint32_t tex_row_stride = ((cp.tex_width + 15u) & ~15u) * 16u * bpp;
                struct {
                    uint64_t buf_va;
                    uint64_t tex_va;
                    uint32_t copy_w, copy_h, buf_pitch, tex_row_stride;
                    uint32_t ox, oy, bpp, b2t;
                } fau = {
                    cp.buf_va, cp.tex_va, cp.copy_width, cp.copy_height,
                    cp.buf_bytes_per_row, tex_row_stride,
                    cp.origin_x, cp.origin_y, bpp, b2t ? 1u : 0u
                };
                uint32_t wg[3] = { (cp.copy_width + 7u) / 8u, (cp.copy_height + 7u) / 8u, 1u };
                if (!emit_builtin_blit_cs(ctx, &slab, &b, &ctx->blit_u16_copy, &fau, sizeof(fau), wg)) {
                    rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                    goto done;
                }
            } else {
                uint64_t tex_origin_off =
                    (uint64_t)(cp.origin_y / bh) * (uint64_t)cp.tex_bytes_per_row +
                    (uint64_t)(cp.origin_x / bw) * (uint64_t)bpp;
                uint64_t tex_addr = cp.tex_va + tex_origin_off;
                uint64_t src_va = b2t ? cp.buf_va : tex_addr;
                uint64_t dst_va = b2t ? tex_addr : cp.buf_va;
                uint32_t sp = b2t ? cp.buf_bytes_per_row : cp.tex_bytes_per_row;
                uint32_t dp = b2t ? cp.tex_bytes_per_row : cp.buf_bytes_per_row;
                uint32_t row_bytes = ((cp.copy_width + bw - 1u) / bw) * bpp;
                uint32_t rows = (cp.copy_height + bh - 1u) / bh;
                bool u32_path = ((src_va | dst_va | sp | dp | row_bytes) & 3ull) == 0ull;
                struct { uint64_t s, d; uint32_t w, h, sp, dp; } fau = {
                    src_va, dst_va, u32_path ? (row_bytes / 4u) : row_bytes, rows, sp, dp
                };
                uint32_t wg[3] = { (fau.w + 7u) / 8u, (fau.h + 7u) / 8u, 1u };
                const NmMaliBuiltinShader *sh = u32_path ? &ctx->blit_rect_copy_u32 : &ctx->blit_rect_copy_u8;
                if (!emit_builtin_blit_cs(ctx, &slab, &b, sh, &fau, sizeof(fau), wg)) {
                    rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                    goto done;
                }
            }
            emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                              MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
            dirty_lsc = false;
            dirty_ro_l1 = false;
            out_result->blit_ops++;
            break;
        }

        case NM_CMD_BLIT_GENERATE_MIPMAPS: {
            drain_pending_frag(&b, &pfrag, false);
            if (cmd.payload_bytes < sizeof(NmMipmapGenPayload)) {
                rc = FAIL_AT(NM_EMIT_ERR_BOUNDS_OVERFLOW, ci, cmd.opcode);
                goto done;
            }
            NmMipmapGenPayload mp;
            memcpy(&mp, pay, sizeof(mp));
            if (mp.layout == NM_LAYOUT_UBWC_4 || mp.layout == NM_LAYOUT_TILED_6_3) {
                NmMaliImageMipLayout img_lay;
                NmEmitStatus lst = nm_mali_v11_compute_image_mip_layout(
                    mp.width0, mp.height0, mp.pixel_format, mp.mip_levels,
                    mp.array_layers ? mp.array_layers : 1u, mp.layout, &img_lay);
                if (lst != NM_EMIT_OK) {
                    rc = FAIL_AT(lst, ci, cmd.opcode);
                    goto done;
                }
                if (mp.total_size_bytes > 0ull && img_lay.total_bo_bytes > mp.total_size_bytes) {
                    rc = FAIL_AT(NM_EMIT_ERR_BOUNDS_OVERFLOW, ci, cmd.opcode);
                    goto done;
                }
                if (dirty_lsc || dirty_ro_l1) {
                    cs_wait_slot(&b, NM_SB_ITER);
                    emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE,
                                      dirty_lsc ? MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE
                                                : MALI_CS_FLUSH_MODE_NONE,
                                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
                    dirty_lsc = false;
                    dirty_ro_l1 = false;
                }
                uint32_t mg_ts0 = emit_prof_store(pt, &b, MALI_CS_STATE_CYCLE_COUNT);
                for (uint32_t lv = 1u; lv < mp.mip_levels; ++lv) {
                    uint32_t sw = (mp.width0 >> (lv - 1u)) ? (mp.width0 >> (lv - 1u)) : 1u;
                    uint32_t sh = (mp.height0 >> (lv - 1u)) ? (mp.height0 >> (lv - 1u)) : 1u;
                    uint32_t dw = (mp.width0 >> lv) ? (mp.width0 >> lv) : 1u;
                    uint32_t dh = (mp.height0 >> lv) ? (mp.height0 >> lv) : 1u;
                    if (!emit_tbdr_mipgen_step(ctx, &slab, &b, tib_rt_budget, tib_z_budget,
                                               mp.base_va + img_lay.level_offset[lv - 1u],
                                               mp.base_va + img_lay.level_offset[lv],
                                               sw, sh, dw, dh,
                                               img_lay.level_pitch[lv - 1u], img_lay.level_pitch[lv],
                                               mp.pixel_format, mp.layout)) {
                        rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                        goto done;
                    }
                }
                if (pt) {
                    uint32_t mg_ts1 = emit_prof_store(pt, &b, MALI_CS_STATE_CYCLE_COUNT);
                    pt->total_ops++;
                    if (pt->op_count < NM_MALI_PROF_MAX_OPS) {
                        NmMaliProfOp *op = &pt->ops[pt->op_count++];
                        memset(op, 0, sizeof(*op));
                        op->kind = 3u;
                        op->width = (uint16_t)mp.width0;
                        op->height = (uint16_t)mp.height0;
                        op->bbox_w = (uint16_t)mp.mip_levels;
                        op->bbox_h = 1u;
                        op->fmt = mp.pixel_format;
                        op->layout = (uint8_t)((mp.layout & 3u) | ((mp.layout & 3u) << 2));
                        op->ts_idx_start = mg_ts0;
                        op->ts_idx_mid = mg_ts0;
                        op->ts_idx_end = mg_ts1;
                    }
                }
                dirty_tbdr_for_lsc = true;
                out_result->blit_ops++;
                break;
            }
            if (dirty_tbdr_for_lsc) {
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE, MALI_CS_OTHER_FLUSH_MODE_NONE);
                dirty_tbdr_for_lsc = false;
            }
            NmMaliLinearMipLayout lay;
            if (nm_mali_v11_compute_linear_mip_layout_ex(
                    mp.width0, mp.height0, mp.pixel_format, mp.mip_levels,
                    mp.array_layers ? mp.array_layers : 1u, mp.pitch0, &lay) != NM_EMIT_OK) {
                break;
            }
            uint32_t layers = mp.array_layers ? mp.array_layers : 1u;
            uint64_t layer_stride = mp.layer_size_bytes ? mp.layer_size_bytes : lay.layer_size_bytes;
            for (uint32_t la = 0u; la < layers; ++la) {
                uint64_t la_base = mp.base_va + (uint64_t)la * layer_stride;
                for (uint32_t lv = 1u; lv < mp.mip_levels; ++lv) {
                    uint32_t sw = (mp.width0 >> (lv - 1u)) ? (mp.width0 >> (lv - 1u)) : 1u;
                    uint32_t sh = (mp.height0 >> (lv - 1u)) ? (mp.height0 >> (lv - 1u)) : 1u;
                    uint32_t dw = (mp.width0 >> lv) ? (mp.width0 >> lv) : 1u;
                    uint32_t dh = (mp.height0 >> lv) ? (mp.height0 >> lv) : 1u;
                    struct {
                        uint64_t src_va, dst_va;
                        uint32_t sw, sh, dw, dh, sp, dp;
                    } fau = {
                        la_base + lay.level_offset[lv - 1u],
                        la_base + lay.level_offset[lv],
                        sw, sh, dw, dh, lay.level_pitch[lv - 1u], lay.level_pitch[lv]
                    };
                    uint32_t wg[3] = { (dw + 7u) / 8u, (dh + 7u) / 8u, 1u };
                    if (!emit_builtin_blit_cs(ctx, &slab, &b, &ctx->blit_mipgen_rgba8,
                                              &fau, sizeof(fau), wg)) {
                        rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                        goto done;
                    }
                    emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
                }
            }
            out_result->blit_ops++;
            break;
        }

        case NM_CMD_BEGIN_PASS: {
            if (rp.active || cmd.payload_bytes < sizeof(NmRenderPassBeginPayload)) {
                rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode);
                goto done;
            }
            if (dirty_lsc || dirty_ro_l1 || (cmd.inline_args[2] & 1ull) != 0ull) {
                drain_pending_frag(&b, &pfrag, false);
            }
            if (dirty_lsc || dirty_ro_l1) {
                cs_wait_slot(&b, NM_SB_ITER);
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE,
                                  dirty_lsc ? MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE
                                            : MALI_CS_FLUSH_MODE_NONE,
                                  MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
                dirty_lsc = false;
                dirty_ro_l1 = false;
            }
            memset(&rp, 0, sizeof(rp));
            rp.active = true;
            rp.pass_id = (uint32_t)cmd.inline_args[0];
            rp.self_feedback = (cmd.inline_args[2] & 1ull) != 0ull;
            rp.prof_ts_start = emit_prof_store(pt, &b, MALI_CS_STATE_CYCLE_COUNT);
            memcpy(&rp.begin, pay, sizeof(rp.begin));

            /* Parse optional trailing MSAA resolve attachment descriptors */
            size_t tail_off = sizeof(NmRenderPassBeginPayload);
            for (uint32_t i = 0u; i < rp.begin.color_count && i < 8u; ++i) {
                if ((rp.begin.colors[i].flags & NM_ATT_FLAG_HAS_RESOLVE_TARGET) &&
                    tail_off + sizeof(NmRenderPassAttachmentDesc) <= cmd.payload_bytes) {
                    memcpy(&rp.resolve_atts[i], pay + tail_off, sizeof(NmRenderPassAttachmentDesc));
                    rp.has_resolve[i] = true;
                    tail_off += sizeof(NmRenderPassAttachmentDesc);
                }
            }

            /* Setup pan_fb_layout / load / store */
            uint32_t w = rp.begin.render_width ? rp.begin.render_width : 1u;
            uint32_t h = rp.begin.render_height ? rp.begin.render_height : 1u;
            uint32_t samples = rp.begin.sample_count ? rp.begin.sample_count : 1u;

            rp.fb_layout.width_px = w;
            rp.fb_layout.height_px = h;
            rp.fb_layout.render_area_px = pan_fb_bbox_from_xywh(0u, 0u, w, h);
            rp.fb_layout.tiling_area_px = rp.fb_layout.render_area_px;
            rp.fb_layout.sample_count = (uint8_t)samples;
            rp.fb_layout.rt_count = (uint8_t)(rp.begin.color_count ? rp.begin.color_count : 1u);
            rp.fb_layout.tile_rt_budget_B = tib_rt_budget;
            rp.fb_layout.tile_z_budget_B = tib_z_budget;

            for (uint32_t i = 0u; i < rp.begin.color_count && i < 8u; ++i) {
                const NmRenderPassAttachmentDesc *c = &rp.begin.colors[i];
                enum pipe_format pf = nm_mali_pixel_format_to_pipe(c->pixel_format);
                rp.fb_layout.rt_formats[i] = pf;
                if (pf == PIPE_FORMAT_NONE || c->va == 0ull) continue;

                uint32_t sc = c->sample_count ? c->sample_count : samples;
                bool needs_color_ddr =
                    (c->load_action == NM_LOAD_ACTION_LOAD ||
                     c->store_action == NM_STORE_ACTION_STORE ||
                     c->store_action == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE);
                if (needs_color_ddr &&
                    !nm_mali_init_rt_image(c->va, c->width ? c->width : w, c->height ? c->height : h,
                                           c->stride_bytes, c->array_pitch_bytes,
                                           c->pixel_format, c->layout, sc, false, &rp.color_imgs[i])) {
                    rc = FAIL_AT(NM_EMIT_ERR_UNSUPPORTED_FEATURE, ci, cmd.opcode);
                    goto done;
                }

                if (c->load_action == NM_LOAD_ACTION_CLEAR) {
                    bool partial_rect = needs_color_ddr &&
                                        ((c->width > 0u && w < c->width) || (c->height > 0u && h < c->height));
                    rp.fb_load.rts[i].in_bounds_load = PAN_FB_LOAD_CLEAR;
                    rp.fb_load.rts[i].border_load = partial_rect ? PAN_FB_LOAD_IMAGE : PAN_FB_LOAD_CLEAR;
                    rp.fb_load.rts[i].always = true;
                    if (partial_rect) {
                        rp.fb_load.rts[i].msaa = PAN_FB_MSAA_COPY_ALL;
                        rp.fb_load.rts[i].iview = &rp.color_imgs[i].view;
                    }
                    pack_clear_color_for_format(c->pixel_format, c->clear_value, &rp.fb_load.rts[i].clear.color);
                } else if (c->load_action == NM_LOAD_ACTION_LOAD) {
                    rp.fb_load.rts[i].in_bounds_load = PAN_FB_LOAD_IMAGE;
                    rp.fb_load.rts[i].border_load = PAN_FB_LOAD_IMAGE;
                    rp.fb_load.rts[i].msaa = PAN_FB_MSAA_COPY_ALL;
                    rp.fb_load.rts[i].iview = &rp.color_imgs[i].view;
                }

                if (c->store_action == NM_STORE_ACTION_MULTISAMPLE_RESOLVE && rp.has_resolve[i]) {
                    const NmRenderPassAttachmentDesc *r = &rp.resolve_atts[i];
                    if (nm_mali_init_rt_image(r->va, r->width ? r->width : w, r->height ? r->height : h,
                                              r->stride_bytes, r->array_pitch_bytes,
                                              r->pixel_format, r->layout, 1u, false, &rp.resolve_imgs[i])) {
                        if (c->load_action == NM_LOAD_ACTION_LOAD) {
                            rp.fb_load.rts[i].always = true;
                        }
                        rp.fb_store.rts[i].store = true;
                        rp.fb_store.rts[i].always = (c->load_action == NM_LOAD_ACTION_CLEAR ||
                                                     c->load_action == NM_LOAD_ACTION_LOAD);
                        rp.fb_store.rts[i].msaa = PAN_FB_MSAA_COPY_AVERAGE;
                        rp.fb_store.rts[i].iview = &rp.resolve_imgs[i].view;
                    }
                } else if (c->store_action == NM_STORE_ACTION_STORE ||
                           c->store_action == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE) {
                    rp.fb_store.rts[i].store = true;
                    rp.fb_store.rts[i].always = (c->load_action == NM_LOAD_ACTION_CLEAR);
                    rp.fb_store.rts[i].msaa = PAN_FB_MSAA_COPY_ALL;
                    rp.fb_store.rts[i].iview = &rp.color_imgs[i].view;
                    if (c->store_action == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE && rp.has_resolve[i]) {
                        const NmRenderPassAttachmentDesc *r = &rp.resolve_atts[i];
                        if (nm_mali_init_rt_image(r->va, r->width ? r->width : w, r->height ? r->height : h,
                                                  r->stride_bytes, r->array_pitch_bytes,
                                                  r->pixel_format, r->layout, 1u, false, &rp.resolve_imgs[i])) {
                            rp.needs_post_resolve[i] = true;
                        }
                    }
                }
            }

            if (rp.begin.has_depth_stencil && rp.begin.depth_stencil.va != 0ull) {
                const NmRenderPassAttachmentDesc *ds = &rp.begin.depth_stencil;
                uint32_t dsc = ds->sample_count ? ds->sample_count : samples;
                bool is_s8_only = (ds->pixel_format == NM_FMT_STENCIL8);
                bool has_s = is_s8_only || (ds->pixel_format == NM_FMT_DEPTH32_FLOAT_STENCIL8);
                bool has_z = !is_s8_only;

                if (has_z) {
                    enum pipe_format zpf = nm_mali_pixel_format_to_pipe(ds->pixel_format);
                    rp.fb_layout.z_format = zpf;
                    nm_mali_init_rt_image(ds->va, ds->width ? ds->width : w, ds->height ? ds->height : h,
                                          ds->stride_bytes, ds->array_pitch_bytes,
                                          ds->pixel_format, NM_LAYOUT_LINEAR, dsc, false, &rp.depth_img);
                    if (ds->load_action == NM_LOAD_ACTION_CLEAR) {
                        rp.fb_load.z.in_bounds_load = PAN_FB_LOAD_CLEAR;
                        rp.fb_load.z.border_load = PAN_FB_LOAD_CLEAR;
                        rp.fb_load.z.always = true;
                        memcpy(&rp.fb_load.z.clear.depth, &ds->clear_value[0], sizeof(float));
                    } else if (ds->load_action == NM_LOAD_ACTION_LOAD) {
                        rp.fb_load.z.in_bounds_load = PAN_FB_LOAD_IMAGE;
                        rp.fb_load.z.border_load = PAN_FB_LOAD_IMAGE;
                        rp.fb_load.z.msaa = PAN_FB_MSAA_COPY_ALL;
                        rp.fb_load.z.iview = &rp.depth_img.view;
                    }
                    if (ds->store_action == NM_STORE_ACTION_STORE) {
                        rp.fb_store.zs.store = true;
                        rp.fb_store.zs.always = (ds->load_action == NM_LOAD_ACTION_CLEAR);
                        rp.fb_store.zs.msaa = PAN_FB_MSAA_COPY_ALL;
                        rp.fb_store.zs.iview = &rp.depth_img.view;
                    }
                }
                if (has_s) {
                    rp.fb_layout.s_format = PIPE_FORMAT_S8_UINT;
                    nm_mali_init_rt_image(ds->va, ds->width ? ds->width : w, ds->height ? ds->height : h,
                                          ds->stride_bytes, ds->array_pitch_bytes,
                                          ds->pixel_format, NM_LAYOUT_LINEAR, dsc, !is_s8_only, &rp.stencil_img);
                    uint32_t sload = (ds->flags & NM_ATT_FLAG_HAS_STENCIL_ACTIONS)
                                         ? ((ds->flags >> NM_ATT_FLAG_STENCIL_LOAD_SHIFT) & NM_ATT_FLAG_STENCIL_LOAD_MASK)
                                         : ds->load_action;
                    uint32_t sstore = (ds->flags & NM_ATT_FLAG_HAS_STENCIL_ACTIONS)
                                          ? ((ds->flags >> NM_ATT_FLAG_STENCIL_STORE_SHIFT) & NM_ATT_FLAG_STENCIL_STORE_MASK)
                                          : ds->store_action;
                    if (sload == NM_LOAD_ACTION_CLEAR) {
                        rp.fb_load.s.in_bounds_load = PAN_FB_LOAD_CLEAR;
                        rp.fb_load.s.border_load = PAN_FB_LOAD_CLEAR;
                        rp.fb_load.s.always = true;
                        rp.fb_load.s.clear.stencil = (uint8_t)(rp.begin.stencil_clear_value & 0xFFu);
                    } else if (sload == NM_LOAD_ACTION_LOAD) {
                        rp.fb_load.s.in_bounds_load = PAN_FB_LOAD_IMAGE;
                        rp.fb_load.s.border_load = PAN_FB_LOAD_IMAGE;
                        rp.fb_load.s.msaa = PAN_FB_MSAA_COPY_ALL;
                        rp.fb_load.s.iview = &rp.stencil_img.view;
                    }
                    if (sstore == NM_STORE_ACTION_STORE) {
                        rp.fb_store.s.store = true;
                        rp.fb_store.s.always = (sload == NM_LOAD_ACTION_CLEAR);
                        rp.fb_store.s.msaa = PAN_FB_MSAA_COPY_ALL;
                        rp.fb_store.s.iview = &rp.stencil_img.view;
                    }
                }
            }

            GENX(pan_select_fb_tile_size)(&rp.fb_layout);
            GENX(pan_align_fb_tiling_area)(&rp.fb_layout, &rp.fb_store);

            /* Allocate & pack 128B MALI_TILER_CONTEXT in slab */
            struct pan_ptr td_mem = slab_alloc_aligned(&slab, pan_size(TILER_CONTEXT), 64u);
            if (!td_mem.cpu) { rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode); goto done; }
            rp.tiler_ctx_gpu = td_mem.gpu;

            uint32_t hier_mask = GENX(pan_select_tiler_hierarchy_mask)(
                rp.fb_layout.width_px, rp.fb_layout.height_px,
                max_tiler_levels, rp.fb_layout.tile_size_px,
                ctx->tiler_chunk_size - 64u);
            pan_cast_and_pack(td_mem.cpu, TILER_CONTEXT, cfg) {
                cfg.hierarchy_mask = hier_mask;
                cfg.fb_width = rp.fb_layout.width_px;
                cfg.fb_height = rp.fb_layout.height_px;
                cfg.sample_pattern = pan_sample_pattern(rp.fb_layout.sample_count);
                cfg.first_provoking_vertex = true;
                cfg.layer_count = 1u;
                cfg.layer_offset = 0;
                cfg.heap = ctx->static_bo_gpu_va + NM_STATIC_OFF_TILER_HEAP_DESC;
                cfg.geometry_buffer_size = NM_STATIC_GEOM_BUF_BYTES;
                cfg.geometry_buffer = ctx->static_bo_gpu_va + NM_STATIC_OFF_GEOM_BUF;
            }
            break;
        }

        case NM_CMD_BIND_RENDER_PIPELINE: {
            if (!rp.active || cmd.payload_bytes < sizeof(NmRenderPipelinePayload)) {
                rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode);
                goto done;
            }
            memcpy(&rp.pso, pay, sizeof(rp.pso));
            rp.has_mrt_ext = false;
            rp.has_ext2 = false;
            size_t off = sizeof(NmRenderPipelinePayload);
            if (cmd.payload_bytes >= off + sizeof(NmRenderPipelineMrtExtPayload)) {
                memcpy(&rp.mrt_ext, pay + off, sizeof(rp.mrt_ext));
                rp.has_mrt_ext = true;
                off += sizeof(NmRenderPipelineMrtExtPayload);
                if (cmd.payload_bytes >= off + sizeof(NmRenderPipelineLinkageExtPayload)) {
                    off += sizeof(NmRenderPipelineLinkageExtPayload);
                    if (cmd.payload_bytes >= off + sizeof(NmRenderPipelineExt2Payload)) {
                        memcpy(&rp.ext2, pay + off, sizeof(rp.ext2));
                        rp.has_ext2 = true;
                    }
                }
            }

            uint64_t vs_va = cmd.inline_args[0] ? cmd.inline_args[0] : rp.pso.vs_va;
            uint64_t fs_va = cmd.inline_args[1] ? cmd.inline_args[1] : rp.pso.fs_va;
            rp.has_vs = lookup_shader(ctx, vs_va, &rp.vs_entry);
            rp.has_fs = (fs_va != 0ull) ? lookup_shader(ctx, fs_va, &rp.fs_entry) : false;
            if (!rp.has_vs) {
                rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode);
                goto done;
            }
            rp.cull_mode = rp.pso.cull_mode;
            rp.front_facing_cw = (rp.pso.front_facing_cw != 0u);
            rp.has_pipeline = true;
            break;
        }

        case NM_CMD_SET_VIEWPORT_SCISSOR: {
            if (!rp.active || cmd.payload_bytes < sizeof(NmViewportScissorPayload)) {
                rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode);
                goto done;
            }
            memcpy(&rp.vp, pay, sizeof(rp.vp));
            rp.has_vp = true;
            break;
        }

        case NM_CMD_SET_VERTEX_BUFFERS: {
            if (!rp.active || cmd.payload_bytes < sizeof(NmVertexInputPayload)) {
                rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode);
                goto done;
            }
            memcpy(&rp.vtx, pay, sizeof(rp.vtx));
            rp.has_vtx = true;
            break;
        }

        case NM_CMD_SET_DEPTH_STENCIL_STATE: {
            if (!rp.active || cmd.payload_bytes < sizeof(NmDepthStencilPayload)) {
                rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode);
                goto done;
            }
            memcpy(&rp.ds, pay, sizeof(rp.ds));
            rp.has_ds = true;
            break;
        }

        case NM_CMD_SET_DEPTH_BIAS: {
            if (!rp.active) { rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode); goto done; }
            uint32_t db_bits = (uint32_t)(cmd.inline_args[0] & 0xFFFFFFFFull);
            uint32_t ss_bits = (uint32_t)(cmd.inline_args[0] >> 32);
            uint32_t cl_bits = (uint32_t)(cmd.inline_args[1] & 0xFFFFFFFFull);
            uint32_t clip_clamp = (uint32_t)(cmd.inline_args[1] >> 32);
            uint32_t flags = (uint32_t)cmd.inline_args[2];
            memcpy(&rp.depth_bias_const, &db_bits, 4u);
            memcpy(&rp.depth_bias_slope, &ss_bits, 4u);
            memcpy(&rp.depth_bias_clamp, &cl_bits, 4u);
            rp.depth_bias_enable = (flags & NM_DEPTH_BIAS_FLAG_POLY_OFFSET_EN) != 0u;
            if (flags & NM_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE) {
                rp.depth_clip_clamp = (clip_clamp != 0u);
            }
            if (flags & NM_DEPTH_BIAS_FLAG_HAS_CULL_STATE) {
                rp.cull_mode = (flags >> NM_DEPTH_BIAS_CULL_SHIFT) & NM_DEPTH_BIAS_CULL_MASK;
                rp.front_facing_cw = (flags & NM_DEPTH_BIAS_FLAG_FRONT_CW) != 0u;
            }
            break;
        }

        case NM_CMD_SET_BLEND_COLOR: {
            uint32_t b0 = (uint32_t)(cmd.inline_args[0] & 0xFFFFFFFFull);
            uint32_t b1 = (uint32_t)(cmd.inline_args[0] >> 32);
            uint32_t b2 = (uint32_t)(cmd.inline_args[1] & 0xFFFFFFFFull);
            uint32_t b3 = (uint32_t)(cmd.inline_args[1] >> 32);
            memcpy(&rp.blend_color[0], &b0, 4u);
            memcpy(&rp.blend_color[1], &b1, 4u);
            memcpy(&rp.blend_color[2], &b2, 4u);
            memcpy(&rp.blend_color[3], &b3, 4u);
            break;
        }

        case NM_CMD_SET_GRAPHICS_BINDLESS: {
            uint32_t slot = (uint32_t)cmd.inline_args[0];
            if (slot < 4u) rp.bl_va[slot] = cmd.inline_args[1];
            break;
        }

        case NM_CMD_DRAW_PRIMITIVES: {
            if (!rp.active) { rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode); goto done; }
            uint32_t prim = (uint32_t)cmd.inline_args[0];
            uint32_t vstart = (uint32_t)(cmd.inline_args[1] & 0xFFFFFFFFull);
            uint32_t vcount = (uint32_t)(cmd.inline_args[1] >> 32);
            uint32_t icount = (uint32_t)(cmd.inline_args[2] & 0xFFFFFFFFull);
            uint32_t binst = (uint32_t)(cmd.inline_args[2] >> 32);
            if (!emit_draw_call(ctx, &slab, &b, &rp, &pfrag, prim, false, 0ull, 0u, 0ull,
                                vcount, icount, vstart, binst, false, 0ull, 0u, 0u)) {
                rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                goto done;
            }
            out_result->draw_calls++;
            break;
        }

        case NM_CMD_DRAW_INDEXED_PRIMITIVES: {
            if (!rp.active) { rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode); goto done; }
            uint64_t idx_va = cmd.inline_args[0];
            uint32_t prim = (uint32_t)(cmd.inline_args[1] & 0xFFFFFFFFull);
            uint32_t idx_type = (uint32_t)(cmd.inline_args[1] >> 32);
            uint32_t idx_cnt = (uint32_t)(cmd.inline_args[2] & 0xFFFFFFFFull);
            uint32_t inst_cnt = (uint32_t)(cmd.inline_args[2] >> 32);
            uint32_t vtx_off = (uint32_t)(cmd.inline_args[3] & 0xFFFFFFFFull);
            uint32_t binst = (uint32_t)(cmd.inline_args[3] >> 32);
            uint64_t idx_bytes = cmd.inline_args[4];
            if (!emit_draw_call(ctx, &slab, &b, &rp, &pfrag, prim, true, idx_va, idx_type, idx_bytes,
                                idx_cnt, inst_cnt, vtx_off, binst, false, 0ull, 0u, 0u)) {
                rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                goto done;
            }
            out_result->draw_calls++;
            break;
        }

        case NM_CMD_DRAW_PRIMITIVES_INDIRECT: {
            if (!rp.active) { rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode); goto done; }
            uint64_t ind_va = cmd.inline_args[0];
            uint32_t prim = (uint32_t)(cmd.inline_args[1] & 0xFFFFFFFFull);
            uint32_t dcnt = (uint32_t)(cmd.inline_args[1] >> 32);
            uint32_t stride = (uint32_t)cmd.inline_args[2];
            if (!emit_draw_call(ctx, &slab, &b, &rp, &pfrag, prim, false, 0ull, 0u, 0ull,
                                0u, 0u, 0u, 0u, true, ind_va, dcnt, stride)) {
                rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                goto done;
            }
            out_result->draw_calls++;
            break;
        }

        case NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT: {
            if (!rp.active) { rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode); goto done; }
            uint64_t idx_va = cmd.inline_args[0];
            uint64_t ind_va = cmd.inline_args[1];
            uint32_t prim = (uint32_t)(cmd.inline_args[2] & 0xFFFFFFFFull);
            uint32_t idx_type = (uint32_t)(cmd.inline_args[2] >> 32);
            uint32_t max_idx = (uint32_t)(cmd.inline_args[3] & 0xFFFFFFFFull);
            uint32_t dcnt = (uint32_t)(cmd.inline_args[3] >> 32);
            uint32_t stride = (uint32_t)cmd.inline_args[4];
            uint64_t idx_bytes = (uint64_t)max_idx * ((idx_type == NM_INDEX_TYPE_UINT16) ? 2ull : 4ull);
            if (!emit_draw_call(ctx, &slab, &b, &rp, &pfrag, prim, true, idx_va, idx_type, idx_bytes,
                                0u, 0u, 0u, 0u, true, ind_va, dcnt, stride)) {
                rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                goto done;
            }
            out_result->draw_calls++;
            break;
        }

        case NM_CMD_END_PASS: {
            if (!rp.active) { rc = FAIL_AT(NM_EMIT_ERR_INVALID_ARGUMENT, ci, cmd.opcode); goto done; }
            if (dirty_lsc) rp.wrote_storage = true;
            /* Upstream TBDR optimization (Mali/PanVK/AGX): coalesce consecutive render passes
             * targeting identical attachments (prev STORE -> next LOAD+STORE, no self-feedback,
             * no storage writes, no MSAA resolve) into ONE on-chip tile-buffer pass, saving
             * redundant 21.6 MiB DDR pre-frame load + writeback roundtrips in CoreAnimation & B5! */
            if (!rp.self_feedback && !rp.wrote_storage && !dirty_lsc && !dirty_ro_l1 &&
                rp.draw_count_in_pass < 512u && rp.begin.color_count >= 1u && rp.begin.color_count <= 4u) {
                bool no_res = true;
                for (uint32_t ri = 0u; ri < rp.begin.color_count; ++ri) {
                    if (rp.has_resolve[ri] || rp.needs_post_resolve[ri] ||
                        rp.begin.colors[ri].store_action != NM_STORE_ACTION_STORE) {
                        no_res = false;
                        break;
                    }
                }
                if (no_res) {
                    uint32_t nci = ci + 1u;
                    while (nci < hdr.command_count) {
                        NmCommandRecord peek;
                        memcpy(&peek, batch_bytes + hdr.commands_offset + (size_t)nci * sizeof(peek), sizeof(peek));
                        if (peek.opcode == NM_CMD_NOP || peek.opcode == NM_CMD_BARRIER) {
                            ++nci;
                            continue;
                        }
                        if (peek.opcode == NM_CMD_BEGIN_PASS &&
                            (peek.inline_args[2] & 1ull) == 0ull &&
                            peek.payload_bytes == sizeof(NmRenderPassBeginPayload)) {
                            NmRenderPassBeginPayload nb;
                            memcpy(&nb, batch_bytes + hdr.payload_offset + peek.payload_offset, sizeof(nb));
                            bool match = (nb.render_width == rp.begin.render_width &&
                                          nb.render_height == rp.begin.render_height &&
                                          nb.sample_count == rp.begin.sample_count &&
                                          nb.color_count == rp.begin.color_count &&
                                          nb.has_depth_stencil == rp.begin.has_depth_stencil);
                            for (uint32_t ri = 0u; match && ri < rp.begin.color_count; ++ri) {
                                const NmRenderPassAttachmentDesc *a = &rp.begin.colors[ri];
                                const NmRenderPassAttachmentDesc *b_att = &nb.colors[ri];
                                if (a->va == 0ull || a->va != b_att->va ||
                                    a->width != b_att->width || a->height != b_att->height ||
                                    a->stride_bytes != b_att->stride_bytes ||
                                    a->array_pitch_bytes != b_att->array_pitch_bytes ||
                                    a->pixel_format != b_att->pixel_format ||
                                    a->layout != b_att->layout ||
                                    a->sample_count != b_att->sample_count ||
                                    (b_att->flags & NM_ATT_FLAG_HAS_RESOLVE_TARGET) != 0u ||
                                    b_att->load_action != NM_LOAD_ACTION_LOAD ||
                                    b_att->store_action != NM_STORE_ACTION_STORE) {
                                    match = false;
                                }
                            }
                            if (match && rp.begin.has_depth_stencil) {
                                const NmRenderPassAttachmentDesc *a = &rp.begin.depth_stencil;
                                const NmRenderPassAttachmentDesc *b_att = &nb.depth_stencil;
                                if (a->va != b_att->va || a->width != b_att->width || a->height != b_att->height ||
                                    a->stride_bytes != b_att->stride_bytes ||
                                    a->array_pitch_bytes != b_att->array_pitch_bytes ||
                                    a->pixel_format != b_att->pixel_format || a->layout != b_att->layout ||
                                    a->sample_count != b_att->sample_count || a->flags != b_att->flags) {
                                    match = false;
                                } else if (a->va != 0ull) {
                                    bool d_ok = (a->store_action == NM_STORE_ACTION_STORE &&
                                                 b_att->load_action == NM_LOAD_ACTION_LOAD &&
                                                 b_att->store_action == NM_STORE_ACTION_STORE);
                                    bool s_ok = true;
                                    if (a->flags & NM_ATT_FLAG_HAS_STENCIL_ACTIONS) {
                                        uint32_t ps = (a->flags >> NM_ATT_FLAG_STENCIL_STORE_SHIFT) & NM_ATT_FLAG_STENCIL_STORE_MASK;
                                        uint32_t nl = (b_att->flags >> NM_ATT_FLAG_STENCIL_LOAD_SHIFT) & NM_ATT_FLAG_STENCIL_LOAD_MASK;
                                        uint32_t ns = (b_att->flags >> NM_ATT_FLAG_STENCIL_STORE_SHIFT) & NM_ATT_FLAG_STENCIL_STORE_MASK;
                                        s_ok = (ps == NM_STORE_ACTION_STORE && nl == NM_LOAD_ACTION_LOAD && ns == NM_STORE_ACTION_STORE);
                                    }
                                    if (!d_ok || !s_ok) match = false;
                                }
                            }
                            if (match) {
                                /* Coalesce: keep active tiler/FB in on-chip tile SRAM, reset per-encoder dynamic state! */
                                rp.pass_id = (uint32_t)peek.inline_args[0];
                                rp.has_pipeline = false;
                                rp.has_mrt_ext = false;
                                rp.has_ext2 = false;
                                rp.has_vs = false;
                                rp.has_fs = false;
                                rp.has_vp = false;
                                rp.has_vtx = false;
                                rp.has_ds = false;
                                rp.depth_bias_const = 0.0f;
                                rp.depth_bias_slope = 0.0f;
                                rp.depth_bias_clamp = 0.0f;
                                rp.depth_bias_enable = false;
                                rp.depth_clip_clamp = false;
                                rp.cull_mode = 0u;
                                rp.front_facing_cw = false;
                                memset(rp.blend_color, 0, sizeof(rp.blend_color));
                                memset(rp.bl_va, 0, sizeof(rp.bl_va));
                                out_result->render_passes++;
                                ci = nci; /* loop ++ci advances to first command inside merged pass */
                                goto end_pass_coalesced;
                            }
                        }
                        break;
                    }
                }
            }
            bool any_post_resolve = false;
            for (uint32_t ri = 0u; ri < rp.begin.color_count && ri < 8u; ++ri) {
                if (rp.needs_post_resolve[ri] && rp.has_resolve[ri]) { any_post_resolve = true; break; }
            }
            if (!emit_render_pass_end(ctx, &slab, &b, &rp, &pfrag, !any_post_resolve)) {
                rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                goto done;
            }
            for (uint32_t ri = 0u; ri < rp.begin.color_count && ri < 8u; ++ri) {
                const NmRenderPassAttachmentDesc *c = &rp.begin.colors[ri];
                if (rp.needs_post_resolve[ri] && rp.has_resolve[ri]) {
                    const NmRenderPassAttachmentDesc *r = &rp.resolve_atts[ri];
                    uint32_t sc = c->sample_count ? c->sample_count : rp.fb_layout.sample_count;
                    if (!emit_tbdr_msaa_resolve(ctx, &slab, &b, tib_rt_budget, tib_z_budget,
                                                &rp.color_imgs[ri], &rp.resolve_imgs[ri],
                                                rp.fb_layout.width_px, rp.fb_layout.height_px,
                                                sc, r->pixel_format ? r->pixel_format : c->pixel_format)) {
                        rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
                        goto done;
                    }
                }
                if (c->va != 0ull && c->layout == NM_LAYOUT_UBWC_4 &&
                    (c->store_action == NM_STORE_ACTION_STORE ||
                     c->store_action == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE)) {
                    afbc_dirty_record_bbox(afbc_dirty, c->va, rp.fb_layout.tiling_area_px, false);
                }
                if (rp.has_resolve[ri] && rp.resolve_atts[ri].va != 0ull &&
                    rp.resolve_atts[ri].layout == NM_LAYOUT_UBWC_4 &&
                    (c->store_action == NM_STORE_ACTION_MULTISAMPLE_RESOLVE ||
                     c->store_action == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE)) {
                    afbc_dirty_record_bbox(afbc_dirty, rp.resolve_atts[ri].va, rp.fb_layout.tiling_area_px, false);
                }
            }
            dirty_tbdr_for_lsc = !rp.wrote_storage;
            rp.active = false;
            dirty_lsc = false;
            dirty_ro_l1 = false;
            out_result->render_passes++;
        end_pass_coalesced:
            break;
        }

        case NM_CMD_BARRIER: {
            if (!rp.active && (dirty_lsc || dirty_ro_l1 || (pfrag.active && pfrag.wrote_storage))) {
                drain_pending_frag(&b, &pfrag, false);
                cs_wait_slot(&b, NM_SB_ITER);
                if (dirty_lsc || dirty_ro_l1) {
                    emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE,
                                      dirty_lsc ? MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE
                                                : MALI_CS_FLUSH_MODE_NONE,
                                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
                    dirty_lsc = false;
                    dirty_ro_l1 = false;
                }
            }
            break;
        }

        case NM_CMD_WRITE_TIMESTAMP: {
            uint64_t dst_va = cmd.inline_args[0];
            if (dst_va != 0ull) {
                struct cs_index addr = cs_reg64(&b, NM_REG_SCRATCH_BASE);
                drain_pending_frag(&b, &pfrag, false);
                cs_wait_slot(&b, NM_SB_ITER);
                cs_move64_to(&b, addr, dst_va);
                cs_store_state(&b, addr, 0, MALI_CS_STATE_TIMESTAMP, cs_now());
            }
            break;
        }

        case NM_CMD_SIGNAL_FENCE: {
            uint64_t ev_va = cmd.inline_args[0];
            uint64_t val = cmd.inline_args[1];
            if (ev_va != 0ull) {
                struct cs_index addr = cs_reg64(&b, NM_REG_SCRATCH_BASE);
                struct cs_index vreg = cs_reg64(&b, NM_REG_SCRATCH_BASE + 2u);
                drain_pending_frag(&b, &pfrag, true);
                cs_wait_slot(&b, NM_SB_ITER);
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                                  MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
                cs_move64_to(&b, addr, ev_va);
                cs_move64_to(&b, vreg, val);
                cs_sync64_set(&b, true, MALI_CS_SYNC_SCOPE_SYSTEM, vreg, addr, cs_now());
            }
            break;
        }

        case NM_CMD_WAIT_FENCE: {
            uint64_t ev_va = cmd.inline_args[0];
            uint64_t val = cmd.inline_args[1];
            uint64_t gpu_poll = cmd.inline_args[2];
            drain_pending_frag(&b, &pfrag, false);
            if (ev_va != 0ull && gpu_poll != 0ull) {
                struct cs_index addr = cs_reg64(&b, NM_REG_SCRATCH_BASE);
                struct cs_index vreg = cs_reg64(&b, NM_REG_SCRATCH_BASE + 2u);
                cs_move64_to(&b, addr, ev_va);
                cs_move64_to(&b, vreg, val);
                cs_sync64_wait(&b, false, MALI_CS_CONDITION_GEQUAL, vreg, addr);
            } else if (!rp.active) {
                /* Cross-process already-signaled event wait kept inside the same batch:
                 * invalidate RO-L1/texture cache so subsequent passes see fresh IOSurface writes. */
                emit_flush_caches(&b, MALI_CS_FLUSH_MODE_NONE, MALI_CS_FLUSH_MODE_NONE,
                                  MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
            }
            break;
        }

        default:
            rc = FAIL_AT(NM_EMIT_ERR_INVALID_COMMAND_OPCODE, ci, cmd.opcode);
            goto done;
        }

        if (slab.overflow || !cs_is_valid(&b)) {
            rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, ci, cmd.opcode);
            goto done;
        }
    }

    if (rp.active) {
        /* Defensive auto-close if a batch omitted END_PASS */
        if (!emit_render_pass_end(ctx, &slab, &b, &rp, &pfrag, false)) {
            rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, hdr.command_count, NM_CMD_END_PASS);
            goto done;
        }
        out_result->render_passes++;
    }

    /* Batch Epilogue: drain any pipelined Fragment (skipping its redundant OTHER=INV since
     * epilogue immediately executes full L2 CLEAN + LSC CLEAN_INV + OTHER INV!) + endpoint slot. */
    drain_pending_frag(&b, &pfrag, true);
    cs_wait_slot(&b, NM_SB_ITER);
    if (pt) {
        pt->ts_idx_cyc_end = emit_prof_store_at(pt, &b, 3u, MALI_CS_STATE_CYCLE_COUNT);
        pt->ts_idx_batch_end = emit_prof_store_at(pt, &b, 2u, MALI_CS_STATE_TIMESTAMP);
        cs_wait_slot(&b, NM_SB_LS);
    }
    emit_flush_caches(&b, MALI_CS_FLUSH_MODE_CLEAN, MALI_CS_FLUSH_MODE_CLEAN_AND_INVALIDATE,
                      MALI_CS_OTHER_FLUSH_MODE_INVALIDATE);
    cs_end(&b);

    if (slab.overflow || !cs_is_valid(&b)) {
        rc = FAIL_AT(NM_EMIT_ERR_OUT_OF_CAPACITY, hdr.command_count, 0u);
        goto done;
    }

    out_result->stream_gpu_va = cs_root_chunk_gpu_addr(&b);
    out_result->stream_size_bytes = cs_root_chunk_size(&b);
    out_result->slab_used_bytes = (uint32_t)align_up_sz(slab.cursor, 64u);

done:
    if (slab.required_tls_bytes > 0ull) {
        out_result->required_tls_bytes = slab.required_tls_bytes;
    }
    cs_builder_fini(&b);
    return rc;
}

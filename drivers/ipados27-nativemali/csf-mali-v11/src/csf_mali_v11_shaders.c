/* SPDX-License-Identifier: MIT */
/* Built-in Mali-G615 Valhall v11 Blit compute shaders, Blend shader cache, and Pre-frame Load shader cache.
 * All shaders are compiled straight from NIR via Mesa Panfrost pan_shader_compile (zero Vulkan/LLVM). */
#define PAN_ARCH 11

#include <stdlib.h>
#include <string.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/pan_nir.h"
#include "util/u_dynarray.h"

#include "csf_mali_v11_ctx.h"

uint64_t nm_mali_ctx_upload_exec_locked(NmMaliV11Context *ctx, const void *code, size_t size) {
    if (!ctx || !code || size == 0u) return 0ull;
    uint64_t off = (ctx->static_bo_bump + 127ull) & ~127ull;
    uint64_t end = off + (uint64_t)size;
    if (end > ctx->static_bo_size) return 0ull;
    memcpy(ctx->static_bo_cpu + off, code, size);
    ctx->static_bo_bump = (end + 127ull) & ~127ull;
    return ctx->static_bo_gpu_va + off;
}

void nm_mali_pack_spd(uint32_t stage, uint64_t binary_va, uint32_t work_reg_count,
                      uint64_t preload, uint32_t ftz_mode, bool contains_barrier,
                      bool is_secondary_vs, struct mali_shader_program_packed *out) {
    pan_pack(out, SHADER_PROGRAM, cfg) {
        if (stage == NM_AIR_STAGE_VERTEX) {
            cfg.stage = MALI_SHADER_STAGE_VERTEX;
            cfg.vertex_warp_limit = is_secondary_vs ? MALI_WARP_LIMIT_FULL : MALI_WARP_LIMIT_HALF;
        } else if (stage == NM_AIR_STAGE_FRAGMENT) {
            cfg.stage = MALI_SHADER_STAGE_FRAGMENT;
            cfg.fragment_coverage_bitmask_type = MALI_COVERAGE_BITMASK_TYPE_GL;
            cfg.requires_helper_threads = contains_barrier;
        } else {
            cfg.stage = MALI_SHADER_STAGE_COMPUTE;
        }
        cfg.register_allocation = pan_register_allocation(work_reg_count);
        cfg.binary = binary_va;
        cfg.preload.r48_r63 = (uint32_t)(preload >> 48);
        cfg.flush_to_zero_mode = (enum mali_flush_to_zero_mode)ftz_mode;
    }
}

static nir_def *load_fau(nir_builder *b, unsigned comps, unsigned bits, unsigned byte_off) {
    nir_def *d = nir_load_push_constant(b, comps, bits, nir_imm_int(b, (int)byte_off));
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(nir_def_instr(d));
    nir_intrinsic_set_base(intr, 0);
    nir_intrinsic_set_range(intr, 0);
    return d;
}

static bool compile_builtin_cs(NmMaliV11Context *ctx, nir_shader *nir,
                               uint32_t lx, uint32_t ly, uint32_t lz,
                               uint32_t fau_bytes, NmMaliBuiltinShader *out) {
    nir->info.workgroup_size[0] = (uint16_t)lx;
    nir->info.workgroup_size[1] = (uint16_t)ly;
    nir->info.workgroup_size[2] = (uint16_t)lz;
    nir->info.workgroup_size_variable = false;
    nir->num_uniforms = fau_bytes;
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    struct pan_compile_inputs inputs;
    memset(&inputs, 0, sizeof(inputs));
    inputs.gpu_id = ctx->gpu_id;
    inputs.gpu_variant = ctx->gpu_variant;
    inputs.is_blit = true;

    struct pan_shader_info info;
    memset(&info, 0, sizeof(info));
    struct util_dynarray binary;
    util_dynarray_init(&binary, NULL);

    pan_preprocess_nir(nir, ctx->gpu_id);
    pan_postprocess_nir(nir, &inputs, &info);
    pan_shader_compile(nir, &inputs, &binary, &info);
    ralloc_free(nir);

    if (binary.size == 0) {
        util_dynarray_fini(&binary);
        return false;
    }

    uint64_t code_va = nm_mali_ctx_upload_exec_locked(ctx, binary.data, binary.size);
    uint32_t code_sz = (uint32_t)binary.size;
    util_dynarray_fini(&binary);
    if (code_va == 0ull) return false;

    memset(out, 0, sizeof(*out));
    out->code_va = code_va;
    out->code_bytes = code_sz;
    out->local_size[0] = lx;
    out->local_size[1] = ly;
    out->local_size[2] = lz;
    out->fau_count = (fau_bytes + 7u) / 8u;
    if (info.push.count > 0 && ((info.push.count + 1u) / 2u) > out->fau_count) {
        out->fau_count = (info.push.count + 1u) / 2u;
    }
    out->tls_size = info.tls_size;
    out->wls_size = info.wls_size;
    nm_mali_pack_spd(NM_AIR_STAGE_COMPUTE, code_va, info.work_reg_count,
                     info.preload, MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS,
                     info.contains_barrier, false, &out->spd);
    out->valid = true;
    return true;
}

/* 1. blit_fill_u32: FAU = { u64 dst_va (0), u32 count_u32 (8), u32 fill_dword (12) } = 16B */
static bool build_blit_fill_u32(NmMaliV11Context *ctx) {
    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "nm_blit_fill_u32");

    nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
    nir_def *dst_va = load_fau(&b, 1, 64, 0);
    nir_def *count = load_fau(&b, 1, 32, 8);
    nir_def *val = load_fau(&b, 1, 32, 12);

    nir_push_if(&b, nir_ult(&b, gid, count));
    nir_def *off = nir_ishl_imm(&b, nir_u2u64(&b, gid), 2);
    nir_build_store_global(&b, val, nir_iadd(&b, dst_va, off), .align_mul = 4);
    nir_pop_if(&b, NULL);

    return compile_builtin_cs(ctx, b.shader, 64, 1, 1, 16, &ctx->blit_fill_u32);
}

/* 2. blit_copy_u32: FAU = { u64 src_va (0), u64 dst_va (8), u32 count_u32 (16), u32 pad (20) } = 24B */
static bool build_blit_copy_u32(NmMaliV11Context *ctx) {
    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "nm_blit_copy_u32");

    nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
    nir_def *src_va = load_fau(&b, 1, 64, 0);
    nir_def *dst_va = load_fau(&b, 1, 64, 8);
    nir_def *count = load_fau(&b, 1, 32, 16);

    nir_push_if(&b, nir_ult(&b, gid, count));
    nir_def *off = nir_ishl_imm(&b, nir_u2u64(&b, gid), 2);
    nir_def *v = nir_build_load_global(&b, 1, 32, nir_iadd(&b, src_va, off), .align_mul = 4);
    nir_build_store_global(&b, v, nir_iadd(&b, dst_va, off), .align_mul = 4);
    nir_pop_if(&b, NULL);

    return compile_builtin_cs(ctx, b.shader, 64, 1, 1, 24, &ctx->blit_copy_u32);
}

/* 3. blit_copy_u8: FAU = { u64 src_va (0), u64 dst_va (8), u32 count_u8 (16), u32 pad (20) } = 24B */
static bool build_blit_copy_u8(NmMaliV11Context *ctx) {
    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "nm_blit_copy_u8");

    nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
    nir_def *src_va = load_fau(&b, 1, 64, 0);
    nir_def *dst_va = load_fau(&b, 1, 64, 8);
    nir_def *count = load_fau(&b, 1, 32, 16);

    nir_push_if(&b, nir_ult(&b, gid, count));
    nir_def *off = nir_u2u64(&b, gid);
    nir_def *v = nir_build_load_global(&b, 1, 8, nir_iadd(&b, src_va, off), .align_mul = 1);
    nir_build_store_global(&b, v, nir_iadd(&b, dst_va, off), .align_mul = 1);
    nir_pop_if(&b, NULL);

    return compile_builtin_cs(ctx, b.shader, 64, 1, 1, 24, &ctx->blit_copy_u8);
}

/* 4. blit_rect_copy_u32:
 *    FAU = { u64 src_va (0), u64 dst_va (8), u32 width_u32 (16), u32 height (20),
 *            u32 src_pitch (24), u32 dst_pitch (28) } = 32B */
static bool build_blit_rect_copy_u32(NmMaliV11Context *ctx) {
    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "nm_blit_rect_u32");

    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *x = nir_channel(&b, gid, 0);
    nir_def *y = nir_channel(&b, gid, 1);

    nir_def *src_va = load_fau(&b, 1, 64, 0);
    nir_def *dst_va = load_fau(&b, 1, 64, 8);
    nir_def *w = load_fau(&b, 1, 32, 16);
    nir_def *h = load_fau(&b, 1, 32, 20);
    nir_def *src_pitch = load_fau(&b, 1, 32, 24);
    nir_def *dst_pitch = load_fau(&b, 1, 32, 28);

    nir_push_if(&b, nir_iand(&b, nir_ult(&b, x, w), nir_ult(&b, y, h)));
    nir_def *x_off = nir_ishl_imm(&b, nir_u2u64(&b, x), 2);
    nir_def *s_off = nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, y), nir_u2u64(&b, src_pitch)), x_off);
    nir_def *d_off = nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, y), nir_u2u64(&b, dst_pitch)), x_off);
    nir_def *v = nir_build_load_global(&b, 1, 32, nir_iadd(&b, src_va, s_off), .align_mul = 4);
    nir_build_store_global(&b, v, nir_iadd(&b, dst_va, d_off), .align_mul = 4);
    nir_pop_if(&b, NULL);

    return compile_builtin_cs(ctx, b.shader, 8, 8, 1, 32, &ctx->blit_rect_copy_u32);
}

/* 5. blit_rect_copy_u8:
 *    FAU = { u64 src_va (0), u64 dst_va (8), u32 row_bytes (16), u32 height (20),
 *            u32 src_pitch (24), u32 dst_pitch (28) } = 32B */
static bool build_blit_rect_copy_u8(NmMaliV11Context *ctx) {
    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "nm_blit_rect_u8");

    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *x = nir_channel(&b, gid, 0);
    nir_def *y = nir_channel(&b, gid, 1);

    nir_def *src_va = load_fau(&b, 1, 64, 0);
    nir_def *dst_va = load_fau(&b, 1, 64, 8);
    nir_def *row_b = load_fau(&b, 1, 32, 16);
    nir_def *h = load_fau(&b, 1, 32, 20);
    nir_def *src_pitch = load_fau(&b, 1, 32, 24);
    nir_def *dst_pitch = load_fau(&b, 1, 32, 28);

    nir_push_if(&b, nir_iand(&b, nir_ult(&b, x, row_b), nir_ult(&b, y, h)));
    nir_def *x_off = nir_u2u64(&b, x);
    nir_def *s_off = nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, y), nir_u2u64(&b, src_pitch)), x_off);
    nir_def *d_off = nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, y), nir_u2u64(&b, dst_pitch)), x_off);
    nir_def *v = nir_build_load_global(&b, 1, 8, nir_iadd(&b, src_va, s_off), .align_mul = 1);
    nir_build_store_global(&b, v, nir_iadd(&b, dst_va, d_off), .align_mul = 1);
    nir_pop_if(&b, NULL);

    return compile_builtin_cs(ctx, b.shader, 8, 8, 1, 32, &ctx->blit_rect_copy_u8);
}

/* 6. blit_clear_2d (supports bpp = 1, 2, 4, 8, 16 via packed 4x u32 pixel words):
 *    FAU = { u64 dst_va (0), u32 width (8), u32 height (12), u32 pitch (16), u32 bpp (20),
 *            u32 c0 (24), u32 c1 (28), u32 c2 (32), u32 c3 (36) } = 40B */
static bool build_blit_clear_2d(NmMaliV11Context *ctx) {
    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "nm_blit_clear_2d");

    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *x = nir_channel(&b, gid, 0);
    nir_def *y = nir_channel(&b, gid, 1);

    nir_def *dst_va = load_fau(&b, 1, 64, 0);
    nir_def *w = load_fau(&b, 1, 32, 8);
    nir_def *h = load_fau(&b, 1, 32, 12);
    nir_def *pitch = load_fau(&b, 1, 32, 16);
    nir_def *bpp = load_fau(&b, 1, 32, 20);
    nir_def *c0 = load_fau(&b, 1, 32, 24);
    nir_def *c1 = load_fau(&b, 1, 32, 28);
    nir_def *c2 = load_fau(&b, 1, 32, 32);
    nir_def *c3 = load_fau(&b, 1, 32, 36);

    nir_push_if(&b, nir_iand(&b, nir_ult(&b, x, w), nir_ult(&b, y, h)));
    nir_def *row = nir_imul(&b, nir_u2u64(&b, y), nir_u2u64(&b, pitch));
    nir_def *col = nir_imul(&b, nir_u2u64(&b, x), nir_u2u64(&b, bpp));
    nir_def *addr = nir_iadd(&b, dst_va, nir_iadd(&b, row, col));

    nir_push_if(&b, nir_ieq_imm(&b, bpp, 4));
        nir_build_store_global(&b, c0, addr, .align_mul = 4);
    nir_push_else(&b, NULL);
        nir_push_if(&b, nir_ieq_imm(&b, bpp, 8));
            nir_build_store_global(&b, nir_vec2(&b, c0, c1), addr, .align_mul = 4);
        nir_push_else(&b, NULL);
            nir_push_if(&b, nir_ieq_imm(&b, bpp, 16));
                nir_build_store_global(&b, nir_vec4(&b, c0, c1, c2, c3), addr, .align_mul = 4);
            nir_push_else(&b, NULL);
                nir_push_if(&b, nir_ieq_imm(&b, bpp, 2));
                    nir_build_store_global(&b, nir_u2u16(&b, c0), addr, .align_mul = 2);
                nir_push_else(&b, NULL);
                    nir_build_store_global(&b, nir_u2u8(&b, c0), addr, .align_mul = 1);
                nir_pop_if(&b, NULL);
            nir_pop_if(&b, NULL);
        nir_pop_if(&b, NULL);
    nir_pop_if(&b, NULL);
    nir_pop_if(&b, NULL);

    return compile_builtin_cs(ctx, b.shader, 8, 8, 1, 40, &ctx->blit_clear_2d);
}

/* 7. blit_mipgen_rgba8: 2x2 box filter for 4x8-bit RGBA8/BGRA8 textures.
 *    FAU = { u64 src_va (0), u64 dst_va (8), u32 src_w (16), u32 src_h (20),
 *            u32 dst_w (24), u32 dst_h (28), u32 src_pitch (32), u32 dst_pitch (36) } = 40B */
static bool build_blit_mipgen_rgba8(NmMaliV11Context *ctx) {
    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "nm_blit_mipgen_rgba8");

    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *dx = nir_channel(&b, gid, 0);
    nir_def *dy = nir_channel(&b, gid, 1);

    nir_def *src_va = load_fau(&b, 1, 64, 0);
    nir_def *dst_va = load_fau(&b, 1, 64, 8);
    nir_def *src_w = load_fau(&b, 1, 32, 16);
    nir_def *src_h = load_fau(&b, 1, 32, 20);
    nir_def *dst_w = load_fau(&b, 1, 32, 24);
    nir_def *dst_h = load_fau(&b, 1, 32, 28);
    nir_def *src_pitch = load_fau(&b, 1, 32, 32);
    nir_def *dst_pitch = load_fau(&b, 1, 32, 36);

    nir_push_if(&b, nir_iand(&b, nir_ult(&b, dx, dst_w), nir_ult(&b, dy, dst_h)));
    nir_def *sx0 = nir_ishl_imm(&b, dx, 1);
    nir_def *sy0 = nir_ishl_imm(&b, dy, 1);
    nir_def *sx1 = nir_umin(&b, nir_iadd_imm(&b, sx0, 1), nir_iadd_imm(&b, src_w, -1));
    nir_def *sy1 = nir_umin(&b, nir_iadd_imm(&b, sy0, 1), nir_iadd_imm(&b, src_h, -1));

    nir_def *sp = nir_u2u64(&b, src_pitch);
    nir_def *a00 = nir_iadd(&b, src_va, nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, sy0), sp), nir_ishl_imm(&b, nir_u2u64(&b, sx0), 2)));
    nir_def *a10 = nir_iadd(&b, src_va, nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, sy0), sp), nir_ishl_imm(&b, nir_u2u64(&b, sx1), 2)));
    nir_def *a01 = nir_iadd(&b, src_va, nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, sy1), sp), nir_ishl_imm(&b, nir_u2u64(&b, sx0), 2)));
    nir_def *a11 = nir_iadd(&b, src_va, nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, sy1), sp), nir_ishl_imm(&b, nir_u2u64(&b, sx1), 2)));

    nir_def *p00 = nir_u2u32(&b, nir_build_load_global(&b, 4, 8, a00, .align_mul = 4));
    nir_def *p10 = nir_u2u32(&b, nir_build_load_global(&b, 4, 8, a10, .align_mul = 4));
    nir_def *p01 = nir_u2u32(&b, nir_build_load_global(&b, 4, 8, a01, .align_mul = 4));
    nir_def *p11 = nir_u2u32(&b, nir_build_load_global(&b, 4, 8, a11, .align_mul = 4));

    nir_def *sum = nir_iadd(&b, nir_iadd(&b, p00, p10), nir_iadd(&b, p01, p11));
    nir_def *avg = nir_u2u8(&b, nir_ushr_imm(&b, nir_iadd_imm(&b, sum, 2), 2));

    nir_def *d_addr = nir_iadd(&b, dst_va,
        nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, dy), nir_u2u64(&b, dst_pitch)),
                 nir_ishl_imm(&b, nir_u2u64(&b, dx), 2)));
    nir_build_store_global(&b, avg, d_addr, .align_mul = 4);
    nir_pop_if(&b, NULL);

    return compile_builtin_cs(ctx, b.shader, 8, 8, 1, 40, &ctx->blit_mipgen_rgba8);
}

/* 8. blit_u16_copy: exact Mali 16x16 U-interleaved <-> Linear B2T/T2B rect copy (bpp 1/2/4/8/16).
 *    In-tile U-order index (pan_tiling.c): |y3|(x3^y3)|y2|(x2^y2)|y1|(x1^y1)|y0|(x0^y0)|
 *    FAU = { u64 buf_va (0), u64 tex_va (8), u32 copy_w (16), u32 copy_h (20),
 *            u32 buf_pitch (24), u32 tex_row_stride (28), u32 ox (32), u32 oy (36),
 *            u32 bpp (40), u32 b2t (44) } = 48B */
static nir_def *u16_space4(nir_builder *b, nir_def *v4) {
    nir_def *b0 = nir_iand_imm(b, v4, 1);
    nir_def *b1 = nir_ishl_imm(b, nir_iand_imm(b, v4, 2), 1);
    nir_def *b2 = nir_ishl_imm(b, nir_iand_imm(b, v4, 4), 2);
    nir_def *b3 = nir_ishl_imm(b, nir_iand_imm(b, v4, 8), 3);
    return nir_ior(b, nir_ior(b, b0, b1), nir_ior(b, b2, b3));
}

static bool build_blit_u16_copy(NmMaliV11Context *ctx) {
    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "nm_blit_u16_copy");

    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *x = nir_channel(&b, gid, 0);
    nir_def *y = nir_channel(&b, gid, 1);

    nir_def *buf_va = load_fau(&b, 1, 64, 0);
    nir_def *tex_va = load_fau(&b, 1, 64, 8);
    nir_def *copy_w = load_fau(&b, 1, 32, 16);
    nir_def *copy_h = load_fau(&b, 1, 32, 20);
    nir_def *buf_pitch = load_fau(&b, 1, 32, 24);
    nir_def *tex_row_stride = load_fau(&b, 1, 32, 28);
    nir_def *ox = load_fau(&b, 1, 32, 32);
    nir_def *oy = load_fau(&b, 1, 32, 36);
    nir_def *bpp = load_fau(&b, 1, 32, 40);
    nir_def *b2t = load_fau(&b, 1, 32, 44);

    nir_push_if(&b, nir_iand(&b, nir_ult(&b, x, copy_w), nir_ult(&b, y, copy_h)));
    nir_def *bpp64 = nir_u2u64(&b, bpp);
    nir_def *buf_addr = nir_iadd(&b, buf_va,
        nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, y), nir_u2u64(&b, buf_pitch)),
                     nir_imul(&b, nir_u2u64(&b, x), bpp64)));

    nir_def *px = nir_iadd(&b, ox, x);
    nir_def *py = nir_iadd(&b, oy, y);
    nir_def *tx = nir_ushr_imm(&b, px, 4);
    nir_def *ty = nir_ushr_imm(&b, py, 4);
    nir_def *sx = u16_space4(&b, nir_iand_imm(&b, px, 15));
    nir_def *sy = u16_space4(&b, nir_iand_imm(&b, py, 15));
    nir_def *u_idx = nir_ixor(&b, nir_ior(&b, sy, nir_ishl_imm(&b, sy, 1)), sx);
    nir_def *in_row_px = nir_iadd(&b, nir_ishl_imm(&b, tx, 8), u_idx);
    nir_def *tex_addr = nir_iadd(&b, tex_va,
        nir_iadd(&b, nir_imul(&b, nir_u2u64(&b, ty), nir_u2u64(&b, tex_row_stride)),
                     nir_imul(&b, nir_u2u64(&b, in_row_px), bpp64)));

    nir_def *is_b2t = nir_ine_imm(&b, b2t, 0);
    nir_def *src_addr = nir_bcsel(&b, is_b2t, buf_addr, tex_addr);
    nir_def *dst_addr = nir_bcsel(&b, is_b2t, tex_addr, buf_addr);

    nir_push_if(&b, nir_ieq_imm(&b, bpp, 4));
        nir_def *v4 = nir_build_load_global(&b, 1, 32, src_addr, .align_mul = 4);
        nir_build_store_global(&b, v4, dst_addr, .align_mul = 4);
    nir_push_else(&b, NULL);
        nir_push_if(&b, nir_ieq_imm(&b, bpp, 8));
            nir_def *v8 = nir_build_load_global(&b, 2, 32, src_addr, .align_mul = 4);
            nir_build_store_global(&b, v8, dst_addr, .align_mul = 4);
        nir_push_else(&b, NULL);
            nir_push_if(&b, nir_ieq_imm(&b, bpp, 16));
                nir_def *v16 = nir_build_load_global(&b, 4, 32, src_addr, .align_mul = 4);
                nir_build_store_global(&b, v16, dst_addr, .align_mul = 4);
            nir_push_else(&b, NULL);
                nir_push_if(&b, nir_ieq_imm(&b, bpp, 2));
                    nir_def *v2 = nir_build_load_global(&b, 1, 16, src_addr, .align_mul = 2);
                    nir_build_store_global(&b, v2, dst_addr, .align_mul = 2);
                nir_push_else(&b, NULL);
                    nir_def *v1 = nir_build_load_global(&b, 1, 8, src_addr, .align_mul = 1);
                    nir_build_store_global(&b, v1, dst_addr, .align_mul = 1);
                nir_pop_if(&b, NULL);
            nir_pop_if(&b, NULL);
        nir_pop_if(&b, NULL);
    nir_pop_if(&b, NULL);
    nir_pop_if(&b, NULL);

    return compile_builtin_cs(ctx, b.shader, 8, 8, 1, 48, &ctx->blit_u16_copy);
}

/* 9. blit_mipgen_tbdr: 0-draw Valhall TBDR pre-frame bilinear 2x mipmap downsample shader.
 *    Samples descriptor table (0, 1) with linear normalized clamped sampler (0, 0) at pixel center
 *    ((pixel_coord + 0.5) * inv_dst_size) and writes directly into RT0 (AFBC / TILED / LINEAR).
 *    FAU = { f32 inv_dst_w (0), f32 inv_dst_h (4) } = 8B (1 FAU64). */
static bool build_blit_mipgen_tbdr(NmMaliV11Context *ctx) {
    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, opts, "nm_blit_mipgen_tbdr");

    nir_def *pos_xy = nir_load_pixel_coord(&b);
    nir_def *px = nir_fadd_imm(&b, nir_u2f32(&b, nir_channel(&b, pos_xy, 0)), 0.5);
    nir_def *py = nir_fadd_imm(&b, nir_u2f32(&b, nir_channel(&b, pos_xy, 1)), 0.5);
    nir_def *inv_dst = load_fau(&b, 2, 32, 0);
    nir_def *uv = nir_fmul(&b, nir_vec2(&b, px, py), inv_dst);

    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 2);
    tex->op = nir_texop_txl;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = pan_res_handle(0, 1);
    tex->sampler_index = pan_res_handle(0, 0);
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(&b, 0.0f));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    nir_def *color = &tex->def;

    nir_def *coverage = nir_load_cumulative_coverage_pan(&b);
    nir_def *blend = nir_load_blend_descriptor_pan(&b, .base = 0);
    nir_blend_pan(&b, coverage, blend, color,
                  .src_type = nir_type_float32,
                  .io_semantics.location = FRAG_RESULT_DATA0,
                  .io_semantics.num_slots = 1);

    b.shader->num_uniforms = 8;
    nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));

    struct pan_compile_inputs inputs;
    memset(&inputs, 0, sizeof(inputs));
    inputs.gpu_id = ctx->gpu_id;
    inputs.gpu_variant = ctx->gpu_variant;
    inputs.is_blit = true;

    struct pan_shader_info info;
    memset(&info, 0, sizeof(info));
    struct util_dynarray binary;
    util_dynarray_init(&binary, NULL);

    pan_preprocess_nir(b.shader, ctx->gpu_id);
    pan_postprocess_nir(b.shader, &inputs, &info);
    pan_shader_compile(b.shader, &inputs, &binary, &info);
    ralloc_free(b.shader);

    if (binary.size == 0) {
        util_dynarray_fini(&binary);
        return false;
    }

    uint64_t code_va = nm_mali_ctx_upload_exec_locked(ctx, binary.data, binary.size);
    uint32_t code_sz = (uint32_t)binary.size;
    util_dynarray_fini(&binary);
    if (code_va == 0ull) return false;

    NmMaliBuiltinShader *out = &ctx->blit_mipgen_tbdr;
    memset(out, 0, sizeof(*out));
    out->code_va = code_va;
    out->code_bytes = code_sz;
    out->fau_count = 1u;
    if (info.push.count > 0 && ((info.push.count + 1u) / 2u) > out->fau_count) {
        out->fau_count = (info.push.count + 1u) / 2u;
    }
    out->tls_size = info.tls_size;
    nm_mali_pack_spd(NM_AIR_STAGE_FRAGMENT, code_va, info.work_reg_count,
                     info.preload, MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS,
                     false, false, &out->spd);
    out->valid = true;
    return true;
}

bool nm_mali_ctx_compile_builtin_blits(NmMaliV11Context *ctx) {
    return build_blit_fill_u32(ctx) &&
           build_blit_copy_u32(ctx) &&
           build_blit_copy_u8(ctx) &&
           build_blit_rect_copy_u32(ctx) &&
           build_blit_rect_copy_u8(ctx) &&
           build_blit_clear_2d(ctx) &&
           build_blit_mipgen_rgba8(ctx) &&
           build_blit_u16_copy(ctx) &&
           build_blit_mipgen_tbdr(ctx);
}

/* ---- On-demand Programmable Blend Shader Cache ---- */

static bool lower_blend_const_cb(nir_builder *b, nir_instr *instr, void *data) {
    (void)data;
    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
    if (intr->intrinsic != nir_intrinsic_load_blend_const_color_rgba) return false;
    b->cursor = nir_before_instr(instr);
    /* Blend constants always reside at FAU byte offset 0..15 in NmMaliFragmentSysvals! */
    nir_def *c = load_fau(b, intr->def.num_components, intr->def.bit_size, 0);
    nir_def_rewrite_uses(&intr->def, c);
    return true;
}

uint64_t nm_mali_ctx_get_blend_shader(NmMaliV11Context *ctx,
                                      const struct pan_blend_state *state,
                                      nir_alu_type src0_type,
                                      nir_alu_type src1_type,
                                      unsigned rt) {
    if (!ctx || !state || rt >= 8u) return 0ull;

    struct pan_blend_shader_key key;
    memset(&key, 0, sizeof(key));
    key.format = state->rts[rt].format;
    key.src0_type = src0_type;
    key.src1_type = src1_type;
    key.rt = rt;
    key.logicop_enable = state->logicop_enable;
    key.logicop_func = state->logicop_func;
    key.nr_samples = state->rts[rt].nr_samples ? state->rts[rt].nr_samples : 1u;
    key.alpha_to_one = state->alpha_to_one;
    key.equation = state->rts[rt].equation;

    pthread_mutex_lock(&ctx->lock);
    for (size_t i = 0; i < ctx->blend_count; ++i) {
        if (memcmp(&ctx->blend_cache[i].key, &key, sizeof(key)) == 0) {
            uint64_t va = ctx->blend_cache[i].code_va;
            pthread_mutex_unlock(&ctx->lock);
            return va;
        }
    }

    nir_shader *nir = GENX(pan_blend_create_shader)(state, src0_type, src1_type, rt);
    if (!nir) {
        pthread_mutex_unlock(&ctx->lock);
        return 0ull;
    }

    NIR_PASS(_, nir, nir_shader_instructions_pass, lower_blend_const_cb,
             nir_metadata_control_flow, NULL);
    nir->num_uniforms = 16;

    struct pan_compile_inputs inputs;
    memset(&inputs, 0, sizeof(inputs));
    inputs.gpu_id = ctx->gpu_id;
    inputs.gpu_variant = ctx->gpu_variant;
    inputs.is_blend = true;

    struct pan_shader_info info;
    memset(&info, 0, sizeof(info));
    struct util_dynarray binary;
    util_dynarray_init(&binary, NULL);

    pan_preprocess_nir(nir, ctx->gpu_id);
    pan_postprocess_nir(nir, &inputs, &info);
    pan_shader_compile(nir, &inputs, &binary, &info);
    ralloc_free(nir);

    uint64_t code_va = 0ull;
    if (binary.size > 0) {
        code_va = nm_mali_ctx_upload_exec_locked(ctx, binary.data, binary.size);
    }
    uint32_t code_sz = (uint32_t)binary.size;
    util_dynarray_fini(&binary);

    if (code_va != 0ull) {
        if (ctx->blend_count == ctx->blend_cap) {
            size_t new_cap = ctx->blend_cap ? ctx->blend_cap * 2u : 32u;
            NmMaliBlendCacheEntry *arr = (NmMaliBlendCacheEntry *)realloc(
                ctx->blend_cache, new_cap * sizeof(*arr));
            if (arr) {
                ctx->blend_cache = arr;
                ctx->blend_cap = new_cap;
            }
        }
        if (ctx->blend_count < ctx->blend_cap) {
            ctx->blend_cache[ctx->blend_count].key = key;
            ctx->blend_cache[ctx->blend_count].code_va = code_va;
            ctx->blend_cache[ctx->blend_count].code_bytes = code_sz;
            ctx->blend_count++;
        }
    }

    pthread_mutex_unlock(&ctx->lock);
    return code_va;
}

/* ---- On-demand Pre-Frame Load Shader Cache (MTLLoadActionLoad) ---- */

static uint32_t fb_key_locations_written(const struct pan_fb_shader_key *k) {
    uint32_t locs = 0u;
    for (unsigned rt = 0u; rt < PAN_MAX_RTS; ++rt) {
        if (pan_fb_shader_key_target_written(&k->rts[rt])) {
            locs |= BITFIELD_BIT(FRAG_RESULT_DATA0 + rt);
        }
    }
    if (pan_fb_shader_key_target_written(&k->z)) locs |= BITFIELD_BIT(FRAG_RESULT_DEPTH);
    if (pan_fb_shader_key_target_written(&k->s)) locs |= BITFIELD_BIT(FRAG_RESULT_STENCIL);
    return locs;
}

static bool lower_fb_preload_cb(nir_builder *b, nir_instr *instr, void *data) {
    const struct pan_fb_shader_key *k = (const struct pan_fb_shader_key *)data;
    if (instr->type == nir_instr_type_tex) {
        nir_tex_instr *tex = nir_instr_as_tex(instr);
        uint32_t locs = fb_key_locations_written(k);
        uint32_t tex_idx = (uint32_t)util_bitcount(locs & BITFIELD_MASK(tex->texture_index));
        /* Table 0 slot 0 = sampler, slots 1..N = attachment textures. */
        tex->sampler_index = pan_res_handle(0, 0);
        tex->texture_index = pan_res_handle(0, tex_idx + 1u);
        return true;
    }
    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
    b->cursor = nir_before_instr(instr);

    nir_def *val = NULL;
    switch (intr->intrinsic) {
    case nir_intrinsic_load_fb_render_area_pan:
        val = load_fau(b, 4, 16, (unsigned)offsetof(NmMaliFbPreloadSysvals, render_area_px));
        break;
    case nir_intrinsic_load_clear_value_pan:
        if (nir_intrinsic_io_semantics(intr).location == FRAG_RESULT_DEPTH) {
            val = load_fau(b, 1, 32, (unsigned)offsetof(NmMaliFbPreloadSysvals, clear_depth));
        } else {
            val = nir_u2u32(b, load_fau(b, 1, 8, (unsigned)offsetof(NmMaliFbPreloadSysvals, clear_stencil)));
        }
        break;
    default:
        return false;
    }
    nir_def_replace(&intr->def, val);
    return true;
}

const NmMaliFbShaderCacheEntry *nm_mali_ctx_get_fb_load_shader(NmMaliV11Context *ctx,
                                                               const NmMaliFbShaderKey *key) {
    if (!ctx || !key) return NULL;

    pthread_mutex_lock(&ctx->lock);
    for (size_t i = 0; i < ctx->fb_count; ++i) {
        if (memcmp(&ctx->fb_cache[i].key, key, sizeof(*key)) == 0) {
            const NmMaliFbShaderCacheEntry *e = &ctx->fb_cache[i];
            pthread_mutex_unlock(&ctx->lock);
            return e;
        }
    }

    const struct nir_shader_compiler_options *opts = pan_get_nir_shader_compiler_options(11, false);
    nir_shader *nir = GENX(pan_get_fb_shader)(&key->fb_key, opts);
    if (!nir) {
        pthread_mutex_unlock(&ctx->lock);
        return NULL;
    }

    NIR_PASS(_, nir, nir_shader_instructions_pass, lower_fb_preload_cb,
             nir_metadata_control_flow, (void *)&key->fb_key);
    nir->num_uniforms = sizeof(NmMaliFbPreloadSysvals);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    struct pan_compile_inputs inputs;
    memset(&inputs, 0, sizeof(inputs));
    inputs.gpu_id = ctx->gpu_id;
    inputs.gpu_variant = ctx->gpu_variant;
    inputs.is_blit = true;

    struct pan_shader_info info;
    memset(&info, 0, sizeof(info));
    struct util_dynarray binary;
    util_dynarray_init(&binary, NULL);

    pan_preprocess_nir(nir, ctx->gpu_id);
    pan_postprocess_nir(nir, &inputs, &info);
    pan_shader_compile(nir, &inputs, &binary, &info);
    ralloc_free(nir);

    uint64_t code_va = 0ull;
    if (binary.size > 0) {
        code_va = nm_mali_ctx_upload_exec_locked(ctx, binary.data, binary.size);
    }
    uint32_t code_sz = (uint32_t)binary.size;
    util_dynarray_fini(&binary);

    const NmMaliFbShaderCacheEntry *out = NULL;
    if (code_va != 0ull) {
        if (ctx->fb_count == ctx->fb_cap) {
            size_t new_cap = ctx->fb_cap ? ctx->fb_cap * 2u : 32u;
            NmMaliFbShaderCacheEntry *arr = (NmMaliFbShaderCacheEntry *)realloc(
                ctx->fb_cache, new_cap * sizeof(*arr));
            if (arr) {
                ctx->fb_cache = arr;
                ctx->fb_cap = new_cap;
            }
        }
        if (ctx->fb_count < ctx->fb_cap) {
            NmMaliFbShaderCacheEntry *e = &ctx->fb_cache[ctx->fb_count++];
            memset(e, 0, sizeof(*e));
            e->key = *key;
            e->code_va = code_va;
            e->code_bytes = code_sz;
            e->work_reg_count = info.work_reg_count;
            e->preload = info.preload;
            e->sample_shading = info.fs.sample_shading;
            nm_mali_pack_spd(NM_AIR_STAGE_FRAGMENT, code_va, info.work_reg_count,
                             info.preload, MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS,
                             false, false, &e->spd);
            out = e;
        }
    }

    pthread_mutex_unlock(&ctx->lock);
    return out;
}

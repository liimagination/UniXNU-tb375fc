/* SPDX-License-Identifier: MIT
 * Fast ARM64 NEON detiler for MediaTek MM21 (16x32 Y tiles, 16x16 UV byte tiles)
 * -> standard linear NV12 (kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange / '420v').
 *
 * Also supports fast linear NV12/NM12 stride copy. Userspace only (uses <arm_neon.h>).
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define TB375FC_HAS_NEON 1
#else
#define TB375FC_HAS_NEON 0
#endif

static inline void tb375fc_copy_linear_plane(const uint8_t *src, uint32_t src_stride,
                                             uint8_t *dst, uint32_t dst_stride,
                                             uint32_t row_bytes, uint32_t rows) {
    if (!src || !dst || row_bytes == 0u || rows == 0u) return;
    if (src_stride == dst_stride && src_stride == row_bytes) {
        memcpy(dst, src, static_cast<size_t>(row_bytes) * rows);
        return;
    }
    for (uint32_t y = 0u; y < rows; ++y) {
        memcpy(dst + static_cast<size_t>(y) * dst_stride,
               src + static_cast<size_t>(y) * src_stride,
               row_bytes);
    }
}

/* Detile one plane stored in row-major 16 x tile_h byte tiles.
 * - For MM21 Y  plane: tile_h = 32 (512 B per tile), src_buf_w aligned to 16.
 * - For MM21 UV plane: tile_h = 16 (256 B per tile), src_buf_w aligned to 16 (8 UV pairs * 2 B).
 */
static inline void tb375fc_detile_16xN_plane(const uint8_t * __restrict src,
                                             uint32_t src_buf_w,
                                             uint32_t tile_h,
                                             uint8_t * __restrict dst,
                                             uint32_t dst_stride,
                                             uint32_t width_bytes,
                                             uint32_t height_rows) {
    if (!src || !dst || width_bytes == 0u || height_rows == 0u) return;
    const uint32_t tiles_x      = (src_buf_w + 15u) >> 4;
    const uint32_t tile_bytes   = 16u * tile_h;
    const size_t   tile_row_str = static_cast<size_t>(tiles_x) * tile_bytes;
    const uint32_t full_tiles_x = width_bytes >> 4;
    const uint32_t tail_bytes   = width_bytes & 15u;

    for (uint32_t ty = 0u, y0 = 0u; y0 < height_rows; ++ty, y0 += tile_h) {
        const uint32_t rows_in_tile = (height_rows - y0 < tile_h) ? (height_rows - y0) : tile_h;
        const uint8_t *trow_base = src + static_cast<size_t>(ty) * tile_row_str;
        uint8_t *drow_base = dst + static_cast<size_t>(y0) * dst_stride;

        for (uint32_t r = 0u; r < rows_in_tile; ++r) {
            const uint8_t *sp = trow_base + static_cast<size_t>(r) * 16u;
            uint8_t *dp = drow_base + static_cast<size_t>(r) * dst_stride;
            uint32_t tx = 0u;
#if TB375FC_HAS_NEON
            for (; tx + 4u <= full_tiles_x; tx += 4u) {
                const uint8_t *s0 = sp;
                const uint8_t *s1 = sp + tile_bytes;
                const uint8_t *s2 = sp + static_cast<size_t>(tile_bytes) * 2u;
                const uint8_t *s3 = sp + static_cast<size_t>(tile_bytes) * 3u;
                __builtin_prefetch(s0 + static_cast<size_t>(tile_bytes) * 4u, 0, 1);
                uint8x16_t v0 = vld1q_u8(s0);
                uint8x16_t v1 = vld1q_u8(s1);
                uint8x16_t v2 = vld1q_u8(s2);
                uint8x16_t v3 = vld1q_u8(s3);
                vst1q_u8(dp,      v0);
                vst1q_u8(dp + 16, v1);
                vst1q_u8(dp + 32, v2);
                vst1q_u8(dp + 48, v3);
                sp += static_cast<size_t>(tile_bytes) * 4u;
                dp += 64u;
            }
            for (; tx < full_tiles_x; ++tx) {
                vst1q_u8(dp, vld1q_u8(sp));
                sp += tile_bytes;
                dp += 16u;
            }
#else
            for (; tx < full_tiles_x; ++tx) {
                memcpy(dp, sp, 16u);
                sp += tile_bytes;
                dp += 16u;
            }
#endif
            if (tail_bytes > 0u) {
                memcpy(dp, sp, tail_bytes);
            }
        }
    }
}

static inline void tb375fc_detile_mm21_to_nv12(const uint8_t *src_y,
                                               const uint8_t *src_uv,
                                               uint32_t src_buf_w,
                                               uint8_t *dst_y,
                                               uint32_t dst_y_stride,
                                               uint8_t *dst_uv,
                                               uint32_t dst_uv_stride,
                                               uint32_t width,
                                               uint32_t height) {
    tb375fc_detile_16xN_plane(src_y,  src_buf_w, 32u, dst_y,  dst_y_stride,  width, height);
    tb375fc_detile_16xN_plane(src_uv, src_buf_w, 16u, dst_uv, dst_uv_stride, (width + 1u) & ~1u, (height + 1u) >> 1);
}

static inline uint8_t tb375fc_clamp_u8(int32_t v) {
    return (v <= 0) ? 0u : ((v >= 255) ? 255u : static_cast<uint8_t>(v));
}

/* Portable scalar video-range NV12 (Y in [16..235], UV in [16..240]) -> 32BGRA [B, G, R, 0xFF]. */
static inline void tb375fc_nv12_to_bgra_scalar(const uint8_t * __restrict src_y,
                                               uint32_t y_stride,
                                               const uint8_t * __restrict src_uv,
                                               uint32_t uv_stride,
                                               uint8_t * __restrict dst_bgra,
                                               uint32_t dst_stride,
                                               uint32_t width,
                                               uint32_t height,
                                               bool is_bt709) {
    if (!src_y || !src_uv || !dst_bgra || width == 0u || height == 0u) return;
    const int32_t c_rv = is_bt709 ? 459 : 409;
    const int32_t c_gu = is_bt709 ?  55 : 100;
    const int32_t c_gv = is_bt709 ? 136 : 208;
    const int32_t c_bu = is_bt709 ? 541 : 516;

    for (uint32_t y = 0u; y < height; ++y) {
        const uint8_t *y_row  = src_y + static_cast<size_t>(y) * y_stride;
        const uint8_t *uv_row = src_uv + static_cast<size_t>(y >> 1) * uv_stride;
        uint8_t *dst_row      = dst_bgra + static_cast<size_t>(y) * dst_stride;
        for (uint32_t x = 0u; x < width; ++x) {
            const uint32_t uv_off = x & ~1u;
            const int32_t c = static_cast<int32_t>(y_row[x]) - 16;
            const int32_t d = static_cast<int32_t>(uv_row[uv_off]) - 128;
            const int32_t e = static_cast<int32_t>(uv_row[uv_off + 1u]) - 128;
            const int32_t y298 = 298 * c + 128;
            uint8_t *px = dst_row + static_cast<size_t>(x) * 4u;
            px[0] = tb375fc_clamp_u8((y298 + c_bu * d) >> 8);
            px[1] = tb375fc_clamp_u8((y298 - c_gu * d - c_gv * e) >> 8);
            px[2] = tb375fc_clamp_u8((y298 + c_rv * e) >> 8);
            px[3] = 0xFFu;
        }
    }
}

/* Fast ARM64 NEON + exact scalar-tail video-range NV12 -> 32BGRA ([B, G, R, 0xFF]).
 * Processes 2 rows x 8 pixels per NEON iteration so each UV load + chroma multiply is shared
 * across both vertically subsampled rows, with bit-for-bit parity against the scalar formula. */
static inline void tb375fc_nv12_to_bgra(const uint8_t * __restrict src_y,
                                        uint32_t y_stride,
                                        const uint8_t * __restrict src_uv,
                                        uint32_t uv_stride,
                                        uint8_t * __restrict dst_bgra,
                                        uint32_t dst_stride,
                                        uint32_t width,
                                        uint32_t height,
                                        bool is_bt709) {
    if (!src_y || !src_uv || !dst_bgra || width == 0u || height == 0u) return;
#if defined(__aarch64__)
    const int16_t k_rv = is_bt709 ? 459 : 409;
    const int16_t k_gu = is_bt709 ?  55 : 100;
    const int16_t k_gv = is_bt709 ? 136 : 208;
    const int16_t k_bu = is_bt709 ? 541 : 516;
    const int32_t c_rv = k_rv;
    const int32_t c_gu = k_gu;
    const int32_t c_gv = k_gv;
    const int32_t c_bu = k_bu;

    const int16x8_t v16   = vdupq_n_s16(16);
    const int16x8_t v128s = vdupq_n_s16(128);
    const int32x4_t v128  = vdupq_n_s32(128);
    const int16x4_t vCY   = vdup_n_s16(298);
    const int16x4_t vCRV  = vdup_n_s16(k_rv);
    const int16x4_t vCGU  = vdup_n_s16(k_gu);
    const int16x4_t vCGV  = vdup_n_s16(k_gv);
    const int16x4_t vCBU  = vdup_n_s16(k_bu);
    const uint8x8_t vAlpha = vdup_n_u8(0xFFu);

    const uint32_t simd_w = width & ~7u;

    uint32_t y = 0u;
    for (; y + 1u < height; y += 2u) {
        const uint8_t *y_row0 = src_y + static_cast<size_t>(y) * y_stride;
        const uint8_t *y_row1 = y_row0 + y_stride;
        const uint8_t *uv_row = src_uv + static_cast<size_t>(y >> 1) * uv_stride;
        uint8_t *dst_row0     = dst_bgra + static_cast<size_t>(y) * dst_stride;
        uint8_t *dst_row1     = dst_row0 + dst_stride;

        uint32_t x = 0u;
        for (; x < simd_w; x += 8u) {
            const uint8x8_t uv8   = vld1_u8(uv_row + x);
            const uint8x8_t u_dup = vtrn1_u8(uv8, uv8);
            const uint8x8_t v_dup = vtrn2_u8(uv8, uv8);
            const int16x8_t d16   = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u_dup)), v128s);
            const int16x8_t e16   = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v_dup)), v128s);
            const int16x4_t d_lo  = vget_low_s16(d16);
            const int16x4_t d_hi  = vget_high_s16(d16);
            const int16x4_t e_lo  = vget_low_s16(e16);
            const int16x4_t e_hi  = vget_high_s16(e16);

            const int32x4_t r_uv_lo = vmlal_s16(v128, e_lo, vCRV);
            const int32x4_t r_uv_hi = vmlal_s16(v128, e_hi, vCRV);
            const int32x4_t g_uv_lo = vmlsl_s16(vmlsl_s16(v128, d_lo, vCGU), e_lo, vCGV);
            const int32x4_t g_uv_hi = vmlsl_s16(vmlsl_s16(v128, d_hi, vCGU), e_hi, vCGV);
            const int32x4_t b_uv_lo = vmlal_s16(v128, d_lo, vCBU);
            const int32x4_t b_uv_hi = vmlal_s16(v128, d_hi, vCBU);

            /* Row y */
            {
                const int16x8_t c16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y_row0 + x))), v16);
                const int32x4_t y_lo = vmull_s16(vget_low_s16(c16), vCY);
                const int32x4_t y_hi = vmull_s16(vget_high_s16(c16), vCY);
                uint8x8x4_t out;
                out.val[0] = vqmovun_s16(vcombine_s16(vqshrn_n_s32(vaddq_s32(y_lo, b_uv_lo), 8),
                                                      vqshrn_n_s32(vaddq_s32(y_hi, b_uv_hi), 8)));
                out.val[1] = vqmovun_s16(vcombine_s16(vqshrn_n_s32(vaddq_s32(y_lo, g_uv_lo), 8),
                                                      vqshrn_n_s32(vaddq_s32(y_hi, g_uv_hi), 8)));
                out.val[2] = vqmovun_s16(vcombine_s16(vqshrn_n_s32(vaddq_s32(y_lo, r_uv_lo), 8),
                                                      vqshrn_n_s32(vaddq_s32(y_hi, r_uv_hi), 8)));
                out.val[3] = vAlpha;
                vst4_u8(dst_row0 + static_cast<size_t>(x) * 4u, out);
            }
            /* Row y + 1 */
            {
                const int16x8_t c16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y_row1 + x))), v16);
                const int32x4_t y_lo = vmull_s16(vget_low_s16(c16), vCY);
                const int32x4_t y_hi = vmull_s16(vget_high_s16(c16), vCY);
                uint8x8x4_t out;
                out.val[0] = vqmovun_s16(vcombine_s16(vqshrn_n_s32(vaddq_s32(y_lo, b_uv_lo), 8),
                                                      vqshrn_n_s32(vaddq_s32(y_hi, b_uv_hi), 8)));
                out.val[1] = vqmovun_s16(vcombine_s16(vqshrn_n_s32(vaddq_s32(y_lo, g_uv_lo), 8),
                                                      vqshrn_n_s32(vaddq_s32(y_hi, g_uv_hi), 8)));
                out.val[2] = vqmovun_s16(vcombine_s16(vqshrn_n_s32(vaddq_s32(y_lo, r_uv_lo), 8),
                                                      vqshrn_n_s32(vaddq_s32(y_hi, r_uv_hi), 8)));
                out.val[3] = vAlpha;
                vst4_u8(dst_row1 + static_cast<size_t>(x) * 4u, out);
            }
        }
        for (; x < width; ++x) {
            const uint32_t uv_off = x & ~1u;
            const int32_t d = static_cast<int32_t>(uv_row[uv_off]) - 128;
            const int32_t e = static_cast<int32_t>(uv_row[uv_off + 1u]) - 128;
            const int32_t r_uv = c_rv * e + 128;
            const int32_t g_uv = 128 - c_gu * d - c_gv * e;
            const int32_t b_uv = c_bu * d + 128;
            const int32_t y0 = 298 * (static_cast<int32_t>(y_row0[x]) - 16);
            uint8_t *p0 = dst_row0 + static_cast<size_t>(x) * 4u;
            p0[0] = tb375fc_clamp_u8((y0 + b_uv) >> 8);
            p0[1] = tb375fc_clamp_u8((y0 + g_uv) >> 8);
            p0[2] = tb375fc_clamp_u8((y0 + r_uv) >> 8);
            p0[3] = 0xFFu;
            const int32_t y1 = 298 * (static_cast<int32_t>(y_row1[x]) - 16);
            uint8_t *p1 = dst_row1 + static_cast<size_t>(x) * 4u;
            p1[0] = tb375fc_clamp_u8((y1 + b_uv) >> 8);
            p1[1] = tb375fc_clamp_u8((y1 + g_uv) >> 8);
            p1[2] = tb375fc_clamp_u8((y1 + r_uv) >> 8);
            p1[3] = 0xFFu;
        }
    }
    if (y < height) {
        const uint8_t *y_row  = src_y + static_cast<size_t>(y) * y_stride;
        const uint8_t *uv_row = src_uv + static_cast<size_t>(y >> 1) * uv_stride;
        uint8_t *dst_row      = dst_bgra + static_cast<size_t>(y) * dst_stride;
        uint32_t x = 0u;
        for (; x < simd_w; x += 8u) {
            const uint8x8_t uv8   = vld1_u8(uv_row + x);
            const uint8x8_t u_dup = vtrn1_u8(uv8, uv8);
            const uint8x8_t v_dup = vtrn2_u8(uv8, uv8);
            const int16x8_t d16   = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u_dup)), v128s);
            const int16x8_t e16   = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v_dup)), v128s);
            const int16x8_t c16   = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y_row + x))), v16);
            const int32x4_t y_lo  = vmlal_s16(v128, vget_low_s16(c16), vCY);
            const int32x4_t y_hi  = vmlal_s16(v128, vget_high_s16(c16), vCY);
            const int32x4_t b_lo  = vmlal_s16(y_lo, vget_low_s16(d16), vCBU);
            const int32x4_t b_hi  = vmlal_s16(y_hi, vget_high_s16(d16), vCBU);
            const int32x4_t g_lo  = vmlsl_s16(vmlsl_s16(y_lo, vget_low_s16(d16), vCGU), vget_low_s16(e16), vCGV);
            const int32x4_t g_hi  = vmlsl_s16(vmlsl_s16(y_hi, vget_high_s16(d16), vCGU), vget_high_s16(e16), vCGV);
            const int32x4_t r_lo  = vmlal_s16(y_lo, vget_low_s16(e16), vCRV);
            const int32x4_t r_hi  = vmlal_s16(y_hi, vget_high_s16(e16), vCRV);
            uint8x8x4_t out;
            out.val[0] = vqmovun_s16(vcombine_s16(vqshrn_n_s32(b_lo, 8), vqshrn_n_s32(b_hi, 8)));
            out.val[1] = vqmovun_s16(vcombine_s16(vqshrn_n_s32(g_lo, 8), vqshrn_n_s32(g_hi, 8)));
            out.val[2] = vqmovun_s16(vcombine_s16(vqshrn_n_s32(r_lo, 8), vqshrn_n_s32(r_hi, 8)));
            out.val[3] = vAlpha;
            vst4_u8(dst_row + static_cast<size_t>(x) * 4u, out);
        }
        for (; x < width; ++x) {
            const uint32_t uv_off = x & ~1u;
            const int32_t c = static_cast<int32_t>(y_row[x]) - 16;
            const int32_t d = static_cast<int32_t>(uv_row[uv_off]) - 128;
            const int32_t e = static_cast<int32_t>(uv_row[uv_off + 1u]) - 128;
            const int32_t y298 = 298 * c + 128;
            uint8_t *px = dst_row + static_cast<size_t>(x) * 4u;
            px[0] = tb375fc_clamp_u8((y298 + c_bu * d) >> 8);
            px[1] = tb375fc_clamp_u8((y298 - c_gu * d - c_gv * e) >> 8);
            px[2] = tb375fc_clamp_u8((y298 + c_rv * e) >> 8);
            px[3] = 0xFFu;
        }
    }
#else
    tb375fc_nv12_to_bgra_scalar(src_y, y_stride, src_uv, uv_stride,
                                dst_bgra, dst_stride, width, height, is_bt709);
#endif
}

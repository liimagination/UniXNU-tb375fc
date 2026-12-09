/* SPDX-License-Identifier: MIT
 * Shared kernel <-> userspace IOUserClient ABI for TB375FC / MT6897 VDEC (M3a).
 *
 * Exposed on the existing AGXAccelerator / Tb375fcMali UserClient (selectors 20..25)
 * so sandboxed iPadOS apps (Bilibili, Safari, WebContent, AVPlayer) can use hardware
 * video decoding without any Seatbelt or pack_m2d.py changes.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum Tb375fcMaliVdecSelector {
    MALI_SEL_VDEC_QUERY  = 20u, /* out: Tb375fcVdecQueryOut */
    MALI_SEL_VDEC_OPEN   = 21u, /* in:  Tb375fcVdecOpenIn,   out: Tb375fcVdecOpenOut */
    MALI_SEL_VDEC_DECODE = 22u, /* in:  Tb375fcVdecDecodeIn, out: Tb375fcVdecDecodeOut */
    MALI_SEL_VDEC_POLL   = 23u, /* in:  Tb375fcVdecPollIn,   out: Tb375fcVdecDecodeOut */
    MALI_SEL_VDEC_RESET  = 24u, /* in:  Tb375fcVdecResetIn,  out: Tb375fcVdecResetOut */
    MALI_SEL_VDEC_CLOSE  = 25u, /* in:  Tb375fcVdecCloseIn */
};

/* Matches MT6897 mtk_vcodec_drv.h enum mtk_codec_type */
enum Tb375fcVdecCodecId {
    TB375FC_VDEC_CODEC_UNKNOWN = 0u,
    TB375FC_VDEC_CODEC_H264    = 1u,
    TB375FC_VDEC_CODEC_H265    = 2u,
    TB375FC_VDEC_CODEC_HEIF    = 3u,
    TB375FC_VDEC_CODEC_VP8     = 4u,
    TB375FC_VDEC_CODEC_VP9     = 5u,
    TB375FC_VDEC_CODEC_MPEG4   = 6u,
    TB375FC_VDEC_CODEC_MPEG12  = 8u,
    TB375FC_VDEC_CODEC_AV1     = 12u,
};

#define TB375FC_VDEC_CAP_H264   (1u << 1)
#define TB375FC_VDEC_CAP_H265   (1u << 2)
#define TB375FC_VDEC_CAP_VP8    (1u << 4)
#define TB375FC_VDEC_CAP_VP9    (1u << 5)
#define TB375FC_VDEC_CAP_AV1    (1u << 12)

#define TB375FC_VDEC_DEC_FLAG_HEADER_ONLY (1u << 0)
#define TB375FC_VDEC_DEC_FLAG_KEYFRAME    (1u << 1)
#define TB375FC_VDEC_DEC_FLAG_DRAIN       (1u << 2)
#define TB375FC_VDEC_DEC_FLAG_RAW_TILED   (1u << 3) /* return raw driver plane bytes (e.g. MM21) */

#define TB375FC_VDEC_RESET_FLUSH     0u
#define TB375FC_VDEC_RESET_DRAIN     1u
#define TB375FC_VDEC_RESET_DRAIN_EOS 2u

#define TB375FC_VDEC_ABI_VERSION     1u

struct Tb375fcVdecQueryOut {
    uint32_t abi_version;
    uint32_t ready;           /* 1 when VCP booted & VDEC HW verified */
    uint32_t m2_passed;       /* 1 when boot H.264 128x128 self-test produced valid pixels */
    uint32_t codec_mask;      /* TB375FC_VDEC_CAP_* bitmask */
    uint32_t output_fourcc;   /* Native VDEC output fourcc ('NV12', 'MM21', 'NM12', etc.) */
    uint32_t max_width;
    uint32_t max_height;
    uint32_t fmt_count;
    uint32_t framesize_count;
    uint32_t active_sessions;
    uint32_t max_sessions;
    uint32_t reserved;
};

struct Tb375fcVdecOpenIn {
    uint32_t codec_id;        /* Tb375fcVdecCodecId */
    uint32_t width_hint;
    uint32_t height_hint;
    uint32_t flags;
};

struct Tb375fcVdecOpenOut {
    int32_t  status;          /* 0 on success */
    uint32_t session_id;      /* non-zero handle */
    uint32_t input_driven;
    uint32_t output_async;
};

struct Tb375fcVdecDecodeIn {
    uint32_t session_id;
    uint32_t bs_size;
    uint64_t bs_user_va;      /* Userspace Annex-B (H264/H265) or raw frame (VP8/VP9/AV1) */
    uint64_t pts_ns;
    uint32_t flags;
    uint32_t dst_y_stride;    /* Destination bytes-per-row for linear Y (0 = raw copy) */
    uint64_t dst_y_user_va;   /* Optional userspace destination Y plane (e.g. locked IOSurface) */
    uint32_t dst_y_size;
    uint32_t dst_uv_stride;   /* Destination bytes-per-row for linear UV (0 = raw copy) */
    uint64_t dst_uv_user_va;  /* Optional userspace destination UV plane */
    uint32_t dst_uv_size;
    uint32_t reserved;
};

struct Tb375fcVdecPollIn {
    uint32_t session_id;
    uint32_t flags;
    uint64_t dst_y_user_va;
    uint32_t dst_y_stride;
    uint32_t dst_y_size;
    uint64_t dst_uv_user_va;
    uint32_t dst_uv_stride;
    uint32_t dst_uv_size;
};

struct Tb375fcVdecDecodeOut {
    int32_t  status;          /* 0 on success, <0 on error */
    uint32_t src_chg;         /* VDEC_RES_CHANGE / VDEC_NEED_SEQ_HEADER flags */
    uint32_t pic_w;
    uint32_t pic_h;
    uint32_t buf_w;
    uint32_t buf_h;
    uint32_t crop_l;
    uint32_t crop_t;
    uint32_t crop_w;
    uint32_t crop_h;
    uint32_t fourcc;          /* Actual pixel format copied into dst (or native if RAW_TILED) */
    uint32_t bitdepth;        /* 8 or 10 */
    uint32_t disp_ready;      /* 1 if a frame was copied out into dst_y/dst_uv */
    uint32_t disp_more;       /* remaining frames queued in VSI list_disp */
    uint64_t disp_pts_ns;
    uint32_t y_bytes;         /* bytes written (or required when dst too small) */
    uint32_t uv_bytes;
    uint32_t error_map;
    uint32_t dpb_size;
};

struct Tb375fcVdecResetIn {
    uint32_t session_id;
    uint32_t drain_type;      /* TB375FC_VDEC_RESET_* */
};

struct Tb375fcVdecResetOut {
    int32_t  status;
    uint32_t disp_pending;
};

struct Tb375fcVdecCloseIn {
    uint32_t session_id;
    uint32_t reserved;
};

#ifdef __cplusplus
}
#endif

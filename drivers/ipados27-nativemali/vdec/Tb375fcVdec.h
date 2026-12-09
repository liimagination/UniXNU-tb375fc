/* SPDX-License-Identifier: MIT
 * TB375FC / MT6897 Hardware Video Decode (VDEC M1) Kernel Driver Header.
 *
 * Register-exact VCP RV55, TinySys Mailbox, SMC, and VDEC VCP/VCU IPI ABI
 * reverse-engineered from stock Android TB375FC modules (vcp.ko, mtk-mbox.ko,
 * mtk_tinysys_ipi.ko, mtk-vcodec-dec-v2.ko) and live-fdt.dts.
 *
 * Strictly gated behind boot-arg: vdec=1
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * 1. VCP RV55 & TinySys Mailbox Physical Addresses (MT6897 live-fdt.dts)
 * ========================================================================= */

#define MT6897_VCP_SRAM_PHYS          0x1EA00000ULL
#define MT6897_VCP_SRAM_SIZE          0x00040000ULL /* 256 KiB */

#define MT6897_VCP_CFGREG_PHYS        0x1EC24000ULL
#define MT6897_VCP_CFGREG_SIZE        0x00001000ULL

#define MT6897_VCP_CFGREG_CORE0_PHYS  0x1EC30000ULL
#define MT6897_VCP_CFGREG_CORE0_SIZE  0x00001000ULL

#define MT6897_VCP_INTC_CORE0_PHYS    0x1EC32000ULL
#define MT6897_VCP_INTC_CORE0_SIZE    0x00001000ULL

#define MT6897_VCP_PWR_CTL_PHYS       0x1EC37000ULL
#define MT6897_VCP_PWR_CTL_SIZE       0x00001000ULL

#define MT6897_VCP_CFGREG_SEC_PHYS    0x1ECA5000ULL
#define MT6897_VCP_CFGREG_MMU_PHYS    0x1E820000ULL

/* LK2 + TF-A decrypted/verified VCP firmware reserved DRAM (EMI-MPU protected; DO NOT overwrite) */
#define MT6897_VCP_FW_DRAM_PHYS       0xBEB00000ULL
#define MT6897_VCP_FW_DRAM_SIZE       0x00800000ULL /* 6 MiB FW + 2 MiB secure dump @ +0x600000 */

/* TinySys Mailboxes 0..4 (each 256 B SRAM @ +0x000, IRQ_SET @ +0x100, IRQ_CLR @ +0x10C) */
#define MT6897_VCP_MBOX0_PHYS         0x1ECFB000ULL /* VDEC IPI (TX ipi=0, RX ipi=1) */
#define MT6897_VCP_MBOX1_PHYS         0x1ECFC000ULL /* VCP Ctrl & IPI_IN_VCP_READY_0 (ipi=5) */
#define MT6897_VCP_MBOX2_PHYS         0x1ECFD000ULL /* VENC IPI (TX ipi=16, RX ipi=17) */
#define MT6897_VCP_MBOX3_PHYS         0x1ECFE000ULL /* Aux / Core1 */
#define MT6897_VCP_MBOX4_PHYS         0x1ECFF000ULL /* Aux */
#define MT6897_VCP_MBOX_MAP_SIZE      0x00001000ULL

#define MT6897_MBOX_IRQ_SET_OFF       0x0100u
#define MT6897_MBOX_IRQ_CLR_OFF       0x010Cu

/* MBOX 0 pin table (is64d=1, 8 bytes per pin_idx, SMEM raw payload mode) */
#define MT6897_MBOX0_VDEC_TX_PIN      0u           /* ipi_id=0, bit 0x00000001 */
#define MT6897_MBOX0_VDEC_TX_OFF      0x0000u      /* slot 0,  18 words (72 B) */
#define MT6897_MBOX0_VDEC_TX_WORDS    18u
#define MT6897_MBOX0_VDEC_RX_PIN      9u           /* ipi_id=1, bit 0x00000200 */
#define MT6897_MBOX0_VDEC_RX_OFF      0x0048u      /* slot 18, 18 words (72 B) */
#define MT6897_MBOX0_VDEC_RX_WORDS    18u

/* MBOX 1 pin table (IPI_IN_VCP_READY_0) */
#define MT6897_MBOX1_READY0_PIN       13u          /* ipi_id=5, bit 0x00002000 */
#define MT6897_MBOX1_READY0_OFF       0x0068u      /* slot 26, 1 word (4 B = 0x40000) */

/* =========================================================================
 * 2. VCP Register Offsets (vcp.ko vcpreg)
 * ========================================================================= */

/* vcp_cfgreg (0x1EC24000) */
#define VCP_CFG_SYS_CTRL              0x0000u
#define VCP_CFG_SLP_PROT_EN           0x0008u
#define VCP_CFG_SEMAPHORE             0x0018u
#define VCP_CFG_VCP_TO_SPM_REG        0x0094u      /* AP writes 0xFF on READY */

/* vcp_cfgreg_core0 (0x1EC30000) */
#define VCP_C0_SW_RSTN_CLR            0x0000u
#define VCP_C0_SW_RSTN_SET            0x0004u
#define VCP_C0_MEM_BASE               0x0044u      /* (pa_lo) | ((pa_hi) & 0xF) */
#define VCP_C0_MEM_SIZE               0x0048u
#define VCP_C0_HART0_STATUS           0x0054u
#define VCP_C0_HART1_STATUS           0x0058u
#define VCP_C0_CORE_STATUS            0x0070u      /* 0x7 = stopped (twohart=1) */
#define VCP_C0_MON_PC                 0x0080u
#define VCP_C0_MON_LR                 0x0084u
#define VCP_C0_MON_SP                 0x0088u
#define VCP_C0_T1_MON_PC              0x0160u
#define VCP_C0_T1_MON_LR              0x0164u
#define VCP_C0_T1_MON_SP              0x0168u

/* vcp_intc_core0 (0x1EC32000) */
#define VCP_INTC_IRQ_STA0             0x0000u
#define VCP_INTC_IRQ_STA1             0x0004u
#define VCP_INTC_IRQ_STA2             0x0008u

/* vcp_pwr_ctl (0x1EC37000) */
#define VCP_PWR_SLP_EN                0x0000u
#define VCP_PWR_STATUS                0x0068u

/* =========================================================================
 * 3. MT6897 TF-A SMC Function IDs & Sub-Commands (vcp.ko)
 * ========================================================================= */

#define MTK_SIP_TINYSYS_VCP_CONTROL   0xC200052CULL
#define VCP_SMC_CTRL_DUMP_START       0ULL
#define VCP_SMC_CTRL_DUMP_POLLING     1ULL
#define VCP_SMC_CTRL_RESET_SET        2ULL         /* x2 = 1 (assert reset) */
#define VCP_SMC_CTRL_RESET_RELEASE    3ULL         /* x2 = 1 (normal release) */
#define VCP_SMC_CTRL_SET_LOG_INFO     4ULL

#define MTK_SIP_TINYSYS_VCP_PM        0xC200052EULL
#define VCP_SMC_PM_DISABLE            0ULL
#define VCP_SMC_PM_ENABLE             1ULL

/* =========================================================================
 * 4. VDEC VCP/VCU Wire Protocol Structs (mtk-vcodec-dec-v2.ko)
 * ========================================================================= */

#define VDEC_VCP_IPI_ID_COMMON        1u
#define VDEC_VCP_IPI_ID_RESOURCE      2u

#define AP_IPIMSG_DEC_INIT            0xA000u
#define AP_IPIMSG_DEC_START           0xA001u
#define AP_IPIMSG_DEC_DEINIT          0xA002u
#define AP_IPIMSG_DEC_RESET           0xA003u
#define AP_IPIMSG_DEC_SET_PARAM       0xA004u
#define AP_IPIMSG_DEC_QUERY_CAP       0xA005u
#define AP_IPIMSG_DEC_RESOURCE        0xA006u

#define VCP_IPIMSG_DEC_INIT_ACK       0xB000u
#define VCP_IPIMSG_DEC_START_ACK      0xB001u
#define VCP_IPIMSG_DEC_DEINIT_ACK     0xB002u
#define VCP_IPIMSG_DEC_RESET_ACK      0xB003u
#define VCP_IPIMSG_DEC_SET_PARAM_ACK  0xB004u
#define VCP_IPIMSG_DEC_QUERY_CAP_ACK  0xB005u
#define VCP_IPIMSG_DEC_RESOURCE_ACK   0xB006u

#define VCP_IPIMSG_DEC_MEM_ALLOC      0xC005u
#define AP_IPIMSG_DEC_MEM_ALLOC_ACK   0xD005u
#define VDEC_MEM_TYPE_SHM             6u

#define VDEC_GET_PARAM_CAP_FORMATS    8u /* 2048 B = 128 x 16 B VdecMtkVideoFmt */
#define VDEC_GET_PARAM_CAP_FRAMESIZES 9u /* 5120 B = 128 x 40 B VdecMtkCodecFramesizes */

/* 72-byte MBOX 0 TX/RX envelope (18 x uint32_t) */
struct __attribute__((packed)) VdecVcpIpiMsg {
    uint32_t id;
    uint32_t len;
    uint8_t  share_obj[64];
};

/* 0xA005: AP_IPIMSG_DEC_QUERY_CAP (40 bytes) */
struct __attribute__((packed)) VdecApIpiQueryCap {
    uint32_t msg_id;
    uint32_t ctx_id;
    uint64_t vcu_inst_addr;
    uint64_t ap_inst_addr;
    uint64_t ap_data_addr;
    uint32_t id;
    uint32_t reserved;
};

/* 0xB005: VCP_IPIMSG_DEC_QUERY_CAP_ACK (48 bytes) */
struct __attribute__((packed)) VdecVcpIpiQueryCapAck {
    uint32_t msg_id;
    uint32_t ctx_id;
    int32_t  status;
    uint32_t pad;
    uint64_t ap_inst_addr;
    uint64_t ap_data_addr;
    uint64_t vcu_data_addr;
    uint32_t id;
    uint32_t reserved;
};

/* 0xA000: AP_IPIMSG_DEC_INIT (24 bytes) */
struct __attribute__((packed)) VdecApIpiInit {
    uint32_t msg_id;
    uint32_t ctx_id;
    uint64_t vcu_inst_addr;
    uint64_t ap_inst_addr;
};

/* 0xA001: AP_IPIMSG_DEC_START (40 bytes) */
struct __attribute__((packed)) VdecApIpiDecStart {
    uint32_t msg_id;
    uint32_t ctx_id;
    uint64_t vcu_inst_addr;
    uint32_t data[6];
};

/* Format capability descriptor (16 bytes, array of 128 in VDEC_MEM_ID[0]) */
struct __attribute__((packed)) VdecMtkVideoFmt {
    uint32_t fourcc;
    uint32_t type;
    uint32_t num_planes;
    uint32_t flags;
};

/* Frame-size capability descriptor (40 bytes, array of 128 in VDEC_MEM_ID[0]) */
struct __attribute__((packed)) VdecMtkCodecFramesizes {
    uint32_t fourcc;
    uint32_t profile;
    uint32_t level;
    uint32_t reserved;
    uint32_t min_width;
    uint32_t max_width;
    uint32_t step_width;
    uint32_t min_height;
    uint32_t max_height;
    uint32_t step_height;
};

/* =========================================================================
 * 5. M1 Driver Status & Entry Point
 * ========================================================================= */

struct Tb375fcVdecM1Status {
    uint32_t boot_arg_mode;
    bool     probe_completed;
    bool     vcp_ready;
    bool     query_cap_ok;
    uint64_t smc_pm_rc;
    uint64_t smc_reset_rc;
    uint32_t ready_sram_size;
    uint32_t ready_elapsed_ms;
    int32_t  query_cap_status;
    uint64_t query_cap_vcu_addr;
    uint32_t fmt_count;
    uint32_t framesize_count;
};

/* Strictly gated behind boot-arg vdec=1. Safe to call during kernel/Mali init. */
void tb375fc_vdec_init_async(void);

/* Optional snapshot reader for diagnostics / future M2 IOUserClient. */
bool tb375fc_vdec_get_m1_status(struct Tb375fcVdecM1Status *out);

/* M3a thread-safe multi-session IOUserClient API (dispatched by Tb375fcMaliUserClient). */
struct Tb375fcVdecQueryOut;
struct Tb375fcVdecOpenIn;
struct Tb375fcVdecOpenOut;
struct Tb375fcVdecDecodeIn;
struct Tb375fcVdecDecodeOut;
struct Tb375fcVdecPollIn;
struct Tb375fcVdecResetIn;
struct Tb375fcVdecResetOut;
struct Tb375fcVdecCloseIn;

int32_t tb375fc_vdec_query(struct Tb375fcVdecQueryOut *out);
int32_t tb375fc_vdec_open(void *owner, const struct Tb375fcVdecOpenIn *in, struct Tb375fcVdecOpenOut *out);
int32_t tb375fc_vdec_decode(void *owner, void *userTask, const struct Tb375fcVdecDecodeIn *in, struct Tb375fcVdecDecodeOut *out);
int32_t tb375fc_vdec_poll(void *owner, void *userTask, const struct Tb375fcVdecPollIn *in, struct Tb375fcVdecDecodeOut *out);
int32_t tb375fc_vdec_reset(void *owner, const struct Tb375fcVdecResetIn *in, struct Tb375fcVdecResetOut *out);
int32_t tb375fc_vdec_close(void *owner, const struct Tb375fcVdecCloseIn *in);
void    tb375fc_vdec_close_owner(void *owner);

#ifdef __cplusplus
}
#endif

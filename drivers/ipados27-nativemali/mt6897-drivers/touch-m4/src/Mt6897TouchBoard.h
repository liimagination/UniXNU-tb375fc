/* SPDX-License-Identifier: MIT */
/*
 * TB375FC (Lenovo Xiaoxin Pad Pro 12.7 2025 / MediaTek MT6897) Touch Board Map.
 *
 * Every physical address, register offset, bitmask, and pin number below is
 * verified directly against TB375FC's stock live-fdt.dtb and extracted stock
 * vendor_boot_a kernel modules (spi-mt65xx.ko, clk-mt6897.ko, clk-mt6897-peri.ko,
 * pinctrl-mt6897.ko, nt36532.ko).
 */
#ifndef TB375FC_MT6897_TOUCH_BOARD_H
#define TB375FC_MT6897_TOUCH_BOARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Display & Sensor Geometry ---- */
/* NativeLegacyDisplay GOP framebuffer is 2944x1840 (landscape). */
#define TB375FC_DISP_WIDTH          2944u
#define TB375FC_DISP_HEIGHT         1840u

/* nt36532.ko nvt_ts_work_func: 10x subpixel portrait ranges (0..18400, 0..29440). */
#define TB375FC_NVT_RAW_X_MAX       18400u
#define TB375FC_NVT_RAW_Y_MAX       29440u
#define TB375FC_NVT_MAX_TOUCH       10u

/* ---- MMIO Base Physical Addresses (from live-fdt.dts) ---- */
#define MT6897_TOPCKGEN_PHYS        0x10000000ULL
#define MT6897_TOPCKGEN_SIZE        0x00001000ULL

#define MT6897_GPIO_PHYS            0x10005000ULL
#define MT6897_GPIO_SIZE            0x00001000ULL

#define MT6897_SPI2_PHYS            0x11012000ULL
#define MT6897_SPI2_SIZE            0x00001000ULL  /* node reg size 0x100, mapped 4 KiB */
#define MT6897_SPI2_GIC_SPI         244u           /* interrupts = <0 0xf4 4 0> */

#define MT6897_PERICFG_AO_PHYS      0x11036000ULL
#define MT6897_PERICFG_AO_SIZE      0x00001000ULL

#define MT6897_IOCFG_TM_PHYS        0x11F20000ULL
#define MT6897_IOCFG_TM_SIZE        0x00001000ULL

/* ---- Clocks for spi2@11012000 (clk-mt6897.ko & clk-mt6897-peri.ko) ---- */
/* clocks = <&topckgen 0x7d (mainpll_d6_d2)>, <&topckgen 0x48 (spi2_sel)>, <&pericfg_ao 0x0e (peraop_spi2_bclk)> */

/* topckgen (0x10000000) spi2_sel (id 0x48):
 * mux_ofs=0x130, set_ofs=0x134, clr_ofs=0x138, upd_ofs=0x0c,
 * mux_shift=24, mux_width=3, gate_shift=31, upd_shift=13.
 * spi2_parents: [0]=tck_26m_mx9_ck (26 MHz), [2]=mainpll_d6_d2 (mainpll/12 ~182 MHz). */
#define MT6897_TOPCK_CLK_CFG_UPD2   0x000Cu
#define MT6897_TOPCK_SPI2_UPD_BIT   (1u << 13)
#define MT6897_TOPCK_SPI2_MUX_REG   0x0130u
#define MT6897_TOPCK_SPI2_MUX_SET   0x0134u
#define MT6897_TOPCK_SPI2_MUX_CLR   0x0138u
#define MT6897_TOPCK_SPI2_MUX_SHIFT 24u
#define MT6897_TOPCK_SPI2_MUX_MASK  (0x7u << 24)
#define MT6897_TOPCK_SPI2_PDN_BIT   (1u << 31)
#define MT6897_SPI2_PARENT_26M      0u
#define MT6897_SPI2_PARENT_MAINPLL  2u
#define MT6897_SPI2_CLK_26M_HZ      26000000u
#define MT6897_SPI2_CLK_MAINPLL_HZ  182000000u
#define TB375FC_NVT_SPI_MAX_HZ      9600000u       /* spi-max-frequency = <0x927c00> */

/* pericfg_ao (0x11036000) peraop_spi2_bclk (id 0x0e):
 * perao0_cg_regs: set=0x10, clr=0x28, sta=0x24; bit=14; ops=mtk_clk_gate_ops_setclr (0=enabled). */
#define MT6897_PERAO_CG0_SET        0x0010u
#define MT6897_PERAO_CG0_STA        0x0024u
#define MT6897_PERAO_CG0_CLR        0x0028u
#define MT6897_PERAO_SPI2_BCLK_BIT  (1u << 14)

/* ---- GPIOs & Pinmux (pinctrl-mt6897.ko & live-fdt.dts) ---- */
/* GPIO 9  : NT36532 IRQ   (mode 0 = GPIO, input)
 * GPIO 11 : SPI2_CLK/MI/MO (mode 1)
 * GPIO 12 : SPI2_CSB       (mode 1 = HW CS; mode 0 = manual GPIO CS)
 * GPIO 13 : SPI2_MO/MI     (mode 1)
 * GPIO 14 : SPI2_MI/MO     (mode 1)
 * GPIO 60 : NT36532 RESET  (mode 0 = GPIO, output) */
#define TB375FC_GPIO_TP_IRQ         9u
#define TB375FC_GPIO_SPI2_PIN11     11u
#define TB375FC_GPIO_SPI2_CSB       12u
#define TB375FC_GPIO_SPI2_PIN13     13u
#define TB375FC_GPIO_SPI2_PIN14     14u
#define TB375FC_GPIO_TP_RST         60u

/* gpio (0x10005000): each bank has VAL (+0), SET (+4), CLR (+8) at 0x10 stride. */
#define MT6897_GPIO_DIR0            0x0000u  /* GPIO  0..31 */
#define MT6897_GPIO_DIR1            0x0010u  /* GPIO 32..63 */
#define MT6897_GPIO_DOUT0           0x0100u
#define MT6897_GPIO_DOUT1           0x0110u
#define MT6897_GPIO_DIN0            0x0200u
#define MT6897_GPIO_DIN1            0x0210u
#define MT6897_GPIO_MODE1           0x0310u  /* GPIO  8..15 (4 bits/pin) */
#define MT6897_GPIO_MODE7           0x0370u  /* GPIO 56..63 (4 bits/pin) */
#define MT6897_REG_SET(base)        ((base) + 0x4u)
#define MT6897_REG_CLR(base)        ((base) + 0x8u)

/* iocfg_tm (0x11F20000): IES (input enable) & DRV for GPIO 9, 11..14, 60. */
#define MT6897_IOCFG_TM_DRV1        0x0010u  /* GPIO 9, 60 bits[8:6] */
#define MT6897_IOCFG_TM_DRV2        0x0020u  /* GPIO 11[17:15], 12[20:18], 13[23:21], 14[26:24] */
#define MT6897_IOCFG_TM_IES0        0x0080u  /* GPIO 9 bit 19, GPIO 60 bit 21 */
#define MT6897_IOCFG_TM_IES1        0x0090u  /* GPIO 11..14 bits 12..15 */
#define MT6897_IOCFG_TM_PD0         0x00A0u
#define MT6897_IOCFG_TM_PD1         0x00B0u
#define MT6897_IOCFG_TM_PU0         0x00C0u
#define MT6897_IOCFG_TM_PU1         0x00D0u

/* ---- MediaTek MT6985 / MT6897 SPI IPM v2 Registers (spi-mt65xx.ko) ---- */
/* mt6985_compat: need_pad_sel=1, enhance_timing=1, dma_ext=1, ipm_design=1, ipm_v2=1 */
#define MTK_SPI_CFG0_REG            0x0000u
#define MTK_SPI_CFG1_REG            0x0004u
#define MTK_SPI_TX_SRC_REG          0x0008u
#define MTK_SPI_RX_DST_REG          0x000Cu
#define MTK_SPI_TX_DATA_REG         0x0010u
#define MTK_SPI_RX_DATA_REG         0x0014u
#define MTK_SPI_CMD_REG             0x0018u
#define MTK_SPI_STATUS0_REG         0x001Cu  /* read-to-clear: bit0=FINISH_IF, bit1=PAUSE_IF */
#define MTK_SPI_STATUS1_REG         0x0020u  /* non-zero while status ready (FIFO poll reg) */
#define MTK_SPI_PAD_SEL_REG         0x0024u  /* pad-select = <0x00> */
#define MTK_SPI_CFG2_REG            0x0028u  /* enhance_timing: [31:16]=SCK_LOW, [15:0]=SCK_HIGH */
#define MTK_SPI_CFG3_IPM_REG        0x0040u  /* IPM duplex/mode: 0=full, 8=half-tx, 0xc=half-rx */

#define MTK_SPI_FIFO_SIZE           32u

/* SPI_CMD_REG (+0x18) bits verified from spi-mt65xx.ko disassembly */
#define MTK_SPI_CMD_ACT             (1u << 0)
#define MTK_SPI_CMD_RESUME          (1u << 1)
#define MTK_SPI_CMD_RST             (1u << 2)
#define MTK_SPI_CMD_PAUSE_EN_V1     (1u << 4)
#define MTK_SPI_CMD_CS_POL          (1u << 6)
#define MTK_SPI_CMD_PAUSE_EN_IPMV2  (1u << 7)   /* mt6985_compat ipm_v2=1 uses BIT(7) for PAUSE_EN! */
#define MTK_SPI_CMD_CPHA            (1u << 8)
#define MTK_SPI_CMD_CPOL            (1u << 9)
#define MTK_SPI_CMD_RX_DMA          (1u << 10)
#define MTK_SPI_CMD_TX_DMA          (1u << 11)
#define MTK_SPI_CMD_TXMSBF          (1u << 12)
#define MTK_SPI_CMD_RXMSBF          (1u << 13)
#define MTK_SPI_CMD_RX_ENDIAN       (1u << 14)
#define MTK_SPI_CMD_TX_ENDIAN       (1u << 15)
#define MTK_SPI_CMD_FINISH_IE       (1u << 16)
#define MTK_SPI_CMD_PAUSE_IE        (1u << 17)
#define MTK_SPI_CMD_IPM_NONIDLE     (1u << 18)  /* set by ipm_v2 in prepare_message (0xC0000) */
#define MTK_SPI_CMD_IPM_GET_TICKDLY (1u << 19)  /* set by ipm_design in prepare_message */
#define MTK_SPI_CMD_SAMPLE_SEL      (1u << 21)
#define MTK_SPI_CMD_TICK_DLY_SHIFT  22u         /* bits [24:22]; live-fdt tickdly = <3 0> */
#define MTK_SPI_CMD_TICK_DLY_MASK   (0x7u << 22)

#define MTK_SPI_CFG3_FULL_DUPLEX    0x00u
#define MTK_SPI_CFG3_HALF_TX_1BIT   0x08u
#define MTK_SPI_CFG3_HALF_RX_1BIT   0x0Cu

#define MTK_SPI_STATUS0_FINISH_IF   (1u << 0)
#define MTK_SPI_STATUS0_PAUSE_IF    (1u << 1)

/* Pure clock-divider helper matching mtk_spi_prepare_transfer() in spi-mt65xx.ko */
static inline uint32_t mt6897_spi_calc_half_div(uint32_t src_hz, uint32_t target_hz) {
    if (target_hz == 0 || target_hz >= (src_hz / 2u)) {
        return 1u;
    }
    uint32_t div = (src_hz + target_hz - 1u) / target_hz;
    uint32_t half = (div + 1u) / 2u;
    if (half < 1u) half = 1u;
    if (half > 65536u) half = 65536u;
    return half;
}

static inline uint32_t mt6897_spi_cfg2_for_half_div(uint32_t half_div) {
    uint32_t c = (half_div > 0u) ? (half_div - 1u) : 0u;
    if (c > 0xFFFFu) c = 0xFFFFu;
    return (c << 16) | c;
}

static inline uint32_t mt6897_spi_cfg1_for_chunk(uint32_t existing_cfg1, uint32_t chunk_len) {
    uint32_t pkt_len = (chunk_len > 0u) ? (chunk_len - 1u) : 0u;
    /* Preserve CS_IDLE [7:0], set packet_loop = 0 (1 loop) in [15:8], packet_len in [31:16]. */
    return (existing_cfg1 & 0xFFu) | ((pkt_len & 0xFFFFu) << 16);
}

#ifdef __cplusplus
}
#endif

#endif /* TB375FC_MT6897_TOUCH_BOARD_H */

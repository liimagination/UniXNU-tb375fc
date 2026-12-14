/* SPDX-License-Identifier: MIT */
/*
 * MT6897 / MT6985 IPM v2 SPI Master + Clock + GPIO Driver (Pure MMIO / Host-Testable).
 */
#ifndef TB375FC_MT6897_SPI_H
#define TB375FC_MT6897_SPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mt6897_mmio_ops {
    void *ctx;
    uint32_t (*read32)(void *ctx, uintptr_t base, uint32_t offset);
    void (*write32)(void *ctx, uintptr_t base, uint32_t offset, uint32_t val);
    void (*udelay)(void *ctx, uint32_t us);
} mt6897_mmio_ops_t;

typedef struct mt6897_spi_ctrl {
    mt6897_mmio_ops_t mmio;
    uintptr_t topckgen_base;
    uintptr_t pericfg_ao_base;
    uintptr_t gpio_base;
    uintptr_t iocfg_tm_base;
    uintptr_t spi2_base;

    uint32_t src_clk_hz;
    uint32_t bus_hz;
    uint32_t tick_dly;
    uint8_t  manual_cs;        /* 0 = HW CS + IPMv2 PAUSE_EN(BIT7); 1 = GPIO12 manual CS */
    uint8_t  use_26m_parent;   /* 0 = mainpll_d6_d2 (182 MHz), 1 = tck_26m (26 MHz) */
} mt6897_spi_ctrl_t;

typedef struct mt6897_hw_snapshot {
    uint32_t topck_spi2_mux;
    uint32_t perao_cg0_sta;
    uint32_t gpio_mode1;
    uint32_t gpio_mode7;
    uint32_t gpio_dir0;
    uint32_t gpio_dir1;
    uint32_t gpio_din0;
    uint32_t gpio_dout1;
    uint32_t iocfg_ies0;
    uint32_t iocfg_ies1;
    uint32_t spi_cfg0;
    uint32_t spi_cfg1;
    uint32_t spi_cfg2;
    uint32_t spi_cfg3;
    uint32_t spi_cmd;
    uint32_t spi_pad_sel;
    uint32_t spi_status1;
} mt6897_hw_snapshot_t;

/* Non-invasive Stage-1 register dump (zero MMIO writes). */
void mt6897_spi_snapshot(const mt6897_spi_ctrl_t *c, mt6897_hw_snapshot_t *out);

/* Stage-2: Enable SPI2 clocks (topckgen spi2_sel + pericfg_ao peraop_spi2_bclk). */
int mt6897_spi_enable_clocks(mt6897_spi_ctrl_t *c);

/* Stage-2: Configure GPIO 9 (IRQ input), 11..14 (SPI2), 60 (RESET high output). */
void mt6897_spi_configure_pins(const mt6897_spi_ctrl_t *c);

/* Configure SPI2 IPM v2 controller registers (mode 0, MSB-first, tickdly=3, pad_sel=0). */
void mt6897_spi_init_controller(mt6897_spi_ctrl_t *c);

/* Drive NT36532 hardware reset GPIO 60 (level: 0 = low/assert, 1 = high/release). */
void mt6897_tp_set_reset(const mt6897_spi_ctrl_t *c, int high);

/* Read NT36532 IRQ GPIO 9 level (0 or 1). */
int mt6897_tp_read_irq(const mt6897_spi_ctrl_t *c);

/* Full-duplex or half-duplex SPI transfer of arbitrary length using 32-byte FIFO polling.
 * Either tx or rx may be NULL (or both non-NULL for full-duplex).
 * Returns 0 on success, negative error code on timeout/invalid args. */
int mt6897_spi_xfer(mt6897_spi_ctrl_t *c, const uint8_t *tx, uint8_t *rx, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* TB375FC_MT6897_SPI_H */

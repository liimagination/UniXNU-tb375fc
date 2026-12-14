/* SPDX-License-Identifier: MIT */
/*
 * TB375FC (MT6897 / Dimensity 8300) Native Quad-Speaker Audio Driver
 * for iPadOS 27.0.1 (24A446)
 *
 * Hardware path (verified against TB375FC live-fdt.dts & MT6897 kernel sources):
 *   - Power Domain: MT6897_POWER_DOMAIN_AUDIO (SPM 0x1C001E2C + IFRBUS_AO 0x1002C0E0..EC BIT(6))
 *   - Clocks: APLL2 (196.608 MHz) -> TOPCKGEN (aud_intbus, aud_2, aud_engen2, audio_h)
 *             -> PERICFG_AO (0x11036038 bits 0..2) -> AUDIOSYS (0x11050008/0x10/0x14/0x38)
 *             + BL31 SMC MTK_SIP_AUDIO_CONTROL (0xC2000517: DOMAIN_SIDEBANDS, SRAM_REQUEST)
 *   - AFE Playback: DL2 SRAM ring at 0x11059000 (32 KiB, 48 kHz 16-bit stereo)
 *                   -> Crossbar AFE_CONN116_1 (DL2_CH1) / AFE_CONN117_1 (DL2_CH2)
 *                              AFE_CONN118_1 (DL2_CH1) / AFE_CONN119_1 (DL2_CH2)
 *                   -> ETDM_OUT4 (48 kHz master on GPIO 4/5/62/65 mode 5; 2-ch I2S or 4-ch TDM)
 *   - Quad SmartPAs: 4x Awinic AW883xx @ I2C6 (0x11280000, SCL=GPIO149, SDA=GPIO150)
 *                    addresses 0x34, 0x35, 0x36, 0x37, reset GPIOs 78..81, DSPBY=1 direct mode
 *   - iPadOS 27 Userland: ShengAudio / ShengAudioUserClient <-> CoreAudio HAL Tb375fcAudio.driver
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "ref/ShengAudioAbi.h"

extern "C" {
void kprintf(const char *fmt, ...);
void delay(int usec);
void sheng_audio_service_start(void);
void tb375fc_audio_register_classes(void);
void tb375fc_audio_probe(void);
IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type);
int sheng_audio_request(uint32_t selector);
extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));
}

namespace {

/* =========================================================================
 * Physical Addresses (MT6897 / TB375FC)
 * ========================================================================= */
static constexpr uint64_t PHYS_TOPCKGEN    = 0x10000000ULL;
static constexpr uint64_t PHYS_GPIO        = 0x10005000ULL;
static constexpr uint64_t PHYS_APMIXED     = 0x1000C000ULL;
static constexpr uint64_t PHYS_IFRBUS_AO   = 0x1002C000ULL;
static constexpr uint64_t PHYS_PERICFG_AO  = 0x11036000ULL;
static constexpr uint64_t PHYS_AFE_BASE    = 0x11050000ULL;
static constexpr uint64_t PHYS_AFE_SIZE    = 0x00009000ULL;
static constexpr uint64_t PHYS_AFE_SRAM    = 0x11059000ULL;
static constexpr uint64_t PHYS_AFE_SRAM_SZ = 0x00014000ULL; /* 80 KiB */
static constexpr uint64_t PHYS_I2C6        = 0x11280000ULL;
static constexpr uint64_t PHYS_IMPC_CLK    = 0x11281000ULL;
static constexpr uint64_t PHYS_SPM         = 0x1C001000ULL;

/* BL31 Audio SIP SMC */
static constexpr uint64_t MTK_SIP_AUDIO_CONTROL           = 0xC2000517ULL;
static constexpr uint64_t MTK_AUDIO_SMC_OP_SRAM_REQUEST   = 3ULL;
static constexpr uint64_t MTK_AUDIO_SMC_OP_DOMAIN_SIDEBANDS = 7ULL;

/* SPM Audio Power Domain (MT6897_POWER_DOMAIN_AUDIO) */
static constexpr uint32_t SPM_PWR_CFG_EN    = 0x000U;
static constexpr uint32_t SPM_AUDIO_PWR_CON = 0xE2CU;
static constexpr uint32_t SPM_PWR_RST_B     = (1U << 0);
static constexpr uint32_t SPM_PWR_ISO       = (1U << 1);
static constexpr uint32_t SPM_PWR_ON        = (1U << 2);
static constexpr uint32_t SPM_PWR_ON_2ND    = (1U << 3);
static constexpr uint32_t SPM_PWR_CLK_DIS   = (1U << 4);
static constexpr uint32_t SPM_SRAM_PDN      = (1U << 8);
static constexpr uint32_t SPM_SRAM_PDN_ACK  = (1U << 12);
static constexpr uint32_t SPM_PWR_ACK       = (1U << 30);
static constexpr uint32_t SPM_PWR_ACK_2ND   = (1U << 31);

/* IFRBUS_AO Audio Bus Protect */
static constexpr uint32_t IFR_AUD_EN        = 0x0E0U;
static constexpr uint32_t IFR_AUD_SET       = 0x0E4U;
static constexpr uint32_t IFR_AUD_CLR       = 0x0E8U;
static constexpr uint32_t IFR_AUD_RDY       = 0x0ECU;
static constexpr uint32_t IFR_AUD_BIT       = (1U << 6);

/* APMIXEDSYS APLL2 (196.608 MHz = 48 kHz * 4096) */
static constexpr uint32_t AP_PLL_CON3       = 0x00CU;
static constexpr uint32_t APLL2_TUNER_CON0  = 0x044U;
static constexpr uint32_t APLL2_CON0        = 0x33CU;
static constexpr uint32_t APLL2_CON1        = 0x340U;
static constexpr uint32_t APLL2_CON2        = 0x344U;
static constexpr uint32_t APLL2_CON4        = 0x34CU;
/* VCO = 196.608 * 16 = 3145.728 MHz -> PCW = 3145.728 / 26 * 2^24 = 0x78FD5264 */
static constexpr uint32_t APLL2_PCW_196M    = 0x78FD5264U;

/* TOPCKGEN Audio Muxes */
static constexpr uint32_t TOP_CLK_CFG_UPDATE  = 0x004U;
static constexpr uint32_t TOP_CLK_CFG_UPDATE1 = 0x008U;
static constexpr uint32_t TOP_CLK_CFG_6_SET   = 0x074U;
static constexpr uint32_t TOP_CLK_CFG_6_CLR   = 0x078U;
static constexpr uint32_t TOP_CLK_CFG_10_SET  = 0x0B4U;
static constexpr uint32_t TOP_CLK_CFG_10_CLR  = 0x0B8U;
static constexpr uint32_t TOP_CLK_CFG_11_SET  = 0x0C4U;
static constexpr uint32_t TOP_CLK_CFG_11_CLR  = 0x0C8U;
static constexpr uint32_t TOP_CLK_CFG_13_SET  = 0x0E4U;
static constexpr uint32_t TOP_CLK_CFG_13_CLR  = 0x0E8U;

/* PERICFG_AO & IMP_IIC_WRAP_C Clock Gates */
static constexpr uint32_t PERAO2_CG_CLR     = 0x038U; /* bits 0,1,2 = aud_slv, aud_mst, aud_intbus */
static constexpr uint32_t IMPC_CG_CLR       = 0xE04U; /* bit 0 = impc_ap_clock (i2c6) */
static constexpr uint32_t IMPC_CG_STA       = 0xE00U;

/* AFE Register Offsets (base 0x11050000) */
static constexpr uint32_t AUDIO_TOP_CON0       = 0x0000U;
static constexpr uint32_t AUDIO_TOP_CON1       = 0x0004U;
static constexpr uint32_t AUDIO_TOP_CON2       = 0x0008U; /* bit 8=ETDM_IN4, bit 15=ETDM_OUT4 (0=ungate) */
static constexpr uint32_t AUDIO_TOP_CON3       = 0x000CU;
static constexpr uint32_t AUDIO_TOP_CON4       = 0x0010U; /* bit 0=hop, 1=26m, 2=apll1, 3=apll2, 4=h208m, 12=tuner2 */
static constexpr uint32_t AUDIO_ENGEN_CON0     = 0x0014U; /* bit 0=26M_EN, bit 3=APLL2_EN */
static constexpr uint32_t AFE_APLL2_TUNER_CFG  = 0x0038U;
static constexpr uint32_t ETDM_IN4_CON0        = 0x13C0U;
static constexpr uint32_t ETDM_IN4_CON1        = 0x13C4U;
static constexpr uint32_t ETDM_IN4_CON2        = 0x13C8U;
static constexpr uint32_t ETDM_IN4_CON3        = 0x13CCU;
static constexpr uint32_t ETDM_IN4_CON4        = 0x13D0U;
static constexpr uint32_t ETDM_IN4_CON8        = 0x13E0U;
static constexpr uint32_t ETDM_IN4_CON9        = 0x13E4U;
static constexpr uint32_t ETDM_IN4_MON         = 0x13E8U;
static constexpr uint32_t ETDM_OUT4_MON        = 0x1460U;
static constexpr uint32_t ETDM_OUT4_CON0       = 0x1540U;
static constexpr uint32_t ETDM_OUT4_CON1       = 0x1544U;
static constexpr uint32_t ETDM_OUT4_CON4       = 0x1550U;
static constexpr uint32_t ETDM_4_7_COWORK_CON0 = 0x15E0U;
static constexpr uint32_t AFE_CBIP_CFG0        = 0x4380U;
static constexpr uint32_t AFE_CONN116_1        = 0x2F04U; /* I2SOUT4_CH1 */
static constexpr uint32_t AFE_CONN117_1        = 0x2F24U; /* I2SOUT4_CH2 */
static constexpr uint32_t AFE_CONN118_1        = 0x2F44U; /* I2SOUT4_CH3 */
static constexpr uint32_t AFE_CONN119_1        = 0x2F64U; /* I2SOUT4_CH4 */
static constexpr uint32_t AFE_MEMIF_CON0       = 0x4400U;
static constexpr uint32_t AFE_DL2_BASE_MSB     = 0x44A0U;
static constexpr uint32_t AFE_DL2_BASE         = 0x44A4U;
static constexpr uint32_t AFE_DL2_CUR_MSB      = 0x44A8U;
static constexpr uint32_t AFE_DL2_CUR          = 0x44ACU;
static constexpr uint32_t AFE_DL2_END_MSB      = 0x44B0U;
static constexpr uint32_t AFE_DL2_END          = 0x44B4U;
static constexpr uint32_t AFE_DL2_CON0         = 0x44C0U;

/* DL2 Hardware Ring inside AFE SRAM (32 KiB = 8192 stereo 16-bit frames = 170.7 ms @ 48 kHz) */
static constexpr uint32_t DL2_RING_BYTES  = 32768U;
static constexpr uint32_t DL2_RING_FRAMES = DL2_RING_BYTES / 4U; /* 4 B/frame (2ch x int16) */

/* Quad AW883xx SmartPAs on I2C6 */
static constexpr uint8_t  kAmpAddrs[4]    = { 0x34U, 0x35U, 0x36U, 0x37U };
static constexpr uint32_t kAmpResetGpio[4] = { 78U, 79U, 80U, 81U }; /* 0x4e..0x51 */

struct Mmio {
    IOMemoryMap *map;
    uintptr_t va;
};

static bool mapMmio(Mmio *m, uint64_t phys, uint64_t size, bool wc = false) {
    if (m->va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return false;
    IOOptionBits opt = kIOMapAnywhere | (wc ? kIOMapWriteCombineCache : kIOMapInhibitCache);
    m->map = mem->map(opt);
    if (!m->map && wc) {
        m->map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    }
    mem->release();
    if (!m->map) return false;
    m->va = static_cast<uintptr_t>(m->map->getVirtualAddress());
    return m->va != 0;
}

static inline uint32_t r32(uintptr_t base, uint32_t off) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
static inline void w32(uintptr_t base, uint32_t off, uint32_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    __asm__ volatile("dsb st" ::: "memory");
}
static inline void upd32(uintptr_t base, uint32_t off, uint32_t mask, uint32_t val) {
    uint32_t cur = r32(base, off);
    w32(base, off, (cur & ~mask) | (val & mask));
}

static uint64_t audioSmc(uint64_t fid, uint64_t x1 = 0, uint64_t x2 = 0, uint64_t x3 = 0) {
    register uint64_t r0 __asm__("x0") = fid;
    register uint64_t r1 __asm__("x1") = x1;
    register uint64_t r2 __asm__("x2") = x2;
    register uint64_t r3 __asm__("x3") = x3;
    __asm__ volatile("smc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) :: "x4", "x5", "x6", "x7", "memory");
    return r0;
}

static inline uint64_t nowNs() {
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

/* =========================================================================
 * MT6897 GPIO Helper
 * ========================================================================= */
static Mmio gTop, gGpio, gApmixed, gIfr, gPerao, gAfe, gSram, gI2c6, gImpc, gSpm;

static void gpioSetMode(uint32_t pin, uint32_t mode) {
    uint32_t reg = 0x300U + (pin / 8U) * 0x10U;
    uint32_t sft = (pin % 8U) * 4U;
    w32(gGpio.va, reg + 8U, 0xFU << sft);          /* CLR */
    if (mode) w32(gGpio.va, reg + 4U, (mode & 0x7U) << sft); /* SET */
}
static void gpioSetOutput(uint32_t pin, bool high) {
    uint32_t bank = pin / 32U;
    uint32_t bit  = 1U << (pin % 32U);
    uint32_t dir  = 0x000U + bank * 0x10U;
    uint32_t dout = 0x100U + bank * 0x10U;
    w32(gGpio.va, dout + (high ? 4U : 8U), bit);
    w32(gGpio.va, dir + 4U, bit);
}

/* =========================================================================
 * MT6897 I2C v2 Polling Helper (16-bit Big-Endian AW883xx Registers)
 * ========================================================================= */
static inline uint16_t i2cR16(uint32_t off) {
    uint16_t v = *reinterpret_cast<volatile uint16_t *>(gI2c6.va + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
static inline void i2cW16(uint32_t off, uint16_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint16_t *>(gI2c6.va + off) = v;
    __asm__ volatile("dsb st" ::: "memory");
}
static inline uint8_t i2cR8(uint32_t off) {
    uint8_t v = *reinterpret_cast<volatile uint8_t *>(gI2c6.va + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
static inline void i2cW8(uint32_t off, uint8_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint8_t *>(gI2c6.va + off) = v;
    __asm__ volatile("dsb st" ::: "memory");
}

static void i2c6InitBus() {
    /* Ungate IMP_IIC_WRAP_C bit 0 (i2c6) & configure GPIO 149/150 -> mode 1 (SCL6/SDA6) */
    w32(gImpc.va, IMPC_CG_CLR, 1U);
    gpioSetMode(149U, 1U);
    gpioSetMode(150U, 1U);
    uint16_t t_before = i2cR16(0x20U);
    uint16_t lt_before = i2cR16(0x2CU);
    uint16_t div_before = i2cR16(0x48U);
    uint16_t io_before = i2cR16(0x30U);
    kprintf("[tb375fc-audio] I2C6 init: impc=0x%08x timing=0x%04x ltiming=0x%04x div=0x%04x io=0x%04x\n",
            r32(gImpc.va, IMPC_CG_STA), t_before, lt_before, div_before, io_before);
    /* Only soft-reset & program fallback timing if untouched by LK (preserve gate-ic@11 config!) */
    if (t_before == 0U) {
        i2cW16(0x50U, 0x0001U); /* SOFTRESET */
        IODelay(20);
        i2cW16(0x50U, 0x0000U);
        i2cW16(0x20U, 0x0212U); /* TIMING safe ~240-400kHz fallback */
        i2cW16(0x30U, 0x0003U); /* IO_CONFIG open-drain */
    }
    i2cW16(0x08U, 0U);
    i2cW16(0x0CU, 0x01FFU);
}

static int awRead16(uint8_t slave7, uint8_t reg, uint16_t *out) {
    if (!gI2c6.va || !out) return -1;
    i2cW16(0x08U, 0U);
    i2cW16(0x0CU, 0x01FFU);
    i2cW16(0x38U, 0x0001U);
    i2cW16(0x10U, 0x003AU); /* ACKERR_DET | CLK_EXT_EN | DIR_CHANGE | RS */
    i2cW16(0x94U, static_cast<uint16_t>(slave7 << 1));
    i2cW16(0x14U, 1U);      /* TX 1 byte (reg) */
    i2cW16(0x44U, 2U);      /* RX 2 bytes (BE16) */
    i2cW16(0x18U, 2U);      /* 2 transactions */
    i2cW8(0x00U, reg);
    i2cW16(0x24U, 0x0001U);
    for (int i = 0; i < 500; ++i) {
        uint16_t st = i2cR16(0x0CU);
        if (st & 0x000FU) {
            i2cW16(0x0CU, 0x01FFU);
            if (st & 0x000EU) return -2;
            uint8_t hi = i2cR8(0x00U);
            uint8_t lo = i2cR8(0x00U);
            *out = static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
            return 0;
        }
        IODelay(10);
    }
    i2cW16(0x0CU, 0x01FFU);
    return -3;
}

static int awWrite16(uint8_t slave7, uint8_t reg, uint16_t val) {
    if (!gI2c6.va) return -1;
    i2cW16(0x08U, 0U);
    i2cW16(0x0CU, 0x01FFU);
    i2cW16(0x38U, 0x0001U);
    i2cW16(0x10U, 0x0028U); /* ACKERR_DET | CLK_EXT_EN */
    i2cW16(0x94U, static_cast<uint16_t>(slave7 << 1));
    i2cW16(0x14U, 3U);      /* TX 3 bytes (reg, hi, lo) */
    i2cW16(0x44U, 0U);
    i2cW16(0x18U, 1U);      /* 1 transaction */
    i2cW8(0x00U, reg);
    i2cW8(0x00U, static_cast<uint8_t>((val >> 8) & 0xFFU));
    i2cW8(0x00U, static_cast<uint8_t>(val & 0xFFU));
    i2cW16(0x24U, 0x0001U);
    for (int i = 0; i < 500; ++i) {
        uint16_t st = i2cR16(0x0CU);
        if (st & 0x000FU) {
            i2cW16(0x0CU, 0x01FFU);
            return (st & 0x000EU) ? -2 : 0;
        }
        IODelay(10);
    }
    i2cW16(0x0CU, 0x01FFU);
    return -3;
}

static int awUpd16(uint8_t slave7, uint8_t reg, uint16_t mask, uint16_t val) {
    uint16_t cur = 0;
    int rc = awRead16(slave7, reg, &cur);
    if (rc != 0) return rc;
    return awWrite16(slave7, reg, static_cast<uint16_t>((cur & ~mask) | (val & mask)));
}

/* =========================================================================
 * Audio Subsystem State & Shared Rings
 * ========================================================================= */
struct AudioState {
    uint32_t mode;
    uint32_t started;
    uint32_t hw_ready;
    uint32_t out_running;
    uint32_t in_running;
    uint32_t out_req; /* 0=none, 1=start, 2=stop */
    uint32_t in_req;

    uint16_t amp_pid[4];
    bool     amp_ok[4];
    uint32_t amp_count;

    IOBufferMemoryDescriptor *ctrl_md;
    IOBufferMemoryDescriptor *out_md;
    IOBufferMemoryDescriptor *in_md;
    ShengAudioControl *ctrl;
    ShengAudioDiag    *diag;
    int16_t           *out_ring;
    int16_t           *in_ring;

    uint32_t dl2_wr_frame; /* frame cursor written into DL2 SRAM ring (0..DL2_RING_FRAMES-1) */
    uint64_t next_sample;  /* next sample index to consume from out_ring */
    uint32_t interval_peak;
    bool     dl2_active;
    bool     amps_pd;
    uint32_t idle_pd_en;
    uint32_t wake_flag;
};

static AudioState gAud = {};

/* =========================================================================
 * MT6897 Audio Power Domain + Clocks + ETDM_OUT4 + DL2
 * ========================================================================= */
static bool mt6897AudioPowerOn() {
    /* 1. Enable SPM register access & power on MT6897_POWER_DOMAIN_AUDIO (0xE2C) */
    w32(gSpm.va, SPM_PWR_CFG_EN, 0x0B160001U);
    uint32_t con = r32(gSpm.va, SPM_AUDIO_PWR_CON);
    bool alreadyOn = ((con & (SPM_PWR_ON | SPM_PWR_ACK | SPM_PWR_RST_B)) ==
                      (SPM_PWR_ON | SPM_PWR_ACK | SPM_PWR_RST_B)) &&
                     ((con & (SPM_PWR_ISO | SPM_PWR_CLK_DIS | SPM_SRAM_PDN)) == 0U);
    if (!alreadyOn) {
        upd32(gSpm.va, SPM_AUDIO_PWR_CON, SPM_PWR_ON, SPM_PWR_ON);
        upd32(gSpm.va, SPM_AUDIO_PWR_CON, SPM_PWR_ON_2ND, SPM_PWR_ON_2ND);
        bool ack = false;
        for (int i = 0; i < 200; ++i) {
            if ((r32(gSpm.va, SPM_AUDIO_PWR_CON) & (SPM_PWR_ACK | SPM_PWR_ACK_2ND)) ==
                (SPM_PWR_ACK | SPM_PWR_ACK_2ND)) { ack = true; break; }
            IODelay(50);
        }
        if (!ack) {
            kprintf("[tb375fc-audio] WARN: SPM AUDIO PWR_ACK timeout (con=0x%08x)\n",
                    r32(gSpm.va, SPM_AUDIO_PWR_CON));
        }
        upd32(gSpm.va, SPM_AUDIO_PWR_CON, SPM_PWR_CLK_DIS, 0U);
        upd32(gSpm.va, SPM_AUDIO_PWR_CON, SPM_PWR_ISO, 0U);
        upd32(gSpm.va, SPM_AUDIO_PWR_CON, SPM_PWR_RST_B, SPM_PWR_RST_B);
        upd32(gSpm.va, SPM_AUDIO_PWR_CON, SPM_SRAM_PDN, 0U);
        for (int i = 0; i < 200; ++i) {
            if ((r32(gSpm.va, SPM_AUDIO_PWR_CON) & SPM_SRAM_PDN_ACK) == 0U) break;
            IODelay(50);
        }
    }

    /* 2. Release IFRBUS_AO audio bus protection (BIT 6) */
    w32(gIfr.va, IFR_AUD_CLR, IFR_AUD_BIT);
    for (int i = 0; i < 100; ++i) {
        if ((r32(gIfr.va, IFR_AUD_RDY) & IFR_AUD_BIT) == 0U) break;
        IODelay(50);
    }

    /* 3. Enable PERICFG_AO audio clocks (aud_slv, aud_mst, aud_intbus) */
    w32(gPerao.va, PERAO2_CG_CLR, 0x7U);

    /* 4. Enable APMIXEDSYS APLL2 @ 196.608 MHz */
    uint32_t con0 = r32(gApmixed.va, APLL2_CON0);
    uint32_t con1 = r32(gApmixed.va, APLL2_CON1);
    uint32_t con2 = r32(gApmixed.va, APLL2_CON2);
    kprintf("[tb375fc-audio] APLL2 before: con0=0x%08x con1=0x%08x con2=0x%08x con4=0x%08x\n",
            con0, con1, con2, r32(gApmixed.va, APLL2_CON4));
    if ((con0 & 1U) == 0U) {
        upd32(gApmixed.va, APLL2_CON4, 1U, 1U);      /* PWR_ON */
        IODelay(5);
        upd32(gApmixed.va, APLL2_CON4, 2U, 0U);      /* ISO_EN = 0 */
        IODelay(5);
        upd32(gApmixed.va, APLL2_CON1, (7U << 24), (4U << 24)); /* posdiv = /16 */
        w32(gApmixed.va, APLL2_CON2, APLL2_PCW_196M);
        w32(gApmixed.va, APLL2_TUNER_CON0, APLL2_PCW_196M + 1U);
        upd32(gApmixed.va, APLL2_CON0, 1U, 1U);      /* EN = 1 */
        IODelay(30);
        upd32(gApmixed.va, AP_PLL_CON3, (1U << 1), (1U << 1)); /* APLL2 tuner */
    }
    kprintf("[tb375fc-audio] APLL2 after: con0=0x%08x con1=0x%08x con2=0x%08x con4=0x%08x\n",
            r32(gApmixed.va, APLL2_CON0), r32(gApmixed.va, APLL2_CON1),
            r32(gApmixed.va, APLL2_CON2), r32(gApmixed.va, APLL2_CON4));

    /* 5. Configure TOPCKGEN audio muxes */
    /* aud_intbus_sel: CLK_CFG_6[17:16]=0 (26M), clear pdn[23], update bit 26 */
    w32(gTop.va, TOP_CLK_CFG_6_CLR, (3U << 16) | (1U << 23));
    w32(gTop.va, TOP_CLK_CFG_UPDATE, (1U << 26));
    /* aud_engen2_sel: CLK_CFG_10[9:8]=1 (apll2_d4=49.152M), clear pdn[15], update1 bit 10 */
    w32(gTop.va, TOP_CLK_CFG_10_CLR, (3U << 8) | (1U << 15));
    w32(gTop.va, TOP_CLK_CFG_10_SET, (1U << 8));
    w32(gTop.va, TOP_CLK_CFG_UPDATE1, (1U << 10));
    /* aud_2_sel: CLK_CFG_11[24]=1 (apll2_ck=196.608M), clear pdn[31], update1 bit 16 */
    w32(gTop.va, TOP_CLK_CFG_11_CLR, (1U << 24) | (1U << 31));
    w32(gTop.va, TOP_CLK_CFG_11_SET, (1U << 24));
    w32(gTop.va, TOP_CLK_CFG_UPDATE1, (1U << 16));
    /* audio_h_sel: CLK_CFG_13[17:16]=2 (apll2_d2=98.304M), clear pdn[23], update1 bit 23 */
    w32(gTop.va, TOP_CLK_CFG_13_CLR, (3U << 16) | (1U << 23));
    w32(gTop.va, TOP_CLK_CFG_13_SET, (2U << 16));
    w32(gTop.va, TOP_CLK_CFG_UPDATE1, (1U << 23));
    IODelay(100);

    /* 6. Notify BL31 SPM audio sidebands & SRAM request */
    uint64_t sb = audioSmc(MTK_SIP_AUDIO_CONTROL, MTK_AUDIO_SMC_OP_DOMAIN_SIDEBANDS);
    uint64_t sr = audioSmc(MTK_SIP_AUDIO_CONTROL, MTK_AUDIO_SMC_OP_SRAM_REQUEST);

    /* 7. Ungate ALL AFE internal clocks & enable CBIP (exact match to stock mt6897-afe-pcm.c L4888..4898!) */
    w32(gAfe.va, AUDIO_TOP_CON4, 0x0U);
    w32(gAfe.va, AUDIO_TOP_CON0, 0x0U);
    w32(gAfe.va, AUDIO_TOP_CON1, 0x0U);
    w32(gAfe.va, AUDIO_TOP_CON2, 0x0U);
    w32(gAfe.va, AUDIO_TOP_CON3, 0x0U);
    upd32(gAfe.va, AFE_CBIP_CFG0, 0x1U, 0x1U);
    upd32(gAfe.va, AFE_APLL2_TUNER_CFG, 0x0000FFF7U, 0x00000374U);
    upd32(gAfe.va, AFE_APLL2_TUNER_CFG, 1U, 1U);
    upd32(gAfe.va, AUDIO_ENGEN_CON0, (1U << 0) | (1U << 3), (1U << 0) | (1U << 3));

    /* 8. Configure I2S4 / ETDM_OUT4 pins: GPIO 4(LRCK), 5(DI), 62(DO), 65(BCK) -> mode 5 */
    gpioSetMode(4U, 5U);
    gpioSetMode(5U, 5U);
    gpioSetMode(62U, 5U);
    gpioSetMode(65U, 5U);

    kprintf("[tb375fc-audio] SPM=0x%08x IFR=0x%08x SMC(sb=%lld sr=%lld) TOP2=0x%08x TOP4=0x%08x ENG=0x%08x CBIP=0x%08x\n",
            r32(gSpm.va, SPM_AUDIO_PWR_CON), r32(gIfr.va, IFR_AUD_EN),
            (long long)sb, (long long)sr,
            r32(gAfe.va, AUDIO_TOP_CON2), r32(gAfe.va, AUDIO_TOP_CON4),
            r32(gAfe.va, AUDIO_ENGEN_CON0), r32(gAfe.va, AFE_CBIP_CFG0));
    kprintf("[tb375fc-audio] TOPCLK cfg6=%08x cfg10=%08x cfg11=%08x cfg13=%08x | GPIO m0=%08x m7=%08x m8=%08x\n",
            r32(gTop.va, 0x70U), r32(gTop.va, 0xB0U), r32(gTop.va, 0xC0U), r32(gTop.va, 0xE0U),
            r32(gGpio.va, 0x300U), r32(gGpio.va, 0x370U), r32(gGpio.va, 0x380U));
    return true;
}

static void mt6897StartEtdmAndDl2() {
    /* Zero DL2 SRAM ring (32 KiB @ 0x11059000) */
    volatile uint32_t *sram32 = reinterpret_cast<volatile uint32_t *>(gSram.va);
    for (uint32_t i = 0; i < DL2_RING_BYTES / 4U; ++i) {
        sram32[i] = 0U;
    }
    __asm__ volatile("dsb sy" ::: "memory");

    /* Normal non-compact SRAM access */
    upd32(gAfe.va, AFE_MEMIF_CON0, (1U << 0) | (1U << 1), 0U);

    /* Crossbar: DL2_CH1 (bit 4) -> I2SOUT4_CH1 & CH3; DL2_CH2 (bit 5) -> I2SOUT4_CH2 & CH4 */
    w32(gAfe.va, AFE_CONN116_1, (1U << 4));
    w32(gAfe.va, AFE_CONN117_1, (1U << 5));
    w32(gAfe.va, AFE_CONN118_1, (1U << 4));
    w32(gAfe.va, AFE_CONN119_1, (1U << 5));

    kprintf("[tb375fc-audio] ETDM reset defaults: OUT4(0=%08x 1=%08x 4=%08x) IN4(0=%08x 1=%08x 2=%08x 3=%08x 4=%08x) CW0=%08x\n",
            r32(gAfe.va, ETDM_OUT4_CON0), r32(gAfe.va, ETDM_OUT4_CON1), r32(gAfe.va, ETDM_OUT4_CON4),
            r32(gAfe.va, ETDM_IN4_CON0), r32(gAfe.va, ETDM_IN4_CON1), r32(gAfe.va, ETDM_IN4_CON2),
            r32(gAfe.va, ETDM_IN4_CON3), r32(gAfe.va, ETDM_IN4_CON4), r32(gAfe.va, ETDM_4_7_COWORK_CON0));

    /*
     * Configure ETDM_OUT4 & ETDM_IN4 using RMW upd32() (matching stock mt6897-dai-i2s.c L2600..2895!)
     * CRITICAL: Do NOT overwrite CON1/CON4 with w32() — OUT_REG_CK_EN_SEL_AUTO (bit 10) and
     * OUT_REG_LRCK_AUTO_MODE (bit 29) MUST stay enabled or the clock divider outputs ZERO BCK/LRCK!
     */
    upd32(gAfe.va, ETDM_OUT4_CON0, 1U, 0U); /* disable while configuring */
    upd32(gAfe.va, ETDM_IN4_CON0,  1U, 0U);

    /* ETDM_OUT4 (48 kHz 2-ch 32-bit-slot Philips I2S master = 64fs = 3.072 MHz BCK) */
    upd32(gAfe.va, ETDM_OUT4_CON1,
          (0x1FU << 0) | (0x1FU << 5) | (1U << 15) | (1U << 29),
          (5U << 0)    | (6U << 5)    | (1U << 15) | (1U << 29));
    upd32(gAfe.va, ETDM_OUT4_CON4,
          (0x1FU << 0) | (0x7U << 6) | (1U << 10) | (0x1FU << 24),
          (5U << 0)    | (1U << 6)   | (1U << 10) | (10U << 24)); /* FS=48k, CLK=APLL, CK_AUTO=1, RELATCH=48k */
    upd32(gAfe.va, ETDM_OUT4_CON0,
          (1U << 1) | (1U << 5) | (0x7U << 6) | (0x1FU << 11) | (0x1FU << 16) | (0x1FU << 23) | (0x7U << 28),
          (0U << 1) | (0U << 5) | (0U << 6)   | (31U << 11)   | (31U << 16)   | (1U << 23)    | (1U << 28));

    /* ETDM_IN4 (matching mt6897-dai-i2s.c L2600..2664, synced to ETDM_OUT4 master) */
    upd32(gAfe.va, ETDM_IN4_CON1,
          (0x1FU << 0) | (0x1FU << 5) | (1U << 15),
          (5U << 0)    | (3U << 5)    | (1U << 15));
    /* CRITICAL: REG_CLOCK_SOURCE_SEL is [12:10] (1=APLL), REG_CK_EN_SEL_AUTO is BIT 14 (NOT bit 12!) */
    upd32(gAfe.va, ETDM_IN4_CON2,
          (0x7U << 10) | (1U << 14) | (1U << 31),
          (1U << 10)   | (1U << 14) | (0U << 31)); /* CLK=APLL(1), CK_AUTO(bit14)=1, MULTI_IP=0 */
    upd32(gAfe.va, ETDM_IN4_CON3, (0x1FU << 26), (5U << 26));
    upd32(gAfe.va, ETDM_IN4_CON4, (0x1FU << 20), (10U << 20));
    upd32(gAfe.va, ETDM_IN4_CON8, (1U << 8) | (0x1FU << 0), 0U);
    upd32(gAfe.va, ETDM_IN4_CON9, (0x1FU << 10) | (0x1FU << 5) | (0x1FU << 0), (6U << 10));
    upd32(gAfe.va, ETDM_IN4_CON0,
          (1U << 1) | (1U << 5) | (0x7U << 6) | (0x1FU << 11) | (0x1FU << 16) | (0x1FU << 23) | (0x7U << 28),
          (1U << 1) | (0U << 5) | (0U << 6)   | (31U << 11)   | (31U << 16)   | (1U << 23)    | (1U << 28));

    /* Cowork: ETDM_OUT4 slave_sel=ETDMIN4_MASTER(0), ETDM_IN4 slave_sel=ETDMOUT4_MASTER(8) */
    upd32(gAfe.va, ETDM_4_7_COWORK_CON0, (0xFU << 8) | (0xFU << 24), (0U << 8) | (8U << 24));

    /* Enable ETDM_OUT4 + ETDM_IN4 so BCLK (3.072 MHz) & LRCK (48 kHz) start ticking! */
    upd32(gAfe.va, ETDM_OUT4_CON0, 1U, 1U);
    upd32(gAfe.va, ETDM_IN4_CON0,  1U, 1U);

    kprintf("[tb375fc-audio] ETDM armed: OUT4(0=%08x 1=%08x 4=%08x mon=%08x) IN4(0=%08x 1=%08x 2=%08x mon=%08x) CW0=%08x\n",
            r32(gAfe.va, ETDM_OUT4_CON0), r32(gAfe.va, ETDM_OUT4_CON1), r32(gAfe.va, ETDM_OUT4_CON4), r32(gAfe.va, ETDM_OUT4_MON),
            r32(gAfe.va, ETDM_IN4_CON0), r32(gAfe.va, ETDM_IN4_CON1), r32(gAfe.va, ETDM_IN4_CON2), r32(gAfe.va, ETDM_IN4_MON),
            r32(gAfe.va, ETDM_4_7_COWORK_CON0));

    /* Configure DL2 SRAM Ring (48 kHz, 16-bit stereo, continuous ring) */
    upd32(gAfe.va, AFE_DL2_CON0, (1U << 28), 0U);
    w32(gAfe.va, AFE_DL2_BASE_MSB, 0U);
    w32(gAfe.va, AFE_DL2_END_MSB,  0U);
    w32(gAfe.va, AFE_DL2_BASE, static_cast<uint32_t>(PHYS_AFE_SRAM));
    w32(gAfe.va, AFE_DL2_END,  static_cast<uint32_t>(PHYS_AFE_SRAM + DL2_RING_BYTES - 1U));
    /* DL2_CON0: FS=0xA (48k, bits 12:8), PBUF=2 (bits 6:5), MONO=0 (bit 4), HD=0 (16-bit), ON=1 (bit 28) */
    w32(gAfe.va, AFE_DL2_CON0, (0xAU << 8) | (2U << 5) | (1U << 28));
    gAud.dl2_active = true;
    gAud.dl2_wr_frame = 0;

    IOSleep(5);
    uint32_t cur1 = r32(gAfe.va, AFE_DL2_CUR);
    IOSleep(10);
    uint32_t cur2 = r32(gAfe.va, AFE_DL2_CUR);
    kprintf("[tb375fc-audio] DL2 running! base=0x%08x end=0x%08x cur1=0x%08x cur2=0x%08x (+%u B in 10ms) ETDM_OUT4=0x%08x\n",
            r32(gAfe.va, AFE_DL2_BASE), r32(gAfe.va, AFE_DL2_END),
            cur1, cur2, (cur2 >= cur1) ? (cur2 - cur1) : (DL2_RING_BYTES - (cur1 - cur2)),
            r32(gAfe.va, ETDM_OUT4_CON0));
}

/* =========================================================================
 * Quad AW883xx SmartPA Probe & Direct DSP-Bypass Bring-Up
 * ========================================================================= */
static void aw883xxBringUpAll() {
    i2c6InitBus();

    /* Hardware reset pulse on GPIO 78..81 (mode 0, low 2ms -> high 5ms) */
    for (int i = 0; i < 4; ++i) {
        gpioSetMode(kAmpResetGpio[i], 0U);
        gpioSetOutput(kAmpResetGpio[i], false);
    }
    IOSleep(3);
    for (int i = 0; i < 4; ++i) {
        gpioSetOutput(kAmpResetGpio[i], true);
    }
    IOSleep(6);

    gAud.amp_count = 0;
    for (int i = 0; i < 4; ++i) {
        uint8_t addr = kAmpAddrs[i];
        uint16_t pid = 0;
        int rc = awRead16(addr, 0x00U, &pid);
        if (rc != 0) {
            kprintf("[tb375fc-audio] AW883xx[%d]@0x%02x probe FAILED (rc=%d, impc=0x%08x)\n",
                    i, addr, rc, r32(gImpc.va, IMPC_CG_STA));
            continue;
        }
        gAud.amp_pid[i] = pid;
        gAud.amp_ok[i]  = true;
        gAud.amp_count++;

        /* Even channels (0, 2) = Left (CHSEL=1); Odd channels (1, 3) = Right (CHSEL=2) */
        uint16_t chsel = ((i & 1) == 0) ? 1U : 2U;

        if (pid == 0x2049U) {
            /* AW883xx PID 2049: I2SCTRL(0x06): SLOT=0(I2S), CHSEL, I2SMD=0(Philips), FS=0(16b), BCK=2(64fs), SR=8(48k) */
            uint16_t i2sctrl = static_cast<uint16_t>((0U << 12) | (chsel << 10) | (0U << 8) | (0U << 6) | (2U << 4) | 8U);
            awWrite16(addr, 0x06U, i2sctrl);
            /* I2SCFG1(0x07): I2SRXEN=1 (bit 1), I2STXEN=0 (bit 0) */
            awUpd16(addr, 0x07U, 0x0003U, 0x0002U);
            /* SYSCTRL2(0x05): safe moderate volume (~-12 dB = 0x24 << 6) */
            awUpd16(addr, 0x05U, 0xFFC0U, static_cast<uint16_t>(0x18U << 6));
            /* SYSCTRL(0x04): DSPBY=1(bit2), I2SEN=1(bit6), PWDN=0(bit0) */
            awUpd16(addr, 0x04U, (1U << 8) | (1U << 6) | (1U << 2) | (1U << 1) | (1U << 0),
                    (1U << 8) | (1U << 6) | (1U << 2) | (1U << 1)); /* stay muted+amppd until PLL locks */
        } else {
            /* AW883xx PID 2066 / 2183: I2SCTRL1(0x06), I2SCTRL2(0x07), I2SCTRL3(0x08) */
            uint16_t i2s1 = static_cast<uint16_t>((chsel << 10) | (0U << 8) | (0U << 6) | (2U << 4) | 8U);
            awWrite16(addr, 0x06U, i2s1);
            awUpd16(addr, 0x07U, (7U << 12), 0U);           /* SLOT_NUM = 0 (I2S mode) */
            awUpd16(addr, 0x08U, (1U << 10) | (1U << 9), (1U << 10)); /* I2SRXEN=1, I2STXEN=0 */
            /* SYSCTRL2(0x05): VOL bits [9:0] -> safe ~-12 dB (0x30) */
            awUpd16(addr, 0x05U, 0x03FFU, 0x0030U);
            /* SYSCTRL(0x04): ULS_HMUTE=0(bit15), HMUTE=1(bit8), I2SEN=1(bit6), DSPBY=1(bit2), AMPPD=1(bit1), PWDN=0(bit0) */
            awUpd16(addr, 0x04U, (1U << 15) | (1U << 8) | (1U << 6) | (1U << 2) | (1U << 1) | (1U << 0),
                    (1U << 8) | (1U << 6) | (1U << 2) | (1U << 1));
        }
        IOSleep(5);
        uint16_t st1 = 0;
        (void)awRead16(addr, 0x01U, &st1);
        /* On amp 0, if NOCLKS(bit5) is set or PLLS(bit0) unlocked, test ETDM_IN4 master & auto-off clear */
        if (i == 0 && ((st1 & 0x0020U) != 0U || (st1 & 0x0001U) == 0U)) {
            kprintf("[tb375fc-audio] AW883xx[0] SYSST=0x%04x under ETDM_OUT4 master (mon out=%08x in=%08x) -> trying ETDM_IN4 master...\n",
                    st1, r32(gAfe.va, ETDM_OUT4_MON), r32(gAfe.va, ETDM_IN4_MON));
            upd32(gAfe.va, ETDM_OUT4_CON0, 1U, 0U);
            upd32(gAfe.va, ETDM_IN4_CON0,  1U, 0U);
            upd32(gAfe.va, ETDM_OUT4_CON1, (1U << 10) | (1U << 11), 0U); /* clear LRCK/BCK_AUTO_OFF */
            upd32(gAfe.va, ETDM_IN4_CON1,  (1U << 10) | (1U << 11), 0U);
            upd32(gAfe.va, ETDM_IN4_CON0,  (1U << 1), (0U << 1)); /* IN4 master -> drives I2SIN4_BCK(GPIO65)/LRCK(GPIO4)! */
            upd32(gAfe.va, ETDM_OUT4_CON0, (1U << 1), (1U << 1)); /* OUT4 synced to IN4 master (CW0 OUT4_SLAVE_SEL=0) */
            upd32(gAfe.va, ETDM_IN4_CON0,  1U, 1U);
            upd32(gAfe.va, ETDM_OUT4_CON0, 1U, 1U);
            IOSleep(8);
            uint16_t st_fb = 0;
            (void)awRead16(addr, 0x01U, &st_fb);
            kprintf("[tb375fc-audio] ETDM_IN4 master fallback: SYSST=0x%04x (OUT4=%08x IN4=%08x mon=%08x/%08x)\n",
                    st_fb, r32(gAfe.va, ETDM_OUT4_CON0), r32(gAfe.va, ETDM_IN4_CON0),
                    r32(gAfe.va, ETDM_OUT4_MON), r32(gAfe.va, ETDM_IN4_MON));
            if ((st_fb & 0x0001U) != 0U && (st_fb & 0x0020U) == 0U) {
                st1 = st_fb;
            } else {
                /* Also test ETDM_OUT4 master with LRCK/BCK_AUTO_OFF cleared */
                upd32(gAfe.va, ETDM_OUT4_CON0, 1U, 0U);
                upd32(gAfe.va, ETDM_IN4_CON0,  1U, 0U);
                upd32(gAfe.va, ETDM_OUT4_CON0, (1U << 1), (0U << 1));
                upd32(gAfe.va, ETDM_IN4_CON0,  (1U << 1), (1U << 1));
                upd32(gAfe.va, ETDM_OUT4_CON0, 1U, 1U);
                upd32(gAfe.va, ETDM_IN4_CON0,  1U, 1U);
                IOSleep(8);
                uint16_t st_fb2 = 0;
                (void)awRead16(addr, 0x01U, &st_fb2);
                kprintf("[tb375fc-audio] ETDM_OUT4 master (no-auto-off): SYSST=0x%04x (mon=%08x/%08x)\n",
                        st_fb2, r32(gAfe.va, ETDM_OUT4_MON), r32(gAfe.va, ETDM_IN4_MON));
                st1 = st_fb2;
            }
        }
        /* AW883xx PID 2049 mode2 CCO_MUX fallback (matching aw883xx_device.c:619) if PLL unlocked */
        if ((st1 & 0x0001U) == 0U && (st1 & 0x0020U) == 0U) {
            awUpd16(addr, 0x52U, (1U << 14), 0U);
            IOSleep(4);
            awUpd16(addr, 0x52U, (1U << 14), (1U << 14));
            IOSleep(4);
            (void)awRead16(addr, 0x01U, &st1);
        }
        /* Release AMPPD=0 (bit 1) and HMUTE=0 (bit 8) */
        awUpd16(addr, 0x04U, (1U << 8) | (1U << 1), 0U);
        IOSleep(2);
        uint16_t st2 = 0, sc = 0, s5 = 0, s6 = 0, s7 = 0, s8 = 0;
        (void)awRead16(addr, 0x01U, &st2);
        (void)awRead16(addr, 0x04U, &sc);
        (void)awRead16(addr, 0x05U, &s5);
        (void)awRead16(addr, 0x06U, &s6);
        (void)awRead16(addr, 0x07U, &s7);
        (void)awRead16(addr, 0x08U, &s8);
        kprintf("[tb375fc-audio] AW883xx[%d]@0x%02x PID=0x%04x ch=%s SYSST=0x%04x->0x%04x R4=%04x R5=%04x R6=%04x R7=%04x R8=%04x\n",
                i, addr, pid, (chsel == 1U) ? "L" : "R", st1, st2, sc, s5, s6, s7, s8);
    }
}

static void aw883xxSetIdlePowerDown(bool down) {
    if (down == gAud.amps_pd) return;
    if (down) {
        for (int i = 0; i < 4; ++i) {
            if (!gAud.amp_ok[i]) continue;
            (void)awUpd16(kAmpAddrs[i], 0x04U, (1U << 8) | (1U << 1) | (1U << 0),
                          (1U << 8) | (1U << 1) | (1U << 0));
        }
        gAud.amps_pd = true;
        if (gSram.va) {
            volatile uint32_t *sram32 = reinterpret_cast<volatile uint32_t *>(gSram.va);
            for (uint32_t i = 0; i < DL2_RING_BYTES / 4U; ++i) sram32[i] = 0U;
            __asm__ volatile("dsb st" ::: "memory");
        }
        kprintf("[tb375fc-audio] amps -> IDLE_PD\n");
    } else {
        for (int i = 0; i < 4; ++i) {
            if (!gAud.amp_ok[i]) continue;
            (void)awUpd16(kAmpAddrs[i], 0x04U, (1U << 0), 0U);
        }
        IOSleep(1);
        for (int i = 0; i < 4; ++i) {
            if (!gAud.amp_ok[i]) continue;
            (void)awUpd16(kAmpAddrs[i], 0x04U, (1U << 1), 0U);
        }
        IOSleep(1);
        for (int i = 0; i < 4; ++i) {
            if (!gAud.amp_ok[i]) continue;
            (void)awUpd16(kAmpAddrs[i], 0x04U, (1U << 8), 0U);
        }
        gAud.amps_pd = false;
        kprintf("[tb375fc-audio] amps -> ACTIVE\n");
    }
}
static void audioWaitIdleMs(uint32_t ms) {
    if (__atomic_exchange_n(&gAud.wake_flag, 0U, __ATOMIC_ACQ_REL) != 0U) return;
    uint64_t deadline = 0ULL;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    assert_wait_deadline(reinterpret_cast<event_t>(&gAud.wake_flag), THREAD_UNINT, deadline);
    if (__atomic_exchange_n(&gAud.wake_flag, 0U, __ATOMIC_ACQ_REL) != 0U) {
        clear_wait(current_thread(), THREAD_AWAKENED);
    } else {
        thread_block(THREAD_CONTINUE_NULL);
    }
}

/* =========================================================================
 * ShengAudio Shared Memory & Real-Time Consumer Thread
 * ========================================================================= */
static bool initSharedMemory() {
    gAud.ctrl_md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, 4096U, 4096U);
    gAud.out_md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
        SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_OUT_CHANNELS * sizeof(int16_t), 4096U);
    gAud.in_md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
        SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_IN_CHANNELS * sizeof(int16_t), 4096U);
    if (!gAud.ctrl_md || !gAud.out_md || !gAud.in_md) return false;

    gAud.ctrl = static_cast<ShengAudioControl *>(gAud.ctrl_md->getBytesNoCopy());
    gAud.out_ring = static_cast<int16_t *>(gAud.out_md->getBytesNoCopy());
    gAud.in_ring  = static_cast<int16_t *>(gAud.in_md->getBytesNoCopy());
    memset(gAud.ctrl, 0, 4096U);
    memset(gAud.out_ring, 0, SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_OUT_CHANNELS * sizeof(int16_t));
    memset(gAud.in_ring, 0, SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_IN_CHANNELS * sizeof(int16_t));
    gAud.diag = reinterpret_cast<ShengAudioDiag *>(reinterpret_cast<uint8_t *>(gAud.ctrl) + SHENG_AUDIO_DIAG_OFFSET);

    mach_timebase_info_data_t tb = {};
    clock_timebase_info(&tb);
    uint64_t hz = (tb.numer > 0) ? (1000000000ULL * tb.denom / tb.numer) : 24000000ULL;
    uint64_t tpf_q32 = ((hz << 32) + (SHENG_AUDIO_RATE / 2U)) / SHENG_AUDIO_RATE;

    uint64_t now_ticks = 0;
    clock_get_uptime(&now_ticks);

    gAud.ctrl->magic               = SHENG_AUDIO_MAGIC;
    gAud.ctrl->version             = SHENG_AUDIO_VERSION;
    gAud.ctrl->rate                = SHENG_AUDIO_RATE;
    gAud.ctrl->out_channels        = SHENG_AUDIO_OUT_CHANNELS;
    gAud.ctrl->in_channels         = SHENG_AUDIO_IN_CHANNELS;
    gAud.ctrl->period_frames       = SHENG_AUDIO_PERIOD_FRAMES;
    gAud.ctrl->ring_frames         = SHENG_AUDIO_RING_FRAMES;
    gAud.ctrl->lead_frames         = SHENG_AUDIO_PERIOD_FRAMES * 8U; /* 80 ms lead for video/web load resilience */
    gAud.ctrl->ticks_per_frame_q32 = tpf_q32;
    gAud.ctrl->out_anchor_host     = now_ticks;
    gAud.ctrl->in_anchor_host      = now_ticks;
    gAud.ctrl->state               = ShengAudioOutputReady;
    kprintf("[tb375fc-audio] SharedMem ready: timer=%lluHz tpf_q32=0x%llx lead=%u\n",
            hz, tpf_q32, gAud.ctrl->lead_frames);
    return true;
}

static void pumpDl2FromRing() {
    if (!gAud.dl2_active || !gAud.ctrl || !gAud.out_ring) return;

    uint32_t hw_cur = r32(gAfe.va, AFE_DL2_CUR);
    uint32_t hw_off = (hw_cur >= PHYS_AFE_SRAM && hw_cur < PHYS_AFE_SRAM + DL2_RING_BYTES)
                      ? (hw_cur - static_cast<uint32_t>(PHYS_AFE_SRAM)) : 0U;
    uint32_t hw_frame = (hw_off / 4U) % DL2_RING_FRAMES;

    /* Maintain ~30 ms (1440 frames) buffered ahead of DL2 hardware read pointer */
    const uint32_t kTargetAhead = 1440U;
    uint32_t ahead = (gAud.dl2_wr_frame >= hw_frame)
                     ? (gAud.dl2_wr_frame - hw_frame)
                     : (DL2_RING_FRAMES - hw_frame + gAud.dl2_wr_frame);
    if (ahead >= kTargetAhead && ahead < DL2_RING_FRAMES - 480U) return;

    uint32_t to_write = (ahead < kTargetAhead) ? (kTargetAhead - ahead) : 480U;
    if (to_write > 1920U) to_write = 1920U;

    volatile uint32_t *sram32 = reinterpret_cast<volatile uint32_t *>(gSram.va);
    bool running = (gAud.out_running != 0U);
    uint64_t written = gAud.ctrl->out_written;

    for (uint32_t f = 0; f < to_write; ++f) {
        uint32_t packed = 0U;
        if (running) {
            uint64_t idx = gAud.next_sample++;
            uint32_t slot = static_cast<uint32_t>(idx % SHENG_AUDIO_RING_FRAMES);
            int16_t l = gAud.out_ring[slot * 2U + 0U];
            int16_t r = gAud.out_ring[slot * 2U + 1U];
            uint32_t al = (l < 0) ? static_cast<uint32_t>(-static_cast<int32_t>(l)) : static_cast<uint32_t>(l);
            uint32_t ar = (r < 0) ? static_cast<uint32_t>(-static_cast<int32_t>(r)) : static_cast<uint32_t>(r);
            uint32_t pk = (al > ar) ? al : ar;
            if (pk > gAud.interval_peak) gAud.interval_peak = pk;
            gAud.out_ring[slot * 2U + 0U] = 0;
            gAud.out_ring[slot * 2U + 1U] = 0;
            packed = static_cast<uint32_t>(static_cast<uint16_t>(l)) |
                     (static_cast<uint32_t>(static_cast<uint16_t>(r)) << 16);
        }
        sram32[gAud.dl2_wr_frame] = packed;
        if (++gAud.dl2_wr_frame >= DL2_RING_FRAMES) gAud.dl2_wr_frame = 0;
    }
    __asm__ volatile("dsb st" ::: "memory");

    if (running) {
        gAud.ctrl->out_frames += to_write;
        if (gAud.next_sample > written + SHENG_AUDIO_PERIOD_FRAMES) {
            gAud.ctrl->out_late += 1U;
        }
    }
}

static void unmapMmio(Mmio *m) {
    if (m->map) {
        m->map->release();
        m->map = nullptr;
    }
    m->va = 0;
}

/* Strictly read-only Run 32l MT6897 display controller / OVL / SMI LARB / DISP_IOMMU probe
 * for hardware zero-copy 120 Hz scanout design. Never writes any display register. */
static void mt6897ProbeDispHwOnce(void) {
    uint32_t noProbe = 0;
    if (PE_parse_boot_argn("no-disp-probe", &noProbe, sizeof(noProbe)) && noProbe != 0U) {
        return;
    }
    uint64_t fbPhys = static_cast<uint64_t>(PE_state.video.v_baseAddr);
    kprintf("[tb375fc-disp-probe] PE_video base=0x%llx %lux%lu row=%lu depth=%lu\n",
            static_cast<unsigned long long>(fbPhys),
            static_cast<unsigned long>(PE_state.video.v_width),
            static_cast<unsigned long>(PE_state.video.v_height),
            static_cast<unsigned long>(PE_state.video.v_rowBytes),
            static_cast<unsigned long>(PE_state.video.v_depth));

    static constexpr struct { const char *name; uint64_t phys; } kDispCfgs[] = {
        { "disp0-cfg", 0x14000000ULL },
        { "disp1-cfg", 0x14200000ULL },
        { "ovl0-cfg",  0x14400000ULL },
        { "ovl1-cfg",  0x14600000ULL },
    };
    for (unsigned i = 0; i < 4; ++i) {
        Mmio m = {};
        if (mapMmio(&m, kDispCfgs[i].phys, 0x1000ULL)) {
            kprintf("[tb375fc-disp-probe] %s(0x%08llx) cg100=0x%08x cg110=0x%08x cg120=0x%08x\n",
                    kDispCfgs[i].name, static_cast<unsigned long long>(kDispCfgs[i].phys),
                    r32(m.va, 0x100U), r32(m.va, 0x110U), r32(m.va, 0x120U));
            unmapMmio(&m);
        }
    }

    static constexpr struct { const char *name; uint64_t phys; } kMutexes[] = {
        { "mutex0", 0x14001000ULL },
        { "mutex1", 0x14201000ULL },
        { "omutx0", 0x14401000ULL },
        { "omutx1", 0x14601000ULL },
    };
    for (unsigned i = 0; i < 4; ++i) {
        Mmio m = {};
        if (mapMmio(&m, kMutexes[i].phys, 0x1000ULL)) {
            kprintf("[tb375fc-disp-probe] %s(0x%08llx) inten=0x%08x intsta=0x%08x m0_en=0x%08x m0_mod0=0x%08x m0_mod1=0x%08x m0_ctl=0x%08x\n",
                    kMutexes[i].name, static_cast<unsigned long long>(kMutexes[i].phys),
                    r32(m.va, 0x000U), r32(m.va, 0x004U), r32(m.va, 0x020U),
                    r32(m.va, 0x030U), r32(m.va, 0x034U), r32(m.va, 0x02CU));
            unmapMmio(&m);
        }
    }

    static constexpr struct { const char *name; uint64_t phys; } kOvls[] = {
        { "disp0-ovl0", 0x14402000ULL },
        { "disp0-ovl1", 0x14403000ULL },
        { "disp1-ovl0", 0x14602000ULL },
        { "disp1-ovl1", 0x14603000ULL },
    };
    const uint32_t fbPrefix = static_cast<uint32_t>(fbPhys & 0xfff00000ULL);
    for (unsigned i = 0; i < 4; ++i) {
        Mmio m = {};
        if (mapMmio(&m, kOvls[i].phys, 0x1000ULL)) {
            uint32_t en = r32(m.va, 0x00CU);
            uint32_t roi = r32(m.va, 0x020U);
            uint32_t src = r32(m.va, 0x02CU);
            uint32_t l0con = r32(m.va, 0x030U);
            uint32_t l0sz = r32(m.va, 0x038U);
            uint32_t l0off = r32(m.va, 0x03CU);
            uint32_t l0pit = r32(m.va, 0x044U);
            uint32_t l0adr = r32(m.va, 0xF40U);
            uint32_t l0msb = r32(m.va, 0xF30U);
            kprintf("[tb375fc-disp-probe] %s en=0x%x roi=0x%08x src=0x%x L0(con=0x%08x sz=0x%08x off=0x%08x pit=0x%08x f40=0x%08x f30=0x%08x)\n",
                    kOvls[i].name, en, roi, src, l0con, l0sz, l0off, l0pit, l0adr, l0msb);
            if (fbPrefix != 0U) {
                for (uint32_t off = 0; off < 0x1000U; off += 4U) {
                    uint32_t v = r32(m.va, off);
                    if ((v & 0xfff00000U) == fbPrefix) {
                        kprintf("[tb375fc-disp-probe]   MATCH %s+0x%03x = 0x%08x (fb=0x%llx)\n",
                                kOvls[i].name, off, v, static_cast<unsigned long long>(fbPhys));
                    }
                }
            }
            unmapMmio(&m);
        }
    }

    static constexpr struct { const char *name; uint64_t phys; } kLarbs[] = {
        { "smi-larb0",  0x1440C000ULL },
        { "smi-larb20", 0x1460C000ULL },
    };
    for (unsigned i = 0; i < 2; ++i) {
        Mmio m = {};
        if (mapMmio(&m, kLarbs[i].phys, 0x1000ULL)) {
            kprintf("[tb375fc-disp-probe] %s nsec[0..5]=0x%x,0x%x,0x%x,0x%x,0x%x,0x%x\n",
                    kLarbs[i].name,
                    r32(m.va, 0x380U), r32(m.va, 0x384U), r32(m.va, 0x388U),
                    r32(m.va, 0x38CU), r32(m.va, 0x390U), r32(m.va, 0x394U));
            unmapMmio(&m);
        }
    }

    static constexpr struct { const char *name; uint64_t phys; } kIommus[] = {
        { "disp-iommu0", 0x1E802000ULL },
        { "disp-iommu1", 0x1E810000ULL },
    };
    for (unsigned i = 0; i < 2; ++i) {
        Mmio m = {};
        if (mapMmio(&m, kIommus[i].phys, 0x1000ULL)) {
            kprintf("[tb375fc-disp-probe] %s pt=0x%08x ctrl=0x%08x ivrp=0x%08x axi=0x%08x int0=0x%08x\n",
                    kIommus[i].name,
                    r32(m.va, 0x000U), r32(m.va, 0x048U), r32(m.va, 0x050U),
                    r32(m.va, 0x110U), r32(m.va, 0x120U));
            unmapMmio(&m);
        }
    }
}

static void audioWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb375fc-audio");
    IOSleep(2000); /* Let platform power/I2C settle */

    bool ok = true;
    ok &= mapMmio(&gTop,     PHYS_TOPCKGEN,   0x1000ULL);
    ok &= mapMmio(&gGpio,    PHYS_GPIO,       0x1000ULL);
    ok &= mapMmio(&gApmixed, PHYS_APMIXED,    0x1000ULL);
    ok &= mapMmio(&gIfr,     PHYS_IFRBUS_AO,  0x1000ULL);
    ok &= mapMmio(&gPerao,   PHYS_PERICFG_AO, 0x1000ULL);
    ok &= mapMmio(&gAfe,     PHYS_AFE_BASE,   PHYS_AFE_SIZE);
    ok &= mapMmio(&gSram,    PHYS_AFE_SRAM,   PHYS_AFE_SRAM_SZ, true);
    ok &= mapMmio(&gI2c6,    PHYS_I2C6,       0x1000ULL);
    ok &= mapMmio(&gImpc,    PHYS_IMPC_CLK,   0x1000ULL);
    ok &= mapMmio(&gSpm,     PHYS_SPM,        0x1000ULL);
    if (!ok || !initSharedMemory()) {
        kprintf("[tb375fc-audio] ERROR: MMIO or shared memory init failed!\n");
        (void)thread_terminate(current_thread());
        return;
    }

    (void)mt6897AudioPowerOn();
    mt6897StartEtdmAndDl2();
    aw883xxBringUpAll();

    gAud.hw_ready = 1U;
    sheng_audio_service_start();
    mt6897ProbeDispHwOnce();

    uint32_t pdArg = 1U;
    PE_parse_boot_argn("audio-idle-pd", &pdArg, sizeof(pdArg));
    gAud.idle_pd_en = (pdArg != 0U) ? 1U : 0U;
    gAud.amps_pd = false;
    uint64_t idle_since_ns = nowNs();
    uint64_t next_stat = nowNs() + 10000000000ULL;
    uint64_t start_out_ns = 0ULL;
    uint32_t seen_unk = 0U, seen_tr = 0U, seen_ev = 0U;
    ShengAudioTrace *tr = reinterpret_cast<ShengAudioTrace *>(
        reinterpret_cast<uint8_t *>(gAud.ctrl) + SHENG_AUDIO_TRACE_OFFSET);
    ShengAudioEvLog *evl = reinterpret_cast<ShengAudioEvLog *>(
        reinterpret_cast<uint8_t *>(gAud.ctrl) + SHENG_AUDIO_EVLOG_OFFSET);
    for (;;) {
        uint32_t oreq = __atomic_exchange_n(&gAud.out_req, 0U, __ATOMIC_ACQ_REL);
        if (oreq == 1U) {
            if (gAud.amps_pd) aw883xxSetIdlePowerDown(false);
            idle_since_ns = 0ULL;
            uint64_t now_ticks = 0;
            clock_get_uptime(&now_ticks);
            uint64_t anchor = gAud.ctrl->out_anchor_host;
            uint64_t elapsed_ticks = (now_ticks > anchor) ? (now_ticks - anchor) : 0ULL;
            /* Sample index corresponding to current host time (128-bit to avoid 32-bit uptime overflow!) */
            gAud.next_sample = static_cast<uint64_t>(
                (static_cast<unsigned __int128>(elapsed_ticks) << 32) / gAud.ctrl->ticks_per_frame_q32);
            uint32_t hw_cur = r32(gAfe.va, AFE_DL2_CUR);
            uint32_t hw_off = (hw_cur >= PHYS_AFE_SRAM && hw_cur < PHYS_AFE_SRAM + DL2_RING_BYTES)
                              ? (hw_cur - static_cast<uint32_t>(PHYS_AFE_SRAM)) : 0U;
            gAud.dl2_wr_frame = ((hw_off / 4U) + 960U) % DL2_RING_FRAMES;
            gAud.out_running = 1U;
            gAud.ctrl->state |= ShengAudioOutputRunning;
            start_out_ns = nowNs();
            kprintf("[tb375fc-audio] StartOutput: next_sample=%llu written=%llu wr=%u\n",
                    gAud.next_sample, gAud.ctrl->out_written, gAud.diag->writes);
        } else if (oreq == 2U) {
            gAud.out_running = 0U;
            idle_since_ns = nowNs();
            gAud.ctrl->state &= ~ShengAudioOutputRunning;
            uint64_t dur_ms = start_out_ns ? ((nowNs() - start_out_ns) / 1000000ULL) : 0ULL;
            kprintf("[tb375fc-audio] StopOutput: dur=%llums frames=%llu late=%u wr=%u written=%llu ahead=%d..%d skew=%d..%d iof=%u tc=%d pri=%d\n",
                    dur_ms, gAud.ctrl->out_frames, gAud.ctrl->out_late,
                    gAud.diag->writes, gAud.ctrl->out_written,
                    gAud.diag->ahead_min, gAud.diag->ahead_max,
                    gAud.diag->skew_min, gAud.diag->skew_max,
                    gAud.diag->io_frames, gAud.diag->io_tc, gAud.diag->io_pri);
        }

        /* Drain HAL event ring, unknown properties, and failed/set trace entries */
        uint32_t cur_ev = __atomic_load_n(&evl->seq, __ATOMIC_ACQUIRE);
        if (cur_ev > seen_ev + SHENG_AUDIO_EVLOG_SLOTS) seen_ev = cur_ev - SHENG_AUDIO_EVLOG_SLOTS;
        while (seen_ev < cur_ev) {
            const ShengAudioEv &e = evl->ev[seen_ev % SHENG_AUDIO_EVLOG_SLOTS];
            char tag[13];
            for (int k = 0; k < 12; ++k) tag[k] = e.tag[k];
            tag[12] = '\0';
            const char *kn = (e.kind == ShengEvAddClient) ? "ADD_CLI" :
                             (e.kind == ShengEvRemClient) ? "REM_CLI" :
                             (e.kind == ShengEvStartIO)   ? "START_IO" :
                             (e.kind == ShengEvStopIO)    ? "STOP_IO" :
                             (e.kind == ShengEvSetProp)   ? "SET_PROP" :
                             (e.kind == ShengEvFirstIO)   ? "FIRST_IO" : "?";
            kprintf("[tb375fc-audio] EV#%u %s a=%u b=%d c=%d tag='%s'\n",
                    seen_ev, kn, e.a, static_cast<int32_t>(e.b), static_cast<int32_t>(e.c), tag);
            seen_ev++;
        }
        uint32_t cur_unk = gAud.diag->count;
        if (cur_unk > SHENG_AUDIO_DIAG_SLOTS) cur_unk = SHENG_AUDIO_DIAG_SLOTS;
        while (seen_unk < cur_unk) {
            uint32_t sel = gAud.diag->selector[seen_unk];
            uint32_t wh = gAud.diag->where[seen_unk];
            kprintf("[tb375fc-audio] UNK#%u obj=%u sel='%c%c%c%c'(0x%08x) sc='%c'\n",
                    seen_unk, wh >> 24,
                    static_cast<char>((sel >> 24) & 0xFF), static_cast<char>((sel >> 16) & 0xFF),
                    static_cast<char>((sel >> 8) & 0xFF), static_cast<char>(sel & 0xFF),
                    sel, static_cast<char>(wh & 0xFF));
            seen_unk++;
        }
        uint32_t cur_tr = tr->count;
        if (cur_tr > SHENG_AUDIO_TRACE_SLOTS) cur_tr = SHENG_AUDIO_TRACE_SLOTS;
        while (seen_tr < cur_tr) {
            uint32_t sel = tr->entry[seen_tr][0];
            uint32_t inf = tr->entry[seen_tr][1];
            if ((inf & 3U) != 0U) { /* print all SetPropertyData (bit 0) and any failed call (bit 1) */
                kprintf("[tb375fc-audio] TR#%u obj=%u sel='%c%c%c%c' sc='%c' set=%u fail=%u\n",
                        seen_tr, inf >> 24,
                        static_cast<char>((sel >> 24) & 0xFF), static_cast<char>((sel >> 16) & 0xFF),
                        static_cast<char>((sel >> 8) & 0xFF), static_cast<char>(sel & 0xFF),
                        static_cast<char>((inf >> 16) & 0xFF), inf & 1U, (inf >> 1) & 1U);
            }
            seen_tr++;
        }

        uint64_t t = nowNs();
        const bool dispOff = (&gTb375fcDisplayOff != nullptr &&
                              __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
        if (gAud.out_running == 0U) {
            if (idle_since_ns == 0ULL) idle_since_ns = t;
            if (gAud.idle_pd_en && !gAud.amps_pd &&
                (dispOff || (t >= idle_since_ns + 2000000000ULL))) {
                aw883xxSetIdlePowerDown(true);
            }
        }
        if (gAud.out_running != 0U || !gAud.amps_pd) {
            pumpDl2FromRing();
        }
        if (t >= next_stat) {
            uint32_t cur_pk = gAud.interval_peak;
            gAud.interval_peak = 0U;
            if (!dispOff || gAud.out_running != 0U) {
                kprintf("[tb375fc-audio] stat: amps=%u(pd=%u) run=%u loads=%u wr=%u frames=%llu peak=%u cur=%u vol=%u clk=%u(rc=%d) dl2=0x%08x ah=%d..%d sk=%d..%d tc=%d/%d\n",
                        gAud.amp_count, gAud.amps_pd ? 1U : 0U, gAud.out_running,
                        gAud.diag->loads, gAud.diag->writes, gAud.ctrl->out_frames,
                        gAud.diag->mix_peak, cur_pk, gAud.diag->volume_milli,
                        gAud.diag->host_clock, gAud.diag->host_clock_result,
                        r32(gAfe.va, AFE_DL2_CUR),
                        gAud.diag->ahead_min, gAud.diag->ahead_max,
                        gAud.diag->skew_min, gAud.diag->skew_max,
                        gAud.diag->io_tc, gAud.diag->io_pri);
            }
            next_stat = t + ((dispOff && gAud.out_running == 0U) ? 60000000000ULL : 10000000000ULL);
        }
        if (gAud.out_running != 0U) {
            IOSleep(2U);
        } else {
            audioWaitIdleMs(150U);
        }
    }
}

} /* namespace */

extern "C" IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type) {
    IOBufferMemoryDescriptor *m = nullptr;
    if (type == ShengAudioMemoryControl) m = gAud.ctrl_md;
    else if (type == ShengAudioMemoryOutput) m = gAud.out_md;
    else if (type == ShengAudioMemoryInput) m = gAud.in_md;
    if (m) m->retain();
    return m;
}

extern "C" int sheng_audio_request(uint32_t selector) {
    if (!gAud.hw_ready) return -1;
    if (selector == ShengAudioStartOutput) {
        __atomic_store_n(&gAud.out_req, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&gAud.wake_flag, 1U, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gAud.wake_flag));
        return 0;
    }
    if (selector == ShengAudioStopOutput) {
        __atomic_store_n(&gAud.out_req, 2U, __ATOMIC_RELEASE);
        __atomic_store_n(&gAud.wake_flag, 1U, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gAud.wake_flag));
        return 0;
    }
    if (selector == ShengAudioStartInput || selector == ShengAudioStopInput) {
        return 0;
    }
    return -1;
}

extern "C" void tb375fc_audio_probe(void) {
    uint32_t mode = 0;
    if (!PE_parse_boot_argn("audio", &mode, sizeof(mode)) || mode == 0U) {
        return;
    }
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gAud.started, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    gAud.mode = mode;
    tb375fc_audio_register_classes();

    thread_t th = nullptr;
    if (kernel_thread_start(audioWorker, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    } else {
        kprintf("[tb375fc-audio] ERROR: failed to start tb375fc-audio thread\n");
    }
}

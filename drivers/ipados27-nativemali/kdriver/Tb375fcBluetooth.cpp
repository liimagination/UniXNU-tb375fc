/* SPDX-License-Identifier: MIT */
/*
 * TB375FC (MT6897 / Dimensity 8300) Native CONNSYS Bluetooth 5.x Driver
 * for iPadOS 27.0.1 (24A446)
 *
 * Hardware path (verified against stock MT6897 bt_drv / platform_6897.h / Kbuild):
 *   - SUPPORT_BEIF=1, SUPPORT_BIN2IMG=1, CFG_BT_ATF_SUPPORT=0, ENABLESTP=FALSE
 *   - Shares ConnInfra (D-Die 0x02050400 + MT6637 A-Die + PMIC rails) with Tb375fcConnSys
 *   - LK preloads BT MCU + BT RAM firmware into ro-bt-emi (0x8CC00000, size 0x2E0000)
 *   - Direct MMIO BGFSYS power-on sequence -> BGF_IP_VER 0x02080000 -> SW_DBG_CTL 0x1D1E
 *   - 32 KiB lock-free BEIF shared-memory H4 ring at 0x8D7A0000 (0x8CC00000 + 0xBA0000)
 *   - Bridges raw H4 HCI packets directly to Apple's iPadOS 27 bluetoothd via UART.SK
 *     (qbt_transport.c: com.apple.uart.sk.bluetooth + kern.qbt_{power_on,boot,firmware})
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <string.h>

#include "qbt_transport.h"

extern "C" {
int tb375fc_connsys_get_bt_windows(uintptr_t *connsys_va_out, uintptr_t *emi_va_out, bool *conninfra_up_out);
int tb375fc_connsys_notify_bt_power(bool on);
void tb375fc_bluetooth_probe(void);
extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));
}

namespace {

/* =========================================================================
 * MT6897 CONNSYS / BGFSYS Register Offsets (relative to 0x18000000)
 * ========================================================================= */
static constexpr uint64_t PHYS_INFRACFG_AO_BASE   = 0x10001000ULL;
static constexpr uint32_t OFF_INFRACFG_BGF_CCIF   = 0x00000BF0U; /* 0x10001BF0 */
static constexpr uint64_t PHYS_BGF2MD_PCCIF5_BASE = 0x1025C000ULL;
static constexpr uint32_t OFF_PCCIF5_RX_ACK       = 0x00000014U; /* 0x1025C014 */

/* ConnInfra RGU (0x18000000) */
static constexpr uint32_t OFF_RGU_BGF_ON_PWR_CTL  = 0x00000020U;
static constexpr uint32_t OFF_RGU_BGF_CPU_SW_RST  = 0x00000124U;
static constexpr uint32_t OFF_RGU_SEMA_M1_RST_B   = 0x0000015CU;
static constexpr uint32_t OFF_RGU_BGF_OFF_PWR_ACK = 0x00000424U;

/* ConnInfra CFG (0x18001000) */
static constexpr uint32_t OFF_CFG_BT_PWRCTLCR0    = 0x00001208U;
static constexpr uint32_t OFF_CFG_PWRCTRL1        = 0x00001210U;
static constexpr uint32_t OFF_CFG_CONN2BT_SLP_CTL = 0x00001450U;
static constexpr uint32_t OFF_CFG_CONN2BT_SLP_STA = 0x00001454U;
static constexpr uint32_t OFF_CFG_BT2CONN_SLP_CTL = 0x00001460U;
static constexpr uint32_t OFF_CFG_BT2CONN_SLP_STA = 0x00001464U;

/* ConnInfra WT_SLP_CTL (0x18003000) */
static constexpr uint32_t OFF_WT_SLP_TOP_CK_2     = 0x00003128U;

/* ConnInfra CFG Version (0x18011000) & BT EMI Req (0x18011118) */
static constexpr uint32_t OFF_CONN_CFG_VERSION    = 0x00011000U;
static constexpr uint32_t OFF_CONN_BT_EMI_REQ     = 0x00011118U;
static constexpr uint32_t CONN_INFRA_CFG_ID       = 0x02050400U;

/* BGF Driver Dump / PC (0x18023A00) */
static constexpr uint32_t OFF_BGF_DBG_VAL         = 0x00023A00U;
static constexpr uint32_t OFF_BGF_DBG_SEL         = 0x00023A04U;

/* CCIF4 & BGF MCUCIRQ / SW IRQ (0x1803E000 / 0x1803F000) */
static constexpr uint32_t OFF_CCIF4_BGF2AP_ACK    = 0x0003E014U;
static constexpr uint32_t OFF_BGF_MCUCIRQ         = 0x0003F00CU; /* write 0x3 -> wake BGF for BEIF TX */
static constexpr uint32_t OFF_BGF_SW_IRQ_STATUS   = 0x0003F010U;
static constexpr uint32_t OFF_BGF_SW_IRQ_RESET    = 0x0003F014U;
static constexpr uint32_t BGF_SWIRQ_FW_LOG        = (1U << 0);
static constexpr uint32_t BGF_SWIRQ_SUBSYS_RST    = (1U << 1);
static constexpr uint32_t BGF_SWIRQ_WHOLE_RST     = (1U << 2);
static constexpr uint32_t BGF_SWIRQ_FW2AP_NOTIFY  = (1U << 3);

/* ConnSys Host CSR Top (0x18060000) */
static constexpr uint32_t OFF_BGF_LPCTL           = 0x00060030U;
static constexpr uint32_t OFF_BGF_IRQ_STAT        = 0x00060034U;
static constexpr uint32_t OFF_BGF_IRQ_EN          = 0x00060038U;
static constexpr uint32_t OFF_BGF_IRQ_STAT2       = 0x0006003CU;
static constexpr uint32_t OFF_CONN_WAKEUP_BT      = 0x000601A8U;
static constexpr uint32_t OFF_CONN_MCU_PC         = 0x0006022CU;
static constexpr uint32_t OFF_BGF_MAILBOX_STA     = 0x00060268U;
static constexpr uint32_t OFF_CONNSYS_PWR_STATES  = 0x00060A10U;
static constexpr uint32_t OFF_BGF_MONFLG_ON_OUT   = 0x00060C00U;
static constexpr uint32_t OFF_HOSTCSR2BGF_DBG_SEL = 0x00060C04U;

/* BTSYS Semaphore M1 release (0x18071200..0x18071260) */
static constexpr uint32_t OFF_BTSYS_SEMA_M1_START = 0x00071200U;
static constexpr uint32_t OFF_BTSYS_SEMA_M1_END   = 0x00071260U;

/* BGFSYS Control (0x18800000) & Info (0x18812000) & Delay Chain (0x18820284) */
static constexpr uint32_t OFF_BGF_MCCR            = 0x00800100U;
static constexpr uint32_t OFF_BGF_MCCR_SET        = 0x00800104U;
static constexpr uint32_t OFF_BGF_SW_DBG_CTL      = 0x0080016CU;
static constexpr uint32_t OFF_BGF_IP_VERSION      = 0x00812000U;
static constexpr uint32_t OFF_BGF_HCLK_FRZ_WIN    = 0x00812100U;
static constexpr uint32_t OFF_BGF_DLY_CHAIN_CTL   = 0x00820284U;

static constexpr uint32_t BGF_IP_VER_ID           = 0x02080000U;
static constexpr uint32_t BGF_ROM_READY_MAGIC     = 0x00001D1EU;

/* EMI offsets (relative to 0x8CC00000) */
static constexpr uint32_t EMI_CONNLOG_BT_OFFSET   = 0x00B48000U; /* 64 KiB (mt6897_connsyslog.h) */
static constexpr uint32_t EMI_CONNLOG_BT_SIZE     = 0x00010000U;
static constexpr uint32_t EMI_CONNLOG_PRIM_SIZE   = 0x00008000U; /* 32 KiB */
static constexpr uint32_t EMI_CONNLOG_MCU_SIZE    = 0x00004000U; /* 16 KiB */
static constexpr uint32_t EMI_FW_VER_PTR_OFFSET   = 0x00B48024U;
static constexpr uint32_t EMI_COREDUMP_BT_OFFSET  = 0x00B58000U; /* 96 KiB (mt6897_coredump.c) */
static constexpr uint32_t EMI_COREDUMP_BT_SIZE    = 0x00018000U;
static constexpr uint32_t EMI_BEIF_OFFSET         = 0x00BA0000U;
static constexpr uint32_t EMI_BEIF_SIZE           = 32768U;

/* BEIF protocol constants (exact match to btmtk_beif.c) */
static constexpr uint32_t BEIF_HEADER_KEY         = 0x55665566U;
static constexpr uint32_t BEIF_HEADER_VERSION     = 0U;
static constexpr uint32_t BEIF_GUARD_PATTERN      = 0xDEADBEEFU;
static constexpr uint32_t BEIF_GUARD_BYTES        = 32U;

struct __attribute__((packed)) BeifHeader {
    uint32_t key;
    uint32_t version;
    uint32_t host_ctrl_offset;
    uint32_t fw_ctrl_offset;
    uint32_t h2c_buf_offset;
    uint32_t h2c_buf_size;
    uint32_t c2h_buf_offset;
    uint32_t c2h_buf_size;
};

struct __attribute__((packed)) BeifCtrl {
    uint32_t tx_push;
    uint32_t rx_pop;
    uint32_t dir;
    uint32_t mode;
    uint32_t burst_size;
    uint32_t packet_size;
    uint32_t status;
    uint32_t guardp;
};

static_assert(sizeof(BeifHeader) == 32, "BeifHeader size");
static_assert(sizeof(BeifCtrl) == 32, "BeifCtrl size");

struct MmioMap {
    IOMemoryMap *map;
    uintptr_t va;
};

struct BtState {
    uintptr_t cs_va;         /* 0x18000000 (9 MiB, owned by Tb375fcConnSys) */
    uintptr_t emi_va;        /* 0x8CC00000 (13 MiB, owned by Tb375fcConnSys) */
    MmioMap   infracfg;      /* 0x10001000 (4 KiB) */
    MmioMap   pccif5;        /* 0x1025C000 (4 KiB) */
    IOService *radio;

    uint32_t  boot_mode;     /* bt=1 normal, bt=2 verbose */
    uint32_t  started;
    uint32_t  wake_flag;
    uint32_t  power_req;     /* 0=none, 1=on, 2=off */
    bool      powered;
    bool      beif_ready;

    uint8_t   mac[6];        /* published network-order BD_ADDR */
    char      fw_label[64];

    /* BEIF geometry */
    uintptr_t beif_base;
    volatile BeifHeader *hdr;
    volatile BeifCtrl   *host_ctrl;
    volatile BeifCtrl   *fw_ctrl;
    uint32_t  h2c_off;
    uint32_t  h2c_size;
    uint32_t  c2h_off;
    uint32_t  c2h_size;

    uint64_t  tx_bytes;
    uint64_t  rx_bytes;
    uint32_t  tx_pkts;
    uint32_t  rx_pkts;
    uint32_t  log_budget;
    uint32_t  fail_count;
    uint64_t  next_retry_ns;
};

static BtState g_bt;

static inline void dsb_sy() { __asm__ volatile("dsb sy" ::: "memory"); }

static inline uint32_t r32(uintptr_t base, uint32_t off) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void w32(uintptr_t base, uint32_t off, uint32_t val) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    dsb_sy();
}

static inline void set32(uintptr_t base, uint32_t off, uint32_t bits) {
    w32(base, off, r32(base, off) | bits);
}

static inline void clr32(uintptr_t base, uint32_t off, uint32_t bits) {
    w32(base, off, r32(base, off) & ~bits);
}

static void emi_copy_to(uintptr_t dst, const uint8_t *src, uint32_t len) {
    volatile uint8_t *d = reinterpret_cast<volatile uint8_t *>(dst);
    for (uint32_t i = 0; i < len; ++i) d[i] = src[i];
    dsb_sy();
}

static void emi_copy_from(uint8_t *dst, uintptr_t src, uint32_t len) {
    __asm__ volatile("dsb ld" ::: "memory");
    const volatile uint8_t *s = reinterpret_cast<const volatile uint8_t *>(src);
    for (uint32_t i = 0; i < len; ++i) dst[i] = s[i];
    __asm__ volatile("dsb ld" ::: "memory");
}

static void emi_zero(uintptr_t dst, uint32_t len) {
    volatile uint32_t *d32 = reinterpret_cast<volatile uint32_t *>(dst);
    uint32_t words = len / 4U;
    for (uint32_t i = 0; i < words; ++i) d32[i] = 0U;
    volatile uint8_t *d8 = reinterpret_cast<volatile uint8_t *>(dst + words * 4U);
    for (uint32_t i = 0; i < (len & 3U); ++i) d8[i] = 0U;
    dsb_sy();
}

static uint64_t now_ns() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static bool map_mmio(MmioMap *m, uint64_t phys, size_t len) {
    if (m->va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, len);
    if (!mem) return false;
    m->map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!m->map) return false;
    m->va = static_cast<uintptr_t>(m->map->getVirtualAddress());
    return m->va != 0;
}

static void log_hex(const char *tag, const uint8_t *buf, uint32_t len) {
    uint32_t show = (len > 32U) ? 32U : len;
    char hex[100];
    uint32_t pos = 0;
    for (uint32_t i = 0; i < show && pos + 3 < sizeof(hex); ++i) {
        static const char kHex[] = "0123456789abcdef";
        hex[pos++] = kHex[(buf[i] >> 4) & 0xF];
        hex[pos++] = kHex[buf[i] & 0xF];
        if (i + 1 < show) hex[pos++] = ' ';
    }
    hex[pos] = '\0';
    kprintf("[tb375fc-bt] %s (%u B): %s%s\n", tag, len, hex, (len > show) ? " ..." : "");
}

/* =========================================================================
 * Wake / wait helpers for worker thread
 * ========================================================================= */
static void bt_wake(void *) {
    __atomic_store_n(&g_bt.wake_flag, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&g_bt.wake_flag));
}

static void bt_wait_ms(uint32_t ms) {
    if (__atomic_exchange_n(&g_bt.wake_flag, 0u, __ATOMIC_ACQ_REL)) return;
    uint64_t abs_deadline = 0;
    nanoseconds_to_absolutetime(now_ns() + static_cast<uint64_t>(ms) * 1000000ULL, &abs_deadline);
    assert_wait_deadline(reinterpret_cast<event_t>(&g_bt.wake_flag), THREAD_UNINT, abs_deadline);
    if (__atomic_exchange_n(&g_bt.wake_flag, 0u, __ATOMIC_ACQ_REL)) {
        clear_wait(current_thread(), THREAD_AWAKENED);
    } else {
        thread_block(THREAD_CONTINUE_NULL);
    }
}

static int bt_request_power(void *, bool enabled) {
    __atomic_store_n(&g_bt.power_req, enabled ? 1u : 2u, __ATOMIC_RELEASE);
    bt_wake(nullptr);
    return 0;
}

static void bt_init_emi_regions() {
    if (!g_bt.emi_va) return;

    /* 1. Initialize CONNLOG BT EMI ring buffer (0xB48000, 64 KiB) matching connsyslog.c:288-335 */
    uintptr_t log_base = g_bt.emi_va + EMI_CONNLOG_BT_OFFSET;
    volatile uint32_t *p32 = reinterpret_cast<volatile uint32_t *>(log_base);
    for (uint32_t i = 0; i < EMI_CONNLOG_BT_SIZE / 4U; ++i) p32[i] = 0xFFFFFFFFU;
    emi_zero(log_base, 64U);
    w32(log_base, 0x20U, 1U); /* AP_STATE = resume */

    static const uint8_t kEndPat[32] = {
        'F','W','L','O','G','E','N','D','F','W','L','O','G','E','N','D',
        'F','W','L','O','G','E','N','D','F','W','L','O','G','E','N','D'
    };
    static const uint8_t kReadyPat[8] = { 'E','M','I','F','W','L','O','G' };

    /* Block 0: Primary (32 KiB) */
    uint32_t b0_base = 64U;
    w32(log_base, 0x00U, b0_base);
    w32(log_base, 0x04U, EMI_CONNLOG_PRIM_SIZE);
    emi_zero(log_base + b0_base, 32U);
    emi_copy_to(log_base + b0_base + 32U + EMI_CONNLOG_PRIM_SIZE, kEndPat, 32U);

    /* Block 1: MCU (16 KiB) */
    uint32_t b1_base = b0_base + 32U + EMI_CONNLOG_PRIM_SIZE + 32U; /* 0x8080 */
    w32(log_base, 0x08U, b1_base);
    w32(log_base, 0x0CU, EMI_CONNLOG_MCU_SIZE);
    emi_zero(log_base + b1_base, 32U);
    emi_copy_to(log_base + b1_base + 32U + EMI_CONNLOG_MCU_SIZE, kEndPat, 32U);

    /* Set "EMIFWLOG" ready pattern at +0x38 */
    emi_copy_to(log_base + 0x38U, kReadyPat, 8U);

    /* 2. Clean BTSYS coredump EMI region (0xB58000, 96 KiB) matching connsys_coredump_clean() */
    emi_zero(g_bt.emi_va + EMI_COREDUMP_BT_OFFSET, EMI_COREDUMP_BT_SIZE);
    dsb_sy();
    kprintf("[tb375fc-bt] Pre-boot EMI ready: CONNLOG@0x%x(EMIFWLOG) COREDUMP@0x%x(clean 96K)\n",
            EMI_CONNLOG_BT_OFFSET, EMI_COREDUMP_BT_OFFSET);
}

static void log_ascii_hex_chunk(const char *tag, uintptr_t base, uint32_t len) {
    uint8_t buf[64];
    uint32_t n = (len > sizeof(buf)) ? sizeof(buf) : len;
    emi_copy_from(buf, base, n);
    char ascii[65];
    for (uint32_t i = 0; i < n; ++i) {
        ascii[i] = (buf[i] >= 0x20 && buf[i] < 0x7F) ? static_cast<char>(buf[i]) : '.';
    }
    ascii[n] = '\0';
    log_hex(tag, buf, n);
    kprintf("[tb375fc-bt] %s ASCII: \"%s\"\n", tag, ascii);
}

static void bt_dump_timeout_forensics(uint32_t pc) {
    kprintf("[tb375fc-bt] DIAG host_csr: 22C=%08x 230=%08x 234=%08x 238=%08x 268=%08x 26C=%08x 2CC=%08x\n",
            r32(g_bt.cs_va, 0x6022C), r32(g_bt.cs_va, 0x60230),
            r32(g_bt.cs_va, 0x60234), r32(g_bt.cs_va, 0x60238),
            r32(g_bt.cs_va, 0x60268), r32(g_bt.cs_va, 0x6026C),
            r32(g_bt.cs_va, 0x602CC));
    kprintf("[tb375fc-bt] DIAG irq/lp: lpctl=%08x irq=%08x irq2=%08x sw_irq=%08x cfg1610=%08x cfg1614=%08x ck2=%08x\n",
            r32(g_bt.cs_va, OFF_BGF_LPCTL), r32(g_bt.cs_va, OFF_BGF_IRQ_STAT),
            r32(g_bt.cs_va, OFF_BGF_IRQ_STAT2), r32(g_bt.cs_va, OFF_BGF_SW_IRQ_STATUS),
            r32(g_bt.cs_va, 0x01610), r32(g_bt.cs_va, 0x01614), r32(g_bt.cs_va, 0x03128));
    kprintf("[tb375fc-bt] DIAG SYSRAM_SW_CR: id=%08x ef=%08x/%08x/%08x/%08x def=%08x rad=%08x bld=%08x clk=%08x log=%08x\n",
            r32(g_bt.cs_va, 0x53800), r32(g_bt.cs_va, 0x53804), r32(g_bt.cs_va, 0x53808),
            r32(g_bt.cs_va, 0x5380C), r32(g_bt.cs_va, 0x53810), r32(g_bt.cs_va, 0x53820),
            r32(g_bt.cs_va, 0x53834), r32(g_bt.cs_va, 0x53838), r32(g_bt.cs_va, 0x5383C),
            r32(g_bt.cs_va, 0x53840));
    kprintf("[tb375fc-bt] DIAG INFRA_SYS(18051000): %08x %08x %08x %08x | %08x %08x %08x %08x\n",
            r32(g_bt.cs_va, 0x51000), r32(g_bt.cs_va, 0x51004), r32(g_bt.cs_va, 0x51008), r32(g_bt.cs_va, 0x5100C),
            r32(g_bt.cs_va, 0x51010), r32(g_bt.cs_va, 0x51014), r32(g_bt.cs_va, 0x51018), r32(g_bt.cs_va, 0x5101C));

    /* BGF MCU PC/LR history (0xC0010D00..0xC0010D2F) */
    for (uint32_t row = 0; row < 48U; row += 8U) {
        uint32_t w[8];
        for (uint32_t j = 0; j < 8U; ++j) {
            w32(g_bt.cs_va, OFF_BGF_DBG_SEL, 0xC0010D00U + row + j);
            w[j] = r32(g_bt.cs_va, OFF_BGF_DBG_VAL);
        }
        kprintf("[tb375fc-bt] DIAG PC_LOG[%02x]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                row, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
    w32(g_bt.cs_va, OFF_BGF_DBG_SEL, 0xC0010D2AU);

    /* Inspect CONNLOG BT ring buffer */
    uintptr_t log_base = g_bt.emi_va + EMI_CONNLOG_BT_OFFSET;
    uint32_t ver_off = r32(g_bt.emi_va, EMI_FW_VER_PTR_OFFSET);
    uint32_t p_rd = r32(log_base, 0x40U), p_wr = r32(log_base, 0x44U);
    uint32_t m_rd = r32(log_base, 0x8080U), m_wr = r32(log_base, 0x8084U);
    uint32_t irq_cnt = r32(log_base, 0x30U);
    kprintf("[tb375fc-bt] DIAG CONNLOG_BT: ver_off=0x%08x irq_cnt=%u prim(r=%u w=%u) mcu(r=%u w=%u)\n",
            ver_off, irq_cnt, p_rd, p_wr, m_rd, m_wr);
    if (p_wr > 0 && p_wr <= EMI_CONNLOG_PRIM_SIZE) {
        log_ascii_hex_chunk("CONNLOG_PRIM", log_base + 0x60U, p_wr);
    }
    if (m_wr > 0 && m_wr <= EMI_CONNLOG_MCU_SIZE) {
        log_ascii_hex_chunk("CONNLOG_MCU", log_base + 0x80A0U, m_wr);
    }

    /* Inspect BTSYS coredump EMI (0xB58000) */
    uintptr_t cd_base = g_bt.emi_va + EMI_COREDUMP_BT_OFFSET;
    uint32_t cd_nz = 0, cd_first = 0xFFFFFFFFU;
    for (uint32_t off = 0; off < 0x2000U; off += 4U) {
        if (r32(cd_base, off) != 0U) {
            if (cd_first == 0xFFFFFFFFU) cd_first = off;
            ++cd_nz;
        }
    }
    kprintf("[tb375fc-bt] DIAG COREDUMP_BT: nz_words(8K)=%u first_off=0x%x\n", cd_nz, cd_first);
    if (cd_nz > 0 && cd_first < 0x1FC0U) {
        log_ascii_hex_chunk("COREDUMP[first]", cd_base + cd_first, 64U);
        if (cd_first + 64U < 0x1FC0U) {
            log_ascii_hex_chunk("COREDUMP[+64]", cd_base + cd_first + 64U, 64U);
        }
    }

    if ((pc & 0xFF000000U) == 0xF0000000U) {
        uint32_t emi_off = (pc & 0x00FFFFFFU) & ~0xFU;
        if (emi_off >= 0x40U && emi_off + 0x20U < 0x002E0000U) {
            for (uint32_t base_off = emi_off - 0x40U; base_off <= emi_off; base_off += 0x20U) {
                kprintf("[tb375fc-bt] DIAG EMI@0x%x: %08x %08x %08x %08x | %08x %08x %08x %08x\n",
                        base_off,
                        r32(g_bt.emi_va, base_off + 0x00), r32(g_bt.emi_va, base_off + 0x04),
                        r32(g_bt.emi_va, base_off + 0x08), r32(g_bt.emi_va, base_off + 0x0C),
                        r32(g_bt.emi_va, base_off + 0x10), r32(g_bt.emi_va, base_off + 0x14),
                        r32(g_bt.emi_va, base_off + 0x18), r32(g_bt.emi_va, base_off + 0x1C));
            }
        }
    }
}

/* =========================================================================
 * MT6897 BGFSYS Power-On / Power-Off (direct MMIO, CFG_BT_ATF_SUPPORT=0)
 * ========================================================================= */
static bool bgfsys_check_conninfra_ready() {
    set32(g_bt.cs_va, OFF_CONN_WAKEUP_BT, (1U << 0));
    IODelay(200);

    bool ver_ok = false;
    uint32_t ver = 0;
    for (int i = 0; i < 20; ++i) {
        ver = r32(g_bt.cs_va, OFF_CONN_CFG_VERSION);
        if (ver == CONN_INFRA_CFG_ID) { ver_ok = true; break; }
        IOSleep(1);
    }
    if (!ver_ok) {
        kprintf("[tb375fc-bt] ERROR: conninfra cfg ver=0x%08x (expected 0x%08x)\n", ver, CONN_INFRA_CFG_ID);
        clr32(g_bt.cs_va, OFF_CONN_WAKEUP_BT, (1U << 0));
        return false;
    }

    for (int i = 0; i < 20; ++i) {
        uint32_t pwr = r32(g_bt.cs_va, OFF_CFG_PWRCTRL1);
        if ((pwr & (1U << 16)) != 0U) return true;
        IODelay(500);
    }
    kprintf("[tb375fc-bt] ERROR: conninfra PWRCTRL1 ready timeout (0x%08x)\n",
            r32(g_bt.cs_va, OFF_CFG_PWRCTRL1));
    clr32(g_bt.cs_va, OFF_CONN_WAKEUP_BT, (1U << 0));
    return false;
}

static bool poll_mask_eq(uint32_t off, uint32_t mask, uint32_t expect, int retries, uint32_t us_delay, const char *what) {
    uint32_t val = 0;
    for (int i = 0; i < retries; ++i) {
        val = r32(g_bt.cs_va, off);
        if ((val & mask) == expect) return true;
        if (us_delay >= 1000U) IOSleep(us_delay / 1000U);
        else IODelay(us_delay);
    }
    kprintf("[tb375fc-bt] ERROR: timeout polling %s (off=0x%x val=0x%08x mask=0x%08x exp=0x%08x)\n",
            what, off, val, mask, expect);
    return false;
}

static bool bgfsys_power_on() {
    if (!bgfsys_check_conninfra_ready()) return false;

    /* 1. Hold N10 BGF CPU in reset */
    clr32(g_bt.cs_va, OFF_RGU_BGF_CPU_SW_RST, (1U << 0));

    /* 2. Power on BGFSYS ON TOP domain */
    uint32_t v = r32(g_bt.cs_va, OFF_RGU_BGF_ON_PWR_CTL);
    v = 0x42540080U | (v & ~(0xFFFF0000U | (1U << 7)));
    w32(g_bt.cs_va, OFF_RGU_BGF_ON_PWR_CTL, v);

    /* 3. Poll bgfsys_on iso_en == BIT(18) (mask BITS(18,19)) */
    if (!poll_mask_eq(OFF_CONNSYS_PWR_STATES, (3U << 18), (1U << 18), 100, 500, "bgfsys_on_iso")) {
        clr32(g_bt.cs_va, OFF_CONN_WAKEUP_BT, (1U << 0));
        return false;
    }

    /* 4. Enable BT func en */
    set32(g_bt.cs_va, OFF_CFG_BT_PWRCTLCR0, (1U << 0));

    /* 5. Poll BGFSYS OFF TOP power acks (BIT(24) then BIT(0)) */
    if (!poll_mask_eq(OFF_RGU_BGF_OFF_PWR_ACK, (1U << 24), (1U << 24), 100, 500, "bgf_off_ack_b") ||
        !poll_mask_eq(OFF_RGU_BGF_OFF_PWR_ACK, (1U << 0),  (1U << 0),  100, 500, "bgf_off_ack_s")) {
        kprintf("[tb375fc-bt] DIAG pwr_ack fail: rgu_on=%08x on_ack=%08x off_ack=%08x pwrctl=%08x pwr_sta=%08x\n",
                r32(g_bt.cs_va, OFF_RGU_BGF_ON_PWR_CTL), r32(g_bt.cs_va, 0x00000414U),
                r32(g_bt.cs_va, OFF_RGU_BGF_OFF_PWR_ACK), r32(g_bt.cs_va, OFF_CFG_BT_PWRCTLCR0),
                r32(g_bt.cs_va, OFF_CONNSYS_PWR_STATES));
        clr32(g_bt.cs_va, OFF_CONN_WAKEUP_BT, (1U << 0));
        return false;
    }

    /* 6. Disable conn2bt & bt2conn GALS sleep protection (RX & TX) */
    clr32(g_bt.cs_va, OFF_CFG_CONN2BT_SLP_CTL, (1U << 4));
    if (!poll_mask_eq(OFF_CFG_CONN2BT_SLP_STA, (1U << 22), 0U, 100, 500, "conn2bt_rx_ack")) goto fail;
    clr32(g_bt.cs_va, OFF_CFG_CONN2BT_SLP_CTL, (1U << 0));
    if (!poll_mask_eq(OFF_CFG_CONN2BT_SLP_STA, (1U << 23), 0U, 100, 500, "conn2bt_tx_ack")) goto fail;
    clr32(g_bt.cs_va, OFF_CFG_BT2CONN_SLP_CTL, (1U << 4));
    if (!poll_mask_eq(OFF_CFG_BT2CONN_SLP_STA, (1U << 22), 0U, 100, 500, "bt2conn_rx_ack")) goto fail;
    clr32(g_bt.cs_va, OFF_CFG_BT2CONN_SLP_CTL, (1U << 0));
    if (!poll_mask_eq(OFF_CFG_BT2CONN_SLP_STA, (1U << 23), 0U, 100, 500, "bt2conn_tx_ack")) goto fail;

    IODelay(450);

    /* 7. Verify BGF_IP_VERSION == 0x02080000 */
    {
        uint32_t bgf_ver = r32(g_bt.cs_va, OFF_BGF_IP_VERSION);
        kprintf("[tb375fc-bt] BGF_IP_VERSION = 0x%08x (expected 0x%08x)\n", bgf_ver, BGF_IP_VER_ID);
        if (bgf_ver != BGF_IP_VER_ID) goto fail;
    }

    /* 8. AHB/delay-chain/HCLK freeze window setup (platform_6897.h L1322-1339) */
    clr32(g_bt.cs_va, OFF_BGF_MCCR, (1U << 31));
    w32(g_bt.cs_va, OFF_BGF_MCCR_SET, (1U << 2));

    v = 0x80000U | (r32(g_bt.cs_va, OFF_BGF_DLY_CHAIN_CTL) & ~0x000F0000U);
    w32(g_bt.cs_va, OFF_BGF_DLY_CHAIN_CTL, v);

    set32(g_bt.cs_va, OFF_BGF_HCLK_FRZ_WIN, (1U << 2));

    v = 0x300001U | (r32(g_bt.cs_va, OFF_HOSTCSR2BGF_DBG_SEL) & 0xFFC00000U);
    w32(g_bt.cs_va, OFF_HOSTCSR2BGF_DBG_SEL, v);

    /* 9. Wait conn_infra cmdbt restore done (BIT(15)) */
    if (!poll_mask_eq(OFF_BGF_MONFLG_ON_OUT, (1U << 15), (1U << 15), 100, 500, "conninfra_rdy")) goto fail;

    /* 10. Clear FW own IRQ & ack CCIF4 */
    w32(g_bt.cs_va, OFF_BGF_IRQ_STAT,  (1U << 0));
    w32(g_bt.cs_va, OFF_BGF_IRQ_STAT2, (1U << 0));
    w32(g_bt.cs_va, OFF_CCIF4_BGF2AP_ACK, 0xFFU);

    /* 11. Release N10 BGF CPU from reset! */
    set32(g_bt.cs_va, OFF_RGU_BGF_CPU_SW_RST, (1U << 0));

    /* Clear host_csr debug bgfsys_on_top select */
    v = r32(g_bt.cs_va, OFF_HOSTCSR2BGF_DBG_SEL) & 0xFFC00000U;
    w32(g_bt.cs_va, OFF_HOSTCSR2BGF_DBG_SEL, v);

    /* 12. Poll BGF_MCU_CFG_SW_DBG_CTL == 0x1D1E (ROM + LK-preloaded BT RAM ready!) */
    w32(g_bt.cs_va, OFF_BGF_DBG_SEL, 0xC0010D2AU);
    {
        uint32_t dbg = 0, pc = 0;
        bool ready = false;
        for (int i = 0; i < 400; ++i) {
            pc = r32(g_bt.cs_va, OFF_BGF_DBG_VAL);
            dbg = r32(g_bt.cs_va, OFF_BGF_SW_DBG_CTL);
            if (dbg == BGF_ROM_READY_MAGIC) {
                kprintf("[tb375fc-bt] BGF MCU READY! SW_DBG_CTL=0x%08x PC=0x%08x (%dms)\n", dbg, pc, i * 5);
                ready = true;
                break;
            }
            if ((i % 40) == 0 && i > 0) {
                kprintf("[tb375fc-bt] waiting BGF ROM... t=%dms SW_DBG_CTL=0x%08x PC=0x%08x mcu_pc=0x%08x\n",
                        i * 5, dbg, pc, r32(g_bt.cs_va, OFF_CONN_MCU_PC));
            }
            IOSleep(5);
        }
        if (!ready) {
            kprintf("[tb375fc-bt] ERROR: BGF ROM ready timeout! SW_DBG_CTL=0x%08x PC=0x%08x mbox=0x%08x\n",
                    dbg, pc, r32(g_bt.cs_va, OFF_BGF_MAILBOX_STA));
            bt_dump_timeout_forensics(pc);
            goto fail;
        }
    }

    /* 13. Reset BGF_SW_IRQ pending bits (set-bit write per bt_write_cr(..., TRUE)) */
    set32(g_bt.cs_va, OFF_BGF_SW_IRQ_RESET, BGF_SWIRQ_FW_LOG);
    set32(g_bt.cs_va, OFF_BGF_SW_IRQ_RESET, BGF_SWIRQ_SUBSYS_RST);

    /* Release conn_infra force on */
    clr32(g_bt.cs_va, OFF_CONN_WAKEUP_BT, (1U << 0));
    return true;

fail:
    clr32(g_bt.cs_va, OFF_CONN_WAKEUP_BT, (1U << 0));
    return false;
}

static void bgfsys_power_off() {
    if (!g_bt.cs_va) return;
    if (!bgfsys_check_conninfra_ready()) return;

    set32(g_bt.cs_va, OFF_CFG_BT2CONN_SLP_CTL, (1U << 0));
    (void)poll_mask_eq(OFF_CFG_BT2CONN_SLP_STA, (1U << 23), (1U << 23), 50, 500, "off_bt2conn_tx");
    set32(g_bt.cs_va, OFF_CFG_BT2CONN_SLP_CTL, (1U << 4));
    (void)poll_mask_eq(OFF_CFG_BT2CONN_SLP_STA, (1U << 22), (1U << 22), 50, 500, "off_bt2conn_rx");
    set32(g_bt.cs_va, OFF_CFG_CONN2BT_SLP_CTL, (1U << 0));
    (void)poll_mask_eq(OFF_CFG_CONN2BT_SLP_STA, (1U << 23), (1U << 23), 50, 500, "off_conn2bt_tx");
    set32(g_bt.cs_va, OFF_CFG_CONN2BT_SLP_CTL, (1U << 4));
    (void)poll_mask_eq(OFF_CFG_CONN2BT_SLP_STA, (1U << 22), (1U << 22), 50, 500, "off_conn2bt_rx");

    clr32(g_bt.cs_va, OFF_CFG_BT_PWRCTLCR0, (1U << 0));
    uint32_t v = 0x42540000U | (r32(g_bt.cs_va, OFF_RGU_BGF_ON_PWR_CTL) & ~(0xFFFF0000U | (1U << 7)));
    w32(g_bt.cs_va, OFF_RGU_BGF_ON_PWR_CTL, v);
    clr32(g_bt.cs_va, OFF_RGU_BGF_CPU_SW_RST, (1U << 0));

    IOSleep(1);
    uint32_t st = r32(g_bt.cs_va, OFF_BGF_SW_IRQ_STATUS);
    if (st) set32(g_bt.cs_va, OFF_BGF_SW_IRQ_RESET, st & 0xFU);

    /* Disable A-die top_ck_en_2 */
    clr32(g_bt.cs_va, OFF_WT_SLP_TOP_CK_2, (1U << 0));
    (void)poll_mask_eq(OFF_WT_SLP_TOP_CK_2, (1U << 1), 0U, 50, 500, "top_ck_2_off");

    /* Release BTSYS M1 semaphores */
    for (uint32_t off = OFF_BTSYS_SEMA_M1_START; off <= OFF_BTSYS_SEMA_M1_END; off += 4U) {
        set32(g_bt.cs_va, off, 1U);
    }
    clr32(g_bt.cs_va, OFF_RGU_SEMA_M1_RST_B, (1U << 0));
    set32(g_bt.cs_va, OFF_RGU_SEMA_M1_RST_B, (1U << 0));

    /* Clear bt_emi_req */
    set32(g_bt.cs_va, OFF_CONN_BT_EMI_REQ, (1U << 0));
    clr32(g_bt.cs_va, OFF_CONN_BT_EMI_REQ, (1U << 0));
    set32(g_bt.cs_va, OFF_CONN_BT_EMI_REQ, (1U << 1));
    clr32(g_bt.cs_va, OFF_CONN_BT_EMI_REQ, (1U << 1) | (1U << 2) | (1U << 3));
    set32(g_bt.cs_va, OFF_CONN_BT_EMI_REQ, (1U << 5));
    clr32(g_bt.cs_va, OFF_CONN_BT_EMI_REQ, (1U << 5));

    clr32(g_bt.cs_va, OFF_CONN_WAKEUP_BT, (1U << 0));
    if (g_bt.infracfg.va) w32(g_bt.infracfg.va, OFF_INFRACFG_BGF_CCIF, 0xFF000000U);
    if (g_bt.pccif5.va) w32(g_bt.pccif5.va, OFF_PCCIF5_RX_ACK, 0xFFU);
}

/* =========================================================================
 * Driver Own helper & BEIF 32 KiB Lock-Free Shared Memory H4 Ring
 * ========================================================================= */
static bool bgf_ensure_drv_own() {
    uint32_t lp = r32(g_bt.cs_va, OFF_BGF_LPCTL);
    if ((lp & (1U << 2)) == 0U) return true; /* already driver-owned */

    for (int i = 0; i < 200; ++i) {
        if ((i & 0xF) == 0) w32(g_bt.cs_va, OFF_BGF_LPCTL, (1U << 1)); /* BGF_HOST_CLR_FW_OWN_B */
        lp = r32(g_bt.cs_va, OFF_BGF_LPCTL);
        if ((lp & (1U << 2)) == 0U) {
            w32(g_bt.cs_va, OFF_BGF_IRQ_STAT, (1U << 0));
            return true;
        }
        IODelay(500);
    }
    kprintf("[tb375fc-bt] WARN: DRV_OWN timeout lpctl=0x%08x\n", r32(g_bt.cs_va, OFF_BGF_LPCTL));
    return false;
}

static void beif_notify_fw() {
    /* Direct write per platform_6897.h: bt_write_cr(BGF_MCUCIRQ, BIT(0)|BIT(1), FALSE) */
    w32(g_bt.cs_va, OFF_BGF_MCUCIRQ, 0x3U);
}

static void beif_ack_sw_irq() {
    uint32_t st = r32(g_bt.cs_va, OFF_BGF_SW_IRQ_STATUS);
    if (st == 0U || st == 0xFFFFFFFFU) return;
    if (st & BGF_SWIRQ_FW2AP_NOTIFY) set32(g_bt.cs_va, OFF_BGF_SW_IRQ_RESET, BGF_SWIRQ_FW2AP_NOTIFY);
    if (st & BGF_SWIRQ_FW_LOG)       set32(g_bt.cs_va, OFF_BGF_SW_IRQ_RESET, BGF_SWIRQ_FW_LOG);
    if (st & (BGF_SWIRQ_SUBSYS_RST | BGF_SWIRQ_WHOLE_RST)) {
        kprintf("[tb375fc-bt] WARN: BGF SW_IRQ reset status=0x%08x\n", st);
        set32(g_bt.cs_va, OFF_BGF_SW_IRQ_RESET, st & (BGF_SWIRQ_SUBSYS_RST | BGF_SWIRQ_WHOLE_RST));
    }
}

static bool beif_reset() {
    g_bt.beif_base = g_bt.emi_va + EMI_BEIF_OFFSET;
    uint32_t buf_sz = (EMI_BEIF_SIZE - sizeof(BeifHeader) - (sizeof(BeifCtrl) + BEIF_GUARD_BYTES) * 2U) / 2U;
    if (buf_sz < 1024U) return false;

    g_bt.hdr = reinterpret_cast<volatile BeifHeader *>(g_bt.beif_base);
    g_bt.host_ctrl = reinterpret_cast<volatile BeifCtrl *>(g_bt.beif_base + sizeof(BeifHeader));
    g_bt.fw_ctrl   = reinterpret_cast<volatile BeifCtrl *>(g_bt.beif_base + sizeof(BeifHeader) + sizeof(BeifCtrl));

    g_bt.h2c_off  = sizeof(BeifHeader) + 2U * sizeof(BeifCtrl);
    g_bt.h2c_size = buf_sz;
    g_bt.c2h_off  = g_bt.h2c_off + g_bt.h2c_size + BEIF_GUARD_BYTES;
    g_bt.c2h_size = buf_sz;

    w32(g_bt.beif_base, 0x00, BEIF_HEADER_KEY);
    w32(g_bt.beif_base, 0x04, BEIF_HEADER_VERSION);
    w32(g_bt.beif_base, 0x08, sizeof(BeifHeader));
    w32(g_bt.beif_base, 0x0C, sizeof(BeifHeader) + sizeof(BeifCtrl));
    w32(g_bt.beif_base, 0x10, g_bt.h2c_off);
    w32(g_bt.beif_base, 0x14, g_bt.h2c_size);
    w32(g_bt.beif_base, 0x18, g_bt.c2h_off);
    w32(g_bt.beif_base, 0x1C, g_bt.c2h_size);

    /* Host control block */
    emi_zero(g_bt.beif_base + sizeof(BeifHeader), sizeof(BeifCtrl));
    w32(g_bt.beif_base + sizeof(BeifHeader), 0x1C, BEIF_GUARD_PATTERN);

    /* FW control block */
    emi_zero(g_bt.beif_base + sizeof(BeifHeader) + sizeof(BeifCtrl), sizeof(BeifCtrl));
    w32(g_bt.beif_base + sizeof(BeifHeader) + sizeof(BeifCtrl), 0x1C, BEIF_GUARD_PATTERN);

    /* Zero H2C + write H2C guard */
    emi_zero(g_bt.beif_base + g_bt.h2c_off, g_bt.h2c_size);
    for (uint32_t i = 0; i < BEIF_GUARD_BYTES; i += 4U) {
        w32(g_bt.beif_base + g_bt.h2c_off + g_bt.h2c_size, i, BEIF_GUARD_PATTERN);
    }

    /* Zero C2H + write C2H guard */
    emi_zero(g_bt.beif_base + g_bt.c2h_off, g_bt.c2h_size);
    for (uint32_t i = 0; i < BEIF_GUARD_BYTES; i += 4U) {
        w32(g_bt.beif_base + g_bt.c2h_off + g_bt.c2h_size, i, BEIF_GUARD_PATTERN);
    }

    g_bt.beif_ready = true;
    kprintf("[tb375fc-bt] BEIF initialized @ emi+0x%x (h2c=%u+%u c2h=%u+%u)\n",
            EMI_BEIF_OFFSET, g_bt.h2c_off, g_bt.h2c_size, g_bt.c2h_off, g_bt.c2h_size);
    return true;
}

static int beif_send(const uint8_t *data, uint32_t len) {
    if (!g_bt.beif_ready || !data || len == 0U) return -EINVAL;
    (void)bgf_ensure_drv_own();

    for (int retry = 0; retry < 100; ++retry) {
        uint32_t push = r32(g_bt.beif_base + sizeof(BeifHeader), 0x00);
        uint32_t pop  = r32(g_bt.beif_base + sizeof(BeifHeader) + sizeof(BeifCtrl), 0x04);
        if (push >= g_bt.h2c_size || pop >= g_bt.h2c_size) {
            kprintf("[tb375fc-bt] ERROR: BEIF H2C corrupt push=%u pop=%u\n", push, pop);
            return -EIO;
        }
        uint32_t space = (push >= pop) ? (g_bt.h2c_size - (push - pop) - 1U) : (pop - push - 1U);
        if (space >= len) {
            uint32_t to_end = g_bt.h2c_size - push;
            if (to_end >= len) {
                emi_copy_to(g_bt.beif_base + g_bt.h2c_off + push, data, len);
                w32(g_bt.beif_base + sizeof(BeifHeader), 0x00, (push + len) % g_bt.h2c_size);
            } else {
                emi_copy_to(g_bt.beif_base + g_bt.h2c_off + push, data, to_end);
                emi_copy_to(g_bt.beif_base + g_bt.h2c_off, data + to_end, len - to_end);
                w32(g_bt.beif_base + sizeof(BeifHeader), 0x00, len - to_end);
            }
            beif_notify_fw();
            g_bt.tx_bytes += len;
            ++g_bt.tx_pkts;
            if (g_bt.boot_mode >= 2 || g_bt.log_budget > 0) {
                if (g_bt.log_budget > 0) --g_bt.log_budget;
                log_hex("H2C", data, len);
            }
            return static_cast<int>(len);
        }
        IODelay(200);
    }
    return -EAGAIN;
}

static uint32_t beif_recv(uint8_t *out, uint32_t max_len) {
    if (!g_bt.beif_ready || !out || max_len == 0U) return 0U;
    /* v20i: Always ensure ConnSys BGF driver-own before touching BEIF MMIO/ACK registers! */
    if (!bgf_ensure_drv_own()) return 0U;
    beif_ack_sw_irq();

    uint32_t pop  = r32(g_bt.beif_base + sizeof(BeifHeader), 0x04);
    uint32_t push = r32(g_bt.beif_base + sizeof(BeifHeader) + sizeof(BeifCtrl), 0x00);
    if (push == pop) return 0U;
    if (push >= g_bt.c2h_size || pop >= g_bt.c2h_size) {
        kprintf("[tb375fc-bt] ERROR: BEIF C2H corrupt push=%u pop=%u\n", push, pop);
        return 0U;
    }

    uint32_t avail = (push > pop) ? (push - pop) : (g_bt.c2h_size - pop + push);
    uint32_t take  = (avail < max_len) ? avail : max_len;
    uint32_t first = g_bt.c2h_size - pop;
    if (first >= take) {
        emi_copy_from(out, g_bt.beif_base + g_bt.c2h_off + pop, take);
    } else {
        emi_copy_from(out, g_bt.beif_base + g_bt.c2h_off + pop, first);
        emi_copy_from(out + first, g_bt.beif_base + g_bt.c2h_off, take - first);
    }
    w32(g_bt.beif_base + sizeof(BeifHeader), 0x04, (pop + take) % g_bt.c2h_size);
    g_bt.rx_bytes += take;
    ++g_bt.rx_pkts;
    if (g_bt.boot_mode >= 2 || g_bt.log_budget > 0) {
        if (g_bt.log_budget > 0) --g_bt.log_budget;
        log_hex("C2H", out, take);
    }
    return take;
}

/* Synchronous boot command helper: sends one H4 packet and reads response bytes up to timeout_ms */
static int beif_boot_cmd(const char *name, const uint8_t *cmd, uint32_t cmd_len,
                         uint8_t *rsp, uint32_t rsp_cap, uint32_t min_bytes, uint32_t timeout_ms) {
    log_hex(name, cmd, cmd_len);
    int rc = beif_send(cmd, cmd_len);
    if (rc < 0) {
        kprintf("[tb375fc-bt] %s: send failed rc=%d\n", name, rc);
        return rc;
    }
    uint32_t got = 0;
    uint64_t deadline = now_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ULL;
    while (now_ns() < deadline) {
        uint32_t n = beif_recv(rsp + got, rsp_cap - got);
        if (n > 0) {
            got += n;
            if (got >= min_bytes) {
                /* Give BGF 2ms to finish any trailing bytes of the same event */
                IOSleep(2);
                got += beif_recv(rsp + got, rsp_cap - got);
                break;
            }
        } else {
            IOSleep(2);
        }
    }
    if (got == 0) {
        kprintf("[tb375fc-bt] %s: TIMEOUT (%ums) h2c(push=%u pop=%u) c2h(push=%u pop=%u) sw_irq=0x%08x lp=0x%08x\n",
                name, timeout_ms,
                r32(g_bt.beif_base + sizeof(BeifHeader), 0x00),
                r32(g_bt.beif_base + sizeof(BeifHeader) + sizeof(BeifCtrl), 0x04),
                r32(g_bt.beif_base + sizeof(BeifHeader) + sizeof(BeifCtrl), 0x00),
                r32(g_bt.beif_base + sizeof(BeifHeader), 0x04),
                r32(g_bt.cs_va, OFF_BGF_SW_IRQ_STATUS),
                r32(g_bt.cs_va, OFF_BGF_LPCTL));
        return -ETIMEDOUT;
    }
    log_hex("RSP", rsp, got);
    return static_cast<int>(got);
}

/* =========================================================================
 * Full MT6897 Bluetooth Hardware Bring-Up + Self-Test
 * ========================================================================= */
static int bt_hw_power_on() {
    if (g_bt.powered) return 0;

    /* Prevent BlueTool retry storms from hammering ConnSys/BGF MMIO on failure */
    uint64_t now = now_ns();
    if (g_bt.fail_count >= 2U) {
        return -EIO;
    }
    if (g_bt.fail_count > 0U && now < g_bt.next_retry_ns) {
        return -EAGAIN;
    }

    /* Wait for Tb375fcConnSys to finish Stage 1 + Wi-Fi init (up to 15s) */
    bool ci_up = false;
    for (int i = 0; i < 300; ++i) {
        if (tb375fc_connsys_get_bt_windows(&g_bt.cs_va, &g_bt.emi_va, &ci_up) == 0 && ci_up) {
            break;
        }
        IOSleep(50);
    }
    if (!g_bt.cs_va || !g_bt.emi_va) {
        kprintf("[tb375fc-bt] ERROR: ConnSys MMIO/EMI windows not mapped!\n");
        return -ENODEV;
    }

    if (!map_mmio(&g_bt.infracfg, PHYS_INFRACFG_AO_BASE, 0x1000) ||
        !map_mmio(&g_bt.pccif5, PHYS_BGF2MD_PCCIF5_BASE, 0x1000)) {
        kprintf("[tb375fc-bt] ERROR: Failed to map infracfg/pccif5!\n");
        return -ENOMEM;
    }

    /* Notify ConnInfra that BT radio is powering ON (brings up Stage 1 if Wi-Fi didn't) */
    int nrc = tb375fc_connsys_notify_bt_power(true);
    if (nrc != 0) {
        kprintf("[tb375fc-bt] ERROR: ConnInfra BT power notify failed rc=%d\n", nrc);
        ++g_bt.fail_count;
        g_bt.next_retry_ns = now_ns() + 30000000000ULL;
        return -EIO;
    }

    /* Pre-boot EMI init matching stock Android probe + btmtk_set_power_on():
     *   1) CONNLOG BT EMI ring ("EMIFWLOG" at 0xB48000)
     *   2) BTSYS coredump clean (zero 96 KiB at 0xB58000)
     *   3) BEIF header + 0xDEADBEEF guards at 0xBA0000 BEFORE N10 reset release! */
    bt_init_emi_regions();
    if (!beif_reset()) {
        (void)tb375fc_connsys_notify_bt_power(false);
        ++g_bt.fail_count;
        g_bt.next_retry_ns = now_ns() + 30000000000ULL;
        return -EIO;
    }

    /* MD coex CCIF ON */
    w32(g_bt.infracfg.va, OFF_INFRACFG_BGF_CCIF, 0xFF000000U);

    /* Power on BGFSYS MCU -> wait 0x1D1E */
    if (!bgfsys_power_on()) {
        kprintf("[tb375fc-bt] ERROR: bgfsys_power_on failed (attempt #%u)!\n", g_bt.fail_count + 1U);
        bgfsys_power_off();
        (void)tb375fc_connsys_notify_bt_power(false);
        ++g_bt.fail_count;
        g_bt.next_retry_ns = now_ns() + 30000000000ULL;
        return -EIO;
    }

    /* Read FW version string populated by BGF MCU in EMI_FW_VER_PTR_OFFSET (0xB48024) */
    uint32_t fw_ver_off = r32(g_bt.emi_va, EMI_FW_VER_PTR_OFFSET);
    strlcpy(g_bt.fw_label, "mt6897-soc7_0-bt", sizeof(g_bt.fw_label));
    if (fw_ver_off != 0U && fw_ver_off < 0x00C00000U) {
        uint8_t ver_buf[64] = {};
        emi_copy_from(ver_buf, g_bt.emi_va + fw_ver_off, 63U);
        ver_buf[63] = 0;
        if (ver_buf[0] >= 0x20 && ver_buf[0] < 0x7F) {
            strlcpy(g_bt.fw_label, reinterpret_cast<const char *>(ver_buf), sizeof(g_bt.fw_label));
        }
    }
    kprintf("[tb375fc-bt] BGF FW ver_off=0x%08x label=\"%s\"\n", fw_ver_off, g_bt.fw_label);

    /* Reset BEIF pointers cleanly before WMT Func ON (matches btmtk_wcn_btif_open) */
    if (!beif_reset()) {
        bgfsys_power_off();
        (void)tb375fc_connsys_notify_bt_power(false);
        ++g_bt.fail_count;
        g_bt.next_retry_ns = now_ns() + 30000000000ULL;
        return -EIO;
    }

    /* Send WMT Func ON (BT subsys=0, on=1) */
    static const uint8_t kWmtFuncOn[] = {
        0x01, 0x6F, 0xFC, 0x06,
        0x01, 0x06, 0x02, 0x00, 0x00, 0x01
    };
    uint8_t rsp[256] = {};
    int rlen = beif_boot_cmd("WMT_FUNC_ON", kWmtFuncOn, sizeof(kWmtFuncOn), rsp, sizeof(rsp), 8, 5000);
    if (rlen < 8 || rsp[0] != 0x04 || rsp[1] != 0xE4 || rsp[7] != 0x00) {
        kprintf("[tb375fc-bt] ERROR: WMT Func ON failed (rlen=%d)\n", rlen);
        bgfsys_power_off();
        (void)tb375fc_connsys_notify_bt_power(false);
        ++g_bt.fail_count;
        g_bt.next_retry_ns = now_ns() + 30000000000ULL;
        return -EIO;
    }
    kprintf("[tb375fc-bt] WMT Func ON SUCCESS!\n");

    /* Set our published BD_ADDR into MT6897 controller via MTK VSC 0xFC1A (LE byte order) */
    uint8_t kSetBdAddr[10] = {
        0x01, 0x1A, 0xFC, 0x06,
        g_bt.mac[5], g_bt.mac[4], g_bt.mac[3], g_bt.mac[2], g_bt.mac[1], g_bt.mac[0]
    };
    (void)beif_boot_cmd("MTK_SET_BDADDR", kSetBdAddr, sizeof(kSetBdAddr), rsp, sizeof(rsp), 7, 1000);

    /* Standard HCI_Reset self-test */
    static const uint8_t kHciReset[] = { 0x01, 0x03, 0x0C, 0x00 };
    rlen = beif_boot_cmd("HCI_RESET", kHciReset, sizeof(kHciReset), rsp, sizeof(rsp), 7, 2000);
    if (rlen < 7 || rsp[0] != 0x04 || rsp[1] != 0x0E || rsp[4] != 0x03 || rsp[5] != 0x0C || rsp[6] != 0x00) {
        kprintf("[tb375fc-bt] ERROR: HCI_Reset failed (rlen=%d)\n", rlen);
        bgfsys_power_off();
        (void)tb375fc_connsys_notify_bt_power(false);
        ++g_bt.fail_count;
        g_bt.next_retry_ns = now_ns() + 30000000000ULL;
        return -EIO;
    }

    /* Read Local Version Info & BD_ADDR to verify full H4 path */
    static const uint8_t kReadLocalVer[] = { 0x01, 0x01, 0x10, 0x00 };
    rlen = beif_boot_cmd("HCI_READ_VER", kReadLocalVer, sizeof(kReadLocalVer), rsp, sizeof(rsp), 15, 1000);
    if (rlen >= 15 && rsp[0] == 0x04 && rsp[1] == 0x0E && rsp[6] == 0x00) {
        uint16_t hci_rev = static_cast<uint16_t>(rsp[8] | (rsp[9] << 8));
        uint16_t mfg     = static_cast<uint16_t>(rsp[11] | (rsp[12] << 8));
        uint16_t lmp_sub = static_cast<uint16_t>(rsp[13] | (rsp[14] << 8));
        kprintf("[tb375fc-bt] Controller HCI=%u(rev=0x%04x) LMP=%u(sub=0x%04x) MFG=0x%04x\n",
                rsp[7], hci_rev, rsp[10], lmp_sub, mfg);
    }

    static const uint8_t kReadBdAddr[] = { 0x01, 0x09, 0x10, 0x00 };
    rlen = beif_boot_cmd("HCI_READ_BDADDR", kReadBdAddr, sizeof(kReadBdAddr), rsp, sizeof(rsp), 13, 1000);
    if (rlen >= 13 && rsp[0] == 0x04 && rsp[1] == 0x0E && rsp[6] == 0x00) {
        kprintf("[tb375fc-bt] Controller BD_ADDR=%02x:%02x:%02x:%02x:%02x:%02x\n",
                rsp[12], rsp[11], rsp[10], rsp[9], rsp[8], rsp[7]);
    }

    g_bt.fail_count = 0U;
    g_bt.powered = true;
    g_bt.log_budget = (g_bt.boot_mode >= 2) ? 200U : 30U;
    kprintf("[tb375fc-bt] HARDWARE READY! Bridging BEIF <-> UART.SK (3200000)\n");
    return 0;
}

static void bt_hw_power_off() {
    if (!g_bt.powered) return;
    static const uint8_t kWmtFuncOff[] = {
        0x01, 0x6F, 0xFC, 0x06,
        0x01, 0x06, 0x02, 0x00, 0x00, 0x00
    };
    uint8_t rsp[64] = {};
    (void)beif_boot_cmd("WMT_FUNC_OFF", kWmtFuncOff, sizeof(kWmtFuncOff), rsp, sizeof(rsp), 8, 1000);
    g_bt.powered = false;
    g_bt.beif_ready = false;
    bgfsys_power_off();
    (void)tb375fc_connsys_notify_bt_power(false);
    kprintf("[tb375fc-bt] Powered OFF cleanly.\n");
}

/* =========================================================================
 * v19 H4 HCI Auto-Reconnect Shim (Page Scan Activity / Interlaced + Diag)
 * ========================================================================= */
static uint32_t bt_h4_expected_len(const uint8_t *b, uint32_t have) {
    if (have == 0u) return 0u;
    switch (b[0]) {
        case 0x01u: return (have >= 4u) ? (4u + (uint32_t)b[3]) : 0u;
        case 0x02u: return (have >= 5u) ? (5u + (uint32_t)b[3] + ((uint32_t)b[4] << 8)) : 0u;
        case 0x03u: return (have >= 4u) ? (4u + (uint32_t)b[3]) : 0u;
        case 0x04u: return (have >= 3u) ? (3u + (uint32_t)b[2]) : 0u;
        case 0x05u: return (have >= 5u) ? (5u + ((uint32_t)b[3] | (((uint32_t)b[4] & 0x3Fu) << 8))) : 0u;
        default:    return 1u;
    }
}
static void bt_shim_h2c_packet(uint8_t *pkt, uint32_t len) {
    if (len < 4u || pkt[0] != 0x01u) return;
    const uint16_t op = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);
    const uint8_t plen = pkt[3];
    if (op == 0x0c1cu && plen == 4u && len == 8u) {
        const uint16_t iv  = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);
        const uint16_t win = (uint16_t)pkt[6] | ((uint16_t)pkt[7] << 8);
        if (iv > 0x0100u || win < 0x0024u) {
            pkt[4] = 0x00u; pkt[5] = 0x01u; /* 0x0100 = 160 ms */
            pkt[6] = 0x24u; pkt[7] = 0x00u; /* 0x0024 = 22.5 ms (14% duty, 16x capture) */
            kprintf("[tb375fc-bt] shim 0x0c1c Write_Page_Scan_Activity: 0x%04x/0x%04x -> 0x0100/0x0024\n", iv, win);
        } else {
            kprintf("[tb375fc-bt] h2c 0x0c1c Write_Page_Scan_Activity: 0x%04x/0x%04x (kept)\n", iv, win);
        }
    } else if (op == 0x0c47u && plen == 1u && len == 5u) {
        const uint8_t oldType = pkt[4];
        if (oldType == 0x00u) {
            pkt[4] = 0x01u;
            kprintf("[tb375fc-bt] shim 0x0c47 Write_Page_Scan_Type: 0 -> 1 (Interlaced)\n");
        } else {
            kprintf("[tb375fc-bt] h2c 0x0c47 Write_Page_Scan_Type: %u\n", oldType);
        }
    } else if (op == 0x0c1au && plen == 1u && len == 5u) {
        kprintf("[tb375fc-bt] h2c 0x0c1a Write_Scan_Enable: 0x%02x (inq=%u page=%u)\n",
                pkt[4], pkt[4] & 1u, (pkt[4] >> 1) & 1u);
    } else if (op == 0x0c01u && plen == 8u && len == 12u) {
        kprintf("[tb375fc-bt] h2c 0x0c01 Set_Event_Mask: %02x%02x%02x%02x%02x%02x%02x%02x\n",
                pkt[11], pkt[10], pkt[9], pkt[8], pkt[7], pkt[6], pkt[5], pkt[4]);
    } else if (op == 0x0c05u && len >= 5u) {
        kprintf("[tb375fc-bt] h2c 0x0c05 Set_Event_Filter: type=%u cond=%u plen=%u\n",
                pkt[4], (plen >= 2u) ? pkt[5] : 0u, plen);
    } else if (op == 0x0c18u && plen == 2u && len == 6u) {
        const uint16_t to = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);
        kprintf("[tb375fc-bt] h2c 0x0c18 Write_Page_Timeout: 0x%04x (%ums)\n", to, ((uint32_t)to * 5u) / 8u);
    } else if ((op == 0x0405u || op == 0x0409u || op == 0x040au) && plen >= 6u && len >= 10u) {
        kprintf("[tb375fc-bt] h2c 0x%04x addr=%02x:%02x:%02x:%02x:%02x:%02x\n",
                op, pkt[9], pkt[8], pkt[7], pkt[6], pkt[5], pkt[4]);
    }
}
static void bt_peek_c2h_packet(const uint8_t *pkt, uint32_t len) {
    if (len < 3u || pkt[0] != 0x04u) return;
    const uint8_t evt = pkt[1];
    if (evt == 0x04u && len >= 13u) {
        kprintf("[tb375fc-bt] c2h conn_req addr=%02x:%02x:%02x:%02x:%02x:%02x cod=%02x%02x%02x type=%u\n",
                pkt[8], pkt[7], pkt[6], pkt[5], pkt[4], pkt[3], pkt[11], pkt[10], pkt[9], pkt[12]);
    } else if (evt == 0x03u && len >= 14u) {
        const uint16_t h = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);
        kprintf("[tb375fc-bt] c2h conn_complete st=0x%02x h=0x%04x addr=%02x:%02x:%02x:%02x:%02x:%02x type=%u\n",
                pkt[3], h, pkt[11], pkt[10], pkt[9], pkt[8], pkt[7], pkt[6], pkt[12]);
    } else if (evt == 0x05u && len >= 7u) {
        const uint16_t h = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);
        kprintf("[tb375fc-bt] c2h disconn st=0x%02x h=0x%04x reason=0x%02x\n", pkt[3], h, pkt[6]);
    } else if (evt == 0x0eu && len >= 7u) {
        const uint16_t op = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);
        if (op == 0x0c1cu || op == 0x0c47u || op == 0x0c1au || op == 0x0c18u || op == 0x0c05u || op == 0x0c01u) {
            kprintf("[tb375fc-bt] c2h cmd_complete op=0x%04x st=0x%02x\n", op, pkt[6]);
        }
    }
}
struct BtH4Framer {
    uint8_t  buf[2048];
    uint32_t len;
    void reset() { len = 0u; }
    template <typename EmitFn>
    void feed(const uint8_t *in, uint32_t n, EmitFn emit) {
        for (uint32_t i = 0u; i < n; ++i) {
            if (len < sizeof(buf)) buf[len++] = in[i];
            else { emit(buf, len); len = 0u; buf[len++] = in[i]; }
            const uint32_t want = bt_h4_expected_len(buf, len);
            if (want > 0u && want <= sizeof(buf)) {
                if (len >= want) { emit(buf, want); len = 0u; }
            } else if (want > sizeof(buf)) {
                emit(buf, len); len = 0u;
            }
        }
    }
};

/* =========================================================================
 * Worker Thread: Boots MT6897 BT + Pumps H4 Bytes Between BEIF and UART.SK
 * ========================================================================= */
static void bt_worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb375fc-bt");

    static const struct qbt_transport_ops kOps = {
        nullptr,
        bt_wake,
        bt_request_power,
    };
    int trc = qbt_transport_init(&kOps);
    if (trc != 0) {
        kprintf("[tb375fc-bt] ERROR: qbt_transport_init failed rc=%d\n", trc);
        return;
    }

    int err = bt_hw_power_on();
    qbt_transport_boot_result(err < 0 ? -err : err, g_bt.fw_label, 3200000U);

    uint8_t rx_buf[2048];
    uint8_t tx_buf[2048];
    static BtH4Framer h2c_framer = {};
    static BtH4Framer c2h_framer = {};
    h2c_framer.reset();
    c2h_framer.reset();
    bool prev_active = false;
    uint64_t last_activity_ns = now_ns();
    uint64_t next_stat = now_ns() + 10000000000ULL;

    for (;;) {
        uint32_t req = __atomic_exchange_n(&g_bt.power_req, 0u, __ATOMIC_ACQ_REL);
        if (req == 1U) {
            h2c_framer.reset(); c2h_framer.reset();
            int rc = bt_hw_power_on();
            qbt_transport_power_result(true, rc < 0 ? -rc : rc, g_bt.fw_label, 3200000U);
        } else if (req == 2U) {
            h2c_framer.reset(); c2h_framer.reset();
            bt_hw_power_off();
            qbt_transport_power_result(false, 0, g_bt.fw_label, 3200000U);
        }
        const bool cur_active = (qbt_transport_active() != 0);
        if (cur_active != prev_active) {
            h2c_framer.reset(); c2h_framer.reset();
            prev_active = cur_active;
        }

        bool busy = false;
        if (g_bt.powered && g_bt.beif_ready) {
            /* 1. Host (bluetoothd UART.SK) -> H4 Shim -> Controller (MT6897 BEIF H2C) */
            if (qbt_transport_tx_pending() > 0) {
                uint32_t n = qbt_transport_tx_take(tx_buf, sizeof(tx_buf));
                if (n > 0) {
                    h2c_framer.feed(tx_buf, n, [](uint8_t *pkt, uint32_t plen) {
                        bt_shim_h2c_packet(pkt, plen);
                        (void)beif_send(pkt, plen);
                    });
                    busy = true;
                }
            }

            /* 2. Controller (MT6897 BEIF C2H) -> Event Diag Peek -> Host (bluetoothd UART.SK) */
            uint32_t rn = beif_recv(rx_buf, sizeof(rx_buf));
            if (rn > 0) {
                c2h_framer.feed(rx_buf, rn, [](uint8_t *pkt, uint32_t plen) {
                    bt_peek_c2h_packet(pkt, plen);
                });
                /* Deliver full raw chunk unchanged to UART.SK FIFO */
                uint32_t off = 0;
                for (int tries = 0; off < rn && tries < 50; ++tries) {
                    uint32_t accepted = qbt_transport_receive(rx_buf + off, rn - off);
                    off += accepted;
                    if (off < rn) IOSleep(1);
                }
                busy = true;
            }
        }

        uint64_t t = now_ns();
        if (busy || req != 0U) last_activity_ns = t;
        const bool dispOff = (&gTb375fcDisplayOff != nullptr &&
                              __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
        if (t >= next_stat) {
            if (!dispOff) {
                kprintf("[tb375fc-bt] stat: pwr=%u active=%u tx=%lluB(%u) rx=%lluB(%u) act=[%u,%u,%u,%u]\n",
                        g_bt.powered ? 1U : 0U, qbt_transport_active() ? 1U : 0U,
                        g_bt.tx_bytes, g_bt.tx_pkts, g_bt.rx_bytes, g_bt.rx_pkts,
                        qbt_transport_activity[0], qbt_transport_activity[1],
                        qbt_transport_activity[2], qbt_transport_activity[3]);
            }
            next_stat = t + (dispOff ? 60000000000ULL : 10000000000ULL);
        }

        if (busy) {
            thread_yield_to_preemption();
        } else {
            uint32_t wait_ms;
            if (qbt_transport_active() != 0 && t <= last_activity_ns + 500000000ULL) {
                wait_ms = 2U;
            } else {
                wait_ms = dispOff ? 60U : 15U;
            }
            bt_wait_ms(wait_ms);
        }
    }
}

/* =========================================================================
 * Publish ADT /chosen/mac-address-bluetooth0 + IOService("bluetooth")
 * ========================================================================= */
static bool publish_bluetooth_service() {
    /* Deterministic locally-administered MAC paired with Wi-Fi (02:37:5f:c0:00:01) */
    g_bt.mac[0] = 0x02;
    g_bt.mac[1] = 0x37;
    g_bt.mac[2] = 0x5F;
    g_bt.mac[3] = 0xC0;
    g_bt.mac[4] = 0x00;
    g_bt.mac[5] = 0x02;

    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        if (OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"))) {
            const uint8_t *seed = static_cast<const uint8_t *>(id->getBytesNoCopy());
            uint32_t len = id->getLength();
            bool nonzero = false;
            uint64_t h = 0xcbf29ce484222325ULL;
            static const char dom[] = "tb375fc-bluetooth";
            for (unsigned i = 0; i < sizeof(dom) - 1U; ++i) h = (h ^ static_cast<uint8_t>(dom[i])) * 0x100000001b3ULL;
            for (uint32_t i = 0; i < len; ++i) {
                nonzero |= (seed[i] != 0);
                h = (h ^ seed[i]) * 0x100000001b3ULL;
            }
            if (nonzero) {
                for (unsigned i = 0; i < 6; ++i) g_bt.mac[i] = static_cast<uint8_t>(h >> (i * 8));
                g_bt.mac[0] = (g_bt.mac[0] & 0xFEU) | 0x02U;
            }
        }
        chosen->setProperty("mac-address-bluetooth0", g_bt.mac, 6);
        chosen->release();
    }

    uint32_t wire = 1U;
    uint32_t baud = 3200000U;
    IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    if (node) {
        node->setProperty("local-mac-address", g_bt.mac, 6);
        node->setProperty("transport-encoding", &wire, 4);
        node->setProperty("transport-speed", &baud, 4);
        node->release();
    } else {
        kprintf("[tb375fc-bt] WARN: /arm-io/bluetooth ADT node missing!\n");
    }

    if (!g_bt.radio) {
        IOService *radio = new IOService;
        if (radio && radio->init()) {
            radio->setName("bluetooth");
            radio->setProperty("device_type", "bluetooth");
            radio->setProperty("transport-encoding", &wire, 4);
            radio->setProperty("transport-speed", &baud, 4);
            radio->setProperty("local-mac-address", g_bt.mac, 6);
            IOService *plat = IOService::getPlatform();
            if (plat && radio->attach(plat)) {
                g_bt.radio = radio;
                radio->registerService();
                kprintf("[tb375fc-bt] Published IOService \"bluetooth\" MAC=%02x:%02x:%02x:%02x:%02x:%02x\n",
                        g_bt.mac[0], g_bt.mac[1], g_bt.mac[2], g_bt.mac[3], g_bt.mac[4], g_bt.mac[5]);
                return true;
            }
            radio->release();
        }
    }
    return g_bt.radio != nullptr;
}

} /* namespace */

extern "C" void tb375fc_bluetooth_probe(void) {
    uint32_t mode = 0;
    if (!PE_parse_boot_argn("bt", &mode, sizeof(mode)) || mode == 0U) {
        return;
    }
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&g_bt.started, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    g_bt.boot_mode = mode;
    (void)publish_bluetooth_service();

    thread_t th = nullptr;
    if (kernel_thread_start(bt_worker, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    } else {
        kprintf("[tb375fc-bt] ERROR: failed to start tb375fc-bt thread\n");
    }
}

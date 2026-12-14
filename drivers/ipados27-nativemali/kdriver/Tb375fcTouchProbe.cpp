/* SPDX-License-Identifier: MIT */
/*
 * TB375FC iPadOS 27.0.1 (24A446) NT36532 Touch Kernel Probe
 * (MT6897 SPI2 + EINT9 Hardware Rising-Edge Latch + Embedded Tianma FW + Multi-Touch IOHIDDevice).
 *
 * Enable via boot-args:
 *   touch=1 : Stage 1 — Non-invasive MMIO snapshot only
 *   touch=2 : Stage 2 — Enable SPI2 clocks, GPIO 9/11..14/60, SPI2 IPMv2
 *   touch=3 : Stage 3 — Reset & probe NT36532 Trim ID over SPI2
 *   touch=4 : Stage 4 — Download embedded Tianma NT36532 FW, publish Tb375fcTouchHid (0x0D/0x04),
 *                       and stream 10-finger Multi-Touch HID reports via EINT9 latch!
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Mt6897Spi.h"
#include "Mt6897TouchBoard.h"
#include "Nvt36532Protocol.h"
#include "nvt_fw_tm_embedded.h"
extern "C" {
kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);
int sysctl_thread_bind_cpuid(int cpuid);
int cpu_number(void);
}

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern void _GLOBAL__sub_I_Tb375fcTouchHid_cpp(void) asm("__GLOBAL__sub_I_Tb375fcTouchHid.cpp");
extern void _GLOBAL__sub_I_Tb375fcStylusHid_cpp(void) asm("__GLOBAL__sub_I_Tb375fcStylusHid.cpp");
extern IOService *tb375fc_touch_hid_allocate(void);
extern IOReturn   tb375fc_touch_hid_send_frame(const nvt_frame_t *frame, uint16_t *active_mask_out);
extern IOReturn   tb375fc_touch_hid_release_all(void);
extern void       tb375fc_touch_hid_inspect_tree(bool *event_svc_found_out);
extern IOService *tb375fc_stylus_hid_allocate(void);
extern IOService *tb375fc_stylus_mgmt_hid_allocate(uint32_t page, uint32_t usage);
extern IOReturn   tb375fc_stylus_hid_send(const nvt_stylus_t *st, nvt_rotation_t rot, bool *in_range_out);
extern IOReturn   tb375fc_stylus_hid_release(void);
extern bool       tb375fc_stylus_dispatch_gesture(uint32_t kind, uint32_t flavor, uint32_t phase);
extern void       tb375fc_stylus_hid_inspect_tree(bool *event_svc_found_out);
extern void       tb375fc_mali_note_ui_activity(void);
extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));
}

namespace {

struct MappedRegion {
    IOMemoryDescriptor *desc;
    IOMemoryMap        *map;
    uintptr_t           va;
};

static MappedRegion gTopckgen  = {};
static MappedRegion gPericfgAo = {};
static MappedRegion gGpio      = {};
static MappedRegion gIocfgTm   = {};
static MappedRegion gSpi2      = {};
static MappedRegion gEintN     = {};

static constexpr uint64_t MT6897_EINT_N_PHYS = 0x11FE0000ULL;
static constexpr uint64_t MT6897_EINT_N_SIZE = 0x1000ULL;
static constexpr uint32_t MT6897_EINT9_BIT   = (1u << 5);
static constexpr uint32_t MTK_EINT_STA       = 0x000u;
static constexpr uint32_t MTK_EINT_ACK       = 0x040u;
static constexpr uint32_t MTK_EINT_MASK      = 0x080u;
static constexpr uint32_t MTK_EINT_MASK_SET  = 0x0C0u;
static constexpr uint32_t MTK_EINT_MASK_CLR  = 0x100u;
static constexpr uint32_t MTK_EINT_SENS      = 0x140u;
static constexpr uint32_t MTK_EINT_SENS_CLR  = 0x1C0u;
static constexpr uint32_t MTK_EINT_SOFT_SET  = 0x240u;
static constexpr uint32_t MTK_EINT_SOFT_CLR  = 0x280u;
static constexpr uint32_t MTK_EINT_POL       = 0x300u;
static constexpr uint32_t MTK_EINT_POL_SET   = 0x340u;
static constexpr uint32_t MTK_EINT_DOM_EN    = 0x400u;

static mt6897_spi_ctrl_t gSpi = {};
static uint32_t gTouchStage   = 0;
static uint32_t gTouchRot     = 0;
static uint32_t gTouchLog     = 1;

struct SynthGestureReq {
    uint16_t x0, y0, x1, y1, ms;
};
static SynthGestureReq gSynthReq = {};
static volatile uint32_t gSynthPending = 0;

struct SynthPenReq {
    uint16_t x0, y0, x1, y1, pressure;
    int16_t  tilt_x, tilt_y;
};
static SynthPenReq gSynthPenReq = {};
static volatile uint32_t gSynthPenPending = 0;
static volatile int32_t  gPenModeReq = -1;
static volatile uint32_t gPenGestReq = 0;

extern "C" void tb375fc_stylus_request_gesture(uint8_t cmd);
extern "C" void tb375fc_stylus_request_gesture(uint8_t cmd) {
    if (cmd == 'T' || cmd == 't' || cmd == 'S' || cmd == 's' || cmd == 'H' || cmd == 'h') {
        __atomic_store_n(&gPenGestReq, (uint32_t)cmd, __ATOMIC_RELEASE);
    }
}

extern "C" void tb375fc_touch_request_gesture(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1, uint16_t ms);
extern "C" void tb375fc_touch_request_gesture(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1, uint16_t ms) {
    gSynthReq.x0 = x0;
    gSynthReq.y0 = y0;
    gSynthReq.x1 = x1;
    gSynthReq.y1 = y1;
    gSynthReq.ms = ms;
    __atomic_store_n(&gSynthPending, 1u, __ATOMIC_RELEASE);
}

extern "C" void tb375fc_stylus_request_stroke(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1,
                                              uint16_t pressure, int16_t tilt_x, int16_t tilt_y);
extern "C" void tb375fc_stylus_request_stroke(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1,
                                              uint16_t pressure, int16_t tilt_x, int16_t tilt_y) {
    gSynthPenReq.x0 = x0;
    gSynthPenReq.y0 = y0;
    gSynthPenReq.x1 = x1;
    gSynthPenReq.y1 = y1;
    gSynthPenReq.pressure = pressure;
    gSynthPenReq.tilt_x = tilt_x;
    gSynthPenReq.tilt_y = tilt_y;
    __atomic_store_n(&gSynthPenPending, 1u, __ATOMIC_RELEASE);
}

extern "C" void tb375fc_stylus_request_mode(uint8_t mode);
extern "C" void tb375fc_stylus_request_mode(uint8_t mode) {
    if (mode <= 3u) __atomic_store_n(&gPenModeReq, (int32_t)mode, __ATOMIC_RELEASE);
}

static bool mapMmioRegion(uint64_t phys, uint64_t size, MappedRegion *out) {
    out->desc = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
    if (!out->desc) return false;
    out->map = out->desc->map(kIOMapInhibitCache);
    if (!out->map) {
        out->desc->release();
        out->desc = nullptr;
        return false;
    }
    out->va = (uintptr_t)out->map->getVirtualAddress();
    return out->va != 0;
}

static uint32_t mmio_read32(void *, uintptr_t base, uint32_t offset) {
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(base + offset);
    uint32_t v = *p;
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static void mmio_write32(void *, uintptr_t base, uint32_t offset, uint32_t val) {
    __asm__ volatile("dsb st" ::: "memory");
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(base + offset);
    *p = val;
    __asm__ volatile("dsb st" ::: "memory");
}

static void mmio_udelay(void *, uint32_t us) { IODelay(us); }

static int bus_spi_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len) {
    return mt6897_spi_xfer(static_cast<mt6897_spi_ctrl_t *>(ctx), tx, rx, len);
}

static void bus_msleep(void *, uint32_t ms) { IOSleep(ms); }

static uint64_t now_uptime_ms(void) {
    uint64_t abs_t = 0, ns = 0;
    clock_get_uptime(&abs_t);
    absolutetime_to_nanoseconds(abs_t, &ns);
    return ns / 1000000ULL;
}

/* Stock TB375FC NT36532 host command handshake (nt36xxx_ext_proc.c:889-975):
 * NT36532 firmware boots in Portrait (0 deg) edge-rejection mode (0xBA), which
 * suppresses touches near raw_x=0 — and in Landscape (2944x1840) raw_x=0 IS the
 * bottom Home swipe-up edge (dy=1839)! Switch firmware to Landscape 270 deg
 * (EDGE_REJECT_RIGHT_UP = 0xBC) and disable edge/palm rejection (GAME_MODE 0x79,0x01). */
static constexpr uint32_t NVT36532_HOST_CMD_OFF        = 0x50u;
static constexpr uint8_t  NVT_CMD_EDGE_REJECT_RIGHT_UP = 0xBCu;
static constexpr uint8_t  NVT_CMD_GAME_MODE_PALM       = 0x79u;
static constexpr uint8_t  NVT_SUBCMD_GAME_MODE_NORMAL  = 0x00u; /* Stock nvt_game_mode_set(0): Normal mode (0x01 was Game Mode=2!) */
static constexpr uint8_t  NVT_CMD_SUPPORT_PEN          = 0x7Bu;
static constexpr uint8_t  NVT_SUBCMD_SUPPORT_PEN_ON    = 0x01u; /* Stock echo 1 > /proc/support_pen enables TB375FC stylus! */

static int nvtSendHostCmd(const nvt_bus_t *bus, uint8_t cmd, uint8_t subcmd, bool has_subcmd) {
    uint8_t tx[2] = { cmd, subcmd };
    size_t len = has_subcmd ? 2u : 1u;
    for (int retry = 0; retry < 5; ++retry) {
        if (nvt_write_bytes(bus, NVT36532_EVENT_BUF_ADDR + NVT36532_HOST_CMD_OFF, tx, len) != 0) {
            IOSleep(20);
            continue;
        }
        IOSleep(20);
        uint8_t ack = 0xFFu;
        if (nvt_read_bytes(bus, NVT36532_EVENT_BUF_ADDR + NVT36532_HOST_CMD_OFF, &ack, 1u) == 0 && ack == 0x00u) {
            return 0;
        }
    }
    return -5;
}

static void configureNvtLandscapeEdgeMode(const nvt_bus_t *bus, const char *tag) {
    int rc_edge = nvtSendHostCmd(bus, NVT_CMD_EDGE_REJECT_RIGHT_UP, 0u, false);
    int rc_game = nvtSendHostCmd(bus, NVT_CMD_GAME_MODE_PALM, NVT_SUBCMD_GAME_MODE_NORMAL, true);
    int rc_pen  = nvtSendHostCmd(bus, NVT_CMD_SUPPORT_PEN, NVT_SUBCMD_SUPPORT_PEN_ON, true);
    IOLog("Tb375fcTouch[%s]: NT36532 edge_reject(0xBC)=%d game_mode(0x79,0x00)=%d support_pen(0x7B,0x01)=%d\n",
          tag, rc_edge, rc_game, rc_pen);
}

static void logSnapshot(const char *tag, const mt6897_hw_snapshot_t &s) {
    IOLog("Tb375fcTouch[%s]: topck_mux=0x%08x perao_cg0=0x%08x mode1=0x%08x mode7=0x%08x "
          "dir0=0x%08x dir1=0x%08x din0=0x%08x dout1=0x%08x ies0=0x%08x ies1=0x%08x\n",
          tag, s.topck_spi2_mux, s.perao_cg0_sta, s.gpio_mode1, s.gpio_mode7,
          s.gpio_dir0, s.gpio_dir1, s.gpio_din0, s.gpio_dout1, s.iocfg_ies0, s.iocfg_ies1);
    IOLog("Tb375fcTouch[%s]: spi cfg0=0x%08x cfg1=0x%08x cfg2=0x%08x cfg3=0x%08x "
          "cmd=0x%08x pad=0x%08x st1=0x%08x\n",
          tag, s.spi_cfg0, s.spi_cfg1, s.spi_cfg2, s.spi_cfg3,
          s.spi_cmd, s.spi_pad_sel, s.spi_status1);
}

static bool registerHidDevice(bool *stylus_ok_out) {
    if (stylus_ok_out) *stylus_ok_out = false;
    OSReturn kr = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    OSReturn kr_ed = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver");
    IOLog("Tb375fcTouch: kext load IOHIDFamily=0x%x IOHIDEventDriver=0x%x\n", kr, kr_ed);
    if (kr != kOSReturnSuccess) return false;

    const OSSymbol *psym = OSSymbol::withCStringNoCopy("IOHIDDevice");
    const OSMetaClass *parent = psym ? OSMetaClass::getMetaClassWithName(psym) : nullptr;
    if (psym) psym->release();
    if (!parent || parent->getClassSize() != 0xd0) {
        IOLog("Tb375fcTouch: parent IOHIDDevice missing or size=0x%x != 0xd0\n",
              parent ? parent->getClassSize() : 0u);
        return false;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Tb375fcTouch: OSMetaClass::preModLoad failed\n");
        return false;
    }
    _GLOBAL__sub_I_Tb375fcTouchHid_cpp();
    _GLOBAL__sub_I_Tb375fcStylusHid_cpp();
    OSReturn post_kr = OSMetaClass::postModLoad(handle);
    IOLog("Tb375fcTouch: postModLoad(Tb375fcTouchHid+Tb375fcStylusHid)=0x%x\n", post_kr);
    if (post_kr != kOSReturnSuccess) return false;

    IOService *root = IOService::getPlatform();
    if (!root) return false;

    IOService *hid = tb375fc_touch_hid_allocate();
    if (!hid) return false;

    OSDictionary *props = OSDictionary::withCapacity(4);
    if (!props || !hid->init(props)) {
        if (props) props->release();
        hid->release();
        return false;
    }
    props->release();
    hid->setName("Tb375fcTouchHid");

    bool attached = hid->attach(root);
    bool started  = attached && hid->start(root);
    if (!started) {
        IOLog("Tb375fcTouch: Tb375fcTouchHid attach=%d start=%d FAILED\n", attached, started);
        if (attached) hid->detach(root);
        hid->release();
        return false;
    }
    hid->registerService();
    IOLog("Tb375fcTouch: Tb375fcTouchHid PUBLISHED (2944x1840 10-Finger Multi-Touch 0x0D/0x04)\n");

    uint32_t stylus_en = 1u;
    (void)PE_parse_boot_argn("stylus", &stylus_en, sizeof(stylus_en));
    if (stylus_en != 0u) {
        OSReturn kr_pd = OSKextLoadKextWithIdentifier("com.apple.driver.ApplePencilDriver");
        IOLog("Tb375fcPencilPro: kext load ApplePencilDriver=0x%x\n", kr_pd);
        IOService *shid = tb375fc_stylus_hid_allocate();
        OSDictionary *sprops = shid ? OSDictionary::withCapacity(4) : nullptr;
        if (shid && sprops && shid->init(sprops)) {
            sprops->release();
            shid->setName("Tb375fcStylusHid");
            bool satt = shid->attach(root);
            bool ssta = satt && shid->start(root);
            if (ssta) {
                shid->registerService();
                if (stylus_ok_out) *stylus_ok_out = true;
                IOLog("Tb375fcPencilPro: Tb375fcStylusHid PUBLISHED (Apple Pencil Pro 0x004C:0x0452 0x0D/0x01->0x20 Pressure+Tilt+Hover+Squeeze+DoubleTap)\n");
            } else {
                IOLog("Tb375fcPencilPro: Tb375fcStylusHid attach=%d start=%d FAILED\n", satt, ssta);
                if (satt) shid->detach(root);
                shid->release();
            }
        } else {
            if (sprops) sprops->release();
            if (shid) shid->release();
        }
        /* Publish Apple Pencil Pro management endpoints (matched by ApplePencilDriver / Haptics). */
        static const uint32_t kMgmtIfaces[3][2] = {
            { 0xFF00u, 0x000Bu },
            { 0xFF00u, 0x0033u },
            { 0xFF60u, 0x1005u },
        };
        uint32_t mgmt_ok = 0u;
        for (unsigned mi = 0; mi < 3u; ++mi) {
            IOService *mdev = tb375fc_stylus_mgmt_hid_allocate(kMgmtIfaces[mi][0], kMgmtIfaces[mi][1]);
            OSDictionary *mprops = mdev ? OSDictionary::withCapacity(4) : nullptr;
            if (mdev && mprops && mdev->init(mprops)) {
                mprops->release();
                char mname[32];
                snprintf(mname, sizeof(mname), "Tb375fcPencilMgmt%u", mi);
                mdev->setName(mname);
                bool matt = mdev->attach(root);
                bool msta = matt && mdev->start(root);
                if (msta) {
                    mdev->registerService();
                    ++mgmt_ok;
                } else {
                    if (matt) mdev->detach(root);
                    mdev->release();
                }
            } else {
                if (mprops) mprops->release();
                if (mdev) mdev->release();
            }
        }
        IOLog("Tb375fcPencilPro: published %u/3 Apple Pencil Pro management endpoints (ff00/0b, ff00/33, ff60/1005)\n", mgmt_ok);
    }
    return true;
}

static int gTouchSleepEvt = 0;
static inline void touchSleepCriticalUs(uint32_t us) {
    assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&gTouchSleepEvt),
                                    THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,
                                    us, 0u, kMicrosecondScale);
    thread_block(THREAD_CONTINUE_NULL);
}
static void touchWorkerBody(void) {
    {
        int32_t imp = 60;
        (void)thread_policy_set(current_thread(), 3u, &imp, 1u);
        int c0 = cpu_number();
        int brc = sysctl_thread_bind_cpuid(2);
        IOLog("Tb375fcTouch: [ecore] worker cpu %d->2(now=%d) rc=%d\n", c0, cpu_number(), brc);
    }
    IOLog("Tb375fcTouch: worker started stage=%u rot=%u manual_cs=%u clk26m=%u\n",
          gTouchStage, gTouchRot, (unsigned)gSpi.manual_cs, (unsigned)gSpi.use_26m_parent);

    if (!mapMmioRegion(MT6897_TOPCKGEN_PHYS, MT6897_TOPCKGEN_SIZE, &gTopckgen) ||
        !mapMmioRegion(MT6897_PERICFG_AO_PHYS, MT6897_PERICFG_AO_SIZE, &gPericfgAo) ||
        !mapMmioRegion(MT6897_GPIO_PHYS, MT6897_GPIO_SIZE, &gGpio) ||
        !mapMmioRegion(MT6897_IOCFG_TM_PHYS, MT6897_IOCFG_TM_SIZE, &gIocfgTm) ||
        !mapMmioRegion(MT6897_SPI2_PHYS, MT6897_SPI2_SIZE, &gSpi2)) {
        IOLog("Tb375fcTouch: FATAL MMIO map failed!\n");
        return;
    }

    gSpi.mmio.ctx        = nullptr;
    gSpi.mmio.read32     = mmio_read32;
    gSpi.mmio.write32    = mmio_write32;
    gSpi.mmio.udelay     = mmio_udelay;
    gSpi.topckgen_base   = gTopckgen.va;
    gSpi.pericfg_ao_base = gPericfgAo.va;
    gSpi.gpio_base       = gGpio.va;
    gSpi.iocfg_tm_base   = gIocfgTm.va;
    gSpi.spi2_base       = gSpi2.va;
    gSpi.bus_hz          = 1000000u; /* Hardware-verified TB375FC config: clk26m=1 mcs=1 hz=1M tdly=0 */
    gSpi.tick_dly        = 0u;

    mt6897_hw_snapshot_t snap;
    mt6897_spi_snapshot(&gSpi, &snap);
    logSnapshot("stage1-pre", snap);
    if (gTouchStage < 2u) return;

    int clk_rc = mt6897_spi_enable_clocks(&gSpi);
    mt6897_spi_configure_pins(&gSpi);
    IOSleep(25);
    mt6897_spi_init_controller(&gSpi);
    mt6897_spi_snapshot(&gSpi, &snap);
    IOLog("Tb375fcTouch: stage2 clk_rc=%d src_hz=%u bus_hz=%u\n", clk_rc, gSpi.src_clk_hz, gSpi.bus_hz);
    logSnapshot("stage2-post", snap);
    if (clk_rc != 0 || gTouchStage < 3u) return;

    nvt_bus_t bus = { &gSpi, bus_spi_xfer, bus_msleep };
    nvt_chip_id_t cid = {};
    mt6897_tp_set_reset(&gSpi, 0);
    IOSleep(10);
    mt6897_tp_set_reset(&gSpi, 1);
    IOSleep(30);

    int id_rc = nvt_identify(&bus, &cid);
    IOLog("Tb375fcTouch: stage3 nvt_identify rc=%d matched=%u trim=[%02x %02x %02x %02x %02x %02x] "
          "addr=0x%06x swrst=0x%06x\n",
          id_rc, (unsigned)cid.matched_nt36532,
          cid.trim[0], cid.trim[1], cid.trim[2], cid.trim[3], cid.trim[4], cid.trim[5],
          cid.trim_addr, cid.swrst_addr);

    if (id_rc != 0 || !cid.matched_nt36532) {
        static const struct { uint8_t clk26m; uint8_t mcs; uint32_t hz; uint8_t tdly; } kSweep[] = {
            { 1, 0, 1000000u, 0 },
            { 1, 1, 1000000u, 0 },
            { 0, 1, 1000000u, 3 },
            { 0, 0, 1000000u, 0 },
            { 0, 1, 9600000u, 3 },
            { 1, 1, 6500000u, 0 },
        };
        for (size_t s = 0; s < sizeof(kSweep) / sizeof(kSweep[0]); ++s) {
            gSpi.use_26m_parent = kSweep[s].clk26m;
            gSpi.manual_cs      = kSweep[s].mcs;
            gSpi.bus_hz         = kSweep[s].hz;
            gSpi.tick_dly       = kSweep[s].tdly;
            (void)mt6897_spi_enable_clocks(&gSpi);
            mt6897_spi_configure_pins(&gSpi);
            mt6897_spi_init_controller(&gSpi);
            mt6897_tp_set_reset(&gSpi, 0);
            IOSleep(10);
            mt6897_tp_set_reset(&gSpi, 1);
            IOSleep(25);
            nvt_chip_id_t scid = {};
            int src = nvt_identify(&bus, &scid);
            IOLog("Tb375fcTouch[sweep#%zu]: clk26m=%u mcs=%u hz=%u tdly=%u -> rc=%d match=%u trim=[%02x %02x %02x %02x %02x %02x]\n",
                  s, (unsigned)kSweep[s].clk26m, (unsigned)kSweep[s].mcs, kSweep[s].hz, (unsigned)kSweep[s].tdly,
                  src, (unsigned)scid.matched_nt36532,
                  scid.trim[0], scid.trim[1], scid.trim[2], scid.trim[3], scid.trim[4], scid.trim[5]);
            if (src == 0 && scid.matched_nt36532) {
                cid = scid;
                id_rc = 0;
                break;
            }
        }
    }
    if (id_rc != 0 || !cid.matched_nt36532 || gTouchStage < 4u) return;

    /* Stage 4: Download embedded Tianma NT36532 firmware directly into SRAM. */
    IOLog("Tb375fcTouch: stage4 downloading embedded novatek_ts_fw_tm.bin (%zu B) to NT36532 SRAM...\n",
          kNvtFwTmLen);
    nvt_fw_info_t fw_info = {};
    int dl_rc = nvt_download_firmware(&bus, &cid, kNvtFwTm, kNvtFwTmLen, &fw_info);
    IOLog("Tb375fcTouch: stage4 download rc=%d fw_ver=0x%02x PID=0x%04x %ux%u max=(%u,%u)\n",
          dl_rc, fw_info.fw_ver, fw_info.pid, fw_info.x_num, fw_info.y_num,
          fw_info.abs_x_max, fw_info.abs_y_max);
    if (dl_rc != 0) {
        /* One clean HW reset retry in case panel display init raced first download. */
        mt6897_tp_set_reset(&gSpi, 0);
        IOSleep(15);
        mt6897_tp_set_reset(&gSpi, 1);
        IOSleep(30);
        dl_rc = nvt_download_firmware(&bus, &cid, kNvtFwTm, kNvtFwTmLen, &fw_info);
        IOLog("Tb375fcTouch: stage4 retry download rc=%d fw_ver=0x%02x PID=0x%04x %ux%u max=(%u,%u)\n",
              dl_rc, fw_info.fw_ver, fw_info.pid, fw_info.x_num, fw_info.y_num,
              fw_info.abs_x_max, fw_info.abs_y_max);
        if (dl_rc != 0) return;
    }
    configureNvtLandscapeEdgeMode(&bus, "init");

    bool stylus_ok = false;
    bool hid_ok = registerHidDevice(&stylus_ok);
    nvt_rotation_t rot = static_cast<nvt_rotation_t>(gTouchRot & 3u);

    /* Configure MT6897 EINT9 (eint-n @ 0x11FE0000, local bit 5) rising-edge latch. */
    bool eint_ok = mapMmioRegion(MT6897_EINT_N_PHYS, MT6897_EINT_N_SIZE, &gEintN);
    if (eint_ok) {
        uint32_t pre_sta  = mmio_read32(nullptr, gEintN.va, MTK_EINT_STA);
        uint32_t pre_mask = mmio_read32(nullptr, gEintN.va, MTK_EINT_MASK);
        uint32_t pre_sens = mmio_read32(nullptr, gEintN.va, MTK_EINT_SENS);
        uint32_t pre_pol  = mmio_read32(nullptr, gEintN.va, MTK_EINT_POL);
        uint32_t pre_dom  = mmio_read32(nullptr, gEintN.va, MTK_EINT_DOM_EN);

        mmio_write32(nullptr, gEintN.va, MTK_EINT_MASK_SET, MT6897_EINT9_BIT);
        mmio_write32(nullptr, gEintN.va, MTK_EINT_DOM_EN, pre_dom & ~MT6897_EINT9_BIT);
        mmio_write32(nullptr, gEintN.va, MTK_EINT_SENS_CLR, MT6897_EINT9_BIT);
        mmio_write32(nullptr, gEintN.va, MTK_EINT_POL_SET,  MT6897_EINT9_BIT);
        mmio_write32(nullptr, gEintN.va, MTK_EINT_ACK,      MT6897_EINT9_BIT);
        mmio_write32(nullptr, gEintN.va, MTK_EINT_MASK_CLR, MT6897_EINT9_BIT);

        uint32_t st0 = mmio_read32(nullptr, gEintN.va, MTK_EINT_STA);
        mmio_write32(nullptr, gEintN.va, MTK_EINT_SOFT_SET, MT6897_EINT9_BIT);
        IODelay(2);
        uint32_t st1 = mmio_read32(nullptr, gEintN.va, MTK_EINT_STA);
        mmio_write32(nullptr, gEintN.va, MTK_EINT_SOFT_CLR, MT6897_EINT9_BIT);
        mmio_write32(nullptr, gEintN.va, MTK_EINT_ACK,      MT6897_EINT9_BIT);
        IODelay(2);
        uint32_t st2 = mmio_read32(nullptr, gEintN.va, MTK_EINT_STA);
        IOSleep(5);
        uint32_t st3 = mmio_read32(nullptr, gEintN.va, MTK_EINT_STA);
        bool selftest_ok = ((st0 & MT6897_EINT9_BIT) == 0u) &&
                           ((st1 & MT6897_EINT9_BIT) != 0u) &&
                           ((st2 & MT6897_EINT9_BIT) == 0u) &&
                           ((st3 & MT6897_EINT9_BIT) == 0u);
        IOLog("Tb375fcTouch[eint9]: pre sta=0x%x mask=0x%x sens=0x%x pol=0x%x dom=0x%x | "
              "selftest sta=%u->%u->%u idle5ms=%u ok=%u\n",
              pre_sta, pre_mask, pre_sens, pre_pol, pre_dom,
              (st0 & MT6897_EINT9_BIT) ? 1u : 0u,
              (st1 & MT6897_EINT9_BIT) ? 1u : 0u,
              (st2 & MT6897_EINT9_BIT) ? 1u : 0u,
              (st3 & MT6897_EINT9_BIT) ? 1u : 0u,
              (unsigned)selftest_ok);
        if (!selftest_ok) eint_ok = false;
    } else {
        IOLog("Tb375fcTouch[eint9]: WARN map 0x11FE0000 failed, falling back to GPIO9 DIN poll\n");
    }

    uint16_t active_mask = 0;
    bool stylus_in_range = false;
    bool stylus_tip_down = false;
    uint64_t stylus_last_active_ms = 0;
    uint32_t stylus_sent_counter = 0;
    uint32_t stylus_err_counter = 0;
    uint32_t stylus_move_log = 0;
    uint32_t stylus_state_log = 0;
    bool stylus_mac_logged = false;
    uint8_t last_pen_mac[6] = {0, 0, 0, 0, 0, 0};
    bool stylus_id_logged = false;
    uint32_t stylus_raw_eint_logs = 0;
    uint32_t stylus_state_pkt_logs = 0;
    uint32_t move_log_counter = 0;
    uint32_t tap_log_counter = 0;
    uint32_t transient_esd_logs = 0;
    uint32_t eint_hit_counter = 0;
    uint32_t spi_read_counter = 0;
    uint32_t csum_err_counter = 0;
    uint32_t csum_consec_fails = 0;
    uint32_t hid_sent_counter = 0;
    uint32_t hid_err_counter = 0;
    uint64_t last_spi_ms = 0;
    uint64_t next_stat_ms = now_uptime_ms() + 15000u;
    uint64_t next_tree_ms = now_uptime_ms() + 3000u;
    uint32_t stat_prints = 0;
    uint32_t tree_checks = 0;
    bool event_svc_seen = false;
    bool stylus_esvc_seen = false;
    int last_irq = 0;
    uint8_t  prev_pen_btn1 = 0u, prev_pen_btn2 = 0u;
    uint64_t pen_btn1_down_ms = 0ULL;
    bool     pen_squeeze_active = false;
    uint64_t pen_squeeze_deadline_ms = 0ULL;

    for (;;) {
        int32_t pm_req = __atomic_exchange_n(&gPenModeReq, -1, __ATOMIC_ACQ_REL);
        if (pm_req >= 0 && pm_req <= 3) {
            int pm_rc = nvtSendHostCmd(&bus, 0x7Bu, static_cast<uint8_t>(pm_req), true);
            IOLog("Tb375fcStylus[mode]: NT36532 support_pen(0x7B, %d) rc=%d\n", pm_req, pm_rc);
        }
        uint32_t pg_req = __atomic_exchange_n(&gPenGestReq, 0u, __ATOMIC_ACQ_REL);
        if (stylus_ok && pg_req != 0u) {
            tb375fc_mali_note_ui_activity();
            if (pg_req == 'T' || pg_req == 't') {
                bool ok = tb375fc_stylus_dispatch_gesture(0u, 2u, 4u);
                IOLog("Tb375fcPencilPro[synth-gest]: DOUBLE_TAP ok=%d\n", (int)ok);
            } else if (pg_req == 'S' || pg_req == 's') {
                /* Send brief hover pose before Squeeze so UIKit anchors the Squeeze tool palette right under the pen! */
                nvt_stylus_t hst;
                memset(&hst, 0, sizeof(hst));
                hst.present = 1u; hst.format_id = 0x01u; hst.in_range = 1u;
                hst.distance = 1u; hst.tilt_x = 15; hst.tilt_y = -10;
                hst.raw_x = static_cast<uint16_t>(18399u - 900u * 10u);
                hst.raw_y = static_cast<uint16_t>(1850u * 10u);
                hst.disp_x = 1850u; hst.disp_y = 900u;
                bool ir = false;
                (void)tb375fc_stylus_hid_send(&hst, NVT_ROT_LANDSCAPE_CW, &ir);
                IOSleep(40);
                bool ok1 = tb375fc_stylus_dispatch_gesture(5u, 0u, 1u);
                IOSleep(180);
                bool ok2 = tb375fc_stylus_dispatch_gesture(5u, 0u, 4u);
                IOSleep(100);
                (void)tb375fc_stylus_hid_release();
                IOLog("Tb375fcPencilPro[synth-gest]: SQUEEZE began=%d ended=%d\n", (int)ok1, (int)ok2);
            } else if (pg_req == 'H' || pg_req == 'h') {
                IOLog("Tb375fcPencilPro[synth-gest]: HOVER sweep (900,800)->(1900,1000) z=1\n");
                for (uint32_t k = 0; k <= 24u; ++k) {
                    uint16_t hx = static_cast<uint16_t>(900u + 1000u * k / 24u);
                    uint16_t hy = static_cast<uint16_t>(800u + 200u * k / 24u);
                    nvt_stylus_t hst;
                    memset(&hst, 0, sizeof(hst));
                    hst.present = 1u; hst.format_id = 0x01u; hst.in_range = 1u;
                    hst.distance = 1u; hst.tilt_x = 18; hst.tilt_y = -12;
                    hst.raw_x = static_cast<uint16_t>(18399u - (uint32_t)hy * 10u);
                    hst.raw_y = static_cast<uint16_t>((uint32_t)hx * 10u);
                    hst.disp_x = hx; hst.disp_y = hy;
                    bool ir = false;
                    IOReturn hrc = tb375fc_stylus_hid_send(&hst, NVT_ROT_LANDSCAPE_CW, &ir);
                    if (hrc == kIOReturnSuccess) ++stylus_sent_counter; else ++stylus_err_counter;
                    IOSleep(60);
                }
                (void)tb375fc_stylus_hid_release();
            }
        }
        if (stylus_ok && __atomic_exchange_n(&gSynthPenPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
            uint16_t px0 = gSynthPenReq.x0, py0 = gSynthPenReq.y0;
            uint16_t px1 = gSynthPenReq.x1, py1 = gSynthPenReq.y1;
            uint16_t pp  = gSynthPenReq.pressure ? gSynthPenReq.pressure : 2048u;
            int16_t  ptx = gSynthPenReq.tilt_x, pty = gSynthPenReq.tilt_y;
            if (px0 > 2943u) px0 = 2943u;
            if (py0 > 1839u) py0 = 1839u;
            if (px1 > 2943u) px1 = 2943u;
            if (py1 > 1839u) py1 = 1839u;
            if (pp > 4095u) pp = 4095u;
            if (ptx < -60) ptx = -60; else if (ptx > 60) ptx = 60;
            if (pty < -60) pty = -60; else if (pty > 60) pty = 60;
            IOLog("Tb375fcStylus[synth]: (%u,%u)->(%u,%u) p=%u tilt=(%d,%d)\n",
                  (unsigned)px0, (unsigned)py0, (unsigned)px1, (unsigned)py1,
                  (unsigned)pp, (int)ptx, (int)pty);
            tb375fc_mali_note_ui_activity();
            if (hid_ok && active_mask != 0u) {
                (void)tb375fc_touch_hid_release_all();
                active_mask = 0u;
            }
            /* Helper: map landscape display coords (dx,dy) -> raw portrait (rx,ry) for NVT_ROT_LANDSCAPE_CW */
            auto sendPenStep = [&](uint16_t dx, uint16_t dy, uint16_t press, bool inr) {
                nvt_stylus_t st;
                memset(&st, 0, sizeof(st));
                st.present    = 1u;
                st.format_id  = inr ? 0x01u : 0xFFu;
                st.in_range   = inr ? 1u : 0u;
                st.tip_switch = (inr && press > 0u) ? 1u : 0u;
                st.distance   = (inr && press == 0u) ? 1u : 0u;
                st.pressure   = inr ? press : 0u;
                st.tilt_x     = static_cast<int8_t>(ptx);
                st.tilt_y     = static_cast<int8_t>(pty);
                st.raw_x      = static_cast<uint16_t>(18399u - (uint32_t)dy * 10u);
                st.raw_y      = static_cast<uint16_t>((uint32_t)dx * 10u);
                st.disp_x     = dx;
                st.disp_y     = dy;
                bool ir = false;
                IOReturn src = tb375fc_stylus_hid_send(&st, NVT_ROT_LANDSCAPE_CW, &ir);
                if (src == kIOReturnSuccess) ++stylus_sent_counter;
                else ++stylus_err_counter;
            };
            /* 1. Hover in */
            sendPenStep(px0, py0, 0u, true);
            IOSleep(20);
            /* 2. Pressure-ramped stroke (16 steps) */
            const uint32_t steps = (px0 == px1 && py0 == py1) ? 4u : 16u;
            for (uint32_t k = 0; k <= steps; ++k) {
                uint16_t cx = static_cast<uint16_t>((int32_t)px0 + ((int32_t)px1 - (int32_t)px0) * (int32_t)k / (int32_t)steps);
                uint16_t cy = static_cast<uint16_t>((int32_t)py0 + ((int32_t)py1 - (int32_t)py0) * (int32_t)k / (int32_t)steps);
                uint16_t cp = static_cast<uint16_t>((uint32_t)pp * (4u + (k <= steps / 2u ? k : (steps - k))) / (4u + steps / 2u));
                if (cp == 0u) cp = 1u;
                sendPenStep(cx, cy, cp, true);
                IOSleep(12);
            }
            /* 3. Tip up (hover) -> Out of range */
            sendPenStep(px1, py1, 0u, true);
            IOSleep(20);
            (void)tb375fc_stylus_hid_release();
            stylus_in_range = false;
            stylus_tip_down = false;
            stylus_last_active_ms = now_uptime_ms();
        }
        if (hid_ok && __atomic_exchange_n(&gSynthPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
            uint16_t sx0 = gSynthReq.x0, sy0 = gSynthReq.y0;
            uint16_t sx1 = gSynthReq.x1, sy1 = gSynthReq.y1;
            uint16_t sms = gSynthReq.ms;
            if (sx0 > 2943u) sx0 = 2943u;
            if (sy0 > 1839u) sy0 = 1839u;
            if (sx1 > 2943u) sx1 = 2943u;
            if (sy1 > 1839u) sy1 = 1839u;
            if (sms < 20u) sms = 20u;
            if (sms > 2000u) sms = 2000u;
            uint32_t steps = (sx0 == sx1 && sy0 == sy1) ? 2u : 16u;
            uint32_t dt_ms = sms / steps;
            if (dt_ms < 8u) dt_ms = 8u;
            IOLog("Tb375fcTouch[synth]: (%u,%u)->(%u,%u) %ums steps=%u\n",
                  (unsigned)sx0, (unsigned)sy0, (unsigned)sx1, (unsigned)sy1,
                  (unsigned)sms, (unsigned)steps);
            tb375fc_mali_note_ui_activity();
            for (uint32_t k = 0; k <= steps; ++k) {
                nvt_frame_t sf;
                memset(&sf, 0, sizeof(sf));
                sf.checksum_ok = 1u;
                sf.contact_count = 1u;
                sf.contacts[0].active = 1u;
                sf.contacts[0].slot_id = 0u;
                sf.contacts[0].disp_x = static_cast<uint16_t>(
                    (int32_t)sx0 + ((int32_t)sx1 - (int32_t)sx0) * (int32_t)k / (int32_t)steps);
                sf.contacts[0].disp_y = static_cast<uint16_t>(
                    (int32_t)sy0 + ((int32_t)sy1 - (int32_t)sy0) * (int32_t)k / (int32_t)steps);
                uint16_t sm = 0;
                IOReturn hrc = tb375fc_touch_hid_send_frame(&sf, &sm);
                if (hrc == kIOReturnSuccess) ++hid_sent_counter;
                else ++hid_err_counter;
                IOSleep(dt_ms);
            }
            (void)tb375fc_touch_hid_release_all();
            active_mask = 0u;
        }
        bool eint_latched = false;
        if (eint_ok) {
            uint32_t sta = mmio_read32(nullptr, gEintN.va, MTK_EINT_STA);
            if ((sta & MT6897_EINT9_BIT) != 0u) {
                eint_latched = true;
                mmio_write32(nullptr, gEintN.va, MTK_EINT_ACK, MT6897_EINT9_BIT);
                ++eint_hit_counter;
            }
        }
        int irq = mt6897_tp_read_irq(&gSpi);
        uint64_t loop_ms = now_uptime_ms();

        /* Watch IORegistry until AppleUserHIDEventService matches IOHIDInterface (after driverkitd activates). */
        if (hid_ok && (!event_svc_seen || (stylus_ok && !stylus_esvc_seen)) && tree_checks < 100u && loop_ms >= next_tree_ms) {
            ++tree_checks;
            next_tree_ms = loop_ms + 3000u;
            if (!event_svc_seen) tb375fc_touch_hid_inspect_tree(&event_svc_seen);
            if (stylus_ok && !stylus_esvc_seen) tb375fc_stylus_hid_inspect_tree(&stylus_esvc_seen);
        }
        if (loop_ms >= next_stat_ms) {
            ++stat_prints;
            next_stat_ms = loop_ms + ((stat_prints < 8u) ? 20000u : 60000u);
            IOLog("Tb375fcTouch[stat]: eint=%u spi=%u csum=%u hid_ok=%u hid_err=%u mask=0x%x esvc=%u | pen_hid=%u/%u pen_ir=%u pen_esvc=%u irq=%d\n",
                  eint_hit_counter, spi_read_counter, csum_err_counter,
                  hid_sent_counter, hid_err_counter, (unsigned)active_mask,
                  (unsigned)event_svc_seen, stylus_sent_counter, stylus_err_counter,
                  (unsigned)stylus_in_range, (unsigned)stylus_esvc_seen, irq);
        }

        const bool disp_off = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
        bool active = (active_mask != 0u) || stylus_in_range;
        bool active_watchdog = active && (loop_ms >= last_spi_ms) && ((loop_ms - last_spi_ms) >= 24u);
        /* Periodic idle ESD/health poll (2s screen ON, 15s screen OFF to maximize deep sleep residency!). */
        const uint64_t esd_interval_ms = 2000u;
        bool idle_esd_poll = !disp_off && !active && (loop_ms >= last_spi_ms) && ((loop_ms - last_spi_ms) >= esd_interval_ms);
        bool should_read = eint_latched || irq || (irq != last_irq) || active_watchdog || idle_esd_poll;
        if (should_read) {
            last_spi_ms = loop_ms;
            ++spi_read_counter;
            nvt_frame_t frame;
            int frc = nvt_read_frame(&bus, rot, &frame);
            if (frc == -74) {
                ++csum_err_counter;
                IODelay(200);
                frc = nvt_read_frame(&bus, rot, &frame);
                if (frc == -74) ++csum_err_counter;
            }
            if (frc == -74) {
                if (++csum_consec_fails >= 5u) {
                    IOLog("Tb375fcTouch: %u consecutive csum errors (-74) — auto-reloading NT36532 FW!\n",
                          csum_consec_fails);
                    csum_consec_fails = 0u;
                    if (hid_ok && active_mask != 0u) (void)tb375fc_touch_hid_release_all();
                    if (stylus_ok && stylus_in_range) (void)tb375fc_stylus_hid_release();
                    active_mask = 0u; stylus_in_range = false; stylus_tip_down = false;
                    int rdl = nvt_download_firmware(&bus, &cid, kNvtFwTm, kNvtFwTmLen, &fw_info);
                    IOLog("Tb375fcTouch: csum auto-reload rc=%d fw_ver=0x%02x PID=0x%04x\n",
                          rdl, (unsigned)fw_info.fw_ver, (unsigned)fw_info.pid);
                    if (rdl == 0) configureNvtLandscapeEdgeMode(&bus, "csum");
                    if (eint_ok) mmio_write32(nullptr, gEintN.va, MTK_EINT_ACK, MT6897_EINT9_BIT);
                }
            } else if (frc == 0) {
                csum_consec_fails = 0u;
            }
            if (frc == 0) {
                if (frame.esd_reset_req) {
                    bool confirmed_esd = true;
                    for (int retry = 0; retry < 2; ++retry) {
                        IOSleep(20);
                        nvt_frame_t vframe;
                        if (nvt_read_frame(&bus, rot, &vframe) != 0 || !vframe.esd_reset_req) {
                            confirmed_esd = false;
                            break;
                        }
                    }
                    if (confirmed_esd) {
                        uint8_t rst5[5] = {0};
                        uint8_t rst_state = 0;
                        if (nvt_read_bytes(&bus, NVT36532_EVENT_BUF_ADDR + NVT36532_RESET_STATE_OFF, rst5, 5u) == 0) {
                            rst_state = rst5[0];
                        }
                        IOLog("Tb375fcTouch: CONFIRMED ESD reset hdr=[%02x %02x %02x %02x %02x %02x] rst=0x%02x — reloading FW\n",
                              frame.raw_hdr[0], frame.raw_hdr[1], frame.raw_hdr[2],
                              frame.raw_hdr[3], frame.raw_hdr[4], frame.raw_hdr[5],
                              (unsigned)rst_state);
                        if (hid_ok && active_mask != 0u) {
                            (void)tb375fc_touch_hid_release_all();
                        }
                        if (stylus_ok && stylus_in_range) {
                            (void)tb375fc_stylus_hid_release();
                        }
                        active_mask = 0u;
                        stylus_in_range = false;
                        stylus_tip_down = false;
                        if (nvt_download_firmware(&bus, &cid, kNvtFwTm, kNvtFwTmLen, &fw_info) == 0) {
                            configureNvtLandscapeEdgeMode(&bus, "esd");
                        }
                        if (eint_ok) mmio_write32(nullptr, gEintN.va, MTK_EINT_ACK, MT6897_EINT9_BIT);
                    } else if (++transient_esd_logs <= 8u) {
                        IOLog("Tb375fcTouch: ignored transient esd hdr=[%02x %02x %02x %02x %02x %02x]\n",
                              frame.raw_hdr[0], frame.raw_hdr[1], frame.raw_hdr[2],
                              frame.raw_hdr[3], frame.raw_hdr[4], frame.raw_hdr[5]);
                    }
                } else if (frame.checksum_ok) {
                    /* Stock nvt_check_stylus_state (nt36532.ko 0x1d10): hdr[0]>>3 == 0x1E && hdr[1] == 0x05 */
                    if ((frame.raw_hdr[0] >> 3) == 0x1Eu && frame.raw_hdr[1] == 0x05u) {
                        const uint32_t st_n = ++stylus_state_pkt_logs;
                        if (st_n <= 24u || (st_n % 128u) == 0u) {
                            IOLog("Tb375fcStylus[state #%u]: sub=%u hdr=[%02x %02x %02x %02x %02x %02x]\n",
                                  st_n, (unsigned)frame.raw_hdr[2],
                                  frame.raw_hdr[0], frame.raw_hdr[1], frame.raw_hdr[2],
                                  frame.raw_hdr[3], frame.raw_hdr[4], frame.raw_hdr[5]);
                        }
                    }
                    /* Run 33e/33f: NT36532 Active Stylus (payload[65..78]) -> Native Apple Pencil Pro (UITouchTypePencil) */
                    if (frame.stylus.format_id == 0xF0u) {
                        const bool mac_changed = !stylus_mac_logged ||
                            memcmp(last_pen_mac, frame.stylus.raw_pen + 1u, 6u) != 0;
                        if (mac_changed) {
                            stylus_mac_logged = true;
                            memcpy(last_pen_mac, frame.stylus.raw_pen + 1u, 6u);
                            IOLog("Tb375fcStylus: pen MAC=%02x:%02x:%02x:%02x:%02x:%02x\n",
                                  last_pen_mac[0], last_pen_mac[1], last_pen_mac[2],
                                  last_pen_mac[3], last_pen_mac[4], last_pen_mac[5]);
                        }
                    } else if (frame.stylus.format_id == 0xF1u && !stylus_id_logged) {
                        stylus_id_logged = true;
                        IOLog("Tb375fcStylus: pen ID=[%02x %02x %02x %02x %02x %02x %02x %02x]\n",
                              frame.stylus.raw_pen[1], frame.stylus.raw_pen[2], frame.stylus.raw_pen[3],
                              frame.stylus.raw_pen[4], frame.stylus.raw_pen[5], frame.stylus.raw_pen[6],
                              frame.stylus.raw_pen[7], frame.stylus.raw_pen[8]);
                    }
                    if (!frame.stylus.present && frame.contact_count == 0u && eint_latched && active_mask == 0u) {
                        /* Diagnostic: log raw SPI bytes whenever hardware EINT9 fires with 0 fingers and no decoded stylus! */
                        const uint32_t rc_n = ++stylus_raw_eint_logs;
                        if (rc_n <= 32u || (rc_n % 64u) == 0u) {
                            IOLog("Tb375fcStylus[raw-eint #%u]: hdr=[%02x %02x %02x %02x %02x %02x] "
                                  "pen[65..78]=[%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x]\n",
                                  rc_n,
                                  frame.raw_hdr[0], frame.raw_hdr[1], frame.raw_hdr[2],
                                  frame.raw_hdr[3], frame.raw_hdr[4], frame.raw_hdr[5],
                                  frame.stylus.raw_pen[0], frame.stylus.raw_pen[1], frame.stylus.raw_pen[2],
                                  frame.stylus.raw_pen[3], frame.stylus.raw_pen[4], frame.stylus.raw_pen[5],
                                  frame.stylus.raw_pen[6], frame.stylus.raw_pen[7], frame.stylus.raw_pen[8],
                                  frame.stylus.raw_pen[9], frame.stylus.raw_pen[10], frame.stylus.raw_pen[11],
                                  frame.stylus.raw_pen[12], frame.stylus.raw_pen[13]);
                        }
                    } else if (frame.stylus.present) {
                        bool prev_ir = stylus_in_range;
                        bool prev_tip = stylus_tip_down;
                        bool new_ir = (frame.stylus.in_range != 0u);
                        bool new_tip = new_ir && (frame.stylus.tip_switch != 0u || frame.stylus.pressure > 0u);
                        if (stylus_ok) {
                            IOReturn src = tb375fc_stylus_hid_send(&frame.stylus, rot, &new_ir);
                            if (new_ir || prev_ir) {
                                if (src == kIOReturnSuccess) ++stylus_sent_counter;
                                else ++stylus_err_counter;
                            }
                            /* Hardware NT36532 barrel buttons -> Apple Pencil Pro Squeeze & Double-Tap! */
                            const uint8_t b1 = new_ir ? frame.stylus.btn1 : 0u;
                            const uint8_t b2 = new_ir ? frame.stylus.btn2 : 0u;
                            if (b2 && !prev_pen_btn2 && !pen_squeeze_active) {
                                pen_squeeze_active = tb375fc_stylus_dispatch_gesture(5u, 0u, 1u);
                                pen_squeeze_deadline_ms = loop_ms + 5000u;
                            } else if (!b2 && prev_pen_btn2 && pen_squeeze_active && !b1) {
                                (void)tb375fc_stylus_dispatch_gesture(5u, 0u, new_ir ? 4u : 8u);
                                pen_squeeze_active = false;
                            }
                            if (b1 && !prev_pen_btn1) {
                                pen_btn1_down_ms = loop_ms;
                            } else if (b1 && prev_pen_btn1 && !pen_squeeze_active &&
                                       pen_btn1_down_ms != 0ULL && (loop_ms - pen_btn1_down_ms) >= 250u) {
                                pen_squeeze_active = tb375fc_stylus_dispatch_gesture(5u, 0u, 1u);
                                pen_squeeze_deadline_ms = loop_ms + 5000u;
                            } else if (!b1 && prev_pen_btn1) {
                                if (pen_squeeze_active && !b2) {
                                    (void)tb375fc_stylus_dispatch_gesture(5u, 0u, new_ir ? 4u : 8u);
                                    pen_squeeze_active = false;
                                } else if (!pen_squeeze_active && pen_btn1_down_ms != 0ULL &&
                                           (loop_ms - pen_btn1_down_ms) < 250u) {
                                    (void)tb375fc_stylus_dispatch_gesture(0u, 2u, 4u);
                                }
                                pen_btn1_down_ms = 0ULL;
                            }
                            if (pen_squeeze_active && (!new_ir || loop_ms >= pen_squeeze_deadline_ms)) {
                                (void)tb375fc_stylus_dispatch_gesture(5u, 0u, 8u);
                                pen_squeeze_active = false;
                            }
                            prev_pen_btn1 = b1;
                            prev_pen_btn2 = b2;
                        }
                        stylus_in_range = new_ir;
                        stylus_tip_down = new_tip;
                        if (new_ir || prev_ir) {
                            stylus_last_active_ms = loop_ms;
                            static uint64_t last_pen_dvfs_ms = 0;
                            if (!prev_ir || (loop_ms >= last_pen_dvfs_ms + 40u)) {
                                last_pen_dvfs_ms = loop_ms;
                                tb375fc_mali_note_ui_activity();
                            }
                        }
                        if (gTouchLog && ((prev_ir != new_ir) || (prev_tip != new_tip))) {
                            if (++stylus_state_log <= 80u) {
                                const char *ev = (!prev_ir && new_ir) ? "HOVER_IN"
                                               : (prev_ir && !new_ir) ? "OUT_OF_RANGE"
                                               : (!prev_tip && new_tip) ? "TIP_DOWN" : "TIP_UP";
                                IOLog("Tb375fcStylus: %s disp=(%u,%u) raw=(%u,%u) p=%u tilt=(%d,%d) d=%u btn=%u/%u bat=%u hid=%u\n",
                                      ev, frame.stylus.disp_x, frame.stylus.disp_y,
                                      frame.stylus.raw_x, frame.stylus.raw_y, frame.stylus.pressure,
                                      (int)frame.stylus.tilt_x, (int)frame.stylus.tilt_y,
                                      frame.stylus.distance, (unsigned)frame.stylus.btn1, (unsigned)frame.stylus.btn2,
                                      (unsigned)frame.stylus.battery, stylus_sent_counter);
                            }
                        } else if (gTouchLog && new_ir && ((stylus_move_log++ % 32u) == 0u)) {
                            IOLog("Tb375fcStylus: MOVE disp=(%u,%u) p=%u tilt=(%d,%d) btn=%u/%u\n",
                                  frame.stylus.disp_x, frame.stylus.disp_y, frame.stylus.pressure,
                                  (int)frame.stylus.tilt_x, (int)frame.stylus.tilt_y,
                                  (unsigned)frame.stylus.btn1, (unsigned)frame.stylus.btn2);
                        }
                    }

                    /* Hardware Palm Rejection: suppress stray finger touches while stylus is in range or within 250ms. */
                    const bool palm_reject = stylus_in_range ||
                                             (stylus_last_active_ms != 0ULL && loop_ms < stylus_last_active_ms + 250u);
                    if (palm_reject) {
                        if (hid_ok && active_mask != 0u) {
                            (void)tb375fc_touch_hid_release_all();
                        }
                        active_mask = 0u;
                    } else {
                        uint16_t prev_mask = active_mask;
                        uint16_t new_mask = 0;
                        if (hid_ok) {
                            IOReturn hrc = tb375fc_touch_hid_send_frame(&frame, &new_mask);
                            if (new_mask != 0u || prev_mask != 0u) {
                                if (hrc == kIOReturnSuccess) ++hid_sent_counter;
                                else ++hid_err_counter;
                            }
                        } else {
                            for (uint32_t i = 0; i < frame.contact_count && i < NVT_MAX_SLOTS; ++i) {
                                if (frame.contacts[i].active && frame.contacts[i].slot_id < NVT_MAX_SLOTS) {
                                    new_mask |= static_cast<uint16_t>(1u << frame.contacts[i].slot_id);
                                }
                            }
                        }
                        active_mask = new_mask;
                        if (new_mask != 0u || prev_mask != 0u) {
                            static uint64_t last_dvfs_ms = 0;
                            if (prev_mask == 0u || (loop_ms >= last_dvfs_ms + 40u)) {
                                last_dvfs_ms = loop_ms;
                                tb375fc_mali_note_ui_activity();
                            }
                        }

                        if (gTouchLog && ((prev_mask == 0u && new_mask != 0u) || (prev_mask != 0u && new_mask == 0u))) {
                            if (++tap_log_counter <= 60u) {
                                uint16_t dx = frame.contact_count ? frame.contacts[0].disp_x : 0u;
                                uint16_t dy = frame.contact_count ? frame.contacts[0].disp_y : 0u;
                                IOLog("Tb375fcTouch: %s n=%u disp=(%u,%u) mask=0x%x->0x%x hid=%u\n",
                                      (prev_mask == 0u) ? "DOWN" : "UP",
                                      (unsigned)frame.contact_count, dx, dy,
                                      (unsigned)prev_mask, (unsigned)new_mask, hid_sent_counter);
                            }
                        } else if (gTouchLog && frame.contact_count > 0u && ((move_log_counter++ % 24u) == 0u)) {
                            IOLog("Tb375fcTouch: MOVE n=%u [0] id=%u raw=(%u,%u) disp=(%u,%u) mask=0x%x\n",
                                  (unsigned)frame.contact_count, (unsigned)(frame.contacts[0].slot_id + 1u),
                                  frame.contacts[0].raw_x, frame.contacts[0].raw_y,
                                  frame.contacts[0].disp_x, frame.contacts[0].disp_y,
                                  (unsigned)new_mask);
                        }
                    }
                }
            }
        }
        last_irq = irq;
        /* Adaptive polling (EINT9 HW edge latch guarantees zero missed touches):
         *   Active finger or stylus -> 1ms (full 240Hz responsiveness)
         *   Screen ON, idle         -> 6ms (6x fewer wakeups, enables PSCI deep idle!)
         *   Screen OFF, idle        -> 50ms (50x fewer wakeups during lock/sleep!) */
        if (active_mask != 0u || stylus_in_range || irq) {
            touchSleepCriticalUs(1000u); /* v20al: exact 1.0ms non-coalesced active touch */
        } else if (disp_off) {
            IOSleep(150u); /* v20as: relax screen-off poll 50ms -> 150ms */
        } else {
            touchSleepCriticalUs(2500u); /* v20al: 2.5ms non-coalesced idle (vs 7-10ms coalesced IOSleep(6)) */
        }
    }
}

static void touchWorkerThread(void *, wait_result_t) {
    touchWorkerBody();
    IOLog("Tb375fcTouch: worker exiting cleanly (stage=%u)\n", gTouchStage);
    (void)thread_terminate(current_thread());
}

}  // namespace

extern "C" void tb375fc_touch_probe(void);
extern "C" void tb375fc_touch_probe(void) {
    static bool started = false;
    if (started) return;
    started = true;

    uint32_t stage = 0;
    if (!PE_parse_boot_argn("touch", &stage, sizeof(stage)) || stage == 0u) {
        return; /* Strictly OFF unless boot-arg touch=1..4 is passed */
    }
    gTouchStage = stage;
    (void)PE_parse_boot_argn("touch-rot", &gTouchRot, sizeof(gTouchRot));
    (void)PE_parse_boot_argn("touch-log", &gTouchLog, sizeof(gTouchLog));
    gSpi.manual_cs      = 1u;
    gSpi.use_26m_parent = 1u;
    uint32_t mcs = 1, c26 = 1;
    if (PE_parse_boot_argn("touch-manual-cs", &mcs, sizeof(mcs))) gSpi.manual_cs = (uint8_t)(mcs != 0u);
    if (PE_parse_boot_argn("touch-26m", &c26, sizeof(c26))) gSpi.use_26m_parent = (uint8_t)(c26 != 0u);

    thread_t th = THREAD_NULL;
    if (kernel_thread_start(touchWorkerThread, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
        thread_deallocate(th);
    }
}

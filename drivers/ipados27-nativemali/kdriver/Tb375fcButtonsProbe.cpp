/* SPDX-License-Identifier: MIT */
/*
 * TB375FC iPadOS 27.0.1 (24A446) Physical Hardware Buttons Driver
 *
 * Factory-verified from TB375FC live-fdt.dts + stock vendor_boot_a modules
 * (spmi-mtk-pmif.ko, mtk-pmic-keys.ko, mtk-kpd.ko, mtk-spmi-pmic.ko):
 *   1. Power / Hold (KEY_POWER=0x74 -> Consumer 0x30, report bit 1 = 0x02):
 *        MT6363 PMIC (SPMI sid=4 via MT6897 PMIF@0x1cc04000 AP SWINF_2)
 *        MT6363_TOPSTATUS (reg 0x001E) bit 1 (0x02), ACTIVE-LOW (0=pressed, 1=released)
 *        (Hardware mirror fallback: KPD@0x1c00e000 KP_MEM1 bit 8 = 0x0100)
 *   2. Volume Up (KEY_VOLUMEUP=0x73 -> Consumer 0xE9, report bit 2 = 0x04):
 *        MT6363 PMIC homekey: MT6363_TOPSTATUS (reg 0x001E) bit 3 (0x08), ACTIVE-LOW
 *        (Hardware mirror fallback: KPD@0x1c00e000 KP_MEM2 bit 1 = 0x0002)
 *   3. Volume Down (KEY_VOLUMEDOWN=0x72 -> Consumer 0xEA, report bit 3 = 0x08):
 *        MT6897 KPD@0x1c00e000 KP_MEM1 (+0x04) bit 0 (0x0001), ACTIVE-LOW
 *
 * Enable via boot-args:
 *   buttons=1          : enable hardware buttons driver (default OFF)
 *   buttons-log=0/1    : log button press/release & raw register transitions (default 1)
 *   buttons-poll-ms=N  : poll interval in ms (default 15, clamped 5..100)
 *   rotation-hid=1     : publish a virtual orientation sensor; hold both volume keys to rotate
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern void _GLOBAL__sub_I_Tb375fcButtonsHid_cpp(void) asm("__GLOBAL__sub_I_Tb375fcButtonsHid.cpp");
extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));
extern void tb375fc_backlight_display_power(bool on) __attribute__((weak));
extern void tb375fc_display_kick_vsync(void) __attribute__((weak));
extern IOService *tb375fc_buttons_hid_allocate(void);
extern void       tb375fc_buttons_hid_online(IOService *device, bool rotation);
extern IOReturn   tb375fc_buttons_hid_send_mask(uint8_t mask);
extern IOReturn   tb375fc_rotation_hid_send(bool landscape);
extern bool       tb375fc_buttons_hid_inspect_tree(bool rotation);
}

namespace {

/* Hardware base addresses from TB375FC live-fdt.dts */
static constexpr uint64_t MT6897_PMIF_PHYS = 0x1CC04000ULL;
static constexpr uint64_t MT6897_PMIF_SIZE = 0x1000ULL;
static constexpr uint64_t MT6897_KPD_PHYS  = 0x1C00E000ULL;
static constexpr uint64_t MT6897_KPD_SIZE  = 0x1000ULL;

/* MT6897 PMIF AP SWINF_2 (soc_chan = 2, verified from spmi-mtk-pmif.ko mt6xxx_regs) */
static constexpr uint32_t PMIF_INIT_DONE        = 0x0000u;
static constexpr uint32_t PMIF_SWINF_2_ACC      = 0x0880u;
static constexpr uint32_t PMIF_SWINF_2_RDATA    = 0x0894u;
static constexpr uint32_t PMIF_SWINF_2_VLD_CLR  = 0x08A4u;
static constexpr uint32_t PMIF_SWINF_2_STA      = 0x08A8u;
static constexpr uint32_t PMIF_FSM_MASK         = 0x000Eu;
static constexpr uint32_t PMIF_FSM_IDLE         = 0x0000u;
static constexpr uint32_t PMIF_FSM_WFVLDCLR     = 0x000Cu; /* (6 << 1) */
static constexpr uint32_t PMIF_CMD_EXT_REG_LONG = 0x3u;

/* MT6363 PMIC (SPMI Slave ID = 4) */
static constexpr uint8_t  MT6363_SID            = 4u;
static constexpr uint16_t MT6363_REG_HWCID      = 0x0009u;
static constexpr uint16_t MT6363_REG_SWCID      = 0x000Bu;
static constexpr uint16_t MT6363_REG_TOPSTATUS  = 0x001Eu;
static constexpr uint8_t  MT6363_PWRKEY_DEB_BIT = (1u << 1); /* 0x02, active-low */
static constexpr uint8_t  MT6363_HOMEKEY_DEB_BIT= (1u << 3); /* 0x08, active-low */

/* MT6897 Keypad Controller (kp@1c00e000, verified from mtk-kpd.ko) */
static constexpr uint32_t KP_STA                = 0x0000u;
static constexpr uint32_t KP_MEM1               = 0x0004u;
static constexpr uint32_t KP_MEM2               = 0x0008u;
static constexpr uint32_t KP_DEBOUNCE           = 0x0018u;
static constexpr uint32_t KP_SEL                = 0x0020u;
static constexpr uint32_t KP_EN                 = 0x0024u;
static constexpr uint16_t KP_MEM1_VOLDOWN_BIT   = (1u << 0); /* key 0 = 0x72, active-low */
static constexpr uint16_t KP_MEM1_PWRKEY_BIT    = (1u << 8); /* hw-pwrkey 0x08 mirror */
static constexpr uint16_t KP_MEM2_VOLUP_BIT     = (1u << 1); /* hw-rstkey 0x11 mirror */

/* Consumer HID Report 1 bitmask */
static constexpr uint8_t BTN_MASK_POWER         = (1u << 1); /* 0x02 -> Consumer 0x30 */
static constexpr uint8_t BTN_MASK_VOLUP         = (1u << 2); /* 0x04 -> Consumer 0xE9 */
static constexpr uint8_t BTN_MASK_VOLDOWN       = (1u << 3); /* 0x08 -> Consumer 0xEA */

struct MappedRegion {
    IOMemoryDescriptor *desc;
    IOMemoryMap        *map;
    uintptr_t           va;
};

static MappedRegion gPmif = {};
static MappedRegion gKpd  = {};
static uint32_t gButtonsLog    = 1u;
static uint32_t gButtonsPollMs = 15u;
static volatile uint32_t gButtonsPwrKeyReq = 0u;

extern "C" void tb375fc_buttons_request_pwrkey(void);
extern "C" void tb375fc_buttons_request_pwrkey(void) {
    __atomic_store_n(&gButtonsPwrKeyReq, 1u, __ATOMIC_RELEASE);
}
static uint32_t gRotationEnabled = 1u; /* v20i: default ON (Vol+ + Vol- 650ms rotates; override rotation-hid=0) */
static volatile uint32_t gDesiredOrient = 3u; /* 3=LandscapeLeft, 1=Portrait */
static volatile uint32_t gOrientSeq = 0u;
extern "C" uint32_t tb375fc_get_orient_state(void) {
    uint32_t seq = __atomic_load_n(&gOrientSeq, __ATOMIC_ACQUIRE);
    uint32_t ori = __atomic_load_n(&gDesiredOrient, __ATOMIC_ACQUIRE);
    return ((seq & 0xFFFFFFu) << 8) | (ori & 0xFFu);
}
static uint32_t gRotationToggle;

static bool mapMmio(uint64_t phys, uint64_t size, MappedRegion *out) {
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

static inline uint32_t r32(uintptr_t base, uint32_t off) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void w32(uintptr_t base, uint32_t off, uint32_t val) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb st" ::: "memory");
}

static inline uint16_t r16(uintptr_t base, uint32_t off) {
    uint16_t v = *reinterpret_cast<volatile uint16_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void w16(uintptr_t base, uint32_t off, uint16_t val) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint16_t *>(base + off) = val;
    __asm__ volatile("dsb st" ::: "memory");
}

/* Shared atomic spinlock guarding MT6897 PMIF-M SWINF_2 (0x1CC04000) across
 * Tb375fcButtons and Tb375fcConnSys so concurrent SPMI accesses can never
 * corrupt MT6363_TOPSTATUS reads (which caused spurious Power+VolUp glitches). */
static volatile uint32_t gSpmiSwInf2Lock = 0u;

extern "C" void tb375fc_spmi_lock(void) {
    while (__atomic_exchange_n(&gSpmiSwInf2Lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        IODelay(1);
    }
}

extern "C" void tb375fc_spmi_unlock(void) {
    __atomic_store_n(&gSpmiSwInf2Lock, 0u, __ATOMIC_RELEASE);
}

struct ButtonsSpmiGuard {
    ButtonsSpmiGuard() { tb375fc_spmi_lock(); }
    ~ButtonsSpmiGuard() { tb375fc_spmi_unlock(); }
};

/* Read 1 byte from MT6363 via MT6897 PMIF SWINF_2 (read-only SPMI EXT_REG_LONG). */
static int pmifRead8(uint8_t sid, uint16_t reg16, uint8_t *outVal) {
    if (!gPmif.va || !outVal) return -1;
    ButtonsSpmiGuard guard;

    /* Clear any stale WFVLDCLR left by bootloader. */
    if ((r32(gPmif.va, PMIF_SWINF_2_STA) & PMIF_FSM_MASK) == PMIF_FSM_WFVLDCLR) {
        w32(gPmif.va, PMIF_SWINF_2_VLD_CLR, 1u);
    }

    uint32_t sta = 0;
    bool idle = false;
    for (uint32_t i = 0; i < 2000u; ++i) {
        sta = r32(gPmif.va, PMIF_SWINF_2_STA);
        if ((sta & PMIF_FSM_MASK) == PMIF_FSM_IDLE) {
            idle = true;
            break;
        }
        IODelay(1);
    }
    if (!idle) return -2;

    uint32_t cmd = (PMIF_CMD_EXT_REG_LONG << 30)
                 | ((uint32_t)(sid & 0xFu) << 24)
                 | (0u << 16) /* byte_cnt = len - 1 = 0 -> 1 byte */
                 | (uint32_t)reg16;
    w32(gPmif.va, PMIF_SWINF_2_ACC, cmd);

    bool valid = false;
    for (uint32_t i = 0; i < 2000u; ++i) {
        sta = r32(gPmif.va, PMIF_SWINF_2_STA);
        if ((sta & PMIF_FSM_MASK) == PMIF_FSM_WFVLDCLR) {
            valid = true;
            break;
        }
        IODelay(1);
    }
    if (!valid) return -3;

    uint32_t rdata = r32(gPmif.va, PMIF_SWINF_2_RDATA);
    w32(gPmif.va, PMIF_SWINF_2_VLD_CLR, 1u);
    *outVal = (uint8_t)(rdata & 0xFFu);
    return 0;
}

static bool registerButtonsClass(void) {
    OSReturn kr = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    IOLog("Tb375fcButtons: kext load IOHIDFamily=0x%x\n", kr);
    if (kr != kOSReturnSuccess) return false;

    const OSSymbol *psym = OSSymbol::withCStringNoCopy("IOHIDDevice");
    const OSMetaClass *parent = psym ? OSMetaClass::getMetaClassWithName(psym) : nullptr;
    if (psym) psym->release();
    if (!parent || parent->getClassSize() != 0xd0) {
        IOLog("Tb375fcButtons: parent IOHIDDevice missing or size=0x%x != 0xd0\n",
              parent ? parent->getClassSize() : 0u);
        return false;
    }

    void *handle = nullptr;
    for (uint32_t tries = 0; tries < 20u && !handle; ++tries) {
        handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) IOSleep(100);
    }
    if (!handle) {
        IOLog("Tb375fcButtons: OSMetaClass::preModLoad failed\n");
        return false;
    }
    _GLOBAL__sub_I_Tb375fcButtonsHid_cpp();
    OSReturn post_kr = OSMetaClass::postModLoad(handle);
    IOLog("Tb375fcButtons: postModLoad(Tb375fcButtonsHid)=0x%x\n", post_kr);
    return post_kr == kOSReturnSuccess;
}

static bool publishHidDevice(bool rotation) {
    IOService *root = IOService::getPlatform();
    if (!root) return false;

    IOService *hid = tb375fc_buttons_hid_allocate();
    if (!hid) return false;

    OSDictionary *props = OSDictionary::withCapacity(4);
    if (!props || (rotation && !props->setObject("Tb375fcRotation", kOSBooleanTrue)) || !hid->init(props)) {
        if (props) props->release();
        hid->release();
        return false;
    }
    props->release();
    hid->setName(rotation ? "Tb375fcRotationHid" : "Tb375fcButtonsHid");
    const char *logName = rotation ? "Tb375fcRotation" : "Tb375fcButtons";

    bool attached = hid->attach(root);
    bool started  = attached && hid->start(root);
    if (started) {
        hid->registerService();
        tb375fc_buttons_hid_online(hid, rotation);
        IOLog("%s: PUBLISHED (Built-In %s)\n", logName,
              rotation ? "Sensor 0x20/0x8a Device Orientation" : "Consumer 0x0c/0x01 Power+VolUp+VolDown");
        return true;
    }
    IOLog("%s: HID attach=%d start=%d FAILED\n", logName, attached, started);
    if (attached) hid->detach(root);
    hid->release();
    return false;
}

static void buttonsWorkerThread(void *, wait_result_t) {
    /* Let Tb375fcTouch load IOHIDFamily and finish SPI firmware download first to avoid kext-load races. */
    IOSleep(3500);
    IOLog("Tb375fcButtons: worker started (poll=%ums log=%u)\n", gButtonsPollMs, gButtonsLog);

    if (!registerButtonsClass() || !publishHidDevice(false)) {
        IOLog("Tb375fcButtons: HID publish failed, aborting worker\n");
        return;
    }
    const bool rotation_published = gRotationEnabled && publishHidDevice(true);

    bool pmif_mapped = mapMmio(MT6897_PMIF_PHYS, MT6897_PMIF_SIZE, &gPmif);
    bool kpd_mapped  = mapMmio(MT6897_KPD_PHYS,  MT6897_KPD_SIZE,  &gKpd);
    if (!pmif_mapped || !kpd_mapped) {
        IOLog("Tb375fcButtons: MMIO map pmif=%d kpd=%d\n", pmif_mapped, kpd_mapped);
    }

    /* Probe MT6897 PMIF + MT6363 PMIC */
    uint32_t pmif_init = pmif_mapped ? r32(gPmif.va, PMIF_INIT_DONE) : 0u;
    uint32_t pmif_sta  = pmif_mapped ? r32(gPmif.va, PMIF_SWINF_2_STA) : 0u;
    uint8_t swcid = 0, hwcid = 0, idle_top = 0;
    int sw_rc  = pmif_mapped ? pmifRead8(MT6363_SID, MT6363_REG_SWCID, &swcid) : -1;
    int hw_rc  = pmif_mapped ? pmifRead8(MT6363_SID, MT6363_REG_HWCID, &hwcid) : -1;
    int top_rc = pmif_mapped ? pmifRead8(MT6363_SID, MT6363_REG_TOPSTATUS, &idle_top) : -1;

    /* Probe MT6897 KPD and ensure KP_EN=1 if bootloader left it disabled */
    uint16_t kp_en = 0, kp_deb = 0, kp_sel = 0, kp_sta = 0, idle_kp1 = 0xFFFFu, idle_kp2 = 0xFFFFu;
    if (kpd_mapped) {
        kp_en  = r16(gKpd.va, KP_EN);
        kp_deb = r16(gKpd.va, KP_DEBOUNCE);
        kp_sel = r16(gKpd.va, KP_SEL);
        if ((kp_en & 1u) == 0u) {
            if (kp_deb == 0u) {
                w16(gKpd.va, KP_DEBOUNCE, 0x0400u);
                kp_deb = 0x0400u;
            }
            w16(gKpd.va, KP_EN, 1u);
            kp_en = r16(gKpd.va, KP_EN);
            IOSleep(10);
        }
        kp_sta   = r16(gKpd.va, KP_STA);
        idle_kp1 = r16(gKpd.va, KP_MEM1);
        idle_kp2 = r16(gKpd.va, KP_MEM2);
    }

    bool pmic_ok       = (top_rc == 0);
    bool pwr_pmic_ok   = pmic_ok && ((idle_top & MT6363_PWRKEY_DEB_BIT) != 0u);
    bool volu_pmic_ok  = pmic_ok && ((idle_top & MT6363_HOMEKEY_DEB_BIT) != 0u);
    bool vold_kpd_ok   = kpd_mapped && ((idle_kp1 & KP_MEM1_VOLDOWN_BIT) != 0u);
    bool pwr_kpd_fb_ok = kpd_mapped && ((idle_kp1 & KP_MEM1_PWRKEY_BIT) != 0u);
    bool volu_kpd_fb_ok= kpd_mapped && ((idle_kp2 & KP_MEM2_VOLUP_BIT) != 0u);

    IOLog("Tb375fcButtons: PMIF init=0x%x sta=0x%x swcid=0x%02x(rc=%d) hwcid=0x%02x(rc=%d) top=0x%02x(rc=%d)\n",
          pmif_init, pmif_sta, swcid, sw_rc, hwcid, hw_rc, idle_top, top_rc);
    if (pmif_mapped && pmic_ok) {
        uint8_t pm[20] = {};
        for (uint16_t r = 0; r < 20u; ++r) {
            (void)pmifRead8(MT6363_SID, (uint16_t)(0x000Cu + r), &pm[r]);
        }
        IOLog("Tb375fcButtons: MT6363[0c..1f]=%02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x\n",
              pm[0], pm[1], pm[2], pm[3], pm[4], pm[5], pm[6], pm[7],
              pm[8], pm[9], pm[10], pm[11], pm[12], pm[13], pm[14], pm[15],
              pm[16], pm[17], pm[18], pm[19]);
        uint8_t pm2[16] = {};
        for (uint16_t r = 0; r < 16u; ++r) {
            (void)pmifRead8(MT6363_SID, (uint16_t)(0x0020u + r), &pm2[r]);
        }
        IOLog("Tb375fcButtons: MT6363[20..2f]=%02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x\n",
              pm2[0], pm2[1], pm2[2], pm2[3], pm2[4], pm2[5], pm2[6], pm2[7],
              pm2[8], pm2[9], pm2[10], pm2[11], pm2[12], pm2[13], pm2[14], pm2[15]);
    }
    IOLog("Tb375fcButtons: KPD en=0x%x deb=0x%x sel=0x%x sta=0x%x mem1=0x%04x mem2=0x%04x | armed pwr=%u(fb=%u) vol+=%u(fb=%u) vol-=%u\n",
          kp_en, kp_deb, kp_sel, kp_sta, idle_kp1, idle_kp2,
          (unsigned)pwr_pmic_ok, (unsigned)pwr_kpd_fb_ok,
          (unsigned)volu_pmic_ok, (unsigned)volu_kpd_fb_ok,
          (unsigned)vold_kpd_ok);

    bool event_svc_found = false;
    bool rotation_svc_found = false;
    bool rotation_ready = false;
    bool landscape = true;
    bool suppress_volume = false;
    uint32_t chord_ticks = 0u;
    const uint8_t volume_mask = BTN_MASK_VOLUP | BTN_MASK_VOLDOWN;
    const uint32_t chord_hold_ticks = (650u + gButtonsPollMs - 1u) / gButtonsPollMs;
    uint32_t tree_ticks = 0;
    uint32_t tree_check_interval = (2000u / gButtonsPollMs);
    if (tree_check_interval == 0u) tree_check_interval = 1u;

    uint8_t  last_top  = idle_top;
    uint16_t last_kp1  = idle_kp1;
    uint16_t last_kp2  = idle_kp2;
    uint8_t  prev_mask = 0u;
    uint8_t  cand_mask = 0u;
    uint32_t cand_hits = 0u;
    uint32_t pmif_errs = 0u;

    for (;;) {
        const bool btn_disp_off = (&gTb375fcDisplayOff != nullptr &&
                                   __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
        if (__atomic_exchange_n(&gButtonsPwrKeyReq, 0u, __ATOMIC_ACQ_REL) != 0u) {
            IOLog("Tb375fcButtons[synth]: PWRKEY 80ms pulse (disp_off=%u)\n", (unsigned)btn_disp_off);
            if (btn_disp_off) {
                if (&tb375fc_backlight_display_power) tb375fc_backlight_display_power(true);
                if (&tb375fc_display_kick_vsync) tb375fc_display_kick_vsync();
            }
            (void)tb375fc_buttons_hid_send_mask(BTN_MASK_POWER);
            IOSleep(80);
            (void)tb375fc_buttons_hid_send_mask(prev_mask);
        }
        IOSleep((btn_disp_off && prev_mask == 0u && cand_mask == 0u) ? 30u : gButtonsPollMs);

        if (tree_ticks < (120000u / gButtonsPollMs)) {
            if ((tree_ticks % tree_check_interval) == 0u) {
                if (!event_svc_found) event_svc_found = tb375fc_buttons_hid_inspect_tree(false);
                if (rotation_published && !rotation_svc_found) {
                    rotation_svc_found = tb375fc_buttons_hid_inspect_tree(true);
                }
                if (rotation_svc_found && !rotation_ready) {
                    IOReturn rc = tb375fc_rotation_hid_send(landscape);
                    IOLog("Tb375fcRotation: initial orientation=landscape-left HID rc=0x%x\n", rc);
                    rotation_ready = rc == kIOReturnSuccess;
                }
            }
            tree_ticks++;
            if (rotation_published && !rotation_ready && tree_ticks == (120000u / gButtonsPollMs)) {
                IOLog("Tb375fcRotation: orientation service or initial report timed out\n");
            }
        }

        uint8_t top = last_top;
        if (pmic_ok) {
            uint8_t cur_top = 0;
            int rc = pmifRead8(MT6363_SID, MT6363_REG_TOPSTATUS, &cur_top);
            if (rc == 0) {
                top = cur_top;
            } else {
                pmif_errs++;
                if (pmif_errs <= 5u) {
                    IOLog("Tb375fcButtons: pmifRead8(TOPSTATUS) err=%d (#%u)\n", rc, pmif_errs);
                }
            }
        }
        uint16_t kp1 = kpd_mapped ? r16(gKpd.va, KP_MEM1) : 0xFFFFu;
        uint16_t kp2 = kpd_mapped ? r16(gKpd.va, KP_MEM2) : 0xFFFFu;

        /* Log any raw bit change (masking charger-detect bit 2 noise only if desired — log all for clarity). */
        if (gButtonsLog && (top != last_top || kp1 != last_kp1 || kp2 != last_kp2)) {
            IOLog("Tb375fcButtons[raw]: top=0x%02x->0x%02x kp1=0x%04x->0x%04x kp2=0x%04x->0x%04x\n",
                  last_top, top, last_kp1, kp1, last_kp2, kp2);
            last_top = top;
            last_kp1 = kp1;
            last_kp2 = kp2;
        } else {
            last_top = top;
            last_kp1 = kp1;
            last_kp2 = kp2;
        }

        uint8_t cur_mask = 0u;
        /* Ignore invalid all-zero TOPSTATUS read (bit 4 stays 1 even when Power+Vol+ are both held). */
        if (top != 0x00u) {
            if (pwr_pmic_ok) {
                if ((top & MT6363_PWRKEY_DEB_BIT) == 0u) cur_mask |= BTN_MASK_POWER;
            } else if (pwr_kpd_fb_ok) {
                if ((kp1 & KP_MEM1_PWRKEY_BIT) == 0u) cur_mask |= BTN_MASK_POWER;
            }

            if (volu_pmic_ok) {
                if ((top & MT6363_HOMEKEY_DEB_BIT) == 0u) cur_mask |= BTN_MASK_VOLUP;
            } else if (volu_kpd_fb_ok) {
                if ((kp2 & KP_MEM2_VOLUP_BIT) == 0u) cur_mask |= BTN_MASK_VOLUP;
            }
        }

        if (vold_kpd_ok) {
            if ((kp1 & KP_MEM1_VOLDOWN_BIT) == 0u) cur_mask |= BTN_MASK_VOLDOWN;
        }

        /* 2-sample glitch filter (15 ms): confirms transition against transient bus reads. */
        if (cur_mask == cand_mask) {
            if (cand_hits < 2u) cand_hits++;
        } else {
            cand_mask = cur_mask;
            cand_hits = 1u;
        }

        if (cand_hits < 2u) continue;

        uint8_t button_mask = cand_mask;
        if (gRotationEnabled) {
            const bool chord = cand_mask == volume_mask;
            const bool usb_toggle = __atomic_exchange_n(&gRotationToggle, 0u, __ATOMIC_RELAXED) != 0u;
            bool chord_toggle = false;
            if (chord && !suppress_volume) {
                chord_toggle = ++chord_ticks == chord_hold_ticks;
                suppress_volume = chord_toggle;
            } else if (!chord) {
                chord_ticks = 0u;
                if ((cand_mask & volume_mask) == 0u || (cand_mask & BTN_MASK_POWER) != 0u) {
                    suppress_volume = false;
                }
            }
            if (chord || suppress_volume) button_mask &= ~volume_mask;
            if (chord_toggle || usb_toggle) {
                const bool next_landscape = !landscape;
                landscape = next_landscape;
                const uint32_t next_ori = next_landscape ? 3u : 1u;
                __atomic_store_n(&gDesiredOrient, next_ori, __ATOMIC_RELEASE);
                const uint32_t seq = __atomic_add_fetch(&gOrientSeq, 1u, __ATOMIC_ACQ_REL);
                IOReturn rc = rotation_ready ? tb375fc_rotation_hid_send(next_landscape) : kIOReturnNotReady;
                IOLog("Tb375fcRotation: requested orientation=%s (orient=%u seq=%u) source=%s HID rc=0x%x\n",
                      next_landscape ? "landscape-left" : "portrait",
                      next_ori, seq, chord_toggle ? "volume" : "usb-cdc", rc);
            }
        }

        if (button_mask != prev_mask) {
            uint8_t old_mask = prev_mask;
            prev_mask = button_mask;
            if (btn_disp_off && ((prev_mask & BTN_MASK_POWER) != 0u) && ((old_mask & BTN_MASK_POWER) == 0u)) {
                IOLog("Tb375fcButtons: physical PWRKEY wake while disp_off=1 -> direct backlight+vsync wake\n");
                if (&tb375fc_backlight_display_power) tb375fc_backlight_display_power(true);
                if (&tb375fc_display_kick_vsync) tb375fc_display_kick_vsync();
            }
            IOReturn rc = tb375fc_buttons_hid_send_mask(prev_mask);
            if (gButtonsLog) {
                IOLog("Tb375fcButtons: HID mask=0x%x->0x%x (pwr=%u vol+=%u vol-=%u) rc=0x%x\n",
                      old_mask, prev_mask,
                      (unsigned)((prev_mask & BTN_MASK_POWER) != 0u),
                      (unsigned)((prev_mask & BTN_MASK_VOLUP) != 0u),
                      (unsigned)((prev_mask & BTN_MASK_VOLDOWN) != 0u),
                      (unsigned)rc);
            }
        }
    }
}

} // namespace

extern "C" void tb375fc_rotation_request_toggle(void) {
    __atomic_store_n(&gRotationToggle, 1u, __ATOMIC_RELAXED);
}

extern "C" void tb375fc_buttons_probe(void);
extern "C" void tb375fc_buttons_probe(void) {
    static bool started = false;
    if (started) return;
    started = true;

    uint32_t enabled = 0u;
    if (!PE_parse_boot_argn("buttons", &enabled, sizeof(enabled)) || enabled == 0u) {
        return; /* Strictly OFF unless boot-arg buttons=1 is passed */
    }
    (void)PE_parse_boot_argn("buttons-log", &gButtonsLog, sizeof(gButtonsLog));
    (void)PE_parse_boot_argn("rotation-hid", &gRotationEnabled, sizeof(gRotationEnabled));
    uint32_t poll_ms = 15u;
    if (PE_parse_boot_argn("buttons-poll-ms", &poll_ms, sizeof(poll_ms))) {
        if (poll_ms < 5u) poll_ms = 5u;
        if (poll_ms > 100u) poll_ms = 100u;
        gButtonsPollMs = poll_ms;
    }

    thread_t th = THREAD_NULL;
    if (kernel_thread_start(buttonsWorkerThread, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
        thread_deallocate(th);
    }
}

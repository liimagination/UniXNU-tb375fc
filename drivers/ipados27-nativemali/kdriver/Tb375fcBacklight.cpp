// SPDX-License-Identifier: MIT
// TB375FC (MT6897) Hardware Backlight Service impersonating AppleARMBacklight for iPadOS 27.0.1 (24A446).
// Drives MT6897 disp_pwm0@0x1100e000 directly:
//   - +0x00 DISP_PWM_EN   (bit 0: 1=enable, 0=disable -> true pitch-black LED OFF when duty==0!)
//   - +0x08 DISP_PWM_COMMIT (commit shadow when CON1 is at +0x14)
//   - +0x1c DISP_PWM_CON1 (bits [11:0]=period 0xfff=4095, bits [28:16]=duty 0..4095)
// Impersonates AppleARMBacklight via arm64e PAC-safe getMetaClass() (matching UniXNU-sheng) so
// CoreBrightness (backboardd) discovers it, starts libEDR, controls lock/wake blanking, and drives
// the Control Center brightness slider cleanly with zero wake flash.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

namespace {
constexpr uint64_t kDispPwm0Phys = 0x1100e000ULL;
constexpr uint64_t kDispPwm0Size = 0x1000ULL;
constexpr uint64_t kI2c13BlPhys  = 0x11cc3000ULL; // i2c_lcd_backlight@36
constexpr uint64_t kI2c3BlPhys   = 0x11f00000ULL; // i2c_lcd_second__backlight@36
constexpr uint8_t  kBlI2cSlave   = 0x36u;
constexpr uint32_t kMinNits = 2u;
constexpr uint32_t kMidNits = 140u;
constexpr uint32_t kMaxNits = 500u;
constexpr uint32_t kDefaultPeriod = 4095u;
constexpr uint32_t kDefaultDuty = 1433u; // ~35% initial brightness

static IOMemoryMap *gPwmMap = nullptr;
static volatile uint32_t *gPwmVa = nullptr;
static uint32_t gCon1Off = 0x1Cu;
static uint32_t gPeriod = kDefaultPeriod;
static volatile uint32_t gLastDuty = kDefaultDuty;
static uint32_t gLastNonZeroDuty = kDefaultDuty;
static uint64_t gZeroSetNs = 0ULL;
static uint64_t gWakeGuardUntilNs = 0ULL;
static uint32_t gReqCount = 0u;
static uint32_t gPropLogCount = 0u;
static IOLock *gPwmLock = nullptr;

extern "C" {
volatile uint32_t gTb375fcDisplayOff = 0u;
void tb375fc_mali_note_ui_activity(void);
void tb375fc_mali_note_display_power(bool on) __attribute__((weak));
void tb375fc_display_standby_notify(bool off) __attribute__((weak));
}
static uint32_t gBlI2cOffEn = 0u;
static uint32_t gBlI2cRegArg = 0xFFu;
static uint32_t gBlI2cMaskArg = 0x00u;
static IOLock *gBlI2cLock = nullptr;
struct BlI2cBusState {
    const char *tag;
    IOMemoryMap *map;
    volatile uint8_t *va;
    bool probedOk;
    uint8_t regs[32];
    uint8_t ctrlReg;
    uint8_t ctrlMask;
    uint8_t savedVal;
    bool isOff;
};
static BlI2cBusState gBlI2cBus[2] = {};

static inline uint64_t blNowNs(void) {
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

static inline uint32_t pwmRd(uint32_t off) {
    uint32_t v = gPwmVa[off / 4u];
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void pwmWr(uint32_t off, uint32_t val) {
    __asm__ volatile("dsb st" ::: "memory");
    gPwmVa[off / 4u] = val;
    __asm__ volatile("dsb st" ::: "memory");
}

// Read-only MT6897 I2C v2 polling probe (same register offsets proven in Tb375fcPower.cpp)
// to identify the dual @0x36 LCD backlight ICs (i2c13@0x11cc3000 & i2c3@0x11f00000) without mutating them.
static inline uint16_t i2cRd16(volatile uint8_t *base, uint32_t off) {
    uint16_t v = *reinterpret_cast<volatile uint16_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
static inline void i2cWr16(volatile uint8_t *base, uint32_t off, uint16_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint16_t *>(base + off) = v;
    __asm__ volatile("dsb st" ::: "memory");
}
static inline uint8_t i2cRd8(volatile uint8_t *base, uint32_t off) {
    uint8_t v = *(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
static inline void i2cWr8(volatile uint8_t *base, uint32_t off, uint8_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *(base + off) = v;
    __asm__ volatile("dsb st" ::: "memory");
}

static int mtkI2cReadReg(volatile uint8_t *base, uint8_t slave7, uint8_t reg, uint8_t *outVal) {
    if (!base || !outVal) return -3;
    i2cWr16(base, 0x08u, 0u);        // I2C_INTR_MASK
    i2cWr16(base, 0x0Cu, 0x01FFu);   // I2C_INTR_STAT clear
    i2cWr16(base, 0x38u, 0x0001u);   // I2C_FIFO_ADDR_CLR
    i2cWr16(base, 0x10u, 0x003Au);   // ACKERR_DET | CLK_EXT_EN | DIR_CHANGE | RS
    i2cWr16(base, 0x94u, (uint16_t)(slave7 << 1)); // I2C_SLAVE_ADDR1
    i2cWr16(base, 0x14u, 1u);        // I2C_TRANSFER_LEN
    i2cWr16(base, 0x44u, 1u);        // I2C_TRANSFER_LEN_AUX
    i2cWr16(base, 0x18u, 2u);        // I2C_TRANSAC_LEN
    i2cWr8(base, 0x00u, reg);        // I2C_DATA_PORT
    i2cWr16(base, 0x24u, 0x0001u);   // I2C_START
    for (int i = 0; i < 400; ++i) {
        uint16_t st = i2cRd16(base, 0x0Cu);
        if (st & 0x000Fu) {
            i2cWr16(base, 0x0Cu, 0x01FFu);
            if (st & 0x000Eu) return -1;
            *outVal = i2cRd8(base, 0x00u);
            return 0;
        }
        IODelay(10);
    }
    i2cWr16(base, 0x0Cu, 0x01FFu);
    return -2;
}

static int mtkI2cWriteReg(volatile uint8_t *base, uint8_t slave7, uint8_t reg, uint8_t val) {
    if (!base) return -3;
    i2cWr16(base, 0x08u, 0u);
    i2cWr16(base, 0x0Cu, 0x01FFu);
    i2cWr16(base, 0x38u, 0x0001u);
    i2cWr16(base, 0x10u, 0x0028u); // ACKERR_DET | CLK_EXT_EN
    i2cWr16(base, 0x94u, (uint16_t)(slave7 << 1));
    i2cWr16(base, 0x14u, 2u);
    i2cWr16(base, 0x44u, 0u);
    i2cWr16(base, 0x18u, 1u);
    i2cWr8(base, 0x00u, reg);
    i2cWr8(base, 0x00u, val);
    i2cWr16(base, 0x24u, 0x0001u);
    for (int i = 0; i < 400; ++i) {
        uint16_t st = i2cRd16(base, 0x0Cu);
        if (st & 0x000Fu) {
            i2cWr16(base, 0x0Cu, 0x01FFu);
            return (st & 0x000Eu) ? -1 : 0;
        }
        IODelay(10);
    }
    i2cWr16(base, 0x0Cu, 0x01FFu);
    return -2;
}
static void probeI2cBacklightBus(const char *tag, uint64_t phys, int slotIdx = -1) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, 0x1000ULL);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) {
        IOLog("Tb375fcBacklight: %s map failed\n", tag);
        return;
    }
    volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    uint8_t regs[32] = {};
    int ok = 0, firstRc = 0;
    for (uint8_t r = 0; r < 32u; ++r) {
        int rc = mtkI2cReadReg(va, kBlI2cSlave, r, &regs[r]);
        if (rc == 0) {
            ok++;
        } else if (r == 0) {
            firstRc = rc;
            break;
        }
    }
    if (ok > 0) {
        IOLog("Tb375fcBacklight: %s@0x%02x ok=%d regs[0..15]=%02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x\n",
              tag, kBlI2cSlave, ok,
              regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7],
              regs[8], regs[9], regs[10], regs[11], regs[12], regs[13], regs[14], regs[15]);
        IOLog("Tb375fcBacklight: %s@0x%02x regs[16..31]=%02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x\n",
              tag, kBlI2cSlave,
              regs[16], regs[17], regs[18], regs[19], regs[20], regs[21], regs[22], regs[23],
              regs[24], regs[25], regs[26], regs[27], regs[28], regs[29], regs[30], regs[31]);
        if (gBlI2cOffEn != 0u && slotIdx >= 0 && slotIdx < 2 && ok >= 4) {
            BlI2cBusState &bs = gBlI2cBus[slotIdx];
            bs.tag = tag;
            bs.map = map;
            bs.va  = va;
            memcpy(bs.regs, regs, sizeof(regs));
            if (gBlI2cRegArg < 32u && gBlI2cMaskArg != 0u) {
                bs.ctrlReg  = (uint8_t)gBlI2cRegArg;
                bs.ctrlMask = (uint8_t)gBlI2cMaskArg;
            } else if ((regs[0] == 0x18u || regs[0] == 0x19u) && (regs[2] & 0x01u)) {
                bs.ctrlReg = 0x02u; bs.ctrlMask = 0x01u; /* KTD3136/KTD3137 enable bit */
            } else if ((regs[0x01u] & 0x01u) && regs[0x00u] == 0x00u) {
                bs.ctrlReg = 0x01u; bs.ctrlMask = 0x01u;
            } else {
                bs.ctrlReg = 0xFFu; bs.ctrlMask = 0x00u;
            }
            if (bs.ctrlReg < 32u && bs.ctrlMask != 0u) {
                bs.savedVal = regs[bs.ctrlReg];
                bs.probedOk = true;
                IOLog("Tb375fcBacklight: [bl-i2c-off] armed %s reg=0x%02x mask=0x%02x saved=0x%02x\n",
                      tag, bs.ctrlReg, bs.ctrlMask, bs.savedVal);
                return; /* keep map retained for opt-in bl-i2c-off=1 */
            }
        }
    } else {
        IOLog("Tb375fcBacklight: %s@0x%02x probe rc=%d (no ack/timeout)\n", tag, kBlI2cSlave, firstRc);
    }
    map->release();
}
static void blI2cSetPower(bool on) {
    if (gBlI2cOffEn == 0u || !gBlI2cLock) return;
    IOLockLock(gBlI2cLock);
    for (int i = 0; i < 2; ++i) {
        BlI2cBusState &bs = gBlI2cBus[i];
        if (!bs.probedOk || !bs.va) continue;
        if (!on && !bs.isOff) {
            uint8_t offVal = (uint8_t)(bs.savedVal & ~bs.ctrlMask);
            int rc = mtkI2cWriteReg(bs.va, kBlI2cSlave, bs.ctrlReg, offVal);
            bs.isOff = true;
            IOLog("Tb375fcBacklight: [bl-i2c-off] %s reg[0x%02x] 0x%02x->0x%02x rc=%d\n",
                  bs.tag, bs.ctrlReg, bs.savedVal, offVal, rc);
        } else if (on && bs.isOff) {
            int rc = mtkI2cWriteReg(bs.va, kBlI2cSlave, bs.ctrlReg, bs.savedVal);
            bs.isOff = false;
            IOLog("Tb375fcBacklight: [bl-i2c-off] %s reg[0x%02x] restore 0x%02x rc=%d\n",
                  bs.tag, bs.ctrlReg, bs.savedVal, rc);
        }
    }
    IOLockUnlock(gBlI2cLock);
}

static bool initPwmHw(uint32_t *outInitialDuty) {
    if (!gPwmLock) gPwmLock = IOLockAlloc();
    if (!gPwmVa) {
        IODeviceMemory *mem = IODeviceMemory::withRange(kDispPwm0Phys, kDispPwm0Size);
        gPwmMap = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        gPwmVa = gPwmMap ? reinterpret_cast<volatile uint32_t *>(gPwmMap->getVirtualAddress()) : nullptr;
    }
    if (!gPwmVa) return false;
    uint32_t en  = pwmRd(0x00u);
    uint32_t r04 = pwmRd(0x04u);
    uint32_t r08 = pwmRd(0x08u);
    uint32_t r0c = pwmRd(0x0Cu);
    uint32_t r10 = pwmRd(0x10u);
    uint32_t r14 = pwmRd(0x14u);
    uint32_t r18 = pwmRd(0x18u);
    uint32_t r1c = pwmRd(0x1Cu);
    uint32_t r80 = pwmRd(0x80u);
    uint32_t p14 = r14 & 0xFFFu, h14 = (r14 >> 16) & 0x1FFFu;
    uint32_t p1c = r1c & 0xFFFu, h1c = (r1c >> 16) & 0x1FFFu;
    uint32_t initDuty = kDefaultDuty;
    if (p1c >= 63u) {
        gCon1Off = 0x1Cu;
        gPeriod = p1c;
        initDuty = (h1c > 0u && h1c <= p1c + 1u) ? (h1c > p1c ? p1c : h1c) : kDefaultDuty;
    } else if (p14 >= 63u) {
        gCon1Off = 0x14u;
        gPeriod = p14;
        initDuty = (h14 > 0u && h14 <= p14 + 1u) ? (h14 > p14 ? p14 : h14) : kDefaultDuty;
    } else {
        gCon1Off = 0x1Cu;
        gPeriod = kDefaultPeriod;
        initDuty = kDefaultDuty;
    }
    // Linux pwm-mtk-disp.c (mt8183_pwm_data / mt6897): set bls_debug (+0x80) |= 0x3 to disable
    // display-vsync double buffering so CON_1 (+0x1c) duty updates take effect immediately.
    // CRITICAL (live-proven on MT6897 Run 12): NEVER write +0x08 on con1=0x1c hardware!
    // Offset +0x08 resets the entire disp_pwm0 block to POR defaults (en=0, con1=0x3ff, r80=0)!
    pwmWr(0x80u, r80 | 0x3u);
    uint32_t r80After = pwmRd(0x80u);
    gLastDuty = initDuty;
    if (initDuty > 0u) gLastNonZeroDuty = initDuty;
    if (outInitialDuty) *outInitialDuty = initDuty;
    IOLog("Tb375fcBacklight: pwm0 ready en=0x%x r04=0x%x r08=0x%x r0c=0x%x r10=0x%x r18=0x%x r1c=0x%x r80=0x%x->0x%x con1=0x%x duty=%u/%u\n",
          en, r04, r08, r0c, r10, r18, r1c, r80, r80After, gCon1Off, initDuty, gPeriod);
    return true;
}

static void writePwmDuty(uint32_t duty) {
    if (!gPwmVa) return;
    if (duty > gPeriod) duty = gPeriod;
    if (gPwmLock) IOLockLock(gPwmLock);
    // Exact MT8183/MT6897 (has_commit=false) sequence per Linux drivers/pwm/pwm-mtk-disp.c:
    //   1. Keep bls_debug (+0x80) |= 0x3 (disable double-buffering for immediate CON_1 latch).
    //   2. Write CON_1 (+0x1c) = (gPeriod & 0xfff) | (duty << 16).
    //   3. Keep DISP_PWM_EN (+0x00) = 1 at all times (duty=0 -> strict 0% duty = pitch black;
    //      duty>0 -> immediate wake without ever stopping/resetting the PWM engine).
    //   4. NEVER write +0x08 on MT6897 (con1=0x1c): silicon-proven to soft-reset disp_pwm0!
    uint32_t dbg = pwmRd(0x80u);
    if ((dbg & 0x3u) != 0x3u) {
        pwmWr(0x80u, dbg | 0x3u);
    }
    uint32_t val = (gPeriod & 0xFFFu) | ((duty & 0x1FFFu) << 16);
    pwmWr(gCon1Off, val);
    if (gCon1Off == 0x14u) {
        pwmWr(0x08u, 1u);
    }
    if ((pwmRd(0x00u) & 1u) == 0u) {
        pwmWr(0x00u, 1u);
    }
    __atomic_store_n(&gLastDuty, duty, __ATOMIC_RELEASE);
    uint32_t wasOff = __atomic_exchange_n(&gTb375fcDisplayOff, (duty == 0u) ? 1u : 0u, __ATOMIC_ACQ_REL);
    if (duty > 0u) gLastNonZeroDuty = duty;
    if (gPwmLock) IOLockUnlock(gPwmLock);
    if (wasOff != ((duty == 0u) ? 1u : 0u)) {
        const bool nowOff = (duty == 0u);
        if (gBlI2cOffEn != 0u) blI2cSetPower(!nowOff);
        if (tb375fc_mali_note_display_power) tb375fc_mali_note_display_power(!nowOff);
        if (tb375fc_display_standby_notify) tb375fc_display_standby_notify(nowOff);
    }
}
} // namespace

class Tb375fcBacklight;
static Tb375fcBacklight *gBacklightSvc = nullptr;

class Tb375fcBacklight : public IOService {
    OSDeclareDefaultStructors(Tb375fcBacklight)
    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;

    static uint32_t dutyForNits(int32_t fixed16) {
        if (fixed16 <= 0) return 0u;
        const uint64_t scale = (uint64_t)kMaxNits << 16;
        const uint64_t scaled = ((uint64_t)fixed16 * gPeriod + scale / 2u) / scale;
        if (scaled < 1u) return 1u;
        if (scaled > gPeriod) return gPeriod;
        return (uint32_t)scaled;
    }

    void publishParameters(uint32_t duty) {
        OSDictionary *brightness = OSDictionary::withCapacity(3);
        OSDictionary *milliNits = OSDictionary::withCapacity(3);
        OSDictionary *params = OSDictionary::withCapacity(2);
        OSNumber *minB = OSNumber::withNumber(0ULL, 32);
        OSNumber *maxB = OSNumber::withNumber((unsigned long long)gPeriod, 32);
        OSNumber *curB = OSNumber::withNumber((unsigned long long)duty, 32);
        OSNumber *minM = OSNumber::withNumber((unsigned long long)kMinNits * 1000ULL, 32);
        OSNumber *maxM = OSNumber::withNumber((unsigned long long)kMaxNits * 1000ULL, 32);
        uint64_t curMilli = gPeriod ? ((uint64_t)duty * kMaxNits * 1000ULL) / gPeriod : 0ULL;
        OSNumber *curM = OSNumber::withNumber(curMilli, 32);
        if (brightness && milliNits && params && minB && maxB && curB && minM && maxM && curM) {
            brightness->setObject("min", minB);
            brightness->setObject("max", maxB);
            brightness->setObject("value", curB);
            milliNits->setObject("min", minM);
            milliNits->setObject("max", maxM);
            milliNits->setObject("value", curM);
            params->setObject("brightness", brightness);
            params->setObject("BrightnessMilliNits", milliNits);
            setProperty("IODisplayParameters", params);
        }
        OSSafeReleaseNULL(minB); OSSafeReleaseNULL(maxB); OSSafeReleaseNULL(curB);
        OSSafeReleaseNULL(minM); OSSafeReleaseNULL(maxM); OSSafeReleaseNULL(curM);
        OSSafeReleaseNULL(brightness); OSSafeReleaseNULL(milliNits); OSSafeReleaseNULL(params);
    }

    void publishCalibration() {
        const int32_t table[3] = {
            (int32_t)(kMinNits << 16),
            (int32_t)(kMidNits << 16),
            (int32_t)(kMaxNits << 16),
        };
        if (OSData *mkt = OSData::withBytes(table, sizeof(table))) {
            setProperty("backlight-marketing-table", mkt);
            mkt->release();
        }
        if (OSData *lmax = OSData::withBytes(&table[2], sizeof(table[2]))) {
            setProperty("LmaxProduct", lmax);
            lmax->release();
        }
        if (OSNumber *lmin = OSNumber::withNumber((unsigned long long)kMinNits, 32)) {
            setProperty("LminProduct", lmin);
            lmin->release();
        }
        if (OSNumber *lmid = OSNumber::withNumber((unsigned long long)kMidNits, 32)) {
            setProperty("LmidProduct", lmid);
            lmid->release();
        }
        OSDictionary *cal = OSDictionary::withCapacity(6);
        if (cal) {
            const struct { const char *k; uint32_t n; } fields[6] = {
                {"lMinProduct", kMinNits}, {"lMidProduct", kMidNits}, {"lMaxProduct", kMaxNits},
                {"lMinPanel", kMinNits},   {"lMidPanel", kMidNits},   {"lMaxPanel", kMaxNits},
            };
            for (const auto &f : fields) {
                if (OSNumber *num = OSNumber::withNumber((unsigned long long)f.n << 16, 32)) {
                    cal->setObject(f.k, num);
                    num->release();
                }
            }
            setProperty("backlight-calibration-parameters", cal);
            cal->release();
        }
    }

    bool impersonateAppleBacklight() {
        const OSSymbol *sym = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
        OSSafeReleaseNULL(sym);
        if (!gAppleClass) {
            IOLog("Tb375fcBacklight: AppleARMBacklight metaclass not found!\n");
            return false;
        }
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
    }

public:
    void publishParametersPublic(uint32_t duty) { publishParameters(duty); }

    bool startBacklight(uint32_t initialDuty) {
        uint32_t control = 1u;
        PE_parse_boot_argn("backlight-control", &control, sizeof(control));
        bool imp = (control == 1u) && impersonateAppleBacklight();
        if (imp) {
            setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
            setProperty("backlight-control", kOSBooleanTrue);
            const uint8_t force = 1u;
            if (OSData *fdata = OSData::withBytes(&force, sizeof(force))) {
                setProperty("force-brightness-control", fdata);
                fdata->release();
            }
        }
        if (!gBlI2cLock) gBlI2cLock = IOLockAlloc();
        PE_parse_boot_argn("bl-i2c-off", &gBlI2cOffEn, sizeof(gBlI2cOffEn));
        PE_parse_boot_argn("bl-i2c-reg", &gBlI2cRegArg, sizeof(gBlI2cRegArg));
        PE_parse_boot_argn("bl-i2c-mask", &gBlI2cMaskArg, sizeof(gBlI2cMaskArg));
        probeI2cBacklightBus("i2c13-bl", kI2c13BlPhys, 0);
        probeI2cBacklightBus("i2c3-bl",  kI2c3BlPhys,  1);
        publishCalibration();
        publishParameters(initialDuty);
        registerService();
        IOLog("Tb375fcBacklight: PUBLISHED impersonate=%d control=%u duty=%u/%u\n",
              imp ? 1 : 0, control, initialDuty, gPeriod);
        return true;
    }

    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnBadArgument;
        uint32_t goal = gLastDuty;
        bool handled = false;
        int32_t rawVal = 0;
        const char *kind = "none";
        if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
            rawVal = (int32_t)nits->unsigned32BitValue();
            goal = dutyForNits(rawVal);
            handled = true;
            kind = "nits";
        } else if (OSData *nitsData = OSDynamicCast(OSData, dict->getObject("brightness-nits"))) {
            if (nitsData->getLength() >= 4u) {
                memcpy(&rawVal, nitsData->getBytesNoCopy(), sizeof(rawVal));
                goal = dutyForNits(rawVal);
                handled = true;
                kind = "nits-data";
            }
        } else if (OSNumber *brt = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
            rawVal = (int32_t)brt->unsigned32BitValue();
            goal = rawVal <= 0 ? 0u : ((uint32_t)rawVal > gPeriod ? gPeriod : (uint32_t)rawVal);
            handled = true;
            kind = "raw";
        } else if (OSNumber *sl = OSDynamicCast(OSNumber, dict->getObject("DisplayBrightnessSliderPosition"))) {
            uint64_t slv = sl->unsigned64BitValue();
            if (slv == 0ULL) {
                /* CoreBrightness sends DisplayBrightnessSliderPosition=0x0 on every lock (powerstate 0),
                 * even on 2nd/3rd locks when it omits resending brightness-nits=0x0! */
                rawVal = 0;
                goal = 0u;
                handled = true;
                kind = "slider0";
            }
        }
        uint32_t pcnt = __atomic_add_fetch(&gPropLogCount, 1u, __ATOMIC_RELAXED);
        if (!handled || pcnt <= 24u) {
            char summary[192] = {};
            size_t pos = 0;
            if (OSCollectionIterator *it = OSCollectionIterator::withCollection(dict)) {
                while (const OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject())) {
                    OSObject *v = dict->getObject(k);
                    const char *kn = k->getCStringNoCopy();
                    const char *cn = (v && v->getMetaClass()) ? v->getMetaClass()->getClassName() : "?";
                    if (OSNumber *num = OSDynamicCast(OSNumber, v)) {
                        pos += (size_t)snprintf(summary + pos, sizeof(summary) - pos, "%s%s=0x%llx",
                                                pos ? "," : "", kn ? kn : "?", num->unsigned64BitValue());
                    } else {
                        pos += (size_t)snprintf(summary + pos, sizeof(summary) - pos, "%s%s(%s)",
                                                pos ? "," : "", kn ? kn : "?", cn ? cn : "?");
                    }
                    if (pos + 24u >= sizeof(summary)) break;
                }
                it->release();
            }
            if (!handled) {
                if (pcnt <= 40u) {
                    IOLog("Tb375fcBacklight: setProps #%u UNHANDLED {%s}\n", pcnt, summary);
                }
                return kIOReturnSuccess;
            }
            if (pcnt <= 16u) {
                IOLog("Tb375fcBacklight: setProps #%u {%s}\n", pcnt, summary);
            }
        }
        if (!handled) return kIOReturnSuccess;
        uint64_t nowNs = blNowNs();
        uint32_t prev = __atomic_load_n(&gLastDuty, __ATOMIC_ACQUIRE);
        if (goal == 0u && nowNs < __atomic_load_n(&gWakeGuardUntilNs, __ATOMIC_ACQUIRE)) {
            /* Suppress CoreBrightness's stale brightness-nits=0 sent ~140ms after wake (powerstate 1)! */
            IOLog("Tb375fcBacklight: ignored stale %s=0 during wake guard (keeping duty=%u/%u)\n",
                  kind, prev, gPeriod);
            return kIOReturnSuccess;
        }
        if (goal == 0u) {
            __atomic_store_n(&gZeroSetNs, nowNs, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&gZeroSetNs, 0ULL, __ATOMIC_RELEASE);
        }
        writePwmDuty(goal);
        publishParameters(goal);
        uint32_t n = __atomic_add_fetch(&gReqCount, 1u, __ATOMIC_RELAXED);
        if (n <= 32u || (prev == 0u) != (goal == 0u) || (n % 32u) == 0u) {
            IOLog("Tb375fcBacklight: req #%u (%s=0x%x) duty %u->%u/%u (en=0x%x con1=0x%x r80=0x%x)\n",
                  n, kind, (unsigned)rawVal, prev, goal, gPeriod,
                  gPwmVa ? pwmRd(0x00u) : 0u, gPwmVa ? pwmRd(gCon1Off) : 0u, gPwmVa ? pwmRd(0x80u) : 0u);
        }
        return kIOReturnSuccess;
    }
};

// arm64e PAC-safe OSDefineMetaClassAndStructors with getMetaClass() returning AppleARMBacklight after impersonation.
Tb375fcBacklight::MetaClass Tb375fcBacklight::gMetaClass;
const OSMetaClass * const Tb375fcBacklight::metaClass = &Tb375fcBacklight::gMetaClass;
const OSMetaClass * const Tb375fcBacklight::superClass = &IOService::gMetaClass;
Tb375fcBacklight::Tb375fcBacklight(const OSMetaClass *meta) : IOService(meta) {}
Tb375fcBacklight::~Tb375fcBacklight() {}
const OSMetaClass *Tb375fcBacklight::getMetaClass() const {
    return (__atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass) ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(Tb375fcBacklight, IOService, )
OSDefineDefaultStructors(Tb375fcBacklight, IOService)

extern "C" void tb375fc_backlight_start_impl(void) {
    uint32_t initDuty = kDefaultDuty;
    if (!initPwmHw(&initDuty)) {
        IOLog("Tb375fcBacklight: disp_pwm0 map failed\n");
        return;
    }
    IOService *plat = IOService::getPlatform();
    if (!plat) return;
    Tb375fcBacklight *bl = OSTypeAlloc(Tb375fcBacklight);
    if (!bl || !bl->init() || !bl->attach(plat) || !bl->startBacklight(initDuty)) {
        IOLog("Tb375fcBacklight: start failed\n");
        OSSafeReleaseNULL(bl);
        return;
    }
    gBacklightSvc = bl;
    bl->release();
}

extern "C" void tb375fc_backlight_on_frame_presented(void) {
    /* Fast path (screen already ON): single relaxed atomic load, 0 ns overhead! */
    if (__atomic_load_n(&gLastDuty, __ATOMIC_RELAXED) != 0u) return;
    if (!gPwmVa) return;
    uint64_t nowNs = blNowNs();
    uint64_t zNs = __atomic_load_n(&gZeroSetNs, __ATOMIC_ACQUIRE);
    /* Wait 250ms after lock-to-zero so final 1-2 lock fade-out frames never flicker back ON */
    if (zNs != 0ULL && nowNs < zNs + 250000000ULL) return;
    uint32_t restore = (gLastNonZeroDuty > 0u && gLastNonZeroDuty <= gPeriod) ? gLastNonZeroDuty : kDefaultDuty;
    __atomic_store_n(&gWakeGuardUntilNs, nowNs + 1500000000ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&gZeroSetNs, 0ULL, __ATOMIC_RELEASE);
    writePwmDuty(restore);
    if (gBacklightSvc) gBacklightSvc->publishParametersPublic(restore);
    tb375fc_mali_note_ui_activity();
    IOLog("Tb375fcBacklight: WAKE on non-blank frame! restored duty 0->%u/%u (en=0x%x con1=0x%x r80=0x%x)\n",
          restore, gPeriod, pwmRd(0x00u), pwmRd(gCon1Off), pwmRd(0x80u));
}

extern "C" void tb375fc_backlight_display_power(bool on) {
    if (!gPwmVa) return;
    uint64_t nowNs = blNowNs();
    if (on) {
        uint32_t cur = __atomic_load_n(&gLastDuty, __ATOMIC_ACQUIRE);
        if (cur == 0u) {
            uint32_t restore = (gLastNonZeroDuty > 0u && gLastNonZeroDuty <= gPeriod) ? gLastNonZeroDuty : kDefaultDuty;
            __atomic_store_n(&gWakeGuardUntilNs, nowNs + 1500000000ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&gZeroSetNs, 0ULL, __ATOMIC_RELEASE);
            writePwmDuty(restore);
            if (gBacklightSvc) gBacklightSvc->publishParametersPublic(restore);
            IOLog("Tb375fcBacklight: display_power(1) RESTORED duty 0->%u/%u (en=0x%x con1=0x%x r80=0x%x)\n",
                  restore, gPeriod, pwmRd(0x00u), pwmRd(gCon1Off), pwmRd(0x80u));
        } else {
            __atomic_store_n(&gWakeGuardUntilNs, nowNs + 1500000000ULL, __ATOMIC_RELEASE);
            IOLog("Tb375fcBacklight: display_power(1) already on duty=%u/%u\n", cur, gPeriod);
        }
        /* Clear gTb375fcDisplayOff BEFORE waking Mali so SLEEP->BURST is a single clean transition! */
        tb375fc_mali_note_ui_activity();
    } else {
        uint32_t cur = __atomic_load_n(&gLastDuty, __ATOMIC_ACQUIRE);
        IOLog("Tb375fcBacklight: display_power(0) curDuty=%u saved=%u\n", cur, gLastNonZeroDuty);
        if (cur > 0u) {
            __atomic_store_n(&gZeroSetNs, nowNs, __ATOMIC_RELEASE);
            writePwmDuty(0u);
            if (gBacklightSvc) gBacklightSvc->publishParametersPublic(0u);
        }
    }
}

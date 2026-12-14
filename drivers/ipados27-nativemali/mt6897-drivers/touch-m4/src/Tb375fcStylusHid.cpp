/* SPDX-License-Identifier: MIT */
/*
 * TB375FC iPadOS 27.0.1 (24A446) NT36532 -> Native Apple Pencil Pro (0x004C:0x0452) IOHIDDevice.
 *
 * Architecture informed by Allenwdk/NativeFocusPenPro + Allenwdk/UniXNU-uke (24A446):
 *  - Exact 24A446 65-byte built-in Digitizer (0x0D/0x01) -> Stylus (0x0D/0x20) descriptor with
 *    16-bit normalized X/Y (0..32767), 14-bit TipPressure (0..16383), signed Degree Tilt (-60..+60),
 *    and discrete Hover Z (0..1: 1 when hovering, 0 when touching).
 *  - Promotes Stylus (0x0D/0x20) to PrimaryUsage on IOHIDInterface and publishes MaxHoverHeight=1,
 *    DigitizerCollectionDispatch=true, Min/MaxDigitizerPressureValue=0/120 on AppleUserHIDEventService.
 *  - Installs verified 220-slot 24A446 arm64e PAC vtable wrapper on AppleUserHIDEventService::dispatchEvent
 *    (slot 198, div 0x1134) to:
 *      1) Scale TipPressure (0xB000A) by 120x (compensating for 24A446 UIKit's /120 native Pencil divisor).
 *      2) Tag edge/corner onset contacts with kIOHIDDigitizerEventFromEdgeTip (0x800) for Apple Pencil
 *         Bottom-Left Screenshot & Bottom-Right Quick Note corner swipes.
 *      3) Dispatch native Apple Pencil Pro GenericGesture (type 0x27) events directly in kernel:
 *         - Double-Tap: kind=0, flavor=2, phase=4 (switches Pen <-> Eraser)
 *         - Squeeze:    kind=5, flavor=0, phase=1 (began) -> 4 (ended) (opens Pencil Pro Tool Palette)
 *  - Same class also serves the 3 Apple Pencil Pro Management endpoints (0xff00/0x0b, 0xff00/0x33,
 *    0xff60/0x1005) matched by ApplePencilDriver / AppleEmbeddedBluetoothHaptics.
 */
#include "OriginalHidDeviceABI.h"
#include "Mt6897TouchBoard.h"
#include "Nvt36532Protocol.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IONotifier.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <string.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

/* Exact 24A446 Built-In Apple Pencil Pro Digitizer / Stylus report descriptor (65 bytes). */
static const uint8_t kTb375fcStylusHidDesc[] = {
    0x05, 0x0D, 0x09, 0x01, 0xA1, 0x01,                 /* Usage Page (Digitizer), Usage (Digitizer), App Coll */
    0x09, 0x20, 0xA1, 0x00,                             /*   Usage (Stylus), Physical Coll                     */
    0x85, 0x01,                                         /*   Report ID (1)                                     */
    0x09, 0x32, 0x09, 0x42,                             /*   Usage (In Range) b0, Usage (Tip Switch) b1        */
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
    0x75, 0x06, 0x95, 0x01, 0x81, 0x03,                 /*   6-bit padding                                     */
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31,                 /*   Generic Desktop X, Y (0..32767, 16-bit)           */
    0x15, 0x00, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
    0x05, 0x0D, 0x09, 0x30,                             /*   Digitizer Tip Pressure (0..16383, 16-bit)         */
    0x26, 0xFF, 0x3F, 0x95, 0x01, 0x81, 0x02,
    0x09, 0x3D, 0x09, 0x3E,                             /*   X Tilt, Y Tilt (-60..+60 deg, 16-bit signed)      */
    0x15, 0xC4, 0x25, 0x3C, 0x35, 0xC4, 0x45, 0x3C,
    0x65, 0x14, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
    0x05, 0x01, 0x09, 0x32,                             /*   Generic Desktop Z (0..1 hover height, 8-bit)      */
    0x15, 0x00, 0x25, 0x01, 0x35, 0x00, 0x45, 0x01,
    0x65, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0xC0, 0xC0
};

struct __attribute__((packed)) Tb375fcStylusReport {
    uint8_t  report_id;     /* always 1 */
    uint8_t  flags;         /* bit0=InRange(0x32), bit1=TipSwitch(0x42) */
    uint16_t x;             /* 0..32767 (portrait native X matching display-rotation=270) */
    uint16_t y;             /* 0..32767 (portrait native Y matching display-rotation=270) */
    uint16_t pressure;      /* 0..16383 */
    int16_t  tilt_x;        /* -60..+60 deg */
    int16_t  tilt_y;        /* -60..+60 deg */
    uint8_t  z;             /* 1 when hovering (inRange && !tip), 0 otherwise */
};
static_assert(sizeof(Tb375fcStylusReport) == 13, "Stylus HID report must be 13 bytes");

namespace pen_hook {
static constexpr unsigned kPenPressureMax = 120u;
static constexpr unsigned kPenHoverHeight = 1u;

#if __has_feature(ptrauth_calls)
enum : unsigned {
    kDispatchSlot = 198,
    kEvSetTimeStamp = 17,
    kEvGetType = 18,
    kEvSetType = 19,
    kEvSetPhase = 21,
    kEvGetInteger = 23,
    kEvSetInteger = 24,
    kEvGetFixed = 25,
    kEvSetFixed = 26,
    kEvSetSenderID = 31,
};
enum : uint16_t {
    kVptrDiv = 0xCDA1,
    kDivDispatch = 0x1134,
    kDivEvSetTimeStamp = 0x3419,
    kDivEvGetType = 0x8758,
    kDivEvSetType = 0x856B,
    kDivEvSetPhase = 0xF647,
    kDivEvGetInteger = 0x02C5,
    kDivEvSetInteger = 0x130E,
    kDivEvGetFixed = 0xF637,
    kDivEvSetFixed = 0x6E23,
    kDivEvSetSenderID = 0x3351,
};
enum : uint32_t {
    kTypeDigitizer = 11u,
    kTypeGenericGesture = 39u, /* 0x27 */
    kFldX = 0xB0000u,
    kFldY = 0xB0001u,
    kFldZ = 0xB0002u,
    kFldMask = 0xB0007u,
    kFldInRange = 0xB0008u,
    kFldTouch = 0xB0009u,
    kFldPressure = 0xB000Au,
    kFromEdgeTip = 0x800u,
};
/* 48 panel pixels on 1840x2944 portrait native axes (in 16.16 IOFixed 0..65536). */
static constexpr int32_t kEdgeX = 48 * 65536 / 1840;
static constexpr int32_t kEdgeY = 48 * 65536 / 2944;

using DispatchFn = void (*)(IOService *, OSObject *, IOOptionBits);
static DispatchFn gOrigPenDispatch = nullptr;
static IOService *gPenEventSvc = nullptr;
static uint64_t   gPenSenderId = 0;
static bool       gPenHooked = false;

static void **vtableOf(void *obj) {
    return reinterpret_cast<void **>(ptrauth_auth_data(
        *reinterpret_cast<void **>(obj),
        ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(obj, kVptrDiv)));
}

template <typename R, typename... A>
static R vcall(void *obj, unsigned slot, uint16_t div, A... args) {
    void **entry = vtableOf(obj) + slot;
    void *fn = ptrauth_auth_and_resign(
        *entry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator(entry, div),
        ptrauth_key_function_pointer, 0);
    return reinterpret_cast<R (*)(void *, A...)>(fn)(obj, args...);
}

static bool verifySlot(void **vt, unsigned slot, uint16_t div) {
    void *entry = vt[slot];
    if (!entry) return false;
    void *raw = ptrauth_strip(entry, ptrauth_key_function_pointer);
    return ptrauth_sign_unauthenticated(
        raw, ptrauth_key_function_pointer,
        ptrauth_blend_discriminator(&vt[slot], div)) == entry;
}

static void scalePenPressure(OSObject *ev) {
    const int32_t p = vcall<int32_t, uint32_t, IOOptionBits>(ev, kEvGetFixed, kDivEvGetFixed, kFldPressure, 0);
    if (p <= 0 || p > 65536) return;
    const int32_t scaled = p * static_cast<int32_t>(kPenPressureMax);
    vcall<void, uint32_t, int32_t, IOOptionBits>(ev, kEvSetFixed, kDivEvSetFixed, kFldPressure, scaled, 0);
    static unsigned sLogs = 0;
    if (__atomic_load_n(&sLogs, __ATOMIC_RELAXED) < 6u &&
        __atomic_fetch_add(&sLogs, 1u, __ATOMIC_RELAXED) < 6u) {
        const int32_t rb = vcall<int32_t, uint32_t, IOOptionBits>(ev, kEvGetFixed, kDivEvGetFixed, kFldPressure, 0);
        IOLog("Tb375fcPencilPro[pressure]: raw_fixed=%d scaled=%d rb=%d\n", p, scaled, rb);
    }
}

static bool markPenEdge(OSObject *ev) {
    static bool sWasDown = false;
    static bool sFromEdge = false;
    const bool down = vcall<int32_t, uint32_t, IOOptionBits>(ev, kEvGetInteger, kDivEvGetInteger, kFldTouch, 0) != 0;
    if (down && !sWasDown) {
        const int32_t x = vcall<int32_t, uint32_t, IOOptionBits>(ev, kEvGetFixed, kDivEvGetFixed, kFldX, 0);
        const int32_t y = vcall<int32_t, uint32_t, IOOptionBits>(ev, kEvGetFixed, kDivEvGetFixed, kFldY, 0);
        sFromEdge = (x < kEdgeX || x > 65536 - kEdgeX || y < kEdgeY || y > 65536 - kEdgeY);
        if (sFromEdge) {
            IOLog("Tb375fcPencilPro[edge]: corner/edge onset x_fx=%d y_fx=%d\n", x, y);
        }
    }
    const bool marked = sFromEdge;
    if (marked) {
        const uint32_t mask = static_cast<uint32_t>(
            vcall<int32_t, uint32_t, IOOptionBits>(ev, kEvGetInteger, kDivEvGetInteger, kFldMask, 0));
        vcall<void, uint32_t, int32_t, IOOptionBits>(
            ev, kEvSetInteger, kDivEvSetInteger, kFldMask, static_cast<int32_t>(mask | kFromEdgeTip), 0);
    }
    sWasDown = down;
    if (!down) sFromEdge = false;
    return marked;
}

static void dispatchPen(IOService *self, OSObject *event, IOOptionBits options) {
    if (self) {
        __atomic_store_n(&gPenEventSvc, self, __ATOMIC_RELEASE);
        if (!__atomic_load_n(&gPenSenderId, __ATOMIC_RELAXED)) {
            __atomic_store_n(&gPenSenderId, self->getRegistryEntryID(), __ATOMIC_RELEASE);
        }
    }
    if (event && vcall<uint32_t, IOOptionBits>(event, kEvGetType, kDivEvGetType, 0) == kTypeDigitizer) {
        scalePenPressure(event);
        OSObject *tipEv = nullptr;
        OSArray *children = *reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event) + 24);
        if (children && OSDynamicCast(OSArray, children)) {
            for (unsigned i = 0; i < children->getCount(); ++i) {
                OSObject *ch = children->getObject(i);
                if (ch && ch->metaCast("IOHIDEvent") &&
                    vcall<uint32_t, IOOptionBits>(ch, kEvGetType, kDivEvGetType, 0) == kTypeDigitizer) {
                    if (!tipEv) tipEv = ch;
                    scalePenPressure(ch);
                    const bool inR = vcall<int32_t, uint32_t, IOOptionBits>(ch, kEvGetInteger, kDivEvGetInteger, kFldInRange, 0) != 0;
                    const bool tip = vcall<int32_t, uint32_t, IOOptionBits>(ch, kEvGetInteger, kDivEvGetInteger, kFldTouch, 0) != 0;
                    static unsigned sHoverLogs = 0;
                    if (inR && !tip && __atomic_load_n(&sHoverLogs, __ATOMIC_RELAXED) < 6u &&
                        __atomic_fetch_add(&sHoverLogs, 1u, __ATOMIC_RELAXED) < 6u) {
                        const int32_t zf = vcall<int32_t, uint32_t, IOOptionBits>(ch, kEvGetFixed, kDivEvGetFixed, kFldZ, 0);
                        IOLog("Tb375fcPencilPro[hover]: range=1 tip=0 z_fixed=%d\n", zf);
                    }
                }
            }
        }
        const bool edged = markPenEdge(tipEv ? tipEv : event);
        if (edged && tipEv) {
            const uint32_t mask = static_cast<uint32_t>(
                vcall<int32_t, uint32_t, IOOptionBits>(event, kEvGetInteger, kDivEvGetInteger, kFldMask, 0));
            vcall<void, uint32_t, int32_t, IOOptionBits>(
                event, kEvSetInteger, kDivEvSetInteger, kFldMask, static_cast<int32_t>(mask | kFromEdgeTip), 0);
        }
    }
    gOrigPenDispatch(self, event, options);
}

/* Exact 220-slot 24A446 AppleUserHIDEventService / IOHIDEventDriver vtable PAC diversities. */
static const uint16_t kSlotDiversity[220] = {
    0x3771,0x56b7,0xbaa2,0x3607,0x2e4a,0x3a87,0x89a9,0xfffc,0xfc74,0x5635,0xbe60,0x32e5,
    0x9209,0x4a6a,0xedc5,0x5c68,0x6a10,0x7a2a,0xaf75,0x137e,0x0655,0x43aa,0x12e9,0x4578,
    0x4275,0xff53,0x1814,0x122e,0x13f6,0x1d35,0xacb1,0x7eb0,0x1262,0x82eb,0x164e,0x37a5,
    0xb659,0x6c51,0xa20f,0xb3b6,0x6bcb,0x5a20,0x5062,0x00d7,0x7c85,0x8a26,0x3539,0x688b,
    0x1e60,0x1955,0x0689,0xc256,0xa383,0xf021,0x1f0a,0xb4bb,0x8ffc,0xb5b9,0x8764,0x5d96,
    0x80d9,0x0c9c,0x5d0a,0xcbcc,0x617d,0x848a,0x2312,0x3540,0xc257,0x3025,0x9fc2,0x5038,
    0xc666,0x6cc3,0x550c,0xa19a,0xa51b,0x4577,0x573c,0x1a4e,0x6c3d,0xb049,0xc4b2,0xc90d,
    0x7d59,0x4897,0x3c68,0xb085,0x4529,0x639f,0xccfb,0x55eb,0xe933,0xaec3,0x5ec5,0x5219,
    0xc6b2,0x8a43,0x4a20,0xd9f2,0x981a,0xa27f,0xc4f9,0x6b87,0x60a1,0x7e78,0x36aa,0x86ef,
    0x9be9,0x7318,0x93b7,0x638e,0x61a6,0x9175,0x136b,0xdb58,0x4a31,0x0988,0x5393,0xabe0,
    0x0ad9,0x6c99,0xd52d,0xe213,0x308f,0xd78d,0x3a1d,0xa390,0x240b,0x1b89,0x8d3c,0x2652,
    0x7f14,0x0759,0x63c4,0x800f,0x9cc2,0x02ac,0x785f,0xcc6b,0x82cd,0x808e,0x37ce,0xa4c7,
    0xe8de,0xa343,0x4bc0,0xf8a6,0xac7f,0x7974,0xea1b,0x4b35,0x9eb4,0x595a,0x5b2b,0x699e,
    0x2b52,0xf40e,0x0ddb,0x0f88,0x8700,0x36c3,0x058e,0xf16e,0x3a71,0xda1e,0x10b6,0x8654,
    0x96c3,0x4cb5,0x19b8,0x6518,0x5717,0xd2bf,0x09fa,0xad91,0xd335,0x4902,0xae57,0xaad9,
    0x5299,0xe604,0x8660,0x0189,0xc3de,0x41f6,0x5c1e,0xb54e,0xef25,0x4bdd,0xefa8,0x9835,
    0xae71,0x67cf,0xa85e,0x7b4f,0x4abb,0xc0d0,0x1134,0x7eca,0xf128,0xc748,0xa49a,0xde1d,
    0x90ba,0xea29,0xce88,0xc62d,0x0078,0x0dce,0x454b,0xc58b,0xe23b,0x2684,0xcca1,0xfe11,
    0x69fc,0xaaca,0x6518,0x7547,
};
static constexpr unsigned kDriverSlots = 220u;

static bool installPenDispatch(IORegistryEntry *entry) {
    if (gPenHooked) return true;
    if (!entry) return false;
    IOService *driver = OSDynamicCast(IOService, entry);
    if (!driver) return false;
    const OSMetaClass *meta = driver->getMetaClass();
    const char *cls = meta ? meta->getClassName() : nullptr;
    if (!cls || (strcmp(cls, "IOHIDEventDriver") != 0 && strcmp(cls, "AppleUserHIDEventService") != 0)) {
        IOLog("Tb375fcPencilPro[hook]: skip unsupported class=%s\n", cls ? cls : "?");
        return false;
    }
    void **table = vtableOf(driver);
    void **copy = static_cast<void **>(IOMalloc(kDriverSlots * sizeof(void *)));
    if (!copy) return false;
    DispatchFn orig = nullptr;
    unsigned copied = 0;
    for (unsigned i = 0; i < kDriverSlots; ++i) {
        void *e = table[i];
        void *fn = e ? ptrauth_strip(e, ptrauth_key_function_pointer) : nullptr;
        if (!e || ptrauth_sign_unauthenticated(
                fn, ptrauth_key_function_pointer,
                ptrauth_blend_discriminator(&table[i], kSlotDiversity[i])) != e) {
            IOLog("Tb375fcPencilPro[hook]: PAC audit mismatch at slot=%u class=%s\n", i, cls);
            copied = 0;
            break;
        }
        if (i == kDispatchSlot) {
            orig = reinterpret_cast<DispatchFn>(
                ptrauth_sign_unauthenticated(fn, ptrauth_key_function_pointer, 0));
            fn = ptrauth_strip(reinterpret_cast<void *>(&dispatchPen), ptrauth_key_function_pointer);
        }
        copy[i] = ptrauth_sign_unauthenticated(
            fn, ptrauth_key_function_pointer,
            ptrauth_blend_discriminator(&copy[i], kSlotDiversity[i]));
        copied = i + 1;
    }
    if (copied != kDriverSlots || !orig) {
        IOFree(copy, kDriverSlots * sizeof(void *));
        return false;
    }
    gOrigPenDispatch = orig;
    __atomic_store_n(&gPenEventSvc, driver, __ATOMIC_RELEASE);
    __atomic_store_n(&gPenSenderId, driver->getRegistryEntryID(), __ATOMIC_RELEASE);
    __asm__ volatile("dmb ish" ::: "memory");
    *reinterpret_cast<void **>(driver) = ptrauth_sign_unauthenticated(
        copy, ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(driver, kVptrDiv));
    gPenHooked = true;
    IOLog("Tb375fcPencilPro[hook]: INSTALLED 220-slot PAC dispatchPen on %s sender=%llu\n",
          cls, (unsigned long long)gPenSenderId);
    return true;
}

/* Native Apple Pencil Pro GenericGesture (type 0x27) kernel dispatcher:
 *  - Double-Tap: kind=0, flavor=2, phase=4
 *  - Squeeze:    kind=5, flavor=0, phase=1 (began) / 4 (ended) / 8 (cancelled)
 */
static bool dispatchGenericGesture(uint32_t kind, uint32_t flavor, uint32_t phase) {
    IOService *svc = __atomic_load_n(&gPenEventSvc, __ATOMIC_ACQUIRE);
    uint64_t sid = __atomic_load_n(&gPenSenderId, __ATOMIC_ACQUIRE);
    if (!gPenHooked || !gOrigPenDispatch || !svc || !sid) return false;
    OSObject *ev = OSMetaClass::allocClassWithName("IOHIDEvent");
    if (!ev) return false;
    void **vt = vtableOf(ev);
    if (!verifySlot(vt, kEvSetTimeStamp, kDivEvSetTimeStamp) ||
        !verifySlot(vt, kEvGetType, kDivEvGetType) ||
        !verifySlot(vt, kEvSetType, kDivEvSetType) ||
        !verifySlot(vt, kEvSetPhase, kDivEvSetPhase) ||
        !verifySlot(vt, kEvGetInteger, kDivEvGetInteger) ||
        !verifySlot(vt, kEvSetInteger, kDivEvSetInteger) ||
        !verifySlot(vt, kEvSetSenderID, kDivEvSetSenderID)) {
        IOLog("Tb375fcPencilPro[gesture]: IOHIDEvent PAC slot audit failed\n");
        ev->release();
        return false;
    }
    vcall<void, uint32_t>(ev, kEvSetType, kDivEvSetType, kTypeGenericGesture);
    const uint32_t gotType = vcall<uint32_t, IOOptionBits>(ev, kEvGetType, kDivEvGetType, 0);
    if (gotType != kTypeGenericGesture) {
        IOLog("Tb375fcPencilPro[gesture]: setType(0x27) failed got=0x%x\n", gotType);
        ev->release();
        return false;
    }
    uint64_t ts = 0;
    clock_get_uptime(&ts);
    vcall<void, uint64_t>(ev, kEvSetTimeStamp, kDivEvSetTimeStamp, ts);
    vcall<void, uint32_t, int32_t, IOOptionBits>(ev, kEvSetInteger, kDivEvSetInteger, 0x270000u, static_cast<int32_t>(kind), 0);
    int32_t rbKind = vcall<int32_t, uint32_t, IOOptionBits>(ev, kEvGetInteger, kDivEvGetInteger, 0x270000u, 0);
    if (rbKind != static_cast<int32_t>(kind)) {
        uint8_t *edata = *reinterpret_cast<uint8_t **>(reinterpret_cast<uint8_t *>(ev) + 16);
        if (edata) {
            uint32_t esz = *reinterpret_cast<uint32_t *>(edata + 0);
            uint32_t ety = *reinterpret_cast<uint32_t *>(edata + 4);
            if (ety == kTypeGenericGesture && esz >= 24u) {
                *reinterpret_cast<uint32_t *>(edata + 16) = kind;
                rbKind = vcall<int32_t, uint32_t, IOOptionBits>(ev, kEvGetInteger, kDivEvGetInteger, 0x270000u, 0);
            }
        }
    }
    vcall<void, uint32_t, int32_t, IOOptionBits>(ev, kEvSetInteger, kDivEvSetInteger, 0x270001u, static_cast<int32_t>(flavor), 0);
    vcall<void, uint32_t>(ev, kEvSetPhase, kDivEvSetPhase, phase);
    vcall<void, uint64_t>(ev, kEvSetSenderID, kDivEvSetSenderID, sid);
    gOrigPenDispatch(svc, ev, 0);
    ev->release();
    IOLog("Tb375fcPencilPro[gesture]: dispatched type=0x27 kind=%u(rb=%d) flavor=%u phase=%u sender=%llu\n",
          kind, rbKind, flavor, phase, (unsigned long long)sid);
    return true;
}
#else
static bool installPenDispatch(IORegistryEntry *) { return false; }
static bool dispatchGenericGesture(uint32_t, uint32_t, uint32_t) { return false; }
#endif
} /* namespace pen_hook */

static bool publishPrimaryStylusUsage(IORegistryEntry *iface) {
    if (!iface) return false;
    iface->setProperty("Built-In", kOSBooleanTrue);
    iface->setProperty("DisplayIntegrated", kOSBooleanTrue);
    OSObject *prop = iface->copyProperty("DeviceUsagePairs");
    OSArray *usages = OSDynamicCast(OSArray, prop);
    bool published = false;
    for (unsigned i = 0; usages && i < usages->getCount(); ++i) {
        OSDictionary *pair = OSDynamicCast(OSDictionary, usages->getObject(i));
        if (!pair) continue;
        OSNumber *page = OSDynamicCast(OSNumber, pair->getObject("DeviceUsagePage"));
        OSNumber *usage = OSDynamicCast(OSNumber, pair->getObject("DeviceUsage"));
        if (!page || !usage || page->unsigned32BitValue() != 0x0Du || usage->unsigned32BitValue() != 0x20u) continue;
        if (i == 0u) {
            iface->setProperty("PrimaryUsagePage", page);
            iface->setProperty("PrimaryUsage", usage);
            published = true;
            break;
        }
        OSArray *ordered = OSArray::withArray(usages);
        if (ordered) {
            ordered->removeObject(i);
            published = ordered->setObject(0, pair) &&
                        iface->setProperty("DeviceUsagePairs", ordered) &&
                        iface->setProperty("PrimaryUsagePage", page) &&
                        iface->setProperty("PrimaryUsage", usage);
            ordered->release();
        }
        break;
    }
    if (prop) prop->release();
    return published;
}

static void configurePenEventService(IORegistryEntry *esvc) {
    if (!esvc) return;
    esvc->setProperty("Built-In", kOSBooleanTrue);
    esvc->setProperty("DisplayIntegrated", kOSBooleanTrue);
    esvc->setProperty("PrimaryUsagePage", 0x0DULL, 32);
    esvc->setProperty("PrimaryUsage", 0x20ULL, 32);
    esvc->setProperty("MaxHoverHeight", static_cast<unsigned long long>(pen_hook::kPenHoverHeight), 32);
    const bool hooked = pen_hook::installPenDispatch(esvc);
    const unsigned pmax = hooked ? pen_hook::kPenPressureMax : 1u;
    esvc->setProperty("MinDigitizerPressureValue", 0ULL, 32);
    esvc->setProperty("MaxDigitizerPressureValue", static_cast<unsigned long long>(pmax), 32);
    esvc->setProperty("AccurateMaxDigitizerPressureValue", static_cast<unsigned long long>(pmax), 32);
}

class Tb375fcStylusHid : public IOHIDDevice {
    OSDeclareDefaultStructors(Tb375fcStylusHid)

    IOBufferMemoryDescriptor *report_buf_;
    IOLock *lock_;
    IONotifier *iface_notifier_;
    IONotifier *esvc_notifier_;
    uint32_t mgmt_page_;
    uint32_t mgmt_usage_;
    bool ready_;
    bool prev_in_range_;
    uint16_t last_hx_;
    uint16_t last_hy_;

    static bool onInterfacePublished(void *target, void *, IOService *iface, IONotifier *) {
        if (!target || !iface) return true;
        IORegistryEntry *parent = iface->copyParentEntry(gIOServicePlane);
        const bool mine = (parent == static_cast<IORegistryEntry *>(target));
        if (parent) parent->release();
        if (mine) {
            bool ok = publishPrimaryStylusUsage(iface);
            IOLog("Tb375fcPencilPro[notify]: IOHIDInterface promoted PrimaryUsage=0x0D/0x20 ok=%d\n", (int)ok);
        }
        return true;
    }

    static bool onEventServicePublished(void *target, void *, IOService *esvc, IONotifier *) {
        if (!target || !esvc) return true;
        Tb375fcStylusHid *self = static_cast<Tb375fcStylusHid *>(target);
        if (self->mgmt_page_ != 0u) return true;
        IORegistryEntry *iface = esvc->copyParentEntry(gIOServicePlane);
        IORegistryEntry *parent = (iface && iface->metaCast("IOHIDInterface")) ? iface->copyParentEntry(gIOServicePlane) : nullptr;
        const bool mine = (parent == static_cast<IORegistryEntry *>(target));
        if (parent) parent->release();
        if (iface) iface->release();
        if (mine) {
            configurePenEventService(esvc);
            IOLog("Tb375fcPencilPro[notify]: EventService=%llu configured MaxHoverHeight=1\n",
                  (unsigned long long)esvc->getRegistryEntryID());
        }
        return true;
    }

public:
    void setManagementUsage(uint32_t page, uint32_t usage) { mgmt_page_ = page; mgmt_usage_ = usage; }

    bool init(OSDictionary *properties = nullptr) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    bool handleStart(IOService *provider) APPLE_KEXT_OVERRIDE;
    void handleStop(IOService *provider) APPLE_KEXT_OVERRIDE;

    OSString *newTransportString() const APPLE_KEXT_OVERRIDE;
    OSString *newManufacturerString() const APPLE_KEXT_OVERRIDE;
    OSString *newProductString() const APPLE_KEXT_OVERRIDE;
    OSNumber *newVendorIDNumber() const APPLE_KEXT_OVERRIDE;
    OSNumber *newProductIDNumber() const APPLE_KEXT_OVERRIDE;
    OSNumber *newVersionNumber() const APPLE_KEXT_OVERRIDE;
    OSNumber *newPrimaryUsageNumber() const APPLE_KEXT_OVERRIDE;
    OSNumber *newPrimaryUsagePageNumber() const APPLE_KEXT_OVERRIDE;
    IOReturn  newReportDescriptor(IOMemoryDescriptor **descriptor) const APPLE_KEXT_OVERRIDE;

    IOReturn publishStylus(const nvt_stylus_t *st, nvt_rotation_t rot, bool *in_range_out);
    IOReturn releaseStylus();
};

OSDefineMetaClassAndStructors(Tb375fcStylusHid, IOHIDDevice)

static Tb375fcStylusHid *gStylusHid = nullptr;

bool Tb375fcStylusHid::init(OSDictionary *properties) {
    report_buf_ = nullptr;
    lock_ = nullptr;
    iface_notifier_ = nullptr;
    esvc_notifier_ = nullptr;
    /* Preserve mgmt_page_/mgmt_usage_ set by tb375fc_stylus_mgmt_hid_allocate() before init()! */
    ready_ = false;
    prev_in_range_ = false;
    last_hx_ = 16384u;
    last_hy_ = 16384u;
    if (!IOHIDDevice::init(properties)) return false;
    lock_ = IOLockAlloc();
    report_buf_ = IOBufferMemoryDescriptor::withCapacity(sizeof(Tb375fcStylusReport), kIODirectionOutIn, true);
    if (!lock_ || !report_buf_) {
        if (report_buf_) { report_buf_->release(); report_buf_ = nullptr; }
        if (lock_) { IOLockFree(lock_); lock_ = nullptr; }
        return false;
    }
    report_buf_->setLength(sizeof(Tb375fcStylusReport));
    return true;
}

void Tb375fcStylusHid::free() {
    ready_ = false;
    if (iface_notifier_) { iface_notifier_->remove(); iface_notifier_ = nullptr; }
    if (esvc_notifier_)  { esvc_notifier_->remove();  esvc_notifier_ = nullptr; }
    if (report_buf_) { report_buf_->release(); report_buf_ = nullptr; }
    if (lock_) { IOLockFree(lock_); lock_ = nullptr; }
    IOHIDDevice::free();
}

bool Tb375fcStylusHid::handleStart(IOService *provider) {
    if (!IOHIDDevice::handleStart(provider)) return false;
    setProperty("HIDDefaultBehavior", kOSBooleanTrue);
    setProperty("VendorID", 0x004CULL, 32);
    setProperty("VendorIDSource", 1ULL, 16);
    setProperty("ProductID", 0x0452ULL, 32);
    setProperty("VersionNumber", 1ULL, 32);
    setProperty("Manufacturer", "Apple");

    if (mgmt_page_ != 0u) {
        setProperty("HIDServiceSupport", kOSBooleanTrue);
        ready_ = true;
        return true;
    }

    setProperty("Built-In", kOSBooleanTrue);
    setProperty("DisplayIntegrated", kOSBooleanTrue);
    setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
    setProperty("MaxHoverHeight", static_cast<unsigned long long>(pen_hook::kPenHoverHeight), 32);
    setProperty("MinDigitizerPressureValue", 0ULL, 32);
    setProperty("MaxDigitizerPressureValue", 1ULL, 32);
    setProperty("AccurateMaxDigitizerPressureValue", 1ULL, 32);
    if (OSDictionary *dims = OSDictionary::withCapacity(2)) {
        if (OSNumber *w = OSNumber::withNumber((1711ULL << 16) / 10ULL, 32)) {
            dims->setObject("Width", w);
            w->release();
        }
        if (OSNumber *h = OSNumber::withNumber((2738ULL << 16) / 10ULL, 32)) {
            dims->setObject("Height", h);
            h->release();
        }
        setProperty("SurfaceDimensions", dims);
        dims->release();
    }
    if (OSDictionary *m1 = IOService::serviceMatching("IOHIDInterface")) {
        iface_notifier_ = IOService::addMatchingNotification(
            gIOFirstPublishNotification, m1, &Tb375fcStylusHid::onInterfacePublished, this, nullptr, 1000);
        m1->release();
    }
    if (OSDictionary *m2 = IOService::serviceMatching("IOHIDEventService")) {
        esvc_notifier_ = IOService::addMatchingNotification(
            gIOFirstPublishNotification, m2, &Tb375fcStylusHid::onEventServicePublished, this, nullptr, 1000);
        m2->release();
    }
    ready_ = true;
    return true;
}

void Tb375fcStylusHid::handleStop(IOService *provider) {
    ready_ = false;
    if (iface_notifier_) { iface_notifier_->remove(); iface_notifier_ = nullptr; }
    if (esvc_notifier_)  { esvc_notifier_->remove();  esvc_notifier_ = nullptr; }
    IOHIDDevice::handleStop(provider);
}

OSString *Tb375fcStylusHid::newTransportString() const {
    return OSString::withCString(mgmt_page_ ? "BluetoothLowEnergy" : "SPI");
}
OSString *Tb375fcStylusHid::newManufacturerString() const {
    return OSString::withCString("Apple");
}
OSString *Tb375fcStylusHid::newProductString() const {
    return OSString::withCString(mgmt_page_ ? "Apple Pencil Pro Management" : "Apple Pencil Pro Digitizer");
}
OSNumber *Tb375fcStylusHid::newVendorIDNumber() const { return OSNumber::withNumber(0x004CULL, 32); }
OSNumber *Tb375fcStylusHid::newProductIDNumber() const { return OSNumber::withNumber(0x0452ULL, 32); }
OSNumber *Tb375fcStylusHid::newVersionNumber() const { return OSNumber::withNumber(1ULL, 32); }
OSNumber *Tb375fcStylusHid::newPrimaryUsagePageNumber() const {
    return OSNumber::withNumber(mgmt_page_ ? (unsigned long long)mgmt_page_ : 0x0DULL, 32);
}
OSNumber *Tb375fcStylusHid::newPrimaryUsageNumber() const {
    return OSNumber::withNumber(mgmt_page_ ? (unsigned long long)mgmt_usage_ : 0x01ULL, 32);
}

IOReturn Tb375fcStylusHid::newReportDescriptor(IOMemoryDescriptor **descriptor) const {
    if (!descriptor) return kIOReturnBadArgument;
    if (mgmt_page_ != 0u) {
        const uint8_t mgmt_desc[] = {
            0x06, static_cast<uint8_t>(mgmt_page_ & 0xFFu), static_cast<uint8_t>((mgmt_page_ >> 8) & 0xFFu),
            0x0A, static_cast<uint8_t>(mgmt_usage_ & 0xFFu), static_cast<uint8_t>((mgmt_usage_ >> 8) & 0xFFu),
            0xA1, 0x01, 0x85, 0x01,
            0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x10, 0x81, 0x02,
            0x91, 0x02, 0xC0
        };
        IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(
            mgmt_desc, sizeof(mgmt_desc), kIODirectionNone);
        if (!buf) return kIOReturnNoMemory;
        *descriptor = buf;
        return kIOReturnSuccess;
    }
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(
        kTb375fcStylusHidDesc, sizeof(kTb375fcStylusHidDesc), kIODirectionNone);
    if (!buf) return kIOReturnNoMemory;
    *descriptor = buf;
    return kIOReturnSuccess;
}

IOReturn Tb375fcStylusHid::publishStylus(const nvt_stylus_t *st, nvt_rotation_t rot, bool *in_range_out) {
    if (!ready_ || !st || !report_buf_ || !lock_ || mgmt_page_ != 0u) return kIOReturnNotReady;
    IOLockLock(lock_);

    Tb375fcStylusReport rep;
    memset(&rep, 0, sizeof(rep));
    rep.report_id = 1u;

    const bool in_range = (st->in_range != 0u);
    if (in_range) {
        uint32_t rx = (st->raw_x > 18399u) ? 18399u : (uint32_t)st->raw_x;
        uint32_t ry = (st->raw_y > 29439u) ? 29439u : (uint32_t)st->raw_y;
        uint32_t lx10 = 0, ly10 = 0;
        switch (rot) {
            case NVT_ROT_LANDSCAPE_CW:
                lx10 = ry;
                ly10 = 18399u - rx;
                break;
            case NVT_ROT_LANDSCAPE_CCW:
                lx10 = 29439u - ry;
                ly10 = rx;
                break;
            case NVT_ROT_LANDSCAPE_XY:
                lx10 = ry;
                ly10 = rx;
                break;
            case NVT_ROT_LANDSCAPE_INV:
            default:
                lx10 = 29439u - ry;
                ly10 = 18399u - rx;
                break;
        }
        /* Keep strictly inside CGRect {{0,0},{1472,920}} (1 px inset preserves 48 px edge gestures!). */
        if (lx10 < 10u) lx10 = 10u;
        else if (lx10 > 29429u) lx10 = 29429u;
        if (ly10 < 10u) ly10 = 10u;
        else if (ly10 > 18389u) ly10 = 18389u;

        /* Map portrait native axes (0..18399, 0..29439) to 0..32767 for display-rotation=270. */
        uint16_t hx = static_cast<uint16_t>(((18399u - ly10) * 32767u) / 18399u);
        uint16_t hy = static_cast<uint16_t>((lx10 * 32767u) / 29439u);
        last_hx_ = hx;
        last_hy_ = hy;

        uint32_t p12 = (st->pressure > 4095u) ? 4095u : (uint32_t)st->pressure;
        const bool tip = (st->tip_switch != 0u) || (p12 > 0u);
        uint16_t p14 = tip ? static_cast<uint16_t>((p12 * 16383u) / 4095u) : 0u;
        if (tip && p14 == 0u) p14 = 1u;

        int32_t tx = static_cast<int32_t>(st->tilt_x);
        int32_t ty = static_cast<int32_t>(st->tilt_y);
        if (tx < -60) tx = -60; else if (tx > 60) tx = 60;
        if (ty < -60) ty = -60; else if (ty > 60) ty = 60;

        rep.flags    = static_cast<uint8_t>(0x01u | (tip ? 0x02u : 0x00u)); /* b0=InRange, b1=Tip */
        rep.x        = hx;
        rep.y        = hy;
        rep.pressure = p14;
        rep.tilt_x   = static_cast<int16_t>(tx);
        rep.tilt_y   = static_cast<int16_t>(ty);
        rep.z        = static_cast<uint8_t>(tip ? 0u : 1u); /* discrete hover height Z=1 */
    } else {
        /* Clean out-of-range release at last position. */
        rep.flags    = 0x00u;
        rep.x        = last_hx_;
        rep.y        = last_hy_;
        rep.pressure = 0u;
        rep.tilt_x   = 0;
        rep.tilt_y   = 0;
        rep.z        = 0u;
    }

    IOReturn kr = kIOReturnSuccess;
    if (in_range || prev_in_range_) {
        memcpy(report_buf_->getBytesNoCopy(), &rep, sizeof(rep));
        report_buf_->setLength(sizeof(rep));
        kr = handleReport(report_buf_, kIOHIDReportTypeInput, 0);
    }
    prev_in_range_ = in_range;
    if (in_range_out) *in_range_out = in_range;

    IOLockUnlock(lock_);
    return kr;
}

IOReturn Tb375fcStylusHid::releaseStylus() {
    if (!ready_ || !report_buf_ || !lock_) return kIOReturnNotReady;
    nvt_stylus_t empty;
    memset(&empty, 0, sizeof(empty));
    empty.present = 1u;
    return publishStylus(&empty, NVT_ROT_LANDSCAPE_CW, nullptr);
}

extern "C" {
IOService *tb375fc_stylus_hid_allocate(void);
IOService *tb375fc_stylus_mgmt_hid_allocate(uint32_t page, uint32_t usage);
IOReturn   tb375fc_stylus_hid_send(const nvt_stylus_t *st, nvt_rotation_t rot, bool *in_range_out);
IOReturn   tb375fc_stylus_hid_release(void);
bool       tb375fc_stylus_dispatch_gesture(uint32_t kind, uint32_t flavor, uint32_t phase);
void       tb375fc_stylus_hid_inspect_tree(bool *event_svc_found_out);
}

extern "C" IOService *tb375fc_stylus_hid_allocate(void) {
    Tb375fcStylusHid *dev = new Tb375fcStylusHid;
    gStylusHid = dev;
    return dev;
}

extern "C" IOService *tb375fc_stylus_mgmt_hid_allocate(uint32_t page, uint32_t usage) {
    Tb375fcStylusHid *dev = new Tb375fcStylusHid;
    if (dev) dev->setManagementUsage(page, usage);
    return dev;
}

extern "C" IOReturn tb375fc_stylus_hid_send(const nvt_stylus_t *st, nvt_rotation_t rot, bool *in_range_out) {
    if (!gStylusHid) return kIOReturnNotReady;
    return gStylusHid->publishStylus(st, rot, in_range_out);
}

extern "C" IOReturn tb375fc_stylus_hid_release(void) {
    if (!gStylusHid) return kIOReturnNotReady;
    return gStylusHid->releaseStylus();
}

extern "C" bool tb375fc_stylus_dispatch_gesture(uint32_t kind, uint32_t flavor, uint32_t phase) {
    return pen_hook::dispatchGenericGesture(kind, flavor, phase);
}

extern "C" void tb375fc_stylus_hid_inspect_tree(bool *event_svc_found_out) {
    if (event_svc_found_out) *event_svc_found_out = false;
    if (!gStylusHid) return;
    OSIterator *c_it = gStylusHid->getChildIterator(gIOServicePlane);
    if (!c_it) return;
    while (IORegistryEntry *iface = OSDynamicCast(IORegistryEntry, c_it->getNextObject())) {
        (void)publishPrimaryStylusUsage(iface);
        OSIterator *g_it = iface->getChildIterator(gIOServicePlane);
        if (!g_it) continue;
        while (IORegistryEntry *esvc = OSDynamicCast(IORegistryEntry, g_it->getNextObject())) {
            const char *iface_cls = iface->getMetaClass() ? iface->getMetaClass()->getClassName() : "?";
            const char *esvc_cls  = esvc->getMetaClass() ? esvc->getMetaClass()->getClassName() : "?";
            configurePenEventService(esvc);
            OSNumber *pup = OSDynamicCast(OSNumber, esvc->getProperty("PrimaryUsagePage"));
            OSNumber *pu  = OSDynamicCast(OSNumber, esvc->getProperty("PrimaryUsage"));
            OSNumber *mh  = OSDynamicCast(OSNumber, esvc->getProperty("MaxHoverHeight"));
            OSNumber *mp  = OSDynamicCast(OSNumber, esvc->getProperty("MaxDigitizerPressureValue"));
            IOLog("Tb375fcPencilPro[hid-tree]: iface=%s eventSvc=%s pup=0x%x pu=0x%x hover=%u pmax=%u\n",
                  iface_cls, esvc_cls,
                  pup ? pup->unsigned32BitValue() : 0u,
                  pu  ? pu->unsigned32BitValue()  : 0u,
                  mh  ? mh->unsigned32BitValue()  : 0u,
                  mp  ? mp->unsigned32BitValue()  : 0u);
            if (event_svc_found_out) *event_svc_found_out = true;
        }
        g_it->release();
    }
    c_it->release();
}

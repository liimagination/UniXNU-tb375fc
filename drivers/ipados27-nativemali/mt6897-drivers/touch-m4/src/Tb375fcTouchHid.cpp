/* SPDX-License-Identifier: MIT */
/*
 * TB375FC iPadOS 27.0.1 (24A446) Multi-Touch Digitizer IOHIDDevice subclass.
 *
 * Exposes a 10-finger parallel Multi-Touch Screen (Usage Page 0x0D, Usage 0x04)
 * with physical dimensions 273.8mm x 171.1mm (2944x1840 landscape), stable
 * Contact Identifiers 1..10, Built-In=true, DisplayIntegrated=true, and
 * clean release-at-last-position reporting for AppleUserHIDEventDriver / backboardd.
 */
#include "OriginalHidDeviceABI.h"
#include "Mt6897TouchBoard.h"
#include "Nvt36532Protocol.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <string.h>

/* One Finger Logical Collection (0x0D / 0x22) -> 6 bytes per finger slot:
 *   byte 0: bit0=TipSwitch(0x42), bit1=InRange(0x32), bit2=Confidence(0x47), bits[7:3]=Const(0)
 *   byte 1: Contact Identifier (0x51), 0..15 (always slot_idx + 1 -> 1..10)
 *   bytes 2..3: X (0x01/0x30) Logical 0..2943, Physical 0..2738 (unit cm, exp -2 -> 273.8 mm)
 *   bytes 4..5: Y (0x01/0x31) Logical 0..1839, Physical 0..1711 (unit cm, exp -2 -> 171.1 mm)
 */
#define TB375FC_FINGER_DESC_SLOT \
    0x05, 0x0D,                    /*   Usage Page (Digitizers)            */ \
    0x09, 0x22,                    /*   Usage (Finger)                     */ \
    0xA1, 0x02,                    /*   Collection (Logical)               */ \
    0x15, 0x00,                    /*     Logical Minimum (0)              */ \
    0x25, 0x01,                    /*     Logical Maximum (1)              */ \
    0x75, 0x01,                    /*     Report Size (1)                  */ \
    0x95, 0x01,                    /*     Report Count (1)                 */ \
    0x09, 0x42,                    /*     Usage (Tip Switch)               */ \
    0x81, 0x02,                    /*     Input (Data, Var, Abs)           */ \
    0x09, 0x32,                    /*     Usage (In Range)                 */ \
    0x81, 0x02,                    /*     Input (Data, Var, Abs)           */ \
    0x09, 0x47,                    /*     Usage (Confidence)               */ \
    0x81, 0x02,                    /*     Input (Data, Var, Abs)           */ \
    0x75, 0x05,                    /*     Report Size (5)                  */ \
    0x95, 0x01,                    /*     Report Count (1)                 */ \
    0x81, 0x03,                    /*     Input (Const, Var, Abs)          */ \
    0x09, 0x51,                    /*     Usage (Contact Identifier)       */ \
    0x15, 0x00,                    /*     Logical Minimum (0)              */ \
    0x25, 0x0F,                    /*     Logical Maximum (15)             */ \
    0x75, 0x08,                    /*     Report Size (8)                  */ \
    0x95, 0x01,                    /*     Report Count (1)                 */ \
    0x81, 0x02,                    /*     Input (Data, Var, Abs)           */ \
    0x05, 0x01,                    /*     Usage Page (Generic Desktop)     */ \
    0x55, 0x0E,                    /*     Unit Exponent (-2)               */ \
    0x65, 0x11,                    /*     Unit (SI Linear: cm -> 0.1mm)    */ \
    0x09, 0x30,                    /*     Usage (X)                        */ \
    0x16, 0x00, 0x00,              /*     Logical Minimum (0)              */ \
    0x26, 0x2F, 0x07,              /*     Logical Maximum (1839)           */ \
    0x36, 0x00, 0x00,              /*     Physical Minimum (0)             */ \
    0x46, 0xAF, 0x06,              /*     Physical Maximum (1711 = 171.1mm)*/ \
    0x75, 0x10,                    /*     Report Size (16)                 */ \
    0x95, 0x01,                    /*     Report Count (1)                 */ \
    0x81, 0x02,                    /*     Input (Data, Var, Abs)           */ \
    0x09, 0x31,                    /*     Usage (Y)                        */ \
    0x16, 0x00, 0x00,              /*     Logical Minimum (0)              */ \
    0x26, 0x7F, 0x0B,              /*     Logical Maximum (2943)           */ \
    0x36, 0x00, 0x00,              /*     Physical Minimum (0)             */ \
    0x46, 0xB2, 0x0A,              /*     Physical Maximum (2738 = 273.8mm)*/ \
    0x75, 0x10,                    /*     Report Size (16)                 */ \
    0x95, 0x01,                    /*     Report Count (1)                 */ \
    0x81, 0x02,                    /*     Input (Data, Var, Abs)           */ \
    0x35, 0x00,                    /*     Physical Minimum (0)             */ \
    0x45, 0x00,                    /*     Physical Maximum (0)             */ \
    0x55, 0x00,                    /*     Unit Exponent (0)                */ \
    0x65, 0x00,                    /*     Unit (None)                      */ \
    0xC0                           /*   End Collection (Logical)           */

static const uint8_t kTb375fcTouchHidDesc[] = {
    0x05, 0x0D,                    /* Usage Page (Digitizers)              */
    0x09, 0x04,                    /* Usage (Touch Screen)                 */
    0xA1, 0x01,                    /* Collection (Application)             */
    0x85, 0x01,                    /*   Report ID (1)                      */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 0 (Contact ID 1)              */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 1 (Contact ID 2)              */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 2 (Contact ID 3)              */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 3 (Contact ID 4)              */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 4 (Contact ID 5)              */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 5 (Contact ID 6)              */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 6 (Contact ID 7)              */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 7 (Contact ID 8)              */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 8 (Contact ID 9)              */
    TB375FC_FINGER_DESC_SLOT,      /*   Slot 9 (Contact ID 10)             */
    0xC0                           /* End Collection (Application)         */
};

struct __attribute__((packed)) Tb375fcFingerReport {
    uint8_t  flags;       /* bit0=TipSwitch, bit1=InRange, bit2=Confidence */
    uint8_t  contact_id;  /* 1..10 */
    uint16_t x;           /* 0..2943 */
    uint16_t y;           /* 0..1839 */
};

struct __attribute__((packed)) Tb375fcTouchReport {
    uint8_t report_id;                           /* always 1 */
    Tb375fcFingerReport slots[NVT_MAX_SLOTS];    /* 10 * 6 = 60 bytes */
};

static_assert(sizeof(Tb375fcFingerReport) == 6, "Finger report slot must be 6 bytes");
static_assert(sizeof(Tb375fcTouchReport) == 61, "Touch HID report must be 61 bytes");

class Tb375fcTouchHid : public IOHIDDevice {
    OSDeclareDefaultStructors(Tb375fcTouchHid)

    IOBufferMemoryDescriptor *report_buf_;
    IOLock *lock_;
    bool ready_;
    uint16_t prev_active_mask_;
    uint16_t last_x_[NVT_MAX_SLOTS];
    uint16_t last_y_[NVT_MAX_SLOTS];

public:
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

    IOReturn publishTouchFrame(const nvt_frame_t *frame, uint16_t *active_mask_out);
    IOReturn releaseAllContacts();
};

OSDefineMetaClassAndStructors(Tb375fcTouchHid, IOHIDDevice)

static Tb375fcTouchHid *gTouchHid = nullptr;

bool Tb375fcTouchHid::init(OSDictionary *properties) {
    report_buf_ = nullptr;
    lock_ = nullptr;
    ready_ = false;
    prev_active_mask_ = 0;
    memset(last_x_, 0, sizeof(last_x_));
    memset(last_y_, 0, sizeof(last_y_));
    if (!IOHIDDevice::init(properties)) return false;
    lock_ = IOLockAlloc();
    report_buf_ = IOBufferMemoryDescriptor::withCapacity(sizeof(Tb375fcTouchReport), kIODirectionOutIn, true);
    if (!lock_ || !report_buf_) {
        if (report_buf_) { report_buf_->release(); report_buf_ = nullptr; }
        if (lock_) { IOLockFree(lock_); lock_ = nullptr; }
        return false;
    }
    report_buf_->setLength(sizeof(Tb375fcTouchReport));
    return true;
}

void Tb375fcTouchHid::free() {
    ready_ = false;
    if (report_buf_) { report_buf_->release(); report_buf_ = nullptr; }
    if (lock_) { IOLockFree(lock_); lock_ = nullptr; }
    IOHIDDevice::free();
}

bool Tb375fcTouchHid::handleStart(IOService *provider) {
    if (!IOHIDDevice::handleStart(provider)) return false;
    setProperty("Built-In", kOSBooleanTrue);
    setProperty("DisplayIntegrated", kOSBooleanTrue);
    setProperty("PrimaryUsagePage", 0x0DULL, 32);
    setProperty("PrimaryUsage", 0x04ULL, 32);
    setProperty("ContactCountMaximum", (unsigned long long)NVT_MAX_SLOTS, 32);
    if (OSDictionary *dims = OSDictionary::withCapacity(2)) {
        /* Portrait native surface matching display-rotation=270 (171.1 mm x 273.8 mm) */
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
    ready_ = true;
    return true;
}

void Tb375fcTouchHid::handleStop(IOService *provider) {
    ready_ = false;
    IOHIDDevice::handleStop(provider);
}

OSString *Tb375fcTouchHid::newTransportString() const { return OSString::withCString("SPI"); }
OSString *Tb375fcTouchHid::newManufacturerString() const { return OSString::withCString("Lenovo/Novatek"); }
OSString *Tb375fcTouchHid::newProductString() const { return OSString::withCString("TB375FC NT36532 Touch"); }
OSNumber *Tb375fcTouchHid::newVendorIDNumber() const { return OSNumber::withNumber(0x17EFULL, 32); }
OSNumber *Tb375fcTouchHid::newProductIDNumber() const { return OSNumber::withNumber(0x6532ULL, 32); }
OSNumber *Tb375fcTouchHid::newVersionNumber() const { return OSNumber::withNumber(0x0100ULL, 32); }
OSNumber *Tb375fcTouchHid::newPrimaryUsagePageNumber() const { return OSNumber::withNumber(0x0DULL, 32); } /* Digitizers */
OSNumber *Tb375fcTouchHid::newPrimaryUsageNumber() const { return OSNumber::withNumber(0x04ULL, 32); }     /* Touch Screen */

IOReturn Tb375fcTouchHid::newReportDescriptor(IOMemoryDescriptor **descriptor) const {
    if (!descriptor) return kIOReturnBadArgument;
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(
        kTb375fcTouchHidDesc, sizeof(kTb375fcTouchHidDesc), kIODirectionNone);
    if (!buf) return kIOReturnNoMemory;
    *descriptor = buf;
    return kIOReturnSuccess;
}

IOReturn Tb375fcTouchHid::publishTouchFrame(const nvt_frame_t *frame, uint16_t *active_mask_out) {
    if (!ready_ || !frame || !report_buf_ || !lock_) return kIOReturnNotReady;
    IOLockLock(lock_);

    Tb375fcTouchReport rep;
    memset(&rep, 0, sizeof(rep));
    rep.report_id = 1u;

    uint16_t cur_mask = 0;
    for (uint32_t s = 0; s < NVT_MAX_SLOTS; ++s) {
        rep.slots[s].contact_id = static_cast<uint8_t>(s + 1u);
        rep.slots[s].x = last_x_[s];
        rep.slots[s].y = last_y_[s];
        /* Preserve Confidence=1 on just-lifted contacts so iPadOS treats liftoff as a clean touchEnd. */
        rep.slots[s].flags = ((prev_active_mask_ & (1u << s)) != 0u) ? 0x04u : 0x00u;
    }

    for (uint32_t i = 0; i < frame->contact_count && i < NVT_MAX_SLOTS; ++i) {
        const nvt_contact_t &c = frame->contacts[i];
        if (!c.active || c.slot_id >= NVT_MAX_SLOTS) continue;
        uint8_t s = c.slot_id;
        /* Convert physical landscape panel coords (0..2943, 0..1839) into Portrait native
         * digitizer space (0..1839, 0..2943) so backboardd's display-rotation=270 (w26=1)
         * transform lands 1:1 on the exact touched pixel in LandscapeRight UI!
         * CRITICAL (Run 31): NEVER emit hx==0 (maps to ui_y=920.0) or hy==2943 (maps to
         * ui_x=1472.0), which lie strictly outside CGRect {{0,0},{1472,920}} and get
         * silently dropped by UIKit CGRectContainsPoint hit-testing on bottom/right edges! */
        uint16_t dx = (c.disp_x < 2944u) ? c.disp_x : 2943u;
        uint16_t dy = (c.disp_y < 1840u) ? c.disp_y : 1839u;
        if ((prev_active_mask_ & static_cast<uint16_t>(1u << s)) == 0u) {
            if (dy >= 1828u)      dy = 1837u; /* hx=2 -> ui_y=919.0 pt (< 920.0) */
            else if (dy <= 12u)   dy = 2u;    /* hx=1837 -> ui_y=1.0 pt */
            if (dx <= 12u)        dx = 2u;    /* hy=2 -> ui_x=1.0 pt */
            else if (dx >= 2932u) dx = 2941u; /* hy=2941 -> ui_x=1471.0 pt (< 1472.0) */
        }
        if (dx < 1u) dx = 1u;
        else if (dx > 2942u) dx = 2942u;
        if (dy < 1u) dy = 1u;
        else if (dy > 1838u) dy = 1838u;
        uint16_t hx = static_cast<uint16_t>(1839u - dy);
        uint16_t hy = dx;
        cur_mask |= static_cast<uint16_t>(1u << s);
        last_x_[s] = hx;
        last_y_[s] = hy;
        rep.slots[s].flags = 0x07u; /* TipSwitch(1) | InRange(2) | Confidence(4) */
        rep.slots[s].contact_id = static_cast<uint8_t>(s + 1u);
        rep.slots[s].x = hx;
        rep.slots[s].y = hy;
    }

    /* Skip duplicate all-idle frames so idle SPI reads never flood IOHIDEventSystem. */
    IOReturn kr = kIOReturnSuccess;
    if (cur_mask != 0u || prev_active_mask_ != 0u) {
        memcpy(report_buf_->getBytesNoCopy(), &rep, sizeof(rep));
        report_buf_->setLength(sizeof(rep));
        kr = handleReport(report_buf_, kIOHIDReportTypeInput, 0);
    }
    prev_active_mask_ = cur_mask;
    if (active_mask_out) *active_mask_out = cur_mask;

    IOLockUnlock(lock_);
    return kr;
}

IOReturn Tb375fcTouchHid::releaseAllContacts() {
    if (!ready_ || !report_buf_ || !lock_) return kIOReturnNotReady;
    nvt_frame_t empty;
    memset(&empty, 0, sizeof(empty));
    empty.checksum_ok = 1u;
    return publishTouchFrame(&empty, nullptr);
}

extern "C" {
IOService *tb375fc_touch_hid_allocate(void);
IOReturn   tb375fc_touch_hid_send_frame(const nvt_frame_t *frame, uint16_t *active_mask_out);
IOReturn   tb375fc_touch_hid_release_all(void);
void       tb375fc_touch_hid_inspect_tree(bool *event_svc_found_out);
}

extern "C" IOService *tb375fc_touch_hid_allocate(void) {
    Tb375fcTouchHid *dev = new Tb375fcTouchHid;
    gTouchHid = dev;
    return dev;
}

extern "C" IOReturn tb375fc_touch_hid_send_frame(const nvt_frame_t *frame, uint16_t *active_mask_out) {
    if (!gTouchHid) return kIOReturnNotReady;
    return gTouchHid->publishTouchFrame(frame, active_mask_out);
}

extern "C" IOReturn tb375fc_touch_hid_release_all(void) {
    if (!gTouchHid) return kIOReturnNotReady;
    return gTouchHid->releaseAllContacts();
}

extern "C" void tb375fc_touch_hid_inspect_tree(bool *event_svc_found_out) {
    if (event_svc_found_out) *event_svc_found_out = false;
    if (!gTouchHid) return;
    OSIterator *c_it = gTouchHid->getChildIterator(gIOServicePlane);
    if (!c_it) return;
    while (IORegistryEntry *iface = OSDynamicCast(IORegistryEntry, c_it->getNextObject())) {
        OSIterator *g_it = iface->getChildIterator(gIOServicePlane);
        if (!g_it) continue;
        while (IORegistryEntry *esvc = OSDynamicCast(IORegistryEntry, g_it->getNextObject())) {
            const char *iface_cls = iface->getMetaClass() ? iface->getMetaClass()->getClassName() : "?";
            const char *esvc_cls  = esvc->getMetaClass() ? esvc->getMetaClass()->getClassName() : "?";
            OSNumber *pup = OSDynamicCast(OSNumber, esvc->getProperty("PrimaryUsagePage"));
            OSNumber *pu  = OSDynamicCast(OSNumber, esvc->getProperty("PrimaryUsage"));
            OSBoolean *bi = OSDynamicCast(OSBoolean, esvc->getProperty("Built-In"));
            OSBoolean *di = OSDynamicCast(OSBoolean, esvc->getProperty("DisplayIntegrated"));
            uint32_t pup_v = pup ? pup->unsigned32BitValue() : 0u;
            uint32_t pu_v  = pu  ? pu->unsigned32BitValue()  : 0u;
            bool bi_v = (bi == kOSBooleanTrue);
            bool di_v = (di == kOSBooleanTrue);
            /* Ensure backboardd digitizer classification properties are populated on the matched event service. */
            bool patched = false;
            if (!bi_v) { esvc->setProperty("Built-In", kOSBooleanTrue); patched = true; }
            if (!di_v) { esvc->setProperty("DisplayIntegrated", kOSBooleanTrue); patched = true; }
            if (pup_v != 0x0Du) { esvc->setProperty("PrimaryUsagePage", 0x0DULL, 32); patched = true; }
            if (pu_v != 0x04u)  { esvc->setProperty("PrimaryUsage", 0x04ULL, 32); patched = true; }
            IOLog("Tb375fcTouch[hid-tree]: iface=%s eventSvc=%s pup=0x%x pu=0x%x bi=%d di=%d patched=%d\n",
                  iface_cls, esvc_cls, pup_v, pu_v, (int)bi_v, (int)di_v, (int)patched);
            if (event_svc_found_out) *event_svc_found_out = true;
        }
        g_it->release();
    }
    c_it->release();
}

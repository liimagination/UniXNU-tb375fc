#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build M4 NT36532 Multi-Touch Digitizer driver (m2d-root/touch-m4/libTb375fcTouch.m4.a)
for TB375FC iPadOS 27.0.1 (24A446, arm64e).

Strictly isolated inside local-artifacts/ipados27-bringup/m2d-root/touch-m4/.
  - Reuses hardware-verified TB375FC MT6897 SPI2 + EINT9 + NT36532 protocol (read-only inputs).
  - Embeds Tianma NT36532 firmware (novatek_ts_fw_tm.bin, 245,760 B) directly into kernel rodata
    so touch brings up instantaneously with zero VFS path dependency.
  - Subclasses 24A446 IOHIDDevice (207 slots, sizeof == 0xd0, ALL 19 base overrides < 168,
    pure slot 180 newReportDescriptor, slot 181 handleReport) with full PAC & BTI/B audit.
  - Exposes a 10-finger Multi-Touch Digitizer Touch Screen (Usage Page 0x0D / Usage 0x04)
    HID report descriptor with Built-In=true, DisplayIntegrated=true, SurfaceDimensions,
    stable Contact Identifiers 1..10, and clean lift-at-last-coord handling for iPadOS 27 backboardd.
"""
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import struct
import subprocess

HERE = Path(__file__).resolve().parent
BRINGUP = HERE.parent
WORKSPACE = BRINGUP.parents[1]
STAGE4_DIR = BRINGUP / "stage4-drivers"
MACOS_BASE = WORKSPACE / "local-artifacts/macos27-firstboot"
TOUCH_PREP = MACOS_BASE / "touch-prep"
TOUCH_FIX = MACOS_BASE / "ram-expansion/kernel/touch-fix"
FW_TM_BIN = MACOS_BASE / "ram-expansion/desktop/novatek_ts_fw_tm.bin"
KC_PATH = WORKSPACE / "UniXNU/out/ipsw/24A446/kernelcache.decompressed"

OUT_DIR = HERE / "touch-m4"
SRC_DIR = OUT_DIR / "src"
OBJS_DIR = OUT_DIR / "objs"

IOHID_SLOTS = 207
IOSERVICE_SLOTS = 168
PURE_SLOT = 180  # IOHIDDevice::newReportDescriptor


def load_stage4():
    spec = importlib.util.spec_from_file_location("stage4_builder", STAGE4_DIR / "build-stage4-drivers.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def generate_embedded_fw_header(fw_path: Path, out_hdr: Path) -> tuple[int, str]:
    raw = fw_path.read_bytes()
    assert len(raw) == 245760, f"Unexpected novatek_ts_fw_tm.bin size: {len(raw)}"
    digest = sha256_bytes(raw)
    lines = [
        "/* Auto-generated embedded Tianma NT36532 touch firmware (read-only from novatek_ts_fw_tm.bin). */",
        f"/* sha256={digest} len={len(raw)} */",
        "#pragma once",
        "#include <stddef.h>",
        "#include <stdint.h>",
        f"static const size_t kNvtFwTmLen = {len(raw)}u;",
        "static const uint8_t kNvtFwTm[] = {",
    ]
    for off in range(0, len(raw), 16):
        chunk = raw[off : off + 16]
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    out_hdr.write_text("\n".join(lines) + "\n")
    return len(raw), digest


def generate_hid_abi_header(out_hdr: Path):
    """Exact 207-slot 24A446 IOHIDDevice ABI header (ALL 19 base overrides + slots 168..206)."""
    lines = [
        "/* SPDX-License-Identifier: MIT */",
        "/* Auto-generated from iPadOS 27.0.1 (24A446) arm64e IOHIDFamily vtable (207 slots, 0xd0 B). */",
        "#pragma once",
        "#include <IOKit/IOService.h>",
        "#include <IOKit/IOMemoryDescriptor.h>",
        "",
        "typedef enum {",
        "    kIOHIDReportTypeInput = 0,",
        "    kIOHIDReportTypeOutput = 1,",
        "    kIOHIDReportTypeFeature = 2,",
        "    kIOHIDReportTypeCount",
        "} IOHIDReportType;",
        "",
        "class IOHIDDevice : public IOService {",
        "    OSDeclareAbstractStructors(IOHIDDevice)",
        "    unsigned char originalPrivate[0xd0 - sizeof(IOService)];",
        "public:",
        "    using IOService::setProperty;",
        "    /* ALL 16 non-dtor/metaClass IOService base overrides (< 168) in 24A446 IOHIDDevice: */",
        "    IOReturn Dispatch(IORPC) APPLE_KEXT_OVERRIDE;",
        "    void free() APPLE_KEXT_OVERRIDE;",
        "    bool init(OSDictionary *properties = nullptr) APPLE_KEXT_OVERRIDE;",
        "    bool setProperty(const OSSymbol *aKey, OSObject *anObject) APPLE_KEXT_OVERRIDE;",
        "    bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;",
        "    bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) APPLE_KEXT_OVERRIDE;",
        "    IOReturn configureReport(IOReportChannelList *channels, IOReportConfigureAction action, void *result, void *destination) APPLE_KEXT_OVERRIDE;",
        "    IOReturn updateReport(IOReportChannelList *channels, IOReportUpdateAction action, void *result, void *destination) APPLE_KEXT_OVERRIDE;",
        "    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;",
        "    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;",
        "    bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) APPLE_KEXT_OVERRIDE;",
        "    void handleClose(IOService *forClient, IOOptionBits options) APPLE_KEXT_OVERRIDE;",
        "    bool handleIsOpen(const IOService *forClient) const APPLE_KEXT_OVERRIDE;",
        "    bool matchPropertyTable(OSDictionary *table, SInt32 *score) APPLE_KEXT_OVERRIDE;",
        "    IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) APPLE_KEXT_OVERRIDE;",
        "    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;",
        "",
        "    /* 24A446 IOHIDDevice slots 168..206: */",
        "    virtual bool handleStart(IOService *provider);",
        "    virtual void handleStop(IOService *provider);",
        '    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_170();',
        "    virtual OSString *newTransportString() const;",
        "    virtual OSString *newManufacturerString() const;",
        "    virtual OSString *newProductString() const;",
        "    virtual OSNumber *newVendorIDNumber() const;",
        "    virtual OSNumber *newProductIDNumber() const;",
        "    virtual OSNumber *newVersionNumber() const;",
        '    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_177();',
        "    virtual OSNumber *newPrimaryUsageNumber() const;",
        "    virtual OSNumber *newPrimaryUsagePageNumber() const;",
        "    virtual IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const = 0;",
        "    virtual IOReturn handleReport(IOMemoryDescriptor *report, IOHIDReportType reportType = kIOHIDReportTypeInput, IOOptionBits options = 0);",
    ]
    for slot in range(182, IOHID_SLOTS):
        lines.append(
            f'    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_{slot}();'
        )
    lines.extend([
        "};",
        'static_assert(sizeof(IOHIDDevice) == 0xd0, "24A446 IOHIDDevice instance size must be 0xd0");',
        "",
    ])
    out_hdr.write_text("\n".join(lines))


def generate_touch_hid_cpp(out_cpp: Path):
    """Generate iPadOS 27.0.1 Multi-Touch Digitizer (0x0D / 0x04) IOHIDDevice subclass."""
    src = r'''/* SPDX-License-Identifier: MIT */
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
'''
    out_cpp.write_text(src)


def generate_stylus_hid_cpp(out_cpp: Path):
    """Generate iPadOS 27.0.1 Native Apple Pencil Pro (24A446) Digitizer + Management IOHIDDevice subclass."""
    src = r'''/* SPDX-License-Identifier: MIT */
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
'''
    out_cpp.write_text(src)


def generate_touch_probe_cpp(out_cpp: Path):
    """Generate TB375FC iPadOS 27.0.1 MT6897 SPI2 + EINT9 + NT36532 Touch Probe with embedded FW."""
    src = r'''/* SPDX-License-Identifier: MIT */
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

static void touchWorkerBody(void) {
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
        const uint64_t esd_interval_ms = disp_off ? 15000u : 2000u;
        bool idle_esd_poll = !active && (loop_ms >= last_spi_ms) && ((loop_ms - last_spi_ms) >= esd_interval_ms);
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
        uint32_t sleep_ms = (active_mask != 0u || stylus_in_range || irq) ? 1u : (disp_off ? 50u : 6u);
        IOSleep(sleep_ms);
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
'''
    out_cpp.write_text(src)


def generate_buttons_hid_cpp(out_cpp: Path):
    """Generate iPadOS 27.0.1 Consumer Control Hardware Buttons (0x0C / 0x01) IOHIDDevice subclass."""
    src = r'''/* SPDX-License-Identifier: MIT */
/*
 * TB375FC iPadOS 27.0.1 (24A446) Hardware Buttons IOHIDDevice subclass.
 *
 * Exposes a pure Built-In Consumer Control HID device (Usage Page 0x0C, Usage 0x01)
 * with NO Keyboard (0x01/0x06) collection (so iPadOS never suppresses the on-screen
 * virtual keyboard), matching AppleUserHIDDrivers.dext directly via DeviceUsagePage=12:
 *   Report ID 1 (2 bytes: { 0x01, mask }):
 *     bit 0 (0x01): Consumer Usage 0x40 (Menu)
 *     bit 1 (0x02): Consumer Usage 0x30 (Power / Hold / Lock-Wake)
 *     bit 2 (0x04): Consumer Usage 0xE9 (Volume Increment)
 *     bit 3 (0x08): Consumer Usage 0xEA (Volume Decrement)
 */
#include "OriginalHidDeviceABI.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <stdint.h>
#include <string.h>

static const uint8_t kTb375fcButtonsHidDesc[] = {
    0x05, 0x0C,        /* Usage Page (Consumer)                  */
    0x09, 0x01,        /* Usage (Consumer Control)               */
    0xA1, 0x01,        /* Collection (Application)               */
    0x85, 0x01,        /*   Report ID (1)                        */
    0x75, 0x01,        /*   Report Size (1)                      */
    0x95, 0x01,        /*   Report Count (1)                     */
    0x81, 0x03,        /*   Input (Const, bit 0 pad — NO physical Menu/Home button on TB375FC!) */
    0x15, 0x00,        /*   Logical Minimum (0)                  */
    0x25, 0x01,        /*   Logical Maximum (1)                  */
    0x75, 0x01,        /*   Report Size (1)                      */
    0x95, 0x03,        /*   Report Count (3)                     */
    0x09, 0x30,        /*   Usage (Power)             bit 1 0x02 */
    0x09, 0xE9,        /*   Usage (Volume Increment)  bit 2 0x04 */
    0x09, 0xEA,        /*   Usage (Volume Decrement)  bit 3 0x08 */
    0x81, 0x02,        /*   Input (Data, Var, Abs)               */
    0x75, 0x04,        /*   Report Size (4)                      */
    0x95, 0x01,        /*   Report Count (1)                     */
    0x81, 0x03,        /*   Input (Const, Var, Abs)              */
    0xC0               /* End Collection                         */
};

struct __attribute__((packed)) Tb375fcButtonsReport {
    uint8_t report_id; /* always 1 */
    uint8_t mask;      /* bit0=Menu, bit1=Power, bit2=VolUp, bit3=VolDown */
};
static_assert(sizeof(Tb375fcButtonsReport) == 2, "Buttons HID report must be 2 bytes");

/* Keep Sensor/Device Orientation as the application usage. The nested
 * physical collection also contributes 0xff0c/0x03 to DeviceUsagePairs,
 * which the 24A446 generic AppleUserHIDEventDriver personality matches.
 * That driver parses motion usages 0x64..0x6a as discrete directions. */
static const uint8_t kTb375fcRotationHidDesc[] = {
    0x05, 0x20,        /* Usage Page (Sensor) */
    0x09, 0x8a,        /* Usage (Device Orientation) */
    0xa1, 0x01,        /* Collection (Application) */
    0x85, 0x01,        /*   Report ID (1) */
    0x06, 0x0c, 0xff,  /*   Usage Page (AppleVendorMotion) */
    0x09, 0x03,        /*   Usage (Apple motion collection) */
    0xa1, 0x00,        /*   Collection (Physical) */
    0x19, 0x64,        /*   Usage Minimum (Ambiguous) */
    0x29, 0x6a,        /*   Usage Maximum (Face Down) */
    0x15, 0x00,        /*   Logical Minimum (0) */
    0x25, 0x01,        /*   Logical Maximum (1) */
    0x75, 0x01,        /*   Report Size (1 bit) */
    0x95, 0x07,        /*   Report Count (7 directions) */
    0x81, 0x02,        /*   Input (Data, Variable, Absolute) */
    0x95, 0x01,        /*   Report Count (1) */
    0x81, 0x03,        /*   Input (Constant) */
    0xc0, 0xc0,
};

class Tb375fcButtonsHid : public IOHIDDevice {
    OSDeclareDefaultStructors(Tb375fcButtonsHid)

    IOBufferMemoryDescriptor *report_buf_;
    IOLock *lock_;
    bool ready_;
    bool rotation_;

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

    IOReturn publishInput(uint8_t mask);
};

OSDefineMetaClassAndStructors(Tb375fcButtonsHid, IOHIDDevice)

static Tb375fcButtonsHid *gButtonsHid = nullptr;
static Tb375fcButtonsHid *gRotationHid = nullptr;

bool Tb375fcButtonsHid::init(OSDictionary *properties) {
    report_buf_ = nullptr;
    lock_ = nullptr;
    ready_ = false;
    rotation_ = properties && properties->getObject("Tb375fcRotation") == kOSBooleanTrue;
    if (!IOHIDDevice::init(properties)) return false;
    lock_ = IOLockAlloc();
    report_buf_ = IOBufferMemoryDescriptor::withCapacity(sizeof(Tb375fcButtonsReport), kIODirectionOutIn, true);
    if (!lock_ || !report_buf_) {
        if (report_buf_) { report_buf_->release(); report_buf_ = nullptr; }
        if (lock_) { IOLockFree(lock_); lock_ = nullptr; }
        return false;
    }
    report_buf_->setLength(sizeof(Tb375fcButtonsReport));
    return true;
}

void Tb375fcButtonsHid::free() {
    ready_ = false;
    if (report_buf_) { report_buf_->release(); report_buf_ = nullptr; }
    if (lock_) { IOLockFree(lock_); lock_ = nullptr; }
    IOHIDDevice::free();
}

bool Tb375fcButtonsHid::handleStart(IOService *provider) {
    if (!IOHIDDevice::handleStart(provider)) return false;
    setProperty("Built-In", kOSBooleanTrue);
    setProperty("PrimaryUsagePage", rotation_ ? 0x20ULL : 0x0cULL, 32);
    setProperty("PrimaryUsage", rotation_ ? 0x8aULL : 0x01ULL, 32);
    setProperty("CountryCode", 0ULL, 32);
    ready_ = true;
    return true;
}

void Tb375fcButtonsHid::handleStop(IOService *provider) {
    ready_ = false;
    IOHIDDevice::handleStop(provider);
}

OSString *Tb375fcButtonsHid::newTransportString() const { return OSString::withCString(rotation_ ? "Virtual" : "SPMI"); }
OSString *Tb375fcButtonsHid::newManufacturerString() const { return OSString::withCString("Lenovo/MediaTek"); }
OSString *Tb375fcButtonsHid::newProductString() const {
    return OSString::withCString(rotation_ ? "TB375FC Device Orientation" : "TB375FC Hardware Buttons");
}
OSNumber *Tb375fcButtonsHid::newVendorIDNumber() const { return OSNumber::withNumber(0x17EFULL, 32); }
OSNumber *Tb375fcButtonsHid::newProductIDNumber() const { return OSNumber::withNumber(rotation_ ? 0x0375ULL : 0x6363ULL, 32); }
OSNumber *Tb375fcButtonsHid::newVersionNumber() const { return OSNumber::withNumber(0x0100ULL, 32); }
OSNumber *Tb375fcButtonsHid::newPrimaryUsagePageNumber() const { return OSNumber::withNumber(rotation_ ? 0x20ULL : 0x0cULL, 32); }
OSNumber *Tb375fcButtonsHid::newPrimaryUsageNumber() const { return OSNumber::withNumber(rotation_ ? 0x8aULL : 0x01ULL, 32); }

IOReturn Tb375fcButtonsHid::newReportDescriptor(IOMemoryDescriptor **descriptor) const {
    if (!descriptor) return kIOReturnBadArgument;
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(
        rotation_ ? kTb375fcRotationHidDesc : kTb375fcButtonsHidDesc,
        rotation_ ? sizeof(kTb375fcRotationHidDesc) : sizeof(kTb375fcButtonsHidDesc),
        kIODirectionNone);
    if (!buf) return kIOReturnNoMemory;
    *descriptor = buf;
    return kIOReturnSuccess;
}

IOReturn Tb375fcButtonsHid::publishInput(uint8_t mask) {
    if (!ready_ || !report_buf_ || !lock_) return kIOReturnNotReady;
    IOLockLock(lock_);
    Tb375fcButtonsReport rep;
    rep.report_id = 1u;
    rep.mask = mask;
    memcpy(report_buf_->getBytesNoCopy(), &rep, sizeof(rep));
    report_buf_->setLength(sizeof(rep));
    IOReturn kr = handleReport(report_buf_, kIOHIDReportTypeInput, 0);
    IOLockUnlock(lock_);
    return kr;
}

extern "C" {
IOService *tb375fc_buttons_hid_allocate(void);
void       tb375fc_buttons_hid_online(IOService *device, bool rotation);
IOReturn   tb375fc_buttons_hid_send_mask(uint8_t mask);
IOReturn   tb375fc_rotation_hid_send(bool landscape);
bool       tb375fc_buttons_hid_inspect_tree(bool rotation);
}

extern "C" IOService *tb375fc_buttons_hid_allocate(void) {
    return new Tb375fcButtonsHid;
}

extern "C" void tb375fc_buttons_hid_online(IOService *device, bool rotation) {
    Tb375fcButtonsHid *hid = static_cast<Tb375fcButtonsHid *>(device);
    if (rotation) gRotationHid = hid;
    else gButtonsHid = hid;
}

extern "C" IOReturn tb375fc_buttons_hid_send_mask(uint8_t mask) {
    if (!gButtonsHid) return kIOReturnNotReady;
    return gButtonsHid->publishInput(mask & 0x0fu);
}

extern "C" IOReturn tb375fc_rotation_hid_send(bool landscape) {
    if (!gRotationHid) return kIOReturnNotReady;
    const uint8_t usage = landscape ? 0x67u : 0x65u;
    return gRotationHid->publishInput(1u << (usage - 0x64u));
}

extern "C" bool tb375fc_buttons_hid_inspect_tree(bool rotation) {
    Tb375fcButtonsHid *hid = rotation ? gRotationHid : gButtonsHid;
    if (!hid) return false;
    OSIterator *c_it = hid->getChildIterator(gIOServicePlane);
    if (!c_it) return false;
    bool found = false;
    while (IORegistryEntry *iface = OSDynamicCast(IORegistryEntry, c_it->getNextObject())) {
        OSIterator *g_it = iface->getChildIterator(gIOServicePlane);
        if (!g_it) continue;
        while (IORegistryEntry *esvc = OSDynamicCast(IORegistryEntry, g_it->getNextObject())) {
            if (rotation) {
                OSObject *orientation = esvc->copyProperty("DeviceOrientation");
                if (!orientation) continue;
                orientation->release();
            }
            OSObject *pup_obj = esvc->copyProperty("PrimaryUsagePage");
            OSObject *pu_obj  = esvc->copyProperty("PrimaryUsage");
            OSObject *bi_obj  = esvc->copyProperty("Built-In");
            OSNumber *pup_num = OSDynamicCast(OSNumber, pup_obj);
            OSNumber *pu_num  = OSDynamicCast(OSNumber, pu_obj);
            uint32_t pup = pup_num ? pup_num->unsigned32BitValue() : 0u;
            uint32_t pu  = pu_num  ? pu_num->unsigned32BitValue()  : 0u;
            bool bi = (bi_obj == kOSBooleanTrue);
            bool patched = false;
            if (!bi) {
                iface->setProperty("Built-In", kOSBooleanTrue);
                esvc->setProperty("Built-In", kOSBooleanTrue);
                patched = true;
            }
            IOLog("%s[hid-tree]: iface=%s eventSvc=%s pup=0x%x pu=0x%x bi=%u patched=%u\n",
                  rotation ? "Tb375fcRotation" : "Tb375fcButtons",
                  iface->getMetaClass()->getClassName(),
                  esvc->getMetaClass()->getClassName(),
                  pup, pu, (unsigned)bi, (unsigned)patched);
            found = true;
            OSSafeReleaseNULL(pup_obj);
            OSSafeReleaseNULL(pu_obj);
            OSSafeReleaseNULL(bi_obj);
        }
        g_it->release();
    }
    c_it->release();
    return found;
}
'''
    out_cpp.write_text(src)


def generate_buttons_probe_cpp(out_cpp: Path):
    """Generate TB375FC MT6897 PMIF/MT6363 + KPD physical buttons driver."""
    src = r'''/* SPDX-License-Identifier: MIT */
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
static uint32_t gRotationEnabled;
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
        if (rotation_ready) {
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
                IOReturn rc = tb375fc_rotation_hid_send(next_landscape);
                if (rc == kIOReturnSuccess) landscape = next_landscape;
                IOLog("Tb375fcRotation: requested orientation=%s source=%s HID rc=0x%x\n",
                      next_landscape ? "landscape-left" : "portrait",
                      chord_toggle ? "volume" : "usb-cdc", rc);
            }
        }

        if (button_mask != prev_mask) {
            uint8_t old_mask = prev_mask;
            prev_mask = button_mask;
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
'''
    out_cpp.write_text(src)


def patch_object_blraa(obj_bytes: bytearray, div_remap: dict[int, tuple[int, int]]) -> list[tuple[str, str, int, str, str]]:
    """Scan __TEXT,__text for movk x16/x17, #div, lsl #48 followed by blraa/braa and align to 24A446 ABI."""
    if not div_remap:
        return []
    off = 32
    ncmds = struct.unpack_from("<I", obj_bytes, 16)[0]
    text_va = text_sz = text_fo = None
    for _ in range(ncmds):
        k, sz = struct.unpack_from("<II", obj_bytes, off)
        if k == 0x19:
            sc = struct.unpack_from("<I", obj_bytes, off + 64)[0]
            for i in range(sc):
                at = off + 72 + i * 80
                sname = obj_bytes[at : at + 16].split(b"\x00", 1)[0].decode("latin1")
                sva, ssz, sfo = struct.unpack_from("<QQI", obj_bytes, at + 32)
                if sname == "__text":
                    text_va, text_sz, text_fo = sva, ssz, sfo
        off += sz
    if text_fo is None:
        return []
    patched = []
    for p in range(0, text_sz - 4, 4):
        fo = text_fo + p
        insn, next_insn = struct.unpack_from("<II", obj_bytes, fo)
        if (insn & 0xFFE0001E) == 0xF2E00010:
            rd = insn & 0x1F
            imm16 = (insn >> 5) & 0xFFFF
            if (next_insn & 0xFFDFFC00) == 0xD71F0800 and (next_insn & 0x1F) == rd and imm16 in div_remap:
                slot_idx, apple_div = div_remap[imm16]
                struct.pack_into("<I", obj_bytes, fo, (insn & ~(0xFFFF << 5)) | (apple_div << 5))
                kind = "blraa" if (next_insn & 0x00200000) else "braa"
                patched.append((hex(text_va + p), kind, slot_idx, hex(imm16), hex(apple_div)))
    return patched


def audit_hid_subclass(
    s4,
    hid_o: Path,
    probe_o: Path,
    cls_len: int,
    cls_name: str,
    target_slots,
    ioservice_slots,
    k_lo: int,
    k_hi: int,
    out_pac_o: Path,
):
    """Audit all 207 vtable slots & PAC diversities of an IOHIDDevice subclass against 24A446."""
    vt_sym = f"__ZTV{cls_len}{cls_name}"
    zn_prefix = f"__ZN{cls_len}{cls_name}"
    znk_prefix = f"__ZNK{cls_len}{cls_name}"
    expected_owned = {
        0: f"{zn_prefix}D1Ev",
        1: f"{zn_prefix}D0Ev",
        7: f"{znk_prefix}12getMetaClassEv",
        14: f"{zn_prefix}4freeEv",
        21: f"{zn_prefix}4initEP12OSDictionary",
        168: f"{zn_prefix}11handleStartEP9IOService",
        169: f"{zn_prefix}10handleStopEP9IOService",
        171: f"{znk_prefix}18newTransportStringEv",
        172: f"{znk_prefix}21newManufacturerStringEv",
        173: f"{znk_prefix}16newProductStringEv",
        174: f"{znk_prefix}17newVendorIDNumberEv",
        175: f"{znk_prefix}18newProductIDNumberEv",
        176: f"{znk_prefix}16newVersionNumberEv",
        178: f"{znk_prefix}21newPrimaryUsageNumberEv",
        179: f"{znk_prefix}25newPrimaryUsagePageNumberEv",
        180: f"{znk_prefix}19newReportDescriptorEPP18IOMemoryDescriptor",
    }

    hid_bytes = bytearray(hid_o.read_bytes())
    compiled, _, symoff, symcount, strings = s4.parse_object_vtable(bytes(hid_bytes), vt_sym)
    assert len(compiled) == IOHID_SLOTS, f"{cls_name}: expected {IOHID_SLOTS} vtable slots, got {len(compiled)}"

    legacy_sym = "__ZN15OSMetaClassBase25_RESERVEDOSMetaClassBase3Ev"
    dispatch_sym = "__ZN15OSMetaClassBase8DispatchE5IORPC"
    slot16_repaired = False
    if compiled[16][0] == legacy_sym:
        dispatch_indices = []
        for idx in range(symcount):
            strx, kind, _, _, _ = struct.unpack_from("<IBBHQ", hid_bytes, symoff + 16 * idx)
            at = strings + strx
            nm = hid_bytes[at : hid_bytes.index(b"\0", at)].decode()
            if kind == 1 and nm == dispatch_sym:
                dispatch_indices.append(idx)
        assert len(dispatch_indices) == 1, f"{cls_name}: expected 1 undefined {dispatch_sym}, got {dispatch_indices}"
        reloc_off = compiled[16][2]
        orig_word = struct.unpack_from("<I", hid_bytes, reloc_off)[0]
        struct.pack_into("<I", hid_bytes, reloc_off, (orig_word & 0xFF000000) | dispatch_indices[0])
        slot16_repaired = True
        compiled, _, _, _, _ = s4.parse_object_vtable(bytes(hid_bytes), vt_sym)

    off = 32
    commands = []
    for _ in range(struct.unpack_from("<I", hid_bytes, 16)[0]):
        k, sz = struct.unpack_from("<II", hid_bytes, off)
        commands.append((k, off, sz))
        off += sz
    (symtab,) = [o for k, o, _ in commands if k == 2]
    symoff, symcount, strings, _ = struct.unpack_from("<4I", hid_bytes, symtab + 8)
    vt_va = None
    for i in range(symcount):
        strx, _, _, _, va = struct.unpack_from("<IBBHQ", hid_bytes, symoff + 16 * i)
        at = strings + strx
        if hid_bytes[at : hid_bytes.index(b"\0", at)].decode() == vt_sym:
            vt_va = va
            break
    sec_va = sec_fo = None
    for k, o, _ in commands:
        if k == 0x19:
            sc = struct.unpack_from("<I", hid_bytes, o + 64)[0]
            for i in range(sc):
                at = o + 72 + i * 80
                sva, ssz, sfo = struct.unpack_from("<QQI", hid_bytes, at + 32)
                if sva <= vt_va < sva + ssz:
                    sec_va, sec_fo = sva, sfo
    assert vt_va is not None and sec_fo is not None

    slot_func_bindings = {}
    parent_vt_specs = []
    missed_hid_slots = []
    owned_slots = []
    div_remap = {}
    patched_opaque = 0

    for idx, ((sym_name, raw_qword, _), (tgt_va, auth, key, div, addr_div)) in enumerate(zip(compiled, target_slots)):
        if idx in expected_owned:
            assert sym_name == expected_owned[idx], f"{cls_name} slot {idx}: got {sym_name}, expected {expected_owned[idx]}"
        exact_qword = (auth << 63) | (key << 49) | (addr_div << 48) | (div << 32)
        clang_div = (raw_qword >> 32) & 0xFFFF
        if idx < IOSERVICE_SLOTS or idx in expected_owned or idx == 181:
            assert raw_qword == exact_qword, (
                f"{cls_name} CRITICAL PAC mismatch on real slot {idx} ({sym_name}): "
                f"clang_div={hex(clang_div)} != kc_div={hex(div)} (raw={hex(raw_qword)} vs {hex(exact_qword)})"
            )
        elif raw_qword != exact_qword:
            div_remap[clang_div] = (idx, div)
            q_fo = sec_fo + (vt_va + 16 + idx * 8 - sec_va)
            struct.pack_into("<Q", hid_bytes, q_fo, exact_qword)
            patched_opaque += 1

        if sym_name.startswith((zn_prefix, znk_prefix)):
            owned_slots.append(idx)
            if idx == PURE_SLOT or idx < 2 or not (k_lo <= tgt_va < k_hi):
                fallback = ioservice_slots[idx] if (2 <= idx < IOSERVICE_SLOTS and idx != PURE_SLOT) else "___cxa_pure_virtual"
                parent_vt_specs.append((fallback, div))
            else:
                p_stub = f"__unixnu_IOHIDDevice_slot_{idx}"
                slot_func_bindings[p_stub] = tgt_va
                parent_vt_specs.append((p_stub, div))
        else:
            if "11IOHIDDevice" in sym_name:
                if k_lo <= tgt_va < k_hi:
                    slot_func_bindings[sym_name] = tgt_va
                    parent_vt_specs.append((sym_name, div))
                else:
                    fallback = ioservice_slots[idx] if idx < IOSERVICE_SLOTS else "___cxa_pure_virtual"
                    parent_vt_specs.append((fallback, div))
            else:
                if k_lo <= tgt_va < k_hi:
                    missed_hid_slots.append((idx, sym_name, hex(tgt_va)))
                parent_vt_specs.append((sym_name, div))

    assert not missed_hid_slots, f"{cls_name} CRITICAL: missed IOHIDFamily overrides: {missed_hid_slots}"
    assert owned_slots == sorted(expected_owned.keys()), f"{cls_name} unexpected owned slots: {owned_slots}"

    hid_blraa_patched = patch_object_blraa(hid_bytes, div_remap)
    out_pac_o.write_bytes(bytes(hid_bytes))
    s4.KERNEL_TARGET.check_object(out_pac_o.read_bytes(), out_pac_o.name)

    probe_bytes = bytearray(probe_o.read_bytes())
    probe_blraa_patched = patch_object_blraa(probe_bytes, div_remap)
    if probe_blraa_patched:
        probe_o.write_bytes(bytes(probe_bytes))
        s4.KERNEL_TARGET.check_object(probe_o.read_bytes(), probe_o.name)

    verified_slots, _, _, _, _ = s4.parse_object_vtable(out_pac_o.read_bytes(), vt_sym)
    for idx, ((sym_name, rq, _), (_, auth, key, div, addr_div)) in enumerate(zip(verified_slots, target_slots)):
        assert rq == ((auth << 63) | (key << 49) | (addr_div << 48) | (div << 32)), f"{cls_name} post-verify slot {idx} PAC mismatch"
        assert sym_name != "___cxa_pure_virtual", f"{cls_name} pure virtual remained at slot {idx}"

    print(
        f"      PASS[{cls_name}]: ALL {IOHID_SLOTS} slots verified (0 missed overrides, 0 real-slot PAC mismatches, "
        f"{patched_opaque} opaque aligned, slot16_repaired={slot16_repaired}, "
        f"blraa={len(hid_blraa_patched)}+{len(probe_blraa_patched)})",
        flush=True,
    )
    return {
        "slot_func_bindings": slot_func_bindings,
        "parent_vt_specs": parent_vt_specs,
        "owned_slots": owned_slots,
        "patched_opaque": patched_opaque,
        "slot16_repaired": slot16_repaired,
    }


def main():
    s4 = load_stage4()
    if OUT_DIR.exists():
        shutil.rmtree(OUT_DIR)
    SRC_DIR.mkdir(parents=True)
    OBJS_DIR.mkdir(parents=True)
    s4.TMP_DIR = OUT_DIR / ".tmp"

    print("[1/5] Preparing isolated M4 NT36532 touch + stylus + hardware buttons sources & embedded Tianma firmware...", flush=True)
    for src_p in (
        TOUCH_PREP / "include/Mt6897TouchBoard.h",
        TOUCH_PREP / "src/Mt6897Spi.h",
        TOUCH_PREP / "src/Mt6897Spi.c",
        TOUCH_FIX / "Nvt36532Protocol.h",
        TOUCH_FIX / "Nvt36532Protocol.c",
    ):
        shutil.copy2(src_p, SRC_DIR / src_p.name)

    # Patch isolated m2d-root copy of Nvt36532Protocol.{h,c} to decode NT36532 active stylus payload[65..78]
    # (factory-verified against TB375FC stock nt36532.ko nvt_ts_work_func 0x4634..0x4c2c).
    nvt_h_path = SRC_DIR / "Nvt36532Protocol.h"
    nvt_h = nvt_h_path.read_text()
    old_nvt_frame = (
        "typedef struct nvt_frame {\n"
        "    uint8_t       esd_reset_req;\n"
        "    uint8_t       checksum_ok;\n"
        "    uint8_t       contact_count;\n"
        "    uint8_t       raw_hdr[6];\n"
        "    nvt_contact_t contacts[NVT_MAX_SLOTS];\n"
        "} nvt_frame_t;"
    )
    new_nvt_frame = (
        "typedef struct nvt_stylus {\n"
        "    uint8_t  present;      /* 1 if payload[65] == 0x01 or 0xFF */\n"
        "    uint8_t  format_id;    /* payload[65]: 0x01=pen, 0xFF=leave, 0xF0=mac, 0xF1=id */\n"
        "    uint8_t  in_range;     /* 1 = hovering or touching */\n"
        "    uint8_t  tip_switch;   /* 1 = pressure > 0 */\n"
        "    uint8_t  btn1;         /* payload[76] bit 0 (BTN_STYLUS) */\n"
        "    uint8_t  btn2;         /* payload[76] bit 1 (BTN_STYLUS2 / Eraser) */\n"
        "    uint8_t  battery;      /* payload[77] */\n"
        "    uint16_t raw_x;        /* 0..18400 (10x portrait X) */\n"
        "    uint16_t raw_y;        /* 0..29440 (10x portrait Y) */\n"
        "    uint16_t disp_x;       /* 0..2943 */\n"
        "    uint16_t disp_y;       /* 0..1839 */\n"
        "    uint16_t pressure;     /* 0..4095 */\n"
        "    uint16_t distance;     /* 0..1 */\n"
        "    int8_t   tilt_x;       /* -60..+60 deg */\n"
        "    int8_t   tilt_y;       /* -60..+60 deg */\n"
        "    uint8_t  raw_pen[14];  /* payload[65..78] */\n"
        "} nvt_stylus_t;\n\n"
        "typedef struct nvt_frame {\n"
        "    uint8_t       esd_reset_req;\n"
        "    uint8_t       checksum_ok;\n"
        "    uint8_t       contact_count;\n"
        "    uint8_t       raw_hdr[6];\n"
        "    nvt_contact_t contacts[NVT_MAX_SLOTS];\n"
        "    nvt_stylus_t  stylus;\n"
        "} nvt_frame_t;"
    )
    assert nvt_h.count(old_nvt_frame) == 1, "Nvt36532Protocol.h nvt_frame_t mismatch"
    nvt_h_path.write_text(nvt_h.replace(old_nvt_frame, new_nvt_frame, 1))

    nvt_c_path = SRC_DIR / "Nvt36532Protocol.c"
    nvt_c = nvt_c_path.read_text()
    old_nvt_ret = "    out->contact_count = count;\n    return 0;\n}"
    new_nvt_ret = (
        "    out->contact_count = count;\n"
        "    /* 4. Decode NT36532 Active Stylus block payload[65..78] (stock nt36532.ko 0x4634..0x4c2c). */\n"
        "    memcpy(out->stylus.raw_pen, payload + 65u, sizeof(out->stylus.raw_pen));\n"
        "    uint8_t pen_fmt = payload[65];\n"
        "    out->stylus.format_id = pen_fmt;\n"
        "    if (pen_fmt == 0x01u) {\n"
        "        uint16_t px = rd_be16(payload + 66u);\n"
        "        uint16_t py = rd_be16(payload + 68u);\n"
        "        if (px <= TB375FC_NVT_RAW_X_MAX && py <= TB375FC_NVT_RAW_Y_MAX) {\n"
        "            uint16_t pp = rd_be16(payload + 70u);\n"
        "            int8_t   tx = (int8_t)payload[72];\n"
        "            int8_t   ty = (int8_t)payload[73];\n"
        "            uint16_t pd = rd_be16(payload + 74u);\n"
        "            uint8_t  pb = payload[76];\n"
        "            out->stylus.present    = 1u;\n"
        "            out->stylus.raw_x      = px;\n"
        "            out->stylus.raw_y      = py;\n"
        "            out->stylus.pressure   = (pp > 4095u) ? 4095u : pp;\n"
        "            out->stylus.tilt_x     = (tx < -60) ? -60 : ((tx > 60) ? 60 : tx);\n"
        "            out->stylus.tilt_y     = (ty < -60) ? -60 : ((ty > 60) ? 60 : ty);\n"
        "            out->stylus.distance   = pd;\n"
        "            out->stylus.btn1       = (uint8_t)(pb & 1u);\n"
        "            out->stylus.btn2       = (uint8_t)((pb >> 1) & 1u);\n"
        "            out->stylus.battery    = payload[77];\n"
        "            out->stylus.tip_switch = (pp > 0u) ? 1u : 0u;\n"
        "            out->stylus.in_range   = ((pp | pd) != 0u) ? 1u : 0u;\n"
        "            nvt_transform_coords(px, py, rot, &out->stylus.disp_x, &out->stylus.disp_y);\n"
        "        }\n"
        "    } else if (pen_fmt == 0xFFu) {\n"
        "        out->stylus.present    = 1u;\n"
        "        out->stylus.in_range   = 0u;\n"
        "        out->stylus.tip_switch = 0u;\n"
        "    }\n"
        "    return 0;\n"
        "}"
    )
    assert nvt_c.count(old_nvt_ret) == 1, "Nvt36532Protocol.c nvt_decode_packet end mismatch"
    nvt_c_path.write_text(nvt_c.replace(old_nvt_ret, new_nvt_ret, 1))

    fw_len, fw_sha = generate_embedded_fw_header(FW_TM_BIN, SRC_DIR / "nvt_fw_tm_embedded.h")
    generate_hid_abi_header(SRC_DIR / "OriginalHidDeviceABI.h")
    generate_touch_hid_cpp(SRC_DIR / "Tb375fcTouchHid.cpp")
    generate_stylus_hid_cpp(SRC_DIR / "Tb375fcStylusHid.cpp")
    generate_touch_probe_cpp(SRC_DIR / "Tb375fcTouchProbe.cpp")
    generate_buttons_hid_cpp(SRC_DIR / "Tb375fcButtonsHid.cpp")
    generate_buttons_probe_cpp(SRC_DIR / "Tb375fcButtonsProbe.cpp")
    print(f"      Embedded novatek_ts_fw_tm.bin ({fw_len:,} B, sha256={fw_sha[:16]}...)", flush=True)

    print("[2/5] Compiling Touch (SPI2/NT36532/TouchHid/StylusHid/TouchProbe) + Buttons...", flush=True)
    c_rec = s4.load_compile_record("bsd/DEVELOPMENT/bsd_init.o.json")
    cpp_rec = s4.load_compile_record("iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    deferred_hdr = s4.write_deferred_metaclass_header()

    sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    inc = ["-isysroot", sdk, "-I", str(SRC_DIR)]
    spi_o = s4.compile_obj(c_rec, SRC_DIR / "Mt6897Spi.c", OBJS_DIR / "Mt6897Spi.o", inc)
    nvt_o = s4.compile_obj(c_rec, SRC_DIR / "Nvt36532Protocol.c", OBJS_DIR / "Nvt36532Protocol.o", inc)
    hid_o = s4.compile_obj(
        cpp_rec,
        SRC_DIR / "Tb375fcTouchHid.cpp",
        OBJS_DIR / "Tb375fcTouchHid.o",
        [*inc, "-include", str(deferred_hdr)],
    )
    stylus_hid_o = s4.compile_obj(
        cpp_rec,
        SRC_DIR / "Tb375fcStylusHid.cpp",
        OBJS_DIR / "Tb375fcStylusHid.o",
        [*inc, "-include", str(deferred_hdr)],
    )
    probe_o = s4.compile_obj(cpp_rec, SRC_DIR / "Tb375fcTouchProbe.cpp", OBJS_DIR / "Tb375fcTouchProbe.o", inc)
    btn_hid_o = s4.compile_obj(
        cpp_rec,
        SRC_DIR / "Tb375fcButtonsHid.cpp",
        OBJS_DIR / "Tb375fcButtonsHid.o",
        [*inc, "-include", str(deferred_hdr)],
    )
    btn_probe_o = s4.compile_obj(cpp_rec, SRC_DIR / "Tb375fcButtonsProbe.cpp", OBJS_DIR / "Tb375fcButtonsProbe.o", inc)

    print("[3/5] Auditing ALL 207 vtable slots & PAC diversities for TouchHid, StylusHid, and ButtonsHid...", flush=True)
    kc = s4.Image(KC_PATH.read_bytes())
    orig_classes = json.loads(s4.ORIG_CLASSES_PATH.read_text())
    info = orig_classes["classes"]["IOHIDDevice"]
    assert info["slots"] == IOHID_SLOTS and info["base_slots"] == IOSERVICE_SLOTS and int(info["size"], 16) == 0xD0

    hid_vt_va = int(info["vtable"], 16)
    hid_c2_va = int(info["constructor"], 16)
    hid_d2_va = int(info["destructor"], 16)
    fixups = kc.fixups()
    target_slots = [fixups[hid_vt_va + 16 + i * 8] for i in range(IOHID_SLOTS)]
    ioservice_slots = s4.load_native_ioservice_slots()
    k_lo, k_hi = s4.kext_text_bounds(kc, "com.apple.iokit.IOHIDFamily")

    repaired_hid_o = OBJS_DIR / "Tb375fcTouchHid.pac.o"
    repaired_stylus_o = OBJS_DIR / "Tb375fcStylusHid.pac.o"
    repaired_btn_o = OBJS_DIR / "Tb375fcButtonsHid.pac.o"

    touch_res = audit_hid_subclass(
        s4, hid_o, probe_o, 15, "Tb375fcTouchHid", target_slots, ioservice_slots, k_lo, k_hi, repaired_hid_o
    )
    stylus_res = audit_hid_subclass(
        s4, stylus_hid_o, probe_o, 16, "Tb375fcStylusHid", target_slots, ioservice_slots, k_lo, k_hi, repaired_stylus_o
    )
    btn_res = audit_hid_subclass(
        s4, btn_hid_o, btn_probe_o, 17, "Tb375fcButtonsHid", target_slots, ioservice_slots, k_lo, k_hi, repaired_btn_o
    )
    assert touch_res["parent_vt_specs"] == btn_res["parent_vt_specs"], "Parent IOHIDDevice vtable specs diverged!"
    assert touch_res["parent_vt_specs"] == stylus_res["parent_vt_specs"], "Stylus parent IOHIDDevice vtable specs diverged!"

    print("[4/5] Emitting shared 24A446 IOHIDDevice BTI/B stubs, late-registering OSMetaClasses, and archiving...", flush=True)
    slot_func_bindings = dict(touch_res["slot_func_bindings"])
    slot_func_bindings.update(stylus_res["slot_func_bindings"])
    slot_func_bindings.update(btn_res["slot_func_bindings"])
    parent_vt_specs = touch_res["parent_vt_specs"]

    undefs = (
        set(s4.nm_undefined(repaired_hid_o))
        | set(s4.nm_undefined(repaired_stylus_o))
        | set(s4.nm_undefined(repaired_btn_o))
    )
    hid_undefs = sorted(u for u in undefs if "11IOHIDDevice" in u)
    func_bindings = {
        "__ZN11IOHIDDeviceC2EPK11OSMetaClass": hid_c2_va,
        "__ZN11IOHIDDeviceD2Ev": hid_d2_va,
    }
    for u in hid_undefs:
        if u in slot_func_bindings:
            func_bindings[u] = slot_func_bindings[u]
    need_parent_vt = "__ZTV11IOHIDDevice" in undefs
    if need_parent_vt:
        for s_sym, _ in parent_vt_specs:
            if s_sym in slot_func_bindings:
                func_bindings[s_sym] = slot_func_bindings[s_sym]
    unhandled = [u for u in hid_undefs if u not in func_bindings and u != "__ZTV11IOHIDDevice"]
    assert not unhandled, f"Unhandled IOHIDDevice imports: {unhandled}"

    stubs_asm, abs_asm = s4.emit_bti_stubs_asm(
        func_bindings,
        [("__ZTV11IOHIDDevice", parent_vt_specs)] if need_parent_vt else None,
    )
    (OUT_DIR / "touch-24A446-bindings.S").write_text(stubs_asm)
    (OUT_DIR / "touch-24A446-abs.S").write_text(abs_asm)
    bind_o = s4.assemble_bindings(OUT_DIR / "touch-24A446-bindings.S", OBJS_DIR / "touch-24A446-bindings.o")
    abs_o = s4.assemble_bindings(OUT_DIR / "touch-24A446-abs.S", OBJS_DIR / "touch-24A446-abs.o")

    hid_late_o, init_sym = s4.make_late_object(repaired_hid_o, "Tb375fcTouchHid.cpp")
    assert init_sym == "__GLOBAL__sub_I_Tb375fcTouchHid.cpp", f"Unexpected init sym: {init_sym}"
    stylus_late_o, stylus_init_sym = s4.make_late_object(repaired_stylus_o, "Tb375fcStylusHid.cpp")
    assert stylus_init_sym == "__GLOBAL__sub_I_Tb375fcStylusHid.cpp", f"Unexpected stylus init sym: {stylus_init_sym}"
    btn_late_o, btn_init_sym = s4.make_late_object(repaired_btn_o, "Tb375fcButtonsHid.cpp")
    assert btn_init_sym == "__GLOBAL__sub_I_Tb375fcButtonsHid.cpp", f"Unexpected buttons init sym: {btn_init_sym}"

    # Verify zero __mod_init_func across all archive members
    llvm_objdump = s4.llvm_tool("llvm-objdump")
    all_objs = [spi_o, nvt_o, hid_late_o, stylus_late_o, probe_o, btn_late_o, btn_probe_o, bind_o, abs_o]
    for obj in all_objs:
        hdrs = subprocess.check_output([llvm_objdump, "-h", str(obj)], text=True)
        assert "__mod_init_func" not in hdrs, f"Unexpected __mod_init_func in {obj.name}"

    archive = OUT_DIR / "libTb375fcTouch.m4.a"
    s4.make_archive(archive, all_objs)
    arc_sha = sha256_bytes(archive.read_bytes())

    print("[5/5] Writing M4 touch + stylus + buttons ABI qualification audit...", flush=True)
    audit = {
        "component": "Tb375fcTouch + Tb375fcStylus + Tb375fcButtons (M4/M7/Run33 iPadOS 27.0.1 24A446)",
        "superclass": "IOHIDDevice (com.apple.iokit.IOHIDFamily)",
        "hid_profiles": [
            "Tb375fcTouchHid: 10-finger Multi-Touch Digitizer Touch Screen (0x0D/0x04), 61-byte parallel report",
            "Tb375fcStylusHid: NT36532 Active Stylus / Pen Digitizer (0x0D/0x02->0x20), 13-byte report (18400x29440 + 4096 pressure + tilt + hover + buttons)",
            "Tb375fcButtonsHid: Built-In Consumer Control Hardware Buttons (0x0C/0x01), 2-byte report (Power/Vol+/Vol-)",
        ],
        "embedded_firmware": {
            "source": str(FW_TM_BIN),
            "bytes": fw_len,
            "sha256": fw_sha,
        },
        "vtable_slots": IOHID_SLOTS,
        "instance_size": 0xD0,
        "touch_owned_slots": touch_res["owned_slots"],
        "stylus_owned_slots": stylus_res["owned_slots"],
        "buttons_owned_slots": btn_res["owned_slots"],
        "opaque_pac_aligned": touch_res["patched_opaque"],
        "slot16_repaired": touch_res["slot16_repaired"],
        "bti_stubs_count": len(func_bindings),
        "parent_vtable_emitted": need_parent_vt,
        "deferred_init_symbols": [init_sym, stylus_init_sym, btn_init_sym],
        "archive_path": str(archive),
        "archive_bytes": archive.stat().st_size,
        "archive_sha256": arc_sha,
    }
    (OUT_DIR / "abi-audit.json").write_text(json.dumps(audit, indent=2) + "\n")
    print(f"PASS: Built {archive} ({archive.stat().st_size:,} B, {len(func_bindings)} BTI stubs, sha256={arc_sha[:16]}...)", flush=True)


if __name__ == "__main__":
    main()

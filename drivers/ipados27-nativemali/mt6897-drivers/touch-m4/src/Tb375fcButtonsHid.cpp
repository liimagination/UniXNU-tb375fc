/* SPDX-License-Identifier: MIT */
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

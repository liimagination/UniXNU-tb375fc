/* SPDX-License-Identifier: MIT */
/* Auto-generated from iPadOS 27.0.1 (24A446) arm64e IOHIDFamily vtable (207 slots, 0xd0 B). */
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>

typedef enum {
    kIOHIDReportTypeInput = 0,
    kIOHIDReportTypeOutput = 1,
    kIOHIDReportTypeFeature = 2,
    kIOHIDReportTypeCount
} IOHIDReportType;

class IOHIDDevice : public IOService {
    OSDeclareAbstractStructors(IOHIDDevice)
    unsigned char originalPrivate[0xd0 - sizeof(IOService)];
public:
    using IOService::setProperty;
    /* ALL 16 non-dtor/metaClass IOService base overrides (< 168) in 24A446 IOHIDDevice: */
    IOReturn Dispatch(IORPC) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    bool init(OSDictionary *properties = nullptr) APPLE_KEXT_OVERRIDE;
    bool setProperty(const OSSymbol *aKey, OSObject *anObject) APPLE_KEXT_OVERRIDE;
    bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
    bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) APPLE_KEXT_OVERRIDE;
    IOReturn configureReport(IOReportChannelList *channels, IOReportConfigureAction action, void *result, void *destination) APPLE_KEXT_OVERRIDE;
    IOReturn updateReport(IOReportChannelList *channels, IOReportUpdateAction action, void *result, void *destination) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) APPLE_KEXT_OVERRIDE;
    void handleClose(IOService *forClient, IOOptionBits options) APPLE_KEXT_OVERRIDE;
    bool handleIsOpen(const IOService *forClient) const APPLE_KEXT_OVERRIDE;
    bool matchPropertyTable(OSDictionary *table, SInt32 *score) APPLE_KEXT_OVERRIDE;
    IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;

    /* 24A446 IOHIDDevice slots 168..206: */
    virtual bool handleStart(IOService *provider);
    virtual void handleStop(IOService *provider);
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_170();
    virtual OSString *newTransportString() const;
    virtual OSString *newManufacturerString() const;
    virtual OSString *newProductString() const;
    virtual OSNumber *newVendorIDNumber() const;
    virtual OSNumber *newProductIDNumber() const;
    virtual OSNumber *newVersionNumber() const;
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_177();
    virtual OSNumber *newPrimaryUsageNumber() const;
    virtual OSNumber *newPrimaryUsagePageNumber() const;
    virtual IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const = 0;
    virtual IOReturn handleReport(IOMemoryDescriptor *report, IOHIDReportType reportType = kIOHIDReportTypeInput, IOOptionBits options = 0);
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_182();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_183();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_184();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_185();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_186();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_187();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_188();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_189();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_190();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_191();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_192();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_193();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_194();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_195();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_196();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_197();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_198();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_199();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_200();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_201();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_202();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_203();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_204();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_205();
    virtual __attribute__((deprecated("opaque IOHIDDevice slot"))) void _opaque_hid_slot_206();
};
static_assert(sizeof(IOHIDDevice) == 0xd0, "24A446 IOHIDDevice instance size must be 0xd0");

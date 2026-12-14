// TB375FC iPadOS 27.0.1 (24A446) GopFramebuffer (NativeLegacyDisplay + NativeGOPPresenter) late glue.
// Default-OFF: executes zero initialization unless explicitly requested via boot-args.
#include <mach/kmod.h>
extern kmod_info_t g_kernel_kmod_info;
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *identifier);
extern "C" void legacy_disp_mod_init(void) __asm("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" void gop_pres_mod_init(void) __asm("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" IOService *native_gop_presenter_create(void);
extern "C" void native_gop_presenter_set_source(IOService *presenter, IOService *nub);
extern "C" bool native_gop_gpu_offer(IOService *presenter, void *display, IOMemoryDescriptor *memory,
                                     uint64_t stride, uint32_t width, uint32_t height, uint32_t format);

extern "C" {
volatile uint32_t native_legacy_stage;
volatile int      native_legacy_meta_status = -1;
volatile int      native_legacy_surface_status = -1;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_gop_virtual;
volatile uint64_t native_legacy_gop_physical;
volatile uint64_t native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width;
volatile uint32_t native_legacy_gop_height;
volatile uint64_t native_legacy_transfers_ok;
volatile uint64_t native_legacy_retirements;
volatile uint64_t native_legacy_clients;
volatile int32_t  native_legacy_client_last_rc;
volatile uint64_t native_legacy_val_ok;
volatile uint64_t native_legacy_val_rej;
volatile uint64_t native_legacy_vsyncs;
volatile uint32_t native_legacy_default_surf_ok;
extern OSObject *native_legacy_iosurface_create(void *surface_root, task_t task, OSDictionary *props);
extern IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern uint64_t native_legacy_surface_width(OSObject *), native_legacy_surface_height(OSObject *);
extern uint64_t native_legacy_surface_allocation(OSObject *);
static IOService *gPresenterService;
static bool gLegacyStarted;
}

extern "C" __attribute__((noinline)) void native_legacy_display_checkpoint(void) {
    __asm__ volatile("" ::: "memory");
}

extern "C" __attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) {
    __asm__ volatile("" ::: "memory");
}

extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot, void *self, void *caller) {
    native_legacy_guard_slot = slot;
    panic("NativeLegacyDisplay: unimplemented IOMobileFramebufferLegacy slot %u (self=%p caller=%p)", slot, self, caller);
}

extern "C" bool native_legacy_gop_mapping_observed(IOService *, IOMemoryMap *map, uint32_t width, uint32_t height) {
    if (!map) return false;
    native_legacy_gop_virtual = map->getVirtualAddress();
    native_legacy_gop_physical = map->getPhysicalAddress();
    native_legacy_gop_bytes = map->getLength();
    native_legacy_gop_width = width;
    native_legacy_gop_height = height;
    native_legacy_gop_mapping_checkpoint();
    return true;
}

extern "C" void native_legacy_registration_observed(IOService *) { native_legacy_stage = 6; }
extern "C" void native_legacy_swap_stage(unsigned s) { native_legacy_stage = 10 + s; }
extern "C" OSObject *native_legacy_create_default_surface(void *surface_root, uint32_t width, uint32_t height) {
    IOService *owned_root = nullptr;
    if (!surface_root) {
        OSDictionary *m = IOService::serviceMatching("IOSurfaceRoot");
        if (m) {
            owned_root = IOService::waitForMatchingService(m, 5000000000ULL);
            m->release();
            surface_root = owned_root;
        }
    }
    if (!surface_root || !width || !height) {
        IOLog("TB375FC GopFramebuffer: installDefaultSurface missing root=%p %ux%u\n", surface_root, width, height);
        OSSafeReleaseNULL(owned_root);
        return nullptr;
    }
    uint32_t bpr = (width * 4u + 63u) & ~63u;
    uint32_t alloc_sz = bpr * height;
    OSDictionary *dict = OSDictionary::withCapacity(8);
    if (!dict) { OSSafeReleaseNULL(owned_root); return nullptr; }
    auto setU32 = [&](const char *k, uint32_t v) {
        OSNumber *n = OSNumber::withNumber((unsigned long long)v, 32);
        bool ok = n && dict->setObject(k, n);
        OSSafeReleaseNULL(n);
        return ok;
    };
    bool ok = setU32("IOSurfaceWidth", width) &&
              setU32("IOSurfaceHeight", height) &&
              setU32("IOSurfaceBytesPerElement", 4u) &&
              setU32("IOSurfaceBytesPerRow", bpr) &&
              setU32("IOSurfaceAllocSize", alloc_sz) &&
              setU32("IOSurfacePixelFormat", 0x42475241u);
    OSObject *surf = ok ? native_legacy_iosurface_create(surface_root, nullptr, dict) : nullptr;
    dict->release();
    OSSafeReleaseNULL(owned_root);
    if (!surf) {
        IOLog("TB375FC GopFramebuffer: IOSurfaceRoot::createSurface(%ux%u) returned NULL\n", width, height);
        return nullptr;
    }
    IOMemoryDescriptor *mem = native_legacy_surface_descriptor(surf);
    uint64_t sw = native_legacy_surface_width(surf), sh = native_legacy_surface_height(surf), sa = native_legacy_surface_allocation(surf);
    if (!mem || sw < width || sh < height || sa < (uint64_t)alloc_sz) {
        IOLog("TB375FC GopFramebuffer: default surface geometry invalid mem=%p %llux%llu alloc=%llu\n", mem, sw, sh, sa);
        surf->release();
        return nullptr;
    }
    native_legacy_default_surf_ok = 1;
    IOLog("TB375FC GopFramebuffer: default BGRA IOSurface ready %llux%llu alloc=%llu surf=%p\n", sw, sh, sa, surf);
    return surf;
}
extern "C" void native_legacy_client_enter(task_t, uint32_t type) {
    uint64_t n = __atomic_add_fetch(&native_legacy_clients, 1, __ATOMIC_RELAXED);
    if (n <= 12) IOLog("M3-DISP-EVENT: newUserClient #%llu type=%u\n", (unsigned long long)n, type);
}
extern "C" void native_legacy_client_observed(IOReturn rc, IOUserClient *uc) {
    native_legacy_client_last_rc = (int32_t)rc;
    uint64_t n = __atomic_load_n(&native_legacy_clients, __ATOMIC_RELAXED);
    if (n <= 12) IOLog("M3-DISP-EVENT: newUserClient #%llu rc=0x%x uc=%p\n", (unsigned long long)n, (unsigned)rc, uc);
}
extern "C" void native_legacy_pm_observed(unsigned step, IOReturn rc, unsigned long ordinal) {
    IOLog("M3-DISP-PM: step=%u rc=0x%x ord=%lu\n", step, (unsigned)rc, ordinal);
}
extern "C" void native_legacy_frame_observed(unsigned, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {}
extern "C" void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}
extern "C" void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *, const void *) {
    if (accepted) {
        uint64_t n = __atomic_add_fetch(&native_legacy_val_ok, 1, __ATOMIC_RELAXED);
        if (n <= 8) IOLog("M3-DISP-EVENT: swap validated #%llu reason=%u\n", (unsigned long long)n, reason);
    } else {
        uint64_t n = __atomic_add_fetch(&native_legacy_val_rej, 1, __ATOMIC_RELAXED);
        if (n <= 8) IOLog("M3-DISP-EVENT: swap REJECTED #%llu reason=%u\n", (unsigned long long)n, reason);
    }
}
extern "C" void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t fmt, uint32_t planes, uint64_t stride, uint64_t alloc, uint64_t len) {
    static uint32_t seen;
    if (__atomic_fetch_add(&seen, 1, __ATOMIC_RELAXED) < 8) {
        IOLog("M3-DISP-EVENT: surface REJECTED %llux%llu fmt=0x%x planes=%u stride=%llu alloc=%llu len=%llu\n", w, h, fmt, planes, stride, alloc, len);
    }
}

extern "C" bool native_legacy_prepare_scanout(void) {
    static bool console_disabled = false;
    if (!console_disabled) {
        console_disabled = true;
        PE_initialize_console(nullptr, kPEDisableScreen);
    }
    return true;
}

extern "C" void native_legacy_transfer_observed(IOReturn rc, const void *, uint64_t bytes) {
    static uint32_t seen;
    if (rc == kIOReturnSuccess) {
        uint64_t n = __atomic_add_fetch(&native_legacy_transfers_ok, 1, __ATOMIC_RELAXED);
        if (n <= 8) IOLog("M3-DISP-EVENT: transfer OK #%llu bytes=%llu\n", (unsigned long long)n, (unsigned long long)bytes);
    } else if (__atomic_fetch_add(&seen, 1, __ATOMIC_RELAXED) < 8) {
        IOLog("M3-DISP-EVENT: transfer ERR rc=0x%x bytes=%llu\n", (unsigned)rc, (unsigned long long)bytes);
    }
}
extern "C" void native_legacy_copy_timing_observed(uint64_t, uint64_t) {}
extern "C" void native_legacy_retirement_observed(IOService *) {
    uint64_t n = __atomic_add_fetch(&native_legacy_retirements, 1, __ATOMIC_RELAXED);
    if (n <= 8) IOLog("M3-DISP-EVENT: retire #%llu\n", (unsigned long long)n);
}
extern "C" bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *mem, uint64_t stride,
                                        uint32_t width, uint32_t height, uint32_t format) {
    return gPresenterService && native_gop_gpu_offer(gPresenterService, display, mem, stride, width, height, format);
}
extern "C" void native_legacy_gpu_fallback_observed(int) {}
extern "C" void native_legacy_vsync_observed(unsigned ev, unsigned hz) {
    if (ev == 1) {
        uint64_t n = __atomic_add_fetch(&native_legacy_vsyncs, 1, __ATOMIC_RELAXED);
        if (n <= 4) IOLog("M3-DISP-VSYNC: ev=1 (tick #%llu) hz=%u\n", (unsigned long long)n, hz);
    } else {
        static uint32_t sEvLog = 0;
        if (__atomic_fetch_add(&sEvLog, 1, __ATOMIC_RELAXED) < 24)
            IOLog("M3-DISP-VSYNC: ev=%u hz=%u\n", ev, hz);
    }
}

extern "C" void native_legacy_display_probe(void) {
    if (gLegacyStarted) return;
    unsigned reg = 0, gop = 0, phase = 0;
    bool want_reg = PE_parse_boot_argn("offline-legacy-register", &reg, sizeof(reg)) && reg == 1;
    bool want_gop = PE_parse_boot_argn("offline-legacy-gop", &gop, sizeof(gop)) && gop == 1;
    bool want_phase = PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase)) && phase > 0;
    if (!want_reg && !want_gop && !want_phase) {
        return;
    }
    gLegacyStarted = true;
    native_legacy_stage = 1;
    native_legacy_surface_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    native_legacy_meta_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
    const OSSymbol *psym = OSSymbol::withCStringNoCopy("IOMobileFramebufferLegacy");
    const OSMetaClass *parent = psym ? OSMetaClass::getMetaClassWithName(psym) : nullptr;
    if (psym) psym->release();
    if (!parent || parent->getClassSize() != 0x1dd8) {
        IOLog("TB375FC GopFramebuffer: IOMobileFramebufferLegacy unavailable or size != 0x1dd8\n");
        return;
    }
    static bool classes_registered = false;
    if (OSDictionary *surf_match = IOService::serviceMatching("IOSurfaceRoot")) {
        IOService *surf_root = IOService::waitForMatchingService(surf_match, 5000000000ULL);
        surf_match->release();
        IOLog("TB375FC GopFramebuffer: IOSurfaceRoot ready=%d\n", surf_root != nullptr);
        OSSafeReleaseNULL(surf_root);
    }
    if (!classes_registered) {
        void *mc_handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!mc_handle) { IOLog("TB375FC GopFramebuffer: preModLoad failed\n"); return; }
        legacy_disp_mod_init();
        gop_pres_mod_init();
        OSReturn mc_rc = OSMetaClass::postModLoad(mc_handle);
        if (mc_rc != kOSReturnSuccess) { IOLog("TB375FC GopFramebuffer: postModLoad failed rc=0x%x\n", mc_rc); return; }
        classes_registered = true;
    }
    PE_Video video = {};
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height) {
        native_legacy_stage = 2;
        return;
    }
    IOService *platform = IOService::getPlatform();
    IODeviceMemory *vram = IODeviceMemory::withRange(video.v_baseAddr, (IOByteCount)(video.v_rowBytes * video.v_height));
    OSArray *memArray = vram ? OSArray::withObjects((const OSObject **)&vram, 1) : nullptr;
    IOService *nub = new IOService;
    if (!platform || !nub || !memArray || !nub->init() || !nub->attach(platform)) {
        OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(memArray);
        OSSafeReleaseNULL(vram);
        return;
    }
    nub->setName("display0");
    unsigned halfResPitch = 0;
    PE_parse_boot_argn("fb-half-res", &halfResPitch, sizeof(halfResPitch));
    if (!halfResPitch) {
        uint32_t dotPitch = 273u;
        if (OSData *dp = OSData::withBytes(&dotPitch, sizeof(dotPitch))) {
            nub->setProperty("dot-pitch", dp);
            dp->release();
        }
    }
    nub->setProperty("BuiltIn", kOSBooleanTrue);
    nub->setDeviceMemory(memArray);
    nub->start(platform);
    OSSafeReleaseNULL(memArray);
    OSSafeReleaseNULL(vram);

    unsigned fb_gpu = 0;
    if (PE_parse_boot_argn("fb-gpu", &fb_gpu, sizeof(fb_gpu)) && fb_gpu == 1) {
        IOService *pres = native_gop_presenter_create();
        if (pres && pres->init() && pres->attach(platform)) {
            native_gop_presenter_set_source(pres, nub);
            if (pres->start(platform)) {
                gPresenterService = pres;
            } else {
                pres->detach(platform);
                pres->release();
            }
        } else {
            OSSafeReleaseNULL(pres);
        }
    }

    IOService *disp = native_legacy_display_allocate();
    if (!disp || !disp->init() || !disp->attach(nub)) {
        OSSafeReleaseNULL(disp);
        return;
    }
    native_legacy_stage = 5;
    if (!disp->start(nub)) {
        disp->detach(nub);
        disp->release();
        native_legacy_stage = 8;
        native_legacy_display_checkpoint();
        return;
    }
    if (want_reg) {
        disp->registerService();
    }
    IOLog("TB375FC GopFramebuffer: NativeLegacyDisplay active (%lux%lu @ %#lx)\n",
          (unsigned long)video.v_width, (unsigned long)video.v_height, (unsigned long)video.v_baseAddr);
    native_legacy_display_checkpoint();
}

extern "C" void native_legacy_display_late_probe(void) {
    native_legacy_display_probe();
}

// SPDX-License-Identifier: MIT
// TB375FC iPadOS 27.0.1 (24A446) platform tunings & QuartzCore BGRA8 branch patch for NativeMaliMetalV2.
// Strictly ZERO metal2vulkan / PanVK / Vulkan code.

#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <libkern/OSCacheControl.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <net/if.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <pthread.h>
#include <pwd.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <atomic>
#include <string>
#include <vector>

#include "Tb375fcMaliABI.h"

namespace {

static bool bootArgToken(const char *key, char *out, size_t outSize) {
    char args[1100] = {};
    size_t sz = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &sz, nullptr, 0) != 0) return false;
    const size_t klen = strlen(key);
    for (const char *p = args; *p;) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        const char *end = p;
        while (*end && *end != ' ' && *end != '\t') ++end;
        if ((size_t)(end - p) >= klen && strncmp(p, key, klen) == 0) {
            if (out && outSize) {
                size_t vlen = (size_t)(end - (p + klen));
                if (vlen >= outSize) vlen = outSize - 1;
                memcpy(out, p + klen, vlen);
                out[vlen] = '\0';
            }
            return true;
        }
        p = end;
    }
    return false;
}

static bool bootArgIsZero(const char *prefixWithEq) {
    char val[32] = {};
    return bootArgToken(prefixWithEq, val, sizeof(val)) && strcmp(val, "0") == 0;
}

static bool bootArgIsOne(const char *prefixWithEq) {
    char val[32] = {};
    return bootArgToken(prefixWithEq, val, sizeof(val)) && strcmp(val, "1") == 0;
}

static io_connect_t maliLogConnect() {
    static io_connect_t sConn = MACH_PORT_NULL;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        CFMutableDictionaryRef match = IOServiceMatching(TB375FC_MALI_SERVICE_NAME);
        if (!match) return;
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
        if (svc == IO_OBJECT_NULL) return;
        io_connect_t c = MACH_PORT_NULL;
        if (IOServiceOpen(svc, mach_task_self(), 0, &c) == KERN_SUCCESS && c != MACH_PORT_NULL) {
            sConn = c;
        }
        IOObjectRelease(svc);
    });
    return sConn;
}

static void maliKernelLog(const char *fmt, ...) {
    Tb375fcMaliDebugLogIn in = {};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(in.msg, sizeof(in.msg), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "%{public}s", in.msg);
    io_connect_t c = maliLogConnect();
    if (c != MACH_PORT_NULL) {
        (void)IOConnectCallStructMethod(c, MALI_SEL_DEBUG_LOG, &in, sizeof(in), nullptr, nullptr);
    }
}

static bool readTask(uintptr_t address, void *out, size_t size) {
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), address, size, (vm_address_t)out, &got) == KERN_SUCCESS && got == size;
}

static bool writeTask(uintptr_t address, const void *data, size_t size) {
    return vm_write(mach_task_self(), address, (vm_offset_t)data, (mach_msg_type_number_t)size) == KERN_SUCCESS;
}

static unsigned patch24A446FramebufferBranch(uintptr_t slide) {
    const uintptr_t site = 0x184461928 + slide;
    uint32_t word = 0;
    if (!readTask(site, &word, sizeof(word))) return 0x6E40;
    if (word == 0xd503201f) return 0x6E42;
    if (word != 0x37000608) return 0x6E41;
    const vm_address_t page = site & ~(uintptr_t)(vm_page_size - 1);
    if (vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) return 0x6E51;
    const uint32_t nop = 0xd503201f;
    const bool wrote = vm_write(mach_task_self(), site, (vm_offset_t)&nop, sizeof(nop)) == KERN_SUCCESS;
    const bool restored = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS;
    sys_icache_invalidate((void *)site, sizeof(nop));
    if (!wrote) return 0x6E52;
    if (!restored) return 0x6E53;
    return 0x6E42;
}

} // namespace

extern "C" void nativeMaliLogLine(const char *msg);
extern "C" void nativeMaliLogLine(const char *msg) {
    if (msg && msg[0]) maliKernelLog("%s", msg);
}

extern "C" unsigned nm_tb375fc_patch_24A446_framebuffer_branch_once(void) {
    static unsigned sResult = 0;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
        setenv("CA_DISPLAY_EDR_HEADROOM", "1", 1);
        setenv("CA_FP16_MIN_HEADROOM", "1e30", 1);
        setenv("CA_ALLOW_EDR_MIRRORING", "0", 1);
        CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
        CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
        if (void *start = dlsym(RTLD_DEFAULT, "CARenderServerStart")) {
#if __has_feature(ptrauth_calls)
            const uintptr_t slide = (uintptr_t)ptrauth_strip(start, ptrauth_key_function_pointer) - 0x1846dce88ULL;
#else
            const uintptr_t slide = (uintptr_t)start - 0x1846dce88ULL;
#endif
            const float one = 1.0f, never = 1e30f;
            const uint8_t off = 0;
            const bool w1 = writeTask(0x1e7021014ULL + slide, &one, sizeof(one));
            const bool w2 = writeTask(0x1e7021104ULL + slide, &never, sizeof(never));
            const bool w3 = writeTask(0x1e702116cULL + 156ULL + slide, &off, sizeof(off));
            unsigned br = 0;
            if (!bootArgIsZero("sheng-fb-bgra=")) {
                br = patch24A446FramebufferBranch(slide);
            }
            sResult = br;
            maliKernelLog("[nm-mali-bb] 24A446 QuartzCore bgra-tune slide=0x%llx w=%d%d%d branch=0x%x",
                          (unsigned long long)slide, (int)w1, (int)w2, (int)w3, br);
        }
    });
    return sResult;
}

__attribute__((constructor)) static void tb375fcNativeMetalCaEnvInit(void) {
    setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
    setenv("CA_DISPLAY_EDR_HEADROOM", "1", 1);
    setenv("CA_FP16_MIN_HEADROOM", "1e30", 1);
    setenv("CA_ALLOW_EDR_MIRRORING", "0", 1);
    // v20am: Force QuartzCore Metal compositor onto its built-in 2-plane R8_UNORM + RG8_UNORM
    // YCbCr->RGB shader path so mediaplaybackd AVPlayer ('420v'/Douyin/HLS/Photos) never hits
    // unsupported Apple private MTLPixelFormat=500!
    setenv("CA_FORCE_YCBCR_SHADER_FALLBACK", "1", 1);
}


// CoreBrightness physical backlight control hook for iPadOS 27 backboardd (from UniXNU BacklightMode.m):
// ADT vmm-present=1 makes MobileGestalt answer IsVirtualDevice=true, so CoreBrightness would pass
// mode=3 (VMBLControl, which drops all brightness-nits requests). Rewrite mode 3 -> 1 (physical)
// without touching CADeviceIsVirtualized so QuartzCore stays untouched.
static BOOL (*gOrigInitBLControl)(__unsafe_unretained id, SEL, long long) = nullptr;

static BOOL tb375fcInitBLControl(__unsafe_unretained id self, SEL cmd, long long mode) {
    const long long eff = (mode == 3) ? 1 : mode;
    const BOOL ok = gOrigInitBLControl ? gOrigInitBLControl(self, cmd, eff) : NO;
    maliKernelLog("[mali-bl] initBLControl: orig=%lld -> eff=%lld ok=%d", mode, eff, (int)ok);
    return ok;
}

// Run 27 Landscape Adaptation: BKOrientationManager initial-landscape hook in backboardd.
// With /chosen/display-rotation=270 (physical 2944x1840 panel rotated 90 deg CCW from Portrait),
// backboardd swaps nativeBounds to 1840x2944 and rotates digitizer coords by w26=1.
// Because TB375FC has no CoreMotion accelerometer, BKOrientationManager would otherwise stay
// stuck at UIDeviceOrientationPortrait (1). Pushing UIDeviceOrientationLandscapeLeft (3) cancels
// display-rotation=270 to 0 deg net upright 2944x1840 scanout with full 6x5 iPad Landscape UI,
// zero black bars in apps (Bilibili/Phigros/etc.), and exact 1:1 touch!
static long long gTargetInitOrient = 3; // 3 = UIDeviceOrientationLandscapeLeft (0 = disabled)
static id gCapturedOrientMgr = nil;
static std::atomic<int> gOrientApplySeq{0};

// CRITICAL: -[BKOrientationManager addOrientationObserver:] returns id<BSInvalidatable>
// (an assertion token that caller MUST retain & invalidate before dealloc, or BaseBoard BSAssert traps!).
static id (*gOrigAddOrientObs)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
static void (*gOrigSetOrientEnabled)(__unsafe_unretained id, SEL, BOOL) = nullptr;

static long long queryOrientLong(id mgr, const char *selName) {
    if (!mgr) return -99;
    SEL s = sel_registerName(selName);
    if (![mgr respondsToSelector:s]) return -98;
    return ((long long (*)(id, SEL))objc_msgSend)(mgr, s);
}

static void pushInitialLandscape(id mgr, const char *reason, bool forceIfPortrait) {
    if (!mgr || gTargetInitOrient < 1 || gTargetInitOrient > 4) return;
    gCapturedOrientMgr = mgr;
    long long eff = queryOrientLong(mgr, "effectiveDeviceOrientation");
    long long raw = queryOrientLong(mgr, "currentRawDeviceOrientation");
    long long lastIf = queryOrientLong(mgr, "lastEffectiveInterfaceOrientation");
    if (!forceIfPortrait && eff == gTargetInitOrient) return;
    if (eff > 1 && eff != gTargetInitOrient && !forceIfPortrait) return;
    SEL updSel = sel_registerName("updateDeviceOrientation:changeSource:");
    if ([mgr respondsToSelector:updSel]) {
        ((void (*)(id, SEL, long long, long long))objc_msgSend)(mgr, updSel, gTargetInitOrient, 1LL);
        int seq = ++gOrientApplySeq;
        if (seq <= 12) {
            maliKernelLog("[mali-orient] %s: pushed orient=%lld (was eff=%lld raw=%lld lastIf=%lld)",
                          reason, gTargetInitOrient, eff, raw, lastIf);
        }
    } else {
        maliKernelLog("[mali-orient] %s: updateDeviceOrientation:changeSource: missing!", reason);
    }
}

static void logBackboardDisplayGeometry(const char *tag) {
    @autoreleasepool {
        @try {
            long long mgRot = -1;
            float mgOrientRad = -1.0f;
            if (void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY)) {
                auto pCopy = reinterpret_cast<CFTypeRef (*)(CFStringRef)>(dlsym(mg, "MGCopyAnswer"));
                auto pFlt = reinterpret_cast<float (*)(CFStringRef, float)>(dlsym(mg, "MGGetFloat32Answer"));
                if (pCopy) {
                    CFTypeRef v = pCopy(CFSTR("MainDisplayRotation"));
                    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
                        int tmp = -1;
                        CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &tmp);
                        mgRot = tmp;
                    }
                    if (v) CFRelease(v);
                }
                if (pFlt) {
                    mgOrientRad = pFlt(CFSTR("main-screen-orientation"), -1.0f);
                }
            }
            NSString *wsDesc = @"none";
            Class wsCls = objc_getClass("CAWindowServer");
            SEL srvSel = sel_registerName("serverIfRunning");
            if (wsCls && [wsCls respondsToSelector:srvSel]) {
                id srv = ((id (*)(id, SEL))objc_msgSend)(wsCls, srvSel);
                id disps = srv ? [srv valueForKey:@"displays"] : nil;
                if ([disps respondsToSelector:@selector(firstObject)]) {
                    id d = [disps firstObject];
                    if (d) {
                        id natO = nil, curO = nil, bnd = nil;
                        @try { natO = [d valueForKey:@"nativeOrientation"]; } @catch (NSException *) {}
                        @try { curO = [d valueForKey:@"orientation"]; } @catch (NSException *) {}
                        @try { bnd = [d valueForKey:@"bounds"]; } @catch (NSException *) {}
                        wsDesc = [NSString stringWithFormat:@"nat=%@ cur=%@ bnd=%@", natO, curO, bnd];
                    }
                }
            }
            long long eff = queryOrientLong(gCapturedOrientMgr, "effectiveDeviceOrientation");
            long long raw = queryOrientLong(gCapturedOrientMgr, "currentRawDeviceOrientation");
            long long lastIf = queryOrientLong(gCapturedOrientMgr, "lastEffectiveInterfaceOrientation");
            maliKernelLog("[mali-orient] %s: MG(rot=%lld rad=%.3f) OM(eff=%lld raw=%lld lastIf=%lld) WS(%.95s)",
                          tag, mgRot, (double)mgOrientRad, eff, raw, lastIf, wsDesc.UTF8String);
        } @catch (NSException *ex) {
            maliKernelLog("[mali-orient] %s diag exc: %.90s", tag, ex.description.UTF8String);
        }
    }
}

static id tb375fcAddOrientObs(__unsafe_unretained id self, SEL cmd, __unsafe_unretained id obs) {
    id ret = gOrigAddOrientObs ? gOrigAddOrientObs(self, cmd, obs) : nil;
    id mgr = self;
    if (!gCapturedOrientMgr) {
        pushInitialLandscape(mgr, "addObserver", true);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(8 * NSEC_PER_SEC)),
                       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            pushInitialLandscape(mgr, "addObserver+8s", false);
            logBackboardDisplayGeometry("bb+8s");
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(20 * NSEC_PER_SEC)),
                       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            pushInitialLandscape(mgr, "addObserver+20s", false);
            logBackboardDisplayGeometry("bb+20s");
        });
    }
    return ret;
}

static void tb375fcSetOrientEnabled(__unsafe_unretained id self, SEL cmd, BOOL enabled) {
    if (gOrigSetOrientEnabled) gOrigSetOrientEnabled(self, cmd, enabled);
    id mgr = self;
    if (enabled) {
        pushInitialLandscape(mgr, "setEnabled(1)", false);
    }
}

__attribute__((constructor)) static void tb375fcBackboarddTuning(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "backboardd") != 0) return;
    @autoreleasepool {
        // 1. Physical backlight control hook
        dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_NOW);
        Class cls = objc_getClass("BrightnessSystemInternal");
        Method m = cls ? class_getInstanceMethod(cls, sel_registerName("initBLControl:")) : nullptr;
        char argType[16] = {};
        if (m) method_getArgumentType(m, 2, argType, sizeof(argType));
        if (m && method_getNumberOfArguments(m) == 3 && argType[0] && strchr("qQlL", argType[0])) {
            gOrigInitBLControl = reinterpret_cast<BOOL (*)(__unsafe_unretained id, SEL, long long)>(
                method_setImplementation(m, reinterpret_cast<IMP>(tb375fcInitBLControl)));
            maliKernelLog("[mali-bl] physical brightness control hook armed (type=%s)", argType);
        } else {
            maliKernelLog("[mali-bl] initBLControl: ABI mismatch (cls=%p m=%p type=%s)", cls, m, argType);
        }

        // 1b. Landscape orientation bootstrap hook on BKOrientationManager (boot-arg init-orient=3)
        char orientBuf[16] = {};
        if (bootArgToken("init-orient=", orientBuf, sizeof(orientBuf)) && orientBuf[0]) {
            gTargetInitOrient = strtoll(orientBuf, nullptr, 0);
        }
        if (gTargetInitOrient >= 1 && gTargetInitOrient <= 4) {
            Class omCls = objc_getClass("BKOrientationManager");
            int hooked = 0;
            char retObs[16] = {}, retEn[16] = {};
            if (omCls) {
                if (Method mo = class_getInstanceMethod(omCls, sel_registerName("addOrientationObserver:"))) {
                    method_getReturnType(mo, retObs, sizeof(retObs));
                    if (retObs[0] == '@' && method_getNumberOfArguments(mo) == 3) {
                        gOrigAddOrientObs = reinterpret_cast<id (*)(__unsafe_unretained id, SEL, __unsafe_unretained id)>(
                            method_setImplementation(mo, reinterpret_cast<IMP>(tb375fcAddOrientObs)));
                        hooked |= 1;
                    }
                }
                if (Method me = class_getInstanceMethod(omCls, sel_registerName("setOrientationEventsEnabled:"))) {
                    method_getReturnType(me, retEn, sizeof(retEn));
                    if (retEn[0] == 'v' && method_getNumberOfArguments(me) == 3) {
                        gOrigSetOrientEnabled = reinterpret_cast<void (*)(__unsafe_unretained id, SEL, BOOL)>(
                            method_setImplementation(me, reinterpret_cast<IMP>(tb375fcSetOrientEnabled)));
                        hooked |= 4;
                    }
                }
            }
            maliKernelLog("[mali-orient] BKOrientationManager hook armed target=%lld cls=%p mask=0x%x ret=(%s,%s)",
                          gTargetInitOrient, omCls, hooked, retObs, retEn);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(4 * NSEC_PER_SEC)),
                           dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                logBackboardDisplayGeometry("bb+4s");
            });

            // v20j: Live BKOrientationManager rotation bridge (polls Tb375fcMali DEV_QUERY info.pad0
            // for Vol+ + Vol- 650ms hold or @@TB375FC_ROTATE@@ orientation toggles!).
            dispatch_queue_t rotQ = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
            static dispatch_source_t sRotTimer = nullptr;
            sRotTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, rotQ);
            if (sRotTimer) {
                dispatch_source_set_timer(sRotTimer,
                                          dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)),
                                          150ULL * NSEC_PER_MSEC, 30ULL * NSEC_PER_MSEC);
                dispatch_source_set_event_handler(sRotTimer, ^{
                    static uint32_t sLastOrientSeq = 0u;
                    io_connect_t conn = maliLogConnect();
                    if (conn == MACH_PORT_NULL || !gCapturedOrientMgr) return;
                    Tb375fcMaliDevInfo di = {};
                    size_t outSz = sizeof(di);
                    if (IOConnectCallStructMethod(conn, MALI_SEL_DEV_QUERY, nullptr, 0, &di, &outSz) != KERN_SUCCESS) return;
                    const uint32_t seq = di.pad0 >> 8;
                    const uint32_t ori = di.pad0 & 0xFFu;
                    if (seq != sLastOrientSeq && ori >= 1u && ori <= 4u) {
                        sLastOrientSeq = seq;
                        gTargetInitOrient = (long long)ori;
                        id mgr = gCapturedOrientMgr;
                        long long eff = queryOrientLong(mgr, "effectiveDeviceOrientation");
                        long long raw = queryOrientLong(mgr, "currentRawDeviceOrientation");
                        long long lastIf = queryOrientLong(mgr, "lastEffectiveInterfaceOrientation");
                        SEL updSel = sel_registerName("updateDeviceOrientation:changeSource:");
                        if ([mgr respondsToSelector:updSel]) {
                            ((void (*)(id, SEL, long long, long long))objc_msgSend)(mgr, updSel, (long long)ori, 1LL);
                            maliKernelLog("[mali-orient] live-rotate seq=%u orient=%u (was eff=%lld raw=%lld lastIf=%lld)",
                                          seq, ori, eff, raw, lastIf);
                            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(600 * NSEC_PER_MSEC)), rotQ, ^{
                                logBackboardDisplayGeometry("post-rot");
                            });
                        }
                    }
                });
                dispatch_resume(sRotTimer);
            }
        }

        // 2. ca-triple-buffer=1: enable CA_FORCE_TRIPLE_BUFFERED_LATENCY for smooth 120Hz pipelining
        if (bootArgIsOne("ca-triple-buffer=")) {
            auto setOption = reinterpret_cast<void (*)(unsigned, bool)>(dlsym(RTLD_DEFAULT, "CASetDebugOption"));
            auto optionName = reinterpret_cast<const char *(*)(unsigned)>(dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName"));
            unsigned idx = ~0u;
            for (unsigned i = 0; optionName && i < 1024u; ++i) {
                const char *nm = optionName(i);
                if (!nm) break;
                if (strcmp(nm, "CA_FORCE_TRIPLE_BUFFERED_LATENCY") == 0) {
                    idx = i;
                    break;
                }
            }
            if (setOption && idx != ~0u) {
                setOption(idx, true);
                maliKernelLog("[mali-bb] CA_FORCE_TRIPLE_BUFFERED_LATENCY set (idx=%u)", idx);
            } else {
                maliKernelLog("[mali-bb] CA_FORCE_TRIPLE_BUFFERED_LATENCY not found (set=%p idx=%u)", (void *)setOption, idx);
            }
        }
    }
}

// Run 30 SpringBoard Tuning:
//   1. AppSync FrontBoard trust hook (moved out of /System/Library/CoreServices bindfs so
//      lsd anchors SpringBoard.app permanently on sealed APFS rootfs /, fixing the recurring
//      second-boot "Got nil for _systemAppInfo." SIGABRT crash!).
//   2. Full-screen 16:10 Classic-Mode bypass for iPad-capable apps (UIDeviceFamily contains 2):
//      iPadOS 27's hardcoded screen table doesn't contain TB375FC's 1472x920 pt (2944x1840 px)
//      reference bounds, causing SpringBoard to force 1318x920 pt (~5% left/right black bars)
//      on third-party iPad apps (Bilibili, Goodnotes, etc.). Leaving iPhone-only apps untouched.
static NSUInteger (*gOrigSBTrustState)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
static BOOL (*gOrigAppInfoDisablesClassic)(__unsafe_unretained id, SEL) = nullptr;
static BOOL (*gOrigAppBypassesClassic)(__unsafe_unretained id, SEL) = nullptr;
static long long (*gOrigAppDefaultClassic)(__unsafe_unretained id, SEL) = nullptr;
static long long (*gOrigAppClassicMode)(__unsafe_unretained id, SEL) = nullptr;
static BOOL (*gOrigAppIsClassic)(__unsafe_unretained id, SEL) = nullptr;
static BOOL (*gOrigAppIsClassicScaled)(__unsafe_unretained id, SEL) = nullptr;
static BOOL (*gOrigAppIsClassicRounded)(__unsafe_unretained id, SEL) = nullptr;

static std::atomic<int> gSBAppSyncHits{0};
static std::atomic<int> gSBFullScreenHits{0};

static bool isUserDataAppBundleURL(NSURL *url) {
    if (!url || ![url isKindOfClass:[NSURL class]] || !url.isFileURL) return false;
    NSString *path = url.URLByResolvingSymlinksInPath.URLByStandardizingPath.path;
    if (!path) return false;
    if (![path hasPrefix:@"/private/var/"] && ![path hasPrefix:@"/var/"]) return false;
    for (NSString *component in path.pathComponents) {
        if ([component hasSuffix:@".app"] && component.length > 4) return true;
    }
    return false;
}

static NSUInteger tb375fcSBTrustState(__unsafe_unretained id self, SEL cmd, __unsafe_unretained id application) {
    NSUInteger state = gOrigSBTrustState ? gOrigSBTrustState(self, cmd, application) : 0;
    if (state == 8 || !application) return state;
    SEL urlSel = sel_registerName("bundleURL");
    if (![application respondsToSelector:urlSel]) return state;
    NSURL *url = ((NSURL *(*)(id, SEL))objc_msgSend)(application, urlSel);
    if (isUserDataAppBundleURL(url)) {
        int seq = ++gSBAppSyncHits;
        if (seq <= 16) {
            maliKernelLog("[mali-sb] appsync trust %lu->8 for %.96s",
                          (unsigned long)state, url.path ? url.path.UTF8String : "?");
        }
        return 8;
    }
    return state;
}

static bool isIpadCapableAppInfo(__unsafe_unretained id info) {
    if (!info) return false;
    SEL famSel = sel_registerName("deviceFamilies");
    if (![info respondsToSelector:famSel]) return false;
    id fams = ((id (*)(id, SEL))objc_msgSend)(info, famSel);
    if (![fams isKindOfClass:[NSArray class]]) return false;
    for (id n in (NSArray *)fams) {
        if ([n respondsToSelector:@selector(intValue)] && [n intValue] == 2) return true;
    }
    return false;
}

static bool shouldBypassClassicForSBApp(__unsafe_unretained id app) {
    if (!app) return false;
    SEL infoSel = sel_registerName("info");
    if (![app respondsToSelector:infoSel]) return false;
    id info = ((id (*)(id, SEL))objc_msgSend)(app, infoSel);
    return isIpadCapableAppInfo(info);
}

static void logSBBypassIfThirdParty(const char *tag, __unsafe_unretained id obj, long long origVal) {
    SEL bidSel = sel_registerName("bundleIdentifier");
    if (!obj || ![obj respondsToSelector:bidSel]) return;
    id bid = ((id (*)(id, SEL))objc_msgSend)(obj, bidSel);
    if (![bid isKindOfClass:[NSString class]]) return;
    NSString *s = (NSString *)bid;
    if ([s hasPrefix:@"com.apple."]) return;
    int seq = ++gSBFullScreenHits;
    if (seq <= 24) {
        maliKernelLog("[mali-sb] fullscreen(%s) orig=%lld -> native 16:10 for %.64s",
                      tag, origVal, s.UTF8String);
    }
}

static BOOL tb375fcAppInfoDisablesClassic(__unsafe_unretained id self, SEL cmd) {
    if (isIpadCapableAppInfo(self)) return YES;
    return gOrigAppInfoDisablesClassic ? gOrigAppInfoDisablesClassic(self, cmd) : NO;
}

static BOOL tb375fcAppBypassesClassic(__unsafe_unretained id self, SEL cmd) {
    if (shouldBypassClassicForSBApp(self)) {
        BOOL orig = gOrigAppBypassesClassic ? gOrigAppBypassesClassic(self, cmd) : NO;
        if (!orig) logSBBypassIfThirdParty("bypass", self, (long long)orig);
        return YES;
    }
    return gOrigAppBypassesClassic ? gOrigAppBypassesClassic(self, cmd) : NO;
}

static long long tb375fcAppDefaultClassic(__unsafe_unretained id self, SEL cmd) {
    if (shouldBypassClassicForSBApp(self)) {
        long long orig = gOrigAppDefaultClassic ? gOrigAppDefaultClassic(self, cmd) : 0;
        if (orig != 0) logSBBypassIfThirdParty("defClassic", self, orig);
        return 0;
    }
    return gOrigAppDefaultClassic ? gOrigAppDefaultClassic(self, cmd) : 0;
}

static long long tb375fcAppClassicMode(__unsafe_unretained id self, SEL cmd) {
    if (shouldBypassClassicForSBApp(self)) {
        long long orig = gOrigAppClassicMode ? gOrigAppClassicMode(self, cmd) : 0;
        if (orig != 0) logSBBypassIfThirdParty("classicMode", self, orig);
        return 0;
    }
    return gOrigAppClassicMode ? gOrigAppClassicMode(self, cmd) : 0;
}

static BOOL tb375fcAppIsClassic(__unsafe_unretained id self, SEL cmd) {
    if (shouldBypassClassicForSBApp(self)) return NO;
    return gOrigAppIsClassic ? gOrigAppIsClassic(self, cmd) : NO;
}

static BOOL tb375fcAppIsClassicScaled(__unsafe_unretained id self, SEL cmd) {
    if (shouldBypassClassicForSBApp(self)) return NO;
    return gOrigAppIsClassicScaled ? gOrigAppIsClassicScaled(self, cmd) : NO;
}

static BOOL tb375fcAppIsClassicRounded(__unsafe_unretained id self, SEL cmd) {
    if (shouldBypassClassicForSBApp(self)) return NO;
    return gOrigAppIsClassicRounded ? gOrigAppIsClassicRounded(self, cmd) : NO;
}

static void (*gOrigSetIgnoreHIDEdgeFlags)(__unsafe_unretained id, SEL, BOOL) = nullptr;
static void (*gOrigSetShouldUseGrapeFlags)(__unsafe_unretained id, SEL, BOOL) = nullptr;

static BOOL tb375fcAlwaysYes(__unsafe_unretained id, SEL) { return YES; }
static BOOL tb375fcAlwaysNo(__unsafe_unretained id, SEL) { return NO; }
static void tb375fcForceIgnoreHIDEdgeFlags(__unsafe_unretained id self, SEL cmd, BOOL) {
    if (gOrigSetIgnoreHIDEdgeFlags) gOrigSetIgnoreHIDEdgeFlags(self, cmd, YES);
}
static void tb375fcForceNoGrapeFlags(__unsafe_unretained id self, SEL cmd, BOOL) {
    if (gOrigSetShouldUseGrapeFlags) gOrigSetShouldUseGrapeFlags(self, cmd, NO);
}

__attribute__((constructor)) static void tb375fcUiKitEdgeGestureTuning(void) {
    if (bootArgIsZero("non-grape-edge=")) return;
    @autoreleasepool {
        unsigned edgeMask = 0;
        auto hookBool0Ret = [&](Class c, const char *selName, BOOL (*fn)(__unsafe_unretained id, SEL), unsigned bit) {
            if (!c) return;
            Method m = class_getInstanceMethod(c, sel_registerName(selName));
            char rt[16] = {};
            if (m) method_getReturnType(m, rt, sizeof(rt));
            if (m && method_getNumberOfArguments(m) == 2 && (rt[0] == 'B' || rt[0] == 'c')) {
                method_setImplementation(m, reinterpret_cast<IMP>(fn));
                edgeMask |= bit;
            }
        };
        auto hookVoid1Bool = [&](Class c, const char *selName, void (*fn)(__unsafe_unretained id, SEL, BOOL),
                                 void (**origOut)(__unsafe_unretained id, SEL, BOOL), unsigned bit) {
            if (!c) return;
            Method m = class_getInstanceMethod(c, sel_registerName(selName));
            char rt[16] = {}, at[16] = {};
            if (m) {
                method_getReturnType(m, rt, sizeof(rt));
                method_getArgumentType(m, 2, at, sizeof(at));
            }
            if (m && method_getNumberOfArguments(m) == 3 && rt[0] == 'v' && (at[0] == 'B' || at[0] == 'c')) {
                *origOut = reinterpret_cast<void (*)(__unsafe_unretained id, SEL, BOOL)>(
                    method_setImplementation(m, reinterpret_cast<IMP>(fn)));
                edgeMask |= bit;
            }
        };

        Class uiseCls = objc_getClass("_UISEGestureFeatureSettings");
        Class sepCls  = objc_getClass("_UIScreenEdgePanRecognizer");
        Class csCls   = objc_getClass("CSCoverSheetDismissGestureSettings");
        hookBool0Ret(uiseCls, "ignoreHIDEdgeFlags", tb375fcAlwaysYes, 1u << 0);
        hookVoid1Bool(uiseCls, "setIgnoreHIDEdgeFlags:", tb375fcForceIgnoreHIDEdgeFlags, &gOrigSetIgnoreHIDEdgeFlags, 1u << 1);
        hookBool0Ret(sepCls, "useGrapeFlags", tb375fcAlwaysNo, 1u << 2);
        hookBool0Ret(sepCls, "shouldUseGrapeFlags", tb375fcAlwaysNo, 1u << 3);
        hookVoid1Bool(sepCls, "setShouldUseGrapeFlags:", tb375fcForceNoGrapeFlags, &gOrigSetShouldUseGrapeFlags, 1u << 4);
        hookBool0Ret(csCls, "usesGrapeFlags", tb375fcAlwaysNo, 1u << 5);

        if (edgeMask != 0) {
            const char *prog = getprogname();
            maliKernelLog("[mali-uikit] non-Grape edge gestures armed mask=0x%x proc=%.28s",
                          edgeMask, prog ? prog : "?");
        }
    }
}

__attribute__((constructor)) static void tb375fcSpringBoardTuning(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "SpringBoard") != 0) return;
    @autoreleasepool {
        int appsyncArmed = 0;
        if (bootArgIsOne("appsync=")) {
            dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_NOW);
            Class fbsCls = objc_getClass("FBSSignatureValidationService");
            Method tm = fbsCls ? class_getInstanceMethod(fbsCls, sel_registerName("trustStateForApplication:")) : nullptr;
            char retT[16] = {}, argT[16] = {};
            if (tm) {
                method_getReturnType(tm, retT, sizeof(retT));
                method_getArgumentType(tm, 2, argT, sizeof(argT));
            }
            if (tm && method_getNumberOfArguments(tm) == 3 && retT[0] == 'Q' && argT[0] == '@') {
                gOrigSBTrustState = reinterpret_cast<NSUInteger (*)(__unsafe_unretained id, SEL, __unsafe_unretained id)>(
                    method_setImplementation(tm, reinterpret_cast<IMP>(tb375fcSBTrustState)));
                appsyncArmed = 1;
            } else {
                maliKernelLog("[mali-sb] appsync ABI mismatch cls=%p m=%p ret=%s arg=%s", fbsCls, tm, retT, argT);
            }
        }

        unsigned classicMask = 0;
        if (!bootArgIsZero("sb-fullscreen=")) {
            auto hookBool0 = [&](Class c, const char *selName, BOOL (*fn)(__unsafe_unretained id, SEL),
                                 BOOL (**origOut)(__unsafe_unretained id, SEL), unsigned bit) {
                if (!c) return;
                Method m = class_getInstanceMethod(c, sel_registerName(selName));
                char rt[16] = {};
                if (m) method_getReturnType(m, rt, sizeof(rt));
                if (m && method_getNumberOfArguments(m) == 2 && (rt[0] == 'B' || rt[0] == 'c')) {
                    *origOut = reinterpret_cast<BOOL (*)(__unsafe_unretained id, SEL)>(
                        method_setImplementation(m, reinterpret_cast<IMP>(fn)));
                    classicMask |= bit;
                }
            };
            auto hookLong0 = [&](Class c, const char *selName, long long (*fn)(__unsafe_unretained id, SEL),
                                 long long (**origOut)(__unsafe_unretained id, SEL), unsigned bit) {
                if (!c) return;
                Method m = class_getInstanceMethod(c, sel_registerName(selName));
                char rt[16] = {};
                if (m) method_getReturnType(m, rt, sizeof(rt));
                if (m && method_getNumberOfArguments(m) == 2 && rt[0] && strchr("qQlL", rt[0])) {
                    *origOut = reinterpret_cast<long long (*)(__unsafe_unretained id, SEL)>(
                        method_setImplementation(m, reinterpret_cast<IMP>(fn)));
                    classicMask |= bit;
                }
            };

            Class appInfoCls = objc_getClass("SBApplicationInfo");
            Class appCls = objc_getClass("SBApplication");
            hookBool0(appInfoCls, "disablesClassicMode", tb375fcAppInfoDisablesClassic, &gOrigAppInfoDisablesClassic, 1u << 0);
            hookBool0(appCls, "_bypassesClassicMode", tb375fcAppBypassesClassic, &gOrigAppBypassesClassic, 1u << 1);
            hookLong0(appCls, "_defaultClassicMode", tb375fcAppDefaultClassic, &gOrigAppDefaultClassic, 1u << 2);
            hookLong0(appCls, "_classicMode", tb375fcAppClassicMode, &gOrigAppClassicMode, 1u << 3);
            hookBool0(appCls, "isClassic", tb375fcAppIsClassic, &gOrigAppIsClassic, 1u << 4);
            hookBool0(appCls, "isClassicAppScaled", tb375fcAppIsClassicScaled, &gOrigAppIsClassicScaled, 1u << 5);
            hookBool0(appCls, "isClassicAppWithRoundedCorners", tb375fcAppIsClassicRounded, &gOrigAppIsClassicRounded, 1u << 6);
        }

        // v20k: Stage Manager / Flexible Windowing enablement (100% root-caused from 24A446 SpringBoard):
        //   SBPlatformController::init reads MGGetBoolAnswer("MedusaPinnedAppCapability") and
        //   "MedusaFloatingLiveAppCapability" (both 0 on J820AP under vmm-present=1), leaving
        //   _medusaCapabilities=0 -> SBWindowScene -supportsMultitasking=NO -> singleAppContext (fl=0, as=0).
        unsigned chamoisMask = 0;
        if (!bootArgIsZero("sb-chamois=")) {
            Class platCls = objc_getClass("SBPlatformController");
            if (platCls) {
                if (Method mCap = class_getInstanceMethod(platCls, sel_registerName("medusaCapabilities"))) {
                    char rt[16] = {};
                    method_getReturnType(mCap, rt, sizeof(rt));
                    if (method_getNumberOfArguments(mCap) == 2 && rt[0] && strchr("qQlLiI", rt[0])) {
                        method_setImplementation(mCap, reinterpret_cast<IMP>(+[](__unsafe_unretained id, SEL) -> long long {
                            return 2LL;
                        }));
                        chamoisMask |= (1u << 0);
                    }
                }
                if (Method mIs = class_getInstanceMethod(platCls, sel_registerName("isMedusaCapable"))) {
                    char rt[16] = {};
                    method_getReturnType(mIs, rt, sizeof(rt));
                    if (method_getNumberOfArguments(mIs) == 2 && (rt[0] == 'B' || rt[0] == 'c')) {
                        method_setImplementation(mIs, reinterpret_cast<IMP>(tb375fcAlwaysYes));
                        chamoisMask |= (1u << 1);
                    }
                }
                // v20l: Sync already-initialized SBPlatformController._medusaCapabilities ivar to 2
                // so any direct-ivar reader matches our swizzled -medusaCapabilities getter.
                if ([platCls respondsToSelector:sel_registerName("sharedInstance")]) {
                    id platInst = ((id (*)(id, SEL))objc_msgSend)(platCls, sel_registerName("sharedInstance"));
                    if (platInst) {
                        if (Ivar iv = class_getInstanceVariable(platCls, "_medusaCapabilities")) {
                            const char *enc = ivar_getTypeEncoding(iv);
                            ptrdiff_t off = ivar_getOffset(iv);
                            if (enc && off > 0) {
                                uint8_t *base = reinterpret_cast<uint8_t *>((__bridge void *)platInst);
                                if (enc[0] == 'q' || enc[0] == 'Q') {
                                    *reinterpret_cast<int64_t *>(base + off) = 2;
                                    chamoisMask |= (1u << 4);
                                } else if (enc[0] == 'i' || enc[0] == 'I') {
                                    *reinterpret_cast<int32_t *>(base + off) = 2;
                                    chamoisMask |= (1u << 4);
                                }
                            }
                        }
                    }
                }
            }
            if (Class appInfoCls2 = objc_getClass("SBApplicationInfo")) {
                static BOOL (*sOrigSupportsMw)(__unsafe_unretained id, SEL) = nullptr;
                static SEL sWfsSel = nullptr;
                static int sWfsPresent = -1;
                if (Method mMw = class_getInstanceMethod(appInfoCls2, sel_registerName("supportsMultiwindow"))) {
                    char rt[16] = {};
                    method_getReturnType(mMw, rt, sizeof(rt));
                    if (method_getNumberOfArguments(mMw) == 2 && (rt[0] == 'B' || rt[0] == 'c')) {
                        sWfsSel = sel_registerName("wantsFullScreen");
                        sWfsPresent = class_getInstanceMethod(appInfoCls2, sWfsSel) ? 1 : 0;
                        sOrigSupportsMw = reinterpret_cast<BOOL (*)(__unsafe_unretained id, SEL)>(
                            method_setImplementation(mMw, reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd) -> BOOL {
                                if (sOrigSupportsMw && sOrigSupportsMw(self, cmd)) return YES;
                                if (!isIpadCapableAppInfo(self)) return NO;
                                if (sWfsPresent == 1 &&
                                    ((BOOL (*)(id, SEL))objc_msgSend)(self, sWfsSel)) {
                                    return NO;
                                }
                                return YES;
                            })));
                        chamoisMask |= (1u << 2);
                    }
                }
            }
        }

        // v20k: Live Screen Rotation in SpringBoard (pairs with backboardd BKOrientationManager poller):
        //   Capture SBDeviceOrientationUpdateManager instance and poll Tb375fcMali DEV_QUERY info.pad0
        //   for Vol+ + Vol- 650ms hold or @@TB375FC_ROTATE@@ toggles -> apply on main queue via
        //   [[UIDevice currentDevice] setOrientation:ori animated:YES] (+ pipeline fallback)!
        static __weak id sCapturedSbOrientMgr = nil;
        if (Class sboCls = objc_getClass("SBDeviceOrientationUpdateManager")) {
            static id (*sOrigSboInit)(__unsafe_unretained id, SEL) = nullptr;
            if (Method mi = class_getInstanceMethod(sboCls, @selector(init))) {
                char rt[16] = {};
                method_getReturnType(mi, rt, sizeof(rt));
                if (method_getNumberOfArguments(mi) == 2 && rt[0] == '@') {
                    sOrigSboInit = reinterpret_cast<id (*)(__unsafe_unretained id, SEL)>(
                        method_setImplementation(mi, reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd) -> id {
                            id r = sOrigSboInit ? sOrigSboInit(self, cmd) : nil;
                            if (r) sCapturedSbOrientMgr = r;
                            return r;
                        })));
                    chamoisMask |= (1u << 3);
                }
            }
        }
        {
            dispatch_queue_t sbRotQ = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
            static dispatch_source_t sSbRotTimer = nullptr;
            sSbRotTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, sbRotQ);
            if (sSbRotTimer) {
                dispatch_source_set_timer(sSbRotTimer,
                                          dispatch_time(DISPATCH_TIME_NOW, (int64_t)(8 * NSEC_PER_SEC)),
                                          150ULL * NSEC_PER_MSEC, 30ULL * NSEC_PER_MSEC);
                dispatch_source_set_event_handler(sSbRotTimer, ^{
                    static uint32_t sLastSbSeq = 0u;
                    io_connect_t conn = maliLogConnect();
                    if (conn == MACH_PORT_NULL) return;
                    Tb375fcMaliDevInfo di = {};
                    size_t outSz = sizeof(di);
                    if (IOConnectCallStructMethod(conn, MALI_SEL_DEV_QUERY, nullptr, 0, &di, &outSz) != KERN_SUCCESS) return;
                    const uint32_t seq = di.pad0 >> 8;
                    const uint32_t ori = di.pad0 & 0xFFu;
                    if (seq != sLastSbSeq && ori >= 1u && ori <= 4u) {
                        sLastSbSeq = seq;
                        dispatch_async(dispatch_get_main_queue(), ^{
                            @autoreleasepool {
                                @try {
                                    int wasLocked = -1;
                                    Class lmCls = objc_getClass("SBOrientationLockManager");
                                    if (lmCls && [lmCls respondsToSelector:sel_registerName("sharedInstance")]) {
                                        id lm = ((id (*)(id, SEL))objc_msgSend)(lmCls, sel_registerName("sharedInstance"));
                                        if (lm && [lm respondsToSelector:sel_registerName("isUserLocked")]) {
                                            BOOL lk = ((BOOL (*)(id, SEL))objc_msgSend)(lm, sel_registerName("isUserLocked"));
                                            wasLocked = lk ? 1 : 0;
                                            if (lk && [lm respondsToSelector:sel_registerName("unlock")]) {
                                                ((void (*)(id, SEL))objc_msgSend)(lm, sel_registerName("unlock"));
                                            }
                                        }
                                    }
                                    id dev = nil;
                                    long long oldDevO = -1, oldIfO = -1;
                                    Class devCls = objc_getClass("UIDevice");
                                    if (devCls && [devCls respondsToSelector:sel_registerName("currentDevice")]) {
                                        dev = ((id (*)(id, SEL))objc_msgSend)(devCls, sel_registerName("currentDevice"));
                                        if (dev && [dev respondsToSelector:sel_registerName("orientation")]) {
                                            oldDevO = ((long long (*)(id, SEL))objc_msgSend)(dev, sel_registerName("orientation"));
                                        }
                                    }
                                    id uiApp = nil;
                                    Class uaCls = objc_getClass("UIApplication");
                                    if (uaCls && [uaCls respondsToSelector:sel_registerName("sharedApplication")]) {
                                        uiApp = ((id (*)(id, SEL))objc_msgSend)(uaCls, sel_registerName("sharedApplication"));
                                        if (uiApp && [uiApp respondsToSelector:sel_registerName("activeInterfaceOrientation")]) {
                                            oldIfO = ((long long (*)(id, SEL))objc_msgSend)(uiApp, sel_registerName("activeInterfaceOrientation"));
                                        }
                                    }
                                    id mgr = sCapturedSbOrientMgr;
                                    int usedPipe = 0;
                                    SEL sPipe = sel_registerName("_pipelineManagerSaysEnqueueOrientationUpdateToDeviceOrientation:source:");
                                    if (mgr && [mgr respondsToSelector:sPipe]) {
                                        ((void (*)(id, SEL, long long, long long))objc_msgSend)(mgr, sPipe, (long long)ori, 1LL);
                                        usedPipe = 1;
                                    }
                                    SEL sSetOA = sel_registerName("setOrientation:animated:");
                                    if (dev && [dev respondsToSelector:sSetOA]) {
                                        ((void (*)(id, SEL, long long, BOOL))objc_msgSend)(dev, sSetOA, (long long)ori, YES);
                                    }
                                    if (mgr && [mgr respondsToSelector:sel_registerName("setLastUpdatedDeviceOrientation:")]) {
                                        ((void (*)(id, SEL, long long))objc_msgSend)(mgr, sel_registerName("setLastUpdatedDeviceOrientation:"), (long long)ori);
                                    }
                                    maliKernelLog("[mali-sb-rot] seq=%u req=%u oldDev=%lld oldIf=%lld lock=%d pipe=%d mgr=%p",
                                                  seq, ori, oldDevO, oldIfO, wasLocked, usedPipe, (__bridge void *)mgr);
                                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(700 * NSEC_PER_MSEC)),
                                                   dispatch_get_main_queue(), ^{
                                        @autoreleasepool {
                                            long long newDevO = (dev && [dev respondsToSelector:sel_registerName("orientation")])
                                                ? ((long long (*)(id, SEL))objc_msgSend)(dev, sel_registerName("orientation")) : -1;
                                            long long newIfO = (uiApp && [uiApp respondsToSelector:sel_registerName("activeInterfaceOrientation")])
                                                ? ((long long (*)(id, SEL))objc_msgSend)(uiApp, sel_registerName("activeInterfaceOrientation")) : -1;
                                            // v20l: Log UIScreen bounds + fixedCoordinateSpace + keyWindow frame for visual rotation root-cause
                                            NSString *scrStr = @"?";
                                            Class scrCls = objc_getClass("UIScreen");
                                            if (scrCls && [scrCls respondsToSelector:sel_registerName("mainScreen")]) {
                                                id scr = ((id (*)(id, SEL))objc_msgSend)(scrCls, sel_registerName("mainScreen"));
                                                if (scr) {
                                                    id bVal = [scr valueForKey:@"bounds"];
                                                    id fx = [scr respondsToSelector:sel_registerName("fixedCoordinateSpace")]
                                                        ? ((id (*)(id, SEL))objc_msgSend)(scr, sel_registerName("fixedCoordinateSpace")) : nil;
                                                    id fxB = fx ? [fx valueForKey:@"bounds"] : nil;
                                                    scrStr = [NSString stringWithFormat:@"b=%@ fx=%@", bVal ?: @"?", fxB ?: @"?"];
                                                }
                                            }
                                            maliKernelLog("[mali-sb-rot] post seq=%u dev=%lld if=%lld scr=%.96s",
                                                          seq, newDevO, newIfO, scrStr.UTF8String);
                                        }
                                    });
                                } @catch (NSException *ex) {
                                    maliKernelLog("[mali-sb-rot] exc: %.90s", ex.description.UTF8String);
                                }
                            }
                        });
                    }
                });
                dispatch_resume(sSbRotTimer);
            }
        }

        maliKernelLog("[mali-sb] SpringBoard hooks armed: appsync=%d classicMask=0x%x chamoisMask=0x%x",
                      appsyncArmed, classicMask, chamoisMask);

        if (bootArgIsOne("gest-diag=")) {
        // Run 31c: Deep gesture & system-gesture diagnostics in SpringBoard (boot-arg gated so hot path has zero overhead)
        static BOOL (*sOrigShouldBeginBottom)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
        static BOOL (*sOrigHomePanShouldBegin)(__unsafe_unretained id, SEL) = nullptr;
        static BOOL (*sOrigGrabFirst)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
        static BOOL (*sOrigGrabSecond)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
        static BOOL (*sOrigFsGrShouldBegin)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
        static BOOL (*sOrigTongueGrShouldBegin)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
        static BOOL (*sOrigDockGrShouldBegin)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
        static BOOL (*sOrigMainSysAllowed)(__unsafe_unretained id, SEL, unsigned long long) = nullptr;
        static BOOL (*sOrigBaseSysAllowed)(__unsafe_unretained id, SEL, unsigned long long) = nullptr;
        static std::atomic<int> sGestLogs{80};
        static std::atomic<int> sSysDenyLogs{40};

        auto hookBool1Obj = [&](Class c, const char *selName,
                                BOOL (*fn)(__unsafe_unretained id, SEL, __unsafe_unretained id),
                                BOOL (**origOut)(__unsafe_unretained id, SEL, __unsafe_unretained id)) -> bool {
            if (!c) return false;
            Method m = class_getInstanceMethod(c, sel_registerName(selName));
            char rt[16] = {}, at[16] = {};
            if (m) {
                method_getReturnType(m, rt, sizeof(rt));
                method_getArgumentType(m, 2, at, sizeof(at));
            }
            if (m && method_getNumberOfArguments(m) == 3 && (rt[0] == 'B' || rt[0] == 'c') && at[0] == '@') {
                *origOut = reinterpret_cast<BOOL (*)(__unsafe_unretained id, SEL, __unsafe_unretained id)>(
                    method_setImplementation(m, reinterpret_cast<IMP>(fn)));
                return true;
            }
            return false;
        };

        auto hookBool0Fn = [&](Class c, const char *selName,
                               BOOL (*fn)(__unsafe_unretained id, SEL),
                               BOOL (**origOut)(__unsafe_unretained id, SEL)) -> bool {
            if (!c) return false;
            Method m = class_getInstanceMethod(c, sel_registerName(selName));
            char rt[16] = {};
            if (m) method_getReturnType(m, rt, sizeof(rt));
            if (m && method_getNumberOfArguments(m) == 2 && (rt[0] == 'B' || rt[0] == 'c')) {
                *origOut = reinterpret_cast<BOOL (*)(__unsafe_unretained id, SEL)>(
                    method_setImplementation(m, reinterpret_cast<IMP>(fn)));
                return true;
            }
            return false;
        };

        auto hookBool1U64 = [&](Class c, const char *selName,
                                BOOL (*fn)(__unsafe_unretained id, SEL, unsigned long long),
                                BOOL (**origOut)(__unsafe_unretained id, SEL, unsigned long long)) -> bool {
            if (!c) return false;
            Method m = class_getInstanceMethod(c, sel_registerName(selName));
            char rt[16] = {}, at[16] = {};
            if (m) {
                method_getReturnType(m, rt, sizeof(rt));
                method_getArgumentType(m, 2, at, sizeof(at));
            }
            if (m && method_getNumberOfArguments(m) == 3 && (rt[0] == 'B' || rt[0] == 'c') &&
                at[0] && strchr("qQlLiI", at[0])) {
                *origOut = reinterpret_cast<BOOL (*)(__unsafe_unretained id, SEL, unsigned long long)>(
                    method_setImplementation(m, reinterpret_cast<IMP>(fn)));
                return true;
            }
            return false;
        };

        unsigned gestMask = 0;
        if (hookBool1Obj(objc_getClass("SBFluidSwitcherGestureManager"), "_shouldBeginBottomEdgePanGesture:",
            [](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id gr) -> BOOL {
                BOOL ret = sOrigShouldBeginBottom ? sOrigShouldBeginBottom(self, cmd, gr) : NO;
                if (++sGestLogs <= 80) {
                    unsigned long edges = 0;
                    int owns = -1, env = -1;
                    @try {
                        SEL sE = sel_registerName("touchedEdges");
                        if (gr && [gr respondsToSelector:sE]) edges = ((unsigned long (*)(id, SEL))objc_msgSend)(gr, sE);
                        SEL sO = sel_registerName("ownsHomeGesture");
                        if ([self respondsToSelector:sO]) owns = ((BOOL (*)(id, SEL))objc_msgSend)(self, sO) ? 1 : 0;
                        SEL sM = sel_registerName("_currentUnlockedEnvironmentMode");
                        if ([self respondsToSelector:sM]) env = (int)((long long (*)(id, SEL))objc_msgSend)(self, sM);
                    } @catch (NSException *) {}
                    maliKernelLog("[mali-sb-gest] shouldBeginBottom=%d edges=0x%lx owns=%d env=%d", (int)ret, edges, owns, env);
                }
                return ret;
            }, &sOrigShouldBeginBottom)) gestMask |= (1u << 0);

        if (hookBool0Fn(objc_getClass("SBHomeGesturePanGestureRecognizer"), "_shouldBegin",
            [](__unsafe_unretained id self, SEL cmd) -> BOOL {
                BOOL ret = sOrigHomePanShouldBegin ? sOrigHomePanShouldBegin(self, cmd) : NO;
                if (++sGestLogs <= 80) {
                    int outTrap = -1;
                    unsigned long edges = 0;
                    const char *grName = "?";
                    const char *delCls = "nil";
                    int gdCnt = -1;
                    const char *gd0 = "none";
                    @try {
                        SEL sT = sel_registerName("_isOutsideOfExclusionTrapezoid");
                        if ([self respondsToSelector:sT]) outTrap = ((BOOL (*)(id, SEL))objc_msgSend)(self, sT) ? 1 : 0;
                        SEL sE = sel_registerName("touchedEdges");
                        if ([self respondsToSelector:sE]) edges = ((unsigned long (*)(id, SEL))objc_msgSend)(self, sE);
                        SEL sN = sel_registerName("name");
                        if ([self respondsToSelector:sN]) {
                            id n = ((id (*)(id, SEL))objc_msgSend)(self, sN);
                            if ([n isKindOfClass:[NSString class]]) grName = ((NSString *)n).UTF8String;
                        }
                        SEL sD = sel_registerName("delegate");
                        if ([self respondsToSelector:sD]) {
                            id d = ((id (*)(id, SEL))objc_msgSend)(self, sD);
                            if (d) delCls = object_getClassName(d);
                        }
                        SEL sGD = sel_registerName("_gestureDelegates");
                        if ([self respondsToSelector:sGD]) {
                            id gds = ((id (*)(id, SEL))objc_msgSend)(self, sGD);
                            if ([gds respondsToSelector:@selector(count)]) {
                                gdCnt = (int)[(NSArray *)gds count];
                                if (gdCnt > 0) {
                                    id first = [gds respondsToSelector:@selector(objectAtIndex:)] ? [gds objectAtIndex:0] :
                                               ([gds respondsToSelector:@selector(anyObject)] ? [gds anyObject] : nil);
                                    if (first) gd0 = object_getClassName(first);
                                }
                            }
                        }
                    } @catch (NSException *) {}
                    maliKernelLog("[mali-sb-gest] homePan._shouldBegin=%d name=%.32s del=%.32s gd=%d(%.28s) outTrap=%d edges=0x%lx",
                                  (int)ret, grName, delCls, gdCnt, gd0, outTrap, edges);
                }
                return ret;
            }, &sOrigHomePanShouldBegin)) gestMask |= (1u << 1);

        if (hookBool1Obj(objc_getClass("SBGrabberTongue"), "_shouldShowTongueOnFirstSwipeWithRecognizer:",
            [](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id gr) -> BOOL {
                BOOL ret = sOrigGrabFirst ? sOrigGrabFirst(self, cmd, gr) : NO;
                if (++sGestLogs <= 80) {
                    const char *tName = "?";
                    @try {
                        id n = [self respondsToSelector:sel_registerName("name")] ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("name")) : nil;
                        if ([n isKindOfClass:[NSString class]]) tName = ((NSString *)n).UTF8String;
                    } @catch (NSException *) {}
                    maliKernelLog("[mali-sb-gest] grabber.showFirst=%d tongue=%.32s", (int)ret, tName);
                }
                return ret;
            }, &sOrigGrabFirst)) gestMask |= (1u << 2);

        if (hookBool1Obj(objc_getClass("SBGrabberTongue"), "_shouldAllowSecondSwipeWithRecognizer:",
            [](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id gr) -> BOOL {
                BOOL ret = sOrigGrabSecond ? sOrigGrabSecond(self, cmd, gr) : NO;
                if (++sGestLogs <= 80) {
                    maliKernelLog("[mali-sb-gest] grabber.allowSecond=%d", (int)ret);
                }
                return ret;
            }, &sOrigGrabSecond)) gestMask |= (1u << 3);

        if (hookBool1Obj(objc_getClass("SBFluidSwitcherGestureManager"), "gestureRecognizerShouldBegin:",
            [](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id gr) -> BOOL {
                BOOL ret = sOrigFsGrShouldBegin ? sOrigFsGrShouldBegin(self, cmd, gr) : NO;
                if (++sGestLogs <= 80) {
                    const char *grName = "?";
                    const char *grCls = gr ? object_getClassName(gr) : "nil";
                    int hasTx = -1;
                    @try {
                        if (gr && [gr respondsToSelector:sel_registerName("name")]) {
                            id n = ((id (*)(id, SEL))objc_msgSend)(gr, sel_registerName("name"));
                            if ([n isKindOfClass:[NSString class]]) grName = ((NSString *)n).UTF8String;
                        }
                        if ([self respondsToSelector:sel_registerName("activeGestureTransaction")]) {
                            hasTx = (((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("activeGestureTransaction")) != nil) ? 1 : 0;
                        }
                    } @catch (NSException *) {}
                    maliKernelLog("[mali-sb-gest] FSGM.shouldBegin=%d gr=%.28s(%.28s) tx=%d", (int)ret, grName, grCls, hasTx);
                }
                return ret;
            }, &sOrigFsGrShouldBegin)) gestMask |= (1u << 4);

        if (hookBool1Obj(objc_getClass("SBGrabberTongue"), "gestureRecognizerShouldBegin:",
            [](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id gr) -> BOOL {
                BOOL ret = sOrigTongueGrShouldBegin ? sOrigTongueGrShouldBegin(self, cmd, gr) : NO;
                if (++sGestLogs <= 80) {
                    const char *tName = "?";
                    const char *grName = "?";
                    @try {
                        if ([self respondsToSelector:sel_registerName("name")]) {
                            id n = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("name"));
                            if ([n isKindOfClass:[NSString class]]) tName = ((NSString *)n).UTF8String;
                        }
                        if (gr && [gr respondsToSelector:sel_registerName("name")]) {
                            id n = ((id (*)(id, SEL))objc_msgSend)(gr, sel_registerName("name"));
                            if ([n isKindOfClass:[NSString class]]) grName = ((NSString *)n).UTF8String;
                        }
                    } @catch (NSException *) {}
                    maliKernelLog("[mali-sb-gest] Tongue.shouldBegin=%d t=%.28s gr=%.28s", (int)ret, tName, grName);
                }
                return ret;
            }, &sOrigTongueGrShouldBegin)) gestMask |= (1u << 5);

        if (hookBool1Obj(objc_getClass("SBFloatingDockController"), "gestureRecognizerShouldBegin:",
            [](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id gr) -> BOOL {
                BOOL ret = sOrigDockGrShouldBegin ? sOrigDockGrShouldBegin(self, cmd, gr) : NO;
                if (++sGestLogs <= 80) {
                    const char *grName = "?";
                    int dockFull = -1;
                    @try {
                        if (gr && [gr respondsToSelector:sel_registerName("name")]) {
                            id n = ((id (*)(id, SEL))objc_msgSend)(gr, sel_registerName("name"));
                            if ([n isKindOfClass:[NSString class]]) grName = ((NSString *)n).UTF8String;
                        }
                        if ([self respondsToSelector:sel_registerName("isFloatingDockFullyPresented")]) {
                            dockFull = ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isFloatingDockFullyPresented")) ? 1 : 0;
                        }
                    } @catch (NSException *) {}
                    maliKernelLog("[mali-sb-gest] Dock.shouldBegin=%d gr=%.28s full=%d", (int)ret, grName, dockFull);
                }
                return ret;
            }, &sOrigDockGrShouldBegin)) gestMask |= (1u << 6);

        if (hookBool1U64(objc_getClass("SBMainDisplaySystemGestureManager"), "_isGestureWithTypeAllowed:",
            [](__unsafe_unretained id self, SEL cmd, unsigned long long gtype) -> BOOL {
                BOOL ret = sOrigMainSysAllowed ? sOrigMainSysAllowed(self, cmd, gtype) : NO;
                if (!ret && ++sSysDenyLogs <= 40) {
                    maliKernelLog("[mali-sb-gest] MainSysGest.DENY type=%llu", gtype);
                }
                return ret;
            }, &sOrigMainSysAllowed)) gestMask |= (1u << 7);

        if (hookBool1U64(objc_getClass("SBSystemGestureManager"), "_isGestureWithTypeAllowed:",
            [](__unsafe_unretained id self, SEL cmd, unsigned long long gtype) -> BOOL {
                BOOL ret = sOrigBaseSysAllowed ? sOrigBaseSysAllowed(self, cmd, gtype) : NO;
                if (!ret && ++sSysDenyLogs <= 40) {
                    int a11y = -1;
                    @try {
                        if ([self respondsToSelector:sel_registerName("areSystemGesturesDisabledForAccessibility")]) {
                            a11y = ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("areSystemGesturesDisabledForAccessibility")) ? 1 : 0;
                        }
                    } @catch (NSException *) {}
                    maliKernelLog("[mali-sb-gest] BaseSysGest.DENY type=%llu a11y=%d", gtype, a11y);
                }
                return ret;
            }, &sOrigBaseSysAllowed)) gestMask |= (1u << 8);

        maliKernelLog("[mali-sb-gest] diagnostic hooks armed mask=0x%x", gestMask);
        }

        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(8 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            @autoreleasepool {
                @try {
                    long long bsHbt = -1, bsDevCls = -1;
                    int platHome = -1, setHome = -1, chamoisEn = -1, inSetup = -1, polCap7 = -1;
                    const char *polExp = "";
                    Class bsCls = objc_getClass("BSPlatform");
                    if (bsCls && [bsCls respondsToSelector:sel_registerName("sharedInstance")]) {
                        id bs = ((id (*)(id, SEL))objc_msgSend)(bsCls, sel_registerName("sharedInstance"));
                        if (bs && [bs respondsToSelector:sel_registerName("homeButtonType")]) {
                            bsHbt = ((long long (*)(id, SEL))objc_msgSend)(bs, sel_registerName("homeButtonType"));
                        }
                        if (bs && [bs respondsToSelector:sel_registerName("deviceClass")]) {
                            bsDevCls = ((long long (*)(id, SEL))objc_msgSend)(bs, sel_registerName("deviceClass"));
                        }
                    }
                    Class pcCls = objc_getClass("SBPlatformController");
                    if (pcCls && [pcCls respondsToSelector:sel_registerName("sharedInstance")]) {
                        id pc = ((id (*)(id, SEL))objc_msgSend)(pcCls, sel_registerName("sharedInstance"));
                        if (pc && [pc respondsToSelector:sel_registerName("isHomeGestureEnabled")]) {
                            platHome = ((BOOL (*)(id, SEL))objc_msgSend)(pc, sel_registerName("isHomeGestureEnabled")) ? 1 : 0;
                        }
                    }
                    Class domCls = objc_getClass("SBHomeGestureDomain");
                    if (domCls && [domCls respondsToSelector:sel_registerName("rootSettings")]) {
                        id st = ((id (*)(id, SEL))objc_msgSend)(domCls, sel_registerName("rootSettings"));
                        if (st && [st respondsToSelector:sel_registerName("isHomeGestureEnabled")]) {
                            setHome = ((BOOL (*)(id, SEL))objc_msgSend)(st, sel_registerName("isHomeGestureEnabled")) ? 1 : 0;
                        }
                    }
                    Class defCls = objc_getClass("SBDefaults");
                    if (defCls && [defCls respondsToSelector:sel_registerName("localDefaults")]) {
                        id ld = ((id (*)(id, SEL))objc_msgSend)(defCls, sel_registerName("localDefaults"));
                        if (ld && [ld respondsToSelector:sel_registerName("appSwitcherDefaults")]) {
                            id asd = ((id (*)(id, SEL))objc_msgSend)(ld, sel_registerName("appSwitcherDefaults"));
                            if (asd && [asd respondsToSelector:sel_registerName("chamoisWindowingEnabled")]) {
                                chamoisEn = ((BOOL (*)(id, SEL))objc_msgSend)(asd, sel_registerName("chamoisWindowingEnabled")) ? 1 : 0;
                            }
                        }
                    }
                    Class suCls = objc_getClass("SBSetupManager");
                    if (suCls && [suCls respondsToSelector:sel_registerName("sharedInstance")]) {
                        id su = ((id (*)(id, SEL))objc_msgSend)(suCls, sel_registerName("sharedInstance"));
                        if (su && [su respondsToSelector:sel_registerName("isInSetupMode")]) {
                            inSetup = ((BOOL (*)(id, SEL))objc_msgSend)(su, sel_registerName("isInSetupMode")) ? 1 : 0;
                        }
                    }
                    Class appCls = objc_getClass("UIApplication");
                    if (appCls && [appCls respondsToSelector:sel_registerName("sharedApplication")]) {
                        id app = ((id (*)(id, SEL))objc_msgSend)(appCls, sel_registerName("sharedApplication"));
                        if (app && [app respondsToSelector:sel_registerName("windowSceneManager")]) {
                            id wsm = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("windowSceneManager"));
                            if (wsm && [wsm respondsToSelector:sel_registerName("embeddedDisplayWindowScene")]) {
                                id ws = ((id (*)(id, SEL))objc_msgSend)(wsm, sel_registerName("embeddedDisplayWindowScene"));
                                if (ws && [ws respondsToSelector:sel_registerName("systemGestureManager")]) {
                                    id sgm = ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("systemGestureManager"));
                                    SEL sAcq = sel_registerName("acquireSystemEdgeGesturesIgnoreHIDEdgeFlagsForReason:");
                                    if (sgm && [sgm respondsToSelector:sAcq]) {
                                        static id sIgnoreEdgeAssertion = nil;
                                        if (!sIgnoreEdgeAssertion) {
                                            sIgnoreEdgeAssertion = ((id (*)(id, SEL, id))objc_msgSend)(sgm, sAcq, @"TB375FC-NonGrapeTouch");
                                            maliKernelLog("[mali-sb-gest] acquired ignoreHIDEdgeFlags assertion=%p", sIgnoreEdgeAssertion);
                                        }
                                    }
                                }
                                if (ws && [ws respondsToSelector:sel_registerName("policyAggregator")]) {
                                    id pa = ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("policyAggregator"));
                                    SEL sCap = sel_registerName("allowsCapability:explanation:");
                                    if (pa && [pa respondsToSelector:sCap]) {
                                        NSString *exp = nil;
                                        polCap7 = ((BOOL (*)(id, SEL, long long, NSString * __autoreleasing *))objc_msgSend)(pa, sCap, 7, &exp) ? 1 : 0;
                                        if (exp) polExp = exp.UTF8String;
                                    }
                                }
                            }
                        }
                    }
                    maliKernelLog("[mali-sb-gest] status: BS.hbt=%lld BS.dev=%lld platHome=%d setHome=%d chamois=%d setup=%d cap7=%d(%.48s)",
                                  bsHbt, bsDevCls, platHome, setHome, chamoisEn, inSetup, polCap7, polExp);
                    // v20j: Stage Manager / Chamois live runtime diagnostics
                    auto qBool = [](id o, const char *sn) -> int {
                        if (!o) return -2;
                        SEL s = sel_registerName(sn);
                        if (![o respondsToSelector:s]) return -3;
                        Method m = class_getInstanceMethod(object_getClass(o), s);
                        char rt[16] = {};
                        if (m) method_getReturnType(m, rt, sizeof(rt));
                        if (!m || method_getNumberOfArguments(m) != 2 || (rt[0] != 'B' && rt[0] != 'c')) return -4;
                        return ((BOOL (*)(id, SEL))objc_msgSend)(o, s) ? 1 : 0;
                    };
                    auto qLong = [](id o, const char *sn) -> long long {
                        if (!o) return -2;
                        SEL s = sel_registerName(sn);
                        if (![o respondsToSelector:s]) return -3;
                        Method m = class_getInstanceMethod(object_getClass(o), s);
                        char rt[16] = {};
                        if (m) method_getReturnType(m, rt, sizeof(rt));
                        if (!m || method_getNumberOfArguments(m) != 2 || !rt[0] || !strchr("qQlLiI", rt[0])) return -4;
                        return ((long long (*)(id, SEL))objc_msgSend)(o, s);
                    };
                    id asd2 = nil;
                    if (defCls && [defCls respondsToSelector:sel_registerName("localDefaults")]) {
                        id ld2 = ((id (*)(id, SEL))objc_msgSend)(defCls, sel_registerName("localDefaults"));
                        if (ld2 && [ld2 respondsToSelector:sel_registerName("appSwitcherDefaults")]) {
                            asd2 = ((id (*)(id, SEL))objc_msgSend)(ld2, sel_registerName("appSwitcherDefaults"));
                        }
                    }
                    id wmc = nil;
                    id sc2 = nil;
                    if (appCls && [appCls respondsToSelector:sel_registerName("sharedApplication")]) {
                        id a2 = ((id (*)(id, SEL))objc_msgSend)(appCls, sel_registerName("sharedApplication"));
                        if (a2 && [a2 respondsToSelector:sel_registerName("windowSceneManager")]) {
                            id wsm2 = ((id (*)(id, SEL))objc_msgSend)(a2, sel_registerName("windowSceneManager"));
                            if (wsm2 && [wsm2 respondsToSelector:sel_registerName("embeddedDisplayWindowScene")]) {
                                id ws2 = ((id (*)(id, SEL))objc_msgSend)(wsm2, sel_registerName("embeddedDisplayWindowScene"));
                                if (ws2 && [ws2 respondsToSelector:sel_registerName("switcherController")]) {
                                    sc2 = ((id (*)(id, SEL))objc_msgSend)(ws2, sel_registerName("switcherController"));
                                    if (sc2 && [sc2 respondsToSelector:sel_registerName("windowManagementContext")]) {
                                        wmc = ((id (*)(id, SEL))objc_msgSend)(sc2, sel_registerName("windowManagementContext"));
                                    }
                                }
                            }
                        }
                    }
                    id prefApp = nil, prefInfo = nil;
                    Class acCls = objc_getClass("SBApplicationController");
                    if (acCls && [acCls respondsToSelector:sel_registerName("sharedInstance")]) {
                        id ac = ((id (*)(id, SEL))objc_msgSend)(acCls, sel_registerName("sharedInstance"));
                        SEL sApp = sel_registerName("applicationWithBundleIdentifier:");
                        if (ac && [ac respondsToSelector:sApp]) {
                            prefApp = ((id (*)(id, SEL, id))objc_msgSend)(ac, sApp, @"com.apple.Preferences");
                            if (prefApp && [prefApp respondsToSelector:sel_registerName("info")]) {
                                prefInfo = ((id (*)(id, SEL))objc_msgSend)(prefApp, sel_registerName("info"));
                            }
                        }
                    }
                    int mgVirt = -2, mgSm = -2, mgMp = -2, mgMf = -2;
                    if (void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY)) {
                        auto pB = reinterpret_cast<bool (*)(CFStringRef)>(dlsym(mg, "MGGetBoolAnswer"));
                        if (pB) {
                            mgVirt = pB(CFSTR("IsVirtualDevice")) ? 1 : 0;
                            mgSm = pB(CFSTR("DeviceSupportsStageManager")) ? 1 : 0;
                            mgMp = pB(CFSTR("MedusaPinnedAppCapability")) ? 1 : 0;
                            mgMf = pB(CFSTR("MedusaFloatingLiveAppCapability")) ? 1 : 0;
                        }
                    }
                    id platObj = nil;
                    Class pcCls2 = objc_getClass("SBPlatformController");
                    if (pcCls2 && [pcCls2 respondsToSelector:sel_registerName("sharedInstance")]) {
                        platObj = ((id (*)(id, SEL))objc_msgSend)(pcCls2, sel_registerName("sharedInstance"));
                    }
                    int wsMt = -2;
                    if (appCls && [appCls respondsToSelector:sel_registerName("sharedApplication")]) {
                        id a3 = ((id (*)(id, SEL))objc_msgSend)(appCls, sel_registerName("sharedApplication"));
                        if (a3 && [a3 respondsToSelector:sel_registerName("windowSceneManager")]) {
                            id wsm3 = ((id (*)(id, SEL))objc_msgSend)(a3, sel_registerName("windowSceneManager"));
                            if (wsm3 && [wsm3 respondsToSelector:sel_registerName("embeddedDisplayWindowScene")]) {
                                id ws3 = ((id (*)(id, SEL))objc_msgSend)(wsm3, sel_registerName("embeddedDisplayWindowScene"));
                                wsMt = qBool(ws3, "supportsMultitasking");
                            }
                        }
                    }
                    const int asdEn = qBool(asd2, "chamoisWindowingEnabled");
                    const int wmcFl = qBool(wmc, "isFlexibleWindowingEnabled");
                    const int wmcAs = qBool(wmc, "isAutomaticStageCreationEnabled");
                    maliKernelLog("[mali-chamois] asd(en=%d wm=%lld hs=%d hd=%d) wmc(fl=%d as=%d) plat(cap=%lld mc=%d wsMt=%d) pref(mw=%d fs=%d cls=%d) mg(v=%d sm=%d mp=%d mf=%d)",
                                  asdEn, qLong(asd2, "windowingMode"),
                                  qBool(asd2, "chamoisHideStrips"), qBool(asd2, "chamoisHideDock"),
                                  wmcFl, wmcAs,
                                  qLong(platObj, "medusaCapabilities"), qBool(platObj, "isMedusaCapable"), wsMt,
                                  qBool(prefInfo, "supportsMultiwindow"),
                                  qBool(prefInfo, "wantsFullScreen"), qBool(prefApp, "isClassic"),
                                  mgVirt, mgSm, mgMp, mgMf);

                    // v20l/v20m2: Crash-safe cold-boot Stage Manager auto-refresh.
                    // If a previous toggle was interrupted by a crash (or v20m's one-time PAC crash mid-toggle),
                    // restore chamoisWindowingEnabled=YES once without overriding future user opt-outs.
                    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
                    const BOOL togglePending = [ud boolForKey:@"TB375FCChamoisTogglePending"];
                    const BOOL needOneTimeV20mRecover = ![ud boolForKey:@"TB375FCChamoisRecoverV20m"] && (asdEn == 0);
                    if (wsMt == 1 && asd2 && sc2 &&
                        ((asdEn == 1 && wmcFl == 0) || (asdEn == 0 && (togglePending || needOneTimeV20mRecover)))) {
                        const char *refMethod = "none";
                        if (asdEn == 0) {
                            if ([asd2 respondsToSelector:sel_registerName("setChamoisWindowingEnabled:")]) {
                                [ud setBool:YES forKey:@"TB375FCChamoisRecoverV20m"];
                                [ud removeObjectForKey:@"TB375FCChamoisTogglePending"];
                                ((void (*)(id, SEL, BOOL))objc_msgSend)(asd2, sel_registerName("setChamoisWindowingEnabled:"), YES);
                                refMethod = togglePending ? "asd.recover-pending" : "asd.recover-v20m";
                            }
                        } else if ([sc2 respondsToSelector:sel_registerName("_updateWindowManagementContext")]) {
                            ((void (*)(id, SEL))objc_msgSend)(sc2, sel_registerName("_updateWindowManagementContext"));
                            refMethod = "sc._updateWMC";
                        } else if ([sc2 respondsToSelector:sel_registerName("updateWindowManagementContext")]) {
                            ((void (*)(id, SEL))objc_msgSend)(sc2, sel_registerName("updateWindowManagementContext"));
                            refMethod = "sc.updateWMC";
                        } else if ([asd2 respondsToSelector:sel_registerName("setChamoisWindowingEnabled:")]) {
                            [ud setBool:YES forKey:@"TB375FCChamoisTogglePending"];
                            [ud setBool:YES forKey:@"TB375FCChamoisRecoverV20m"];
                            ((void (*)(id, SEL, BOOL))objc_msgSend)(asd2, sel_registerName("setChamoisWindowingEnabled:"), NO);
                            ((void (*)(id, SEL, BOOL))objc_msgSend)(asd2, sel_registerName("setChamoisWindowingEnabled:"), YES);
                            [ud removeObjectForKey:@"TB375FCChamoisTogglePending"];
                            refMethod = "asd.sync-toggle";
                        }
                        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(500 * NSEC_PER_MSEC)),
                                       dispatch_get_main_queue(), ^{
                            @autoreleasepool {
                                id wmc2 = [sc2 respondsToSelector:sel_registerName("windowManagementContext")]
                                    ? ((id (*)(id, SEL))objc_msgSend)(sc2, sel_registerName("windowManagementContext")) : nil;
                                maliKernelLog("[mali-chamois] post-refresh(%s) asd(en=%d hs=%d) wmc(fl=%d as=%d bs=%lld)",
                                              refMethod, qBool(asd2, "chamoisWindowingEnabled"),
                                              qBool(asd2, "chamoisHideStrips"),
                                              qBool(wmc2, "isFlexibleWindowingEnabled"),
                                              qBool(wmc2, "isAutomaticStageCreationEnabled"),
                                              qLong(wmc2, "baseStyle"));
                            }
                        });
                    } else if (asdEn == 1 && ![ud boolForKey:@"TB375FCChamoisRecoverV20m"]) {
                        [ud setBool:YES forKey:@"TB375FCChamoisRecoverV20m"];
                    }

                    // v20k/v20l: Live AVAudioSession route + route-change observer diagnostic
                    @try {
                        (void)dlopen("/System/Library/Frameworks/AVFAudio.framework/AVFAudio", RTLD_LAZY);
                        Class avasCls = objc_getClass("AVAudioSession");
                        auto logAudioRoute = ^(const char *tag, long reason) {
                            NSString *outDesc = @"none";
                            NSString *inDesc = @"none";
                            float outVol = -1.0f;
                            double sr = -1.0;
                            if (avasCls && [avasCls respondsToSelector:sel_registerName("sharedInstance")]) {
                                id avas = ((id (*)(id, SEL))objc_msgSend)(avasCls, sel_registerName("sharedInstance"));
                                if (avas) {
                                    outVol = ((float (*)(id, SEL))objc_msgSend)(avas, sel_registerName("outputVolume"));
                                    sr = ((double (*)(id, SEL))objc_msgSend)(avas, sel_registerName("sampleRate"));
                                    id rt = ((id (*)(id, SEL))objc_msgSend)(avas, sel_registerName("currentRoute"));
                                    NSArray *outs = rt ? ((NSArray *(*)(id, SEL))objc_msgSend)(rt, sel_registerName("outputs")) : nil;
                                    if (outs.count > 0) {
                                        NSMutableArray *parts = [NSMutableArray array];
                                        for (id po in outs) {
                                            NSString *pt = ((NSString *(*)(id, SEL))objc_msgSend)(po, sel_registerName("portType"));
                                            NSString *pn = ((NSString *(*)(id, SEL))objc_msgSend)(po, sel_registerName("portName"));
                                            NSString *uid = ((NSString *(*)(id, SEL))objc_msgSend)(po, sel_registerName("UID"));
                                            [parts addObject:[NSString stringWithFormat:@"%@/%@(%@)", pt ?: @"?", pn ?: @"?", uid ?: @"?"]];
                                        }
                                        outDesc = [parts componentsJoinedByString:@","];
                                    }
                                    NSArray *ins = rt ? ((NSArray *(*)(id, SEL))objc_msgSend)(rt, sel_registerName("inputs")) : nil;
                                    if (ins.count > 0) {
                                        id pi = ins.firstObject;
                                        NSString *pt = ((NSString *(*)(id, SEL))objc_msgSend)(pi, sel_registerName("portType"));
                                        NSString *pn = ((NSString *(*)(id, SEL))objc_msgSend)(pi, sel_registerName("portName"));
                                        inDesc = [NSString stringWithFormat:@"%@/%@", pt ?: @"?", pn ?: @"?"];
                                    }
                                }
                            }
                            maliKernelLog("[mali-audio] %s rsn=%ld sr=%.0f vol=%.2f out=[%.80s] in=[%.32s]",
                                          tag, reason, sr, (double)outVol, outDesc.UTF8String, inDesc.UTF8String);
                        };
                        logAudioRoute("route", 0);
                        static id sAudioRouteObs = nil;
                        if (!sAudioRouteObs) {
                            sAudioRouteObs = [[NSNotificationCenter defaultCenter]
                                addObserverForName:@"AVAudioSessionRouteChangeNotification"
                                            object:nil
                                             queue:nil
                                        usingBlock:^(NSNotification *note) {
                                            NSNumber *rsnNum = note.userInfo[@"AVAudioSessionRouteChangeReasonKey"];
                                            logAudioRoute("route-chg", rsnNum ? rsnNum.longValue : -1L);
                                        }];
                        }
                    } @catch (NSException *aex) {
                        maliKernelLog("[mali-audio] route diag exc: %.80s", aex.description.UTF8String);
                    }
                } @catch (NSException *ex) {
                    maliKernelLog("[mali-sb-gest] status exc: %.90s", ex.description.UTF8String);
                }
            }
        });
    }
}

// v20k: Eliminate DockFolderViewService 87x SIGSEGV crash loop (and its 34 MB DYLD unnest stutter!).
// Root cause (24A446 DesktopServicesPriv): -[DOCNodeStartupManager _start] pre-warms
// +[FILocalStorageNode sharedNodeWithDomain:] and immediately drops the returned value,
// but TNode::GetNodeFromPath (0x20f9723dc) dereferences NULL asTNode (+0x10) when no local
// storage TNode root exists yet. Returning nil cleanly stops all 87 crashes with zero side effects.
__attribute__((constructor)) static void tb375fcDockFolderGuard(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "DockFolderViewService") != 0) return;
    @autoreleasepool {
        (void)dlopen("/System/Library/PrivateFrameworks/DesktopServicesPriv.framework/DesktopServicesPriv", RTLD_LAZY);
        Class cls = objc_getClass("FILocalStorageNode");
        if (!cls) {
            maliKernelLog("[mali-dockf] FILocalStorageNode not loaded at ctor");
            return;
        }
        SEL sel = sel_registerName("sharedNodeWithDomain:");
        Method m = class_getClassMethod(cls, sel);
        if (m && method_getNumberOfArguments(m) == 3) {
            static std::atomic<int> sDockLogs{0};
            method_setImplementation(m, reinterpret_cast<IMP>(+[](__unsafe_unretained id, SEL, __unsafe_unretained id dom) -> id {
                if (++sDockLogs <= 4) {
                    maliKernelLog("[mali-dockf] guarded +[FILocalStorageNode sharedNodeWithDomain:%p] -> nil", (__bridge void *)dom);
                }
                return nil;
            }));
            maliKernelLog("[mali-dockf] DockFolderViewService SIGSEGV guard armed");
        }
    }
}

// v20k: Capture exact NSError when WidgetKit/ControlAction.swift:58 fails in
// +[CHSIntentReference referenceFromIntent:error:] inside WorldClockWidget / LauncherControlExtension.
__attribute__((constructor)) static void tb375fcWidgetIntentDiag(void) {
    const char *prog = getprogname();
    if (!prog) return;
    if (strcmp(prog, "WorldClockWidget") != 0 && strstr(prog, "LauncherControl") == nullptr) return;
    @autoreleasepool {
        (void)dlopen("/System/Library/PrivateFrameworks/ChronoServices.framework/ChronoServices", RTLD_LAZY);
        Class cls = objc_getClass("CHSIntentReference");
        SEL sel = sel_registerName("referenceFromIntent:error:");
        Method m = cls ? class_getClassMethod(cls, sel) : nullptr;
        if (m && method_getNumberOfArguments(m) == 4) {
            using Fn = id (*)(__unsafe_unretained id, SEL, __unsafe_unretained id, NSError *__autoreleasing *);
            static Fn sOrigRef = nullptr;
            static std::atomic<int> sWLogs{0};
            sOrigRef = reinterpret_cast<Fn>(method_setImplementation(m, reinterpret_cast<IMP>(
                +[](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id intent, NSError *__autoreleasing *errOut) -> id {
                    NSError *localErr = nil;
                    id ret = sOrigRef ? sOrigRef(self, cmd, intent, &localErr) : nil;
                    if (errOut) *errOut = localErr;
                    if (!ret && ++sWLogs <= 6) {
                        const char *p = getprogname();
                        const char *ic = intent ? object_getClassName(intent) : "nil";
                        NSError *pErr = nil;
                        id plist = nil;
                        SEL sWp = sel_registerName("widgetPlistableRepresentation:");
                        if (intent && [intent respondsToSelector:sWp]) {
                            @try {
                                plist = ((id (*)(id, SEL, NSError *__autoreleasing *))objc_msgSend)(intent, sWp, &pErr);
                            } @catch (NSException *) {}
                        }
                        maliKernelLog("[mali-widget:%.16s] refFromIntent FAIL cls=%.24s plist=%d err=%ld(%.64s) pErr=%ld",
                                      p ? p : "?", ic, plist ? 1 : 0,
                                      localErr ? (long)localErr.code : 0L,
                                      localErr && localErr.localizedDescription ? localErr.localizedDescription.UTF8String : "nil",
                                      pErr ? (long)pErr.code : 0L);
                    }
                    return ret;
                })));
            maliKernelLog("[mali-widget:%.16s] CHSIntentReference diag armed", prog);
        }
    }
}

extern "C" bool tb375fcVdecIsHwActive(void);

// Run 32c / v20w: Automatic FFmpeg software-decode fallback for ijkplayer-based apps (e.g. Bilibili)
// when MT6897 hardware VDEC VideoToolbox bridge is inactive. When tb375fcVdecIsHwActive() returns
// true, allow videotoolbox / h265_hardware / av1_hardware / enableHwCodec while still keeping
// SampleBuffer / DolbyVision / HDRVivid / H266 hardware paths disabled and IJKMetalRenderer active.
__attribute__((constructor)) static void tb375fcIjkSoftwareDecodeTuning(void) {
    if (bootArgIsZero("ijk-swdec=")) return;
    @autoreleasepool {
        Class optCls = objc_getClass("IJKFFOptions");
        if (!optCls) return;

        static void (*sOrigSetInt)(__unsafe_unretained id, SEL, int64_t, __unsafe_unretained id) = nullptr;
        static void (*sOrigSetIntCat)(__unsafe_unretained id, SEL, int64_t, __unsafe_unretained id, int) = nullptr;
        static void (*sOrigSetStr)(__unsafe_unretained id, SEL, __unsafe_unretained id, __unsafe_unretained id) = nullptr;
        static id (*sOrigByDefault)(__unsafe_unretained id, SEL) = nullptr;
        static std::atomic<int> sOptLogs{0};
        static std::atomic<bool> sLoggedHwAllow{false};

        auto isVtActive = []() -> bool {
            bool on = tb375fcVdecIsHwActive();
            if (on && !sLoggedHwAllow.exchange(true)) {
                maliKernelLog("[mali-ijk] HW VDEC active -> allowing videotoolbox=1");
            }
            return on;
        };

        unsigned mask = 0;
        Method mInt = class_getInstanceMethod(optCls, sel_registerName("setPlayerOptionIntValue:forKey:"));
        if (mInt && method_getNumberOfArguments(mInt) == 4) {
            char a2[16] = {}, a3[16] = {};
            method_getArgumentType(mInt, 2, a2, sizeof(a2));
            method_getArgumentType(mInt, 3, a3, sizeof(a3));
            if (a2[0] && strchr("qQlLiI", a2[0]) && a3[0] == '@') {
                IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, int64_t val, __unsafe_unretained id key) {
                    NSString *ks = [key isKindOfClass:[NSString class]] ? (NSString *)key : nil;
                    int64_t eff = val;
                    const bool hwOn = tb375fcVdecIsHwActive();
                    if (hwOn && !sLoggedHwAllow.exchange(true)) {
                        maliKernelLog("[mali-ijk] HW VDEC active -> allowing videotoolbox=1");
                    }
                    if (ks && ([ks isEqualToString:@"vtb_enable_sample_buffer"] ||
                               [ks isEqualToString:@"dolby_vision_hardware"])) {
                        eff = 0;
                    } else if (!hwOn && ks && ([ks isEqualToString:@"videotoolbox"] ||
                                               [ks isEqualToString:@"videotoolbox-async"] ||
                                               [ks isEqualToString:@"videotoolbox-wait-async"] ||
                                               [ks isEqualToString:@"av1_hardware"] ||
                                               [ks isEqualToString:@"h265_hardware"])) {
                        eff = 0;
                    } else if (!hwOn && ks && [ks isEqualToString:@"decoder-type"]) {
                        eff = 1;
                    }
                    int n = ++sOptLogs;
                    if (n <= 40 || eff != val) {
                        maliKernelLog("[mali-ijk] intOpt %s=%lld (orig=%lld hw=%d)",
                                      ks ? ks.UTF8String : "?", (long long)eff, (long long)val, hwOn ? 1 : 0);
                    }
                    if (sOrigSetInt) sOrigSetInt(self, cmd, eff, key);
                });
                sOrigSetInt = reinterpret_cast<void (*)(__unsafe_unretained id, SEL, int64_t, __unsafe_unretained id)>(
                    method_setImplementation(mInt, fn));
                mask |= (1u << 0);
            }
        }

        Method mIntCat = class_getInstanceMethod(optCls, sel_registerName("setOptionIntValue:forKey:ofCategory:"));
        if (mIntCat && method_getNumberOfArguments(mIntCat) == 5) {
            IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, int64_t val, __unsafe_unretained id key, int cat) {
                NSString *ks = [key isKindOfClass:[NSString class]] ? (NSString *)key : nil;
                int64_t eff = val;
                const bool hwOn = tb375fcVdecIsHwActive();
                if (hwOn && !sLoggedHwAllow.exchange(true)) {
                    maliKernelLog("[mali-ijk] HW VDEC active -> allowing videotoolbox=1");
                }
                if (ks && ([ks isEqualToString:@"vtb_enable_sample_buffer"] ||
                           [ks isEqualToString:@"dolby_vision_hardware"])) {
                    eff = 0;
                } else if (!hwOn && ks && ([ks isEqualToString:@"videotoolbox"] ||
                                           [ks isEqualToString:@"videotoolbox-async"] ||
                                           [ks isEqualToString:@"videotoolbox-wait-async"] ||
                                           [ks isEqualToString:@"av1_hardware"] ||
                                           [ks isEqualToString:@"h265_hardware"])) {
                    eff = 0;
                } else if (!hwOn && ks && [ks isEqualToString:@"decoder-type"]) {
                    eff = 1;
                }
                if (eff != val) {
                    maliKernelLog("[mali-ijk] catOpt(%d) %s=%lld (orig=%lld hw=%d)",
                                  cat, ks ? ks.UTF8String : "?", (long long)eff, (long long)val, hwOn ? 1 : 0);
                }
                if (sOrigSetIntCat) sOrigSetIntCat(self, cmd, eff, key, cat);
            });
            sOrigSetIntCat = reinterpret_cast<void (*)(__unsafe_unretained id, SEL, int64_t, __unsafe_unretained id, int)>(
                method_setImplementation(mIntCat, fn));
            mask |= (1u << 13);
        }

        Method mStr = class_getInstanceMethod(optCls, sel_registerName("setPlayerOptionValue:forKey:"));
        if (mStr && method_getNumberOfArguments(mStr) == 4) {
            char a2[16] = {}, a3[16] = {};
            method_getArgumentType(mStr, 2, a2, sizeof(a2));
            method_getArgumentType(mStr, 3, a3, sizeof(a3));
            if (a2[0] == '@' && a3[0] == '@') {
                IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id val, __unsafe_unretained id key) {
                    NSString *ks = [key isKindOfClass:[NSString class]] ? (NSString *)key : nil;
                    NSString *vs = [val isKindOfClass:[NSString class]] ? (NSString *)val : nil;
                    id eff = val;
                    const bool hwOn = tb375fcVdecIsHwActive();
                    if (ks && [ks isEqualToString:@"dolby_vision_hardware"]) {
                        eff = @"0";
                    } else if (!hwOn && ks && ([ks isEqualToString:@"videotoolbox"] ||
                                               [ks isEqualToString:@"av1_hardware"] ||
                                               [ks isEqualToString:@"h265_hardware"])) {
                        eff = @"0";
                    }
                    int n = ++sOptLogs;
                    if (n <= 40 || eff != val) {
                        maliKernelLog("[mali-ijk] strOpt %s=%.32s", ks ? ks.UTF8String : "?",
                                      vs ? vs.UTF8String : "?");
                    }
                    if (sOrigSetStr) sOrigSetStr(self, cmd, eff, key);
                });
                sOrigSetStr = reinterpret_cast<void (*)(__unsafe_unretained id, SEL, __unsafe_unretained id, __unsafe_unretained id)>(
                    method_setImplementation(mStr, fn));
                mask |= (1u << 1);
            }
        }

        Method mDef = class_getClassMethod(optCls, sel_registerName("optionsByDefault"));
        if (mDef && method_getNumberOfArguments(mDef) == 2) {
            char rt[16] = {};
            method_getReturnType(mDef, rt, sizeof(rt));
            if (rt[0] == '@') {
                IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd) -> id {
                    id opt = sOrigByDefault ? sOrigByDefault(self, cmd) : nil;
                    if (opt && sOrigSetInt && !tb375fcVdecIsHwActive()) {
                        SEL s = sel_registerName("setPlayerOptionIntValue:forKey:");
                        sOrigSetInt(opt, s, 0, @"videotoolbox");
                        sOrigSetInt(opt, s, 1, @"decoder-type");
                    }
                    return opt;
                });
                sOrigByDefault = reinterpret_cast<id (*)(__unsafe_unretained id, SEL)>(
                    method_setImplementation(mDef, fn));
                mask |= (1u << 2);
            }
        }

        (void)isVtActive();

        // v20g / v20w: Force enableHwCodec=NO only when HW VDEC bridge is inactive;
        // when tb375fcVdecIsHwActive() is true, forward to each class's original enableHwCodec IMP.
        static std::atomic<int> sHwCodecLogs{0};
        struct HwCfgOrig { Class cls; BOOL (*orig)(__unsafe_unretained id, SEL); };
        static HwCfgOrig sHwCfgOrigs[8] = {};
        static size_t sHwCfgCount = 0;
        const char *const kHwCfgClasses[] = {
            "IJKMediaConfigParams",
            "BBResolverMediaPlayerItem",
            "BBPlayerPreloadItem",
            "BBLivePlayerMediaPlayerItem",
            "BBMallResolverMediaPlayerItem",
            "BBMediaPlayerPreprocessConfig",
        };
        for (const char *clsName : kHwCfgClasses) {
            Class c = objc_getClass(clsName);
            if (!c) continue;
            if (Method m = class_getInstanceMethod(c, sel_registerName("enableHwCodec"))) {
                IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd) -> BOOL {
                    if (tb375fcVdecIsHwActive()) {
                        if (!sLoggedHwAllow.exchange(true)) {
                            maliKernelLog("[mali-ijk] HW VDEC active -> allowing videotoolbox=1");
                        }
                        BOOL origVal = YES;
                        for (Class sc = object_getClass(self); sc; sc = class_getSuperclass(sc)) {
                            for (size_t i = 0; i < sHwCfgCount; ++i) {
                                if (sHwCfgOrigs[i].cls == sc && sHwCfgOrigs[i].orig) {
                                    origVal = sHwCfgOrigs[i].orig(self, cmd);
                                    goto done_lookup;
                                }
                            }
                        }
                    done_lookup:
                        if (++sHwCodecLogs <= 12) {
                            maliKernelLog("[mali-ijk] %s enableHwCodec -> %s (HW VDEC active)",
                                          object_getClassName(self), origVal ? "YES" : "NO");
                        }
                        return origVal;
                    }
                    if (++sHwCodecLogs <= 12) {
                        maliKernelLog("[mali-ijk] %s enableHwCodec -> NO (force FFmpeg SW decode)",
                                      object_getClassName(self));
                    }
                    return NO;
                });
                IMP prev = method_setImplementation(m, fn);
                if (sHwCfgCount < 8 && prev != fn) {
                    sHwCfgOrigs[sHwCfgCount++] = { c, reinterpret_cast<BOOL (*)(__unsafe_unretained id, SEL)>(prev) };
                }
                mask |= (1u << 14);
            }
            if (Method m = class_getInstanceMethod(c, sel_registerName("enableSampleBufferSupport"))) {
                IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd) -> BOOL {
                    (void)self; (void)cmd; return NO;
                });
                method_setImplementation(m, fn);
            }
            if (Method m = class_getInstanceMethod(c, sel_registerName("isHdrVivid"))) {
                IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd) -> BOOL {
                    (void)self; (void)cmd; return NO;
                });
                method_setImplementation(m, fn);
            }
        }
        if (Class utilCls = objc_getClass("IJKFFUtils")) {
            const char *const kFalseClsSels[] = {
                "isDolbyVisionCodecSupported",
                "isHdrVividSupported",
                "isH266SupportHard",
            };
            for (const char *selName : kFalseClsSels) {
                if (Method m = class_getClassMethod(utilCls, sel_registerName(selName))) {
                    IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd) -> BOOL {
                        (void)self; (void)cmd; return NO;
                    });
                    method_setImplementation(m, fn);
                    mask |= (1u << 15);
                }
            }
        }

        // v20b: Switch Bilibili's BFCPlayerControllerV2 & IJKVideoRenderer to type 4 = IJKMetalRenderer
        // (pure MTKView + CVMetalTextureCache + ijk_yuv.metal vertexShader/yuvFragmentShader on Mali-G615!).
        // Type 0 (IJKSampleBufferWrapView) has a 1-instruction `ret` no-op display_pixels:, types 1/3 are
        // OpenGL ES (IJKBGRWrapView/IJKBGROffscreenWrapView), and type 5 (IJKStratifyRenderView) defaults
        // to StratifyRenderView's Native (AVSampleBufferDisplayLayer) strategy instead of Metal.
        Class bfcCls = objc_getClass("BFCPlayerControllerV2");
        if (bfcCls) {
            static NSInteger (*sOrigRenderForItem)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
            static std::atomic<int> sBfcLogs{0};
            Method mRfi = class_getInstanceMethod(bfcCls, sel_registerName("renderForItem:"));
            if (mRfi && method_getNumberOfArguments(mRfi) == 3) {
                char a2[16] = {}, rt[16] = {};
                method_getArgumentType(mRfi, 2, a2, sizeof(a2));
                method_getReturnType(mRfi, rt, sizeof(rt));
                if (a2[0] == '@' && rt[0] && strchr("qQlLiI", rt[0])) {
                    IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id item) -> NSInteger {
                        NSInteger orig = sOrigRenderForItem ? sOrigRenderForItem(self, cmd, item) : 4;
                        NSInteger eff = (orig == 0 || orig == 1 || orig == 2 || orig == 3 || orig == 5) ? 4 : orig;
                        int n = ++sBfcLogs;
                        if (n <= 20) {
                            maliKernelLog("[mali-ijk] BFC renderForItem %ld -> %ld (IJKMetalRenderer)", (long)orig, (long)eff);
                        }
                        return eff;
                    });
                    sOrigRenderForItem = reinterpret_cast<NSInteger (*)(__unsafe_unretained id, SEL, __unsafe_unretained id)>(
                        method_setImplementation(mRfi, fn));
                    mask |= (1u << 8);
                }
            }
        }

        Class vrCls = objc_getClass("IJKVideoRenderer");
        if (vrCls) {
            static id (*sOrigInitByType)(__unsafe_unretained id, SEL, NSUInteger) = nullptr;
            static id (*sOrigInitRend)(__unsafe_unretained id, SEL, BOOL) = nullptr;
            static BOOL (*sOrigSwitchRend)(__unsafe_unretained id, SEL, NSUInteger) = nullptr;
            static std::atomic<int> sVrLogs{0};

            Method mByType = class_getInstanceMethod(vrCls, sel_registerName("initRendererByType:"));
            if (mByType && method_getNumberOfArguments(mByType) == 3) {
                char a2[16] = {}, rt[16] = {};
                method_getArgumentType(mByType, 2, a2, sizeof(a2));
                method_getReturnType(mByType, rt, sizeof(rt));
                if (rt[0] == '@' && a2[0] && strchr("qQlLiI", a2[0])) {
                    IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, NSUInteger type) -> id {
                        NSUInteger eff = (type == 0 || type == 1 || type == 2 || type == 3 || type == 5) ? 4 : type;
                        int n = ++sVrLogs;
                        if (n <= 20) {
                            maliKernelLog("[mali-ijk] initRendererByType %lu -> %lu (IJKMetalRenderer)",
                                          (unsigned long)type, (unsigned long)eff);
                        }
                        return sOrigInitByType ? sOrigInitByType(self, cmd, eff) : nil;
                    });
                    sOrigInitByType = reinterpret_cast<id (*)(__unsafe_unretained id, SEL, NSUInteger)>(
                        method_setImplementation(mByType, fn));
                    mask |= (1u << 3);
                }
            }

            Method mInit = class_getInstanceMethod(vrCls, sel_registerName("initRenderer:"));
            if (mInit && sOrigInitByType && method_getNumberOfArguments(mInit) == 3) {
                char a2[16] = {}, rt[16] = {};
                method_getArgumentType(mInit, 2, a2, sizeof(a2));
                method_getReturnType(mInit, rt, sizeof(rt));
                if (rt[0] == '@' && a2[0] && strchr("BcCsSiIqQlL", a2[0])) {
                    IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, BOOL isExt) -> id {
                        (void)cmd;
                        int n = ++sVrLogs;
                        if (n <= 20) {
                            maliKernelLog("[mali-ijk] initRenderer(%d) -> IJKMetalRenderer(4)", (int)isExt);
                        }
                        return sOrigInitByType(self, sel_registerName("initRendererByType:"), 4);
                    });
                    sOrigInitRend = reinterpret_cast<id (*)(__unsafe_unretained id, SEL, BOOL)>(
                        method_setImplementation(mInit, fn));
                    (void)sOrigInitRend;
                    mask |= (1u << 4);
                }
            }

            Method mSw = class_getInstanceMethod(vrCls, sel_registerName("switchRenderer:"));
            if (mSw && method_getNumberOfArguments(mSw) == 3) {
                char a2[16] = {};
                method_getArgumentType(mSw, 2, a2, sizeof(a2));
                if (a2[0] && strchr("qQlLiI", a2[0])) {
                    IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, NSUInteger type) -> BOOL {
                        NSUInteger eff = (type == 0 || type == 1 || type == 2 || type == 3 || type == 5) ? 4 : type;
                        int n = ++sVrLogs;
                        if (n <= 20) {
                            maliKernelLog("[mali-ijk] switchRenderer %lu -> %lu (IJKMetalRenderer)",
                                          (unsigned long)type, (unsigned long)eff);
                        }
                        return sOrigSwitchRend ? sOrigSwitchRend(self, cmd, eff) : NO;
                    });
                    sOrigSwitchRend = reinterpret_cast<BOOL (*)(__unsafe_unretained id, SEL, NSUInteger)>(
                        method_setImplementation(mSw, fn));
                    mask |= (1u << 5);
                }
            }
        }

        // v20c: Bilibili's IJKMetalLayerRenderer::initLayerRender ALWAYS compiles yuvFragmentShaderVivid
        // which multiplies every RGB pixel by curve.read(...) (texture(2)). On all SDR videos
        // (hdr_metadata == NULL), render:pixelBuf:hdr_metadata: skips binding texture(2), so
        // curve.read().r == 0.0 -> ratio == 0.0 -> solid black screen! Redirect yuvFragmentShaderVivid
        // to the standard yuvFragmentShader already present in the exact same MTLLibrary!
        Class nmLibCls = objc_getClass("NMV2Library");
        if (nmLibCls) {
            static id (*sOrigNewFnName)(__unsafe_unretained id, SEL, __unsafe_unretained NSString *) = nullptr;
            static std::atomic<int> sVividRedirLogs{0};
            Method mNewFn = class_getInstanceMethod(nmLibCls, sel_registerName("newFunctionWithName:"));
            if (mNewFn && method_getNumberOfArguments(mNewFn) == 3) {
                IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd,
                                                   __unsafe_unretained NSString *name) -> id {
                    if (name && [name isEqualToString:@"yuvFragmentShaderVivid"] && sOrigNewFnName) {
                        id sdrFn = sOrigNewFnName(self, cmd, @"yuvFragmentShader");
                        if (sdrFn) {
                            if (++sVividRedirLogs <= 8) {
                                maliKernelLog("[mali-ijk] NMV2Library yuvFragmentShaderVivid -> yuvFragmentShader (SDR curve-zero fix)");
                            }
                            return sdrFn;
                        }
                    }
                    return sOrigNewFnName ? sOrigNewFnName(self, cmd, name) : nil;
                });
                sOrigNewFnName = reinterpret_cast<id (*)(__unsafe_unretained id, SEL, __unsafe_unretained NSString *)>(
                    method_setImplementation(mNewFn, fn));
                mask |= (1u << 11);
            }
        }

        Class mtlRendCls = objc_getClass("IJKMetalRenderer");
        if (mtlRendCls) {
            static void (*sOrigMtlDisp)(__unsafe_unretained id, SEL, void *) = nullptr;
            static void (*sOrigMtlDraw)(__unsafe_unretained id, SEL, __unsafe_unretained id) = nullptr;
            static std::atomic<int> sMtlDispLogs{0};
            static std::atomic<int> sMtlDrawLogs{0};
            Method mDisp = class_getInstanceMethod(mtlRendCls, sel_registerName("display_pixels:"));
            if (mDisp && method_getNumberOfArguments(mDisp) == 3) {
                char a2[32] = {};
                method_getArgumentType(mDisp, 2, a2, sizeof(a2));
                if (a2[0] == '^') {
                    IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, void *overlay) {
                        int n = ++sMtlDispLogs;
                        void *convPb = nullptr;
                        uint64_t origPbWord = 0;
                        uint64_t *uv = overlay ? reinterpret_cast<uint64_t *>(overlay) : nullptr;
                        static uint32_t (*pCvFmt)(void *) = nullptr;
                        static void *(*pCvSurf)(void *) = nullptr;
                        static const void *(*pCvGetAtt)(void *, const void *, int32_t *) = nullptr;
                        static void (*pCvSetAtt)(void *, const void *, const void *, uint32_t) = nullptr;
                        static int32_t (*pCvLock)(void *, uint64_t) = nullptr;
                        static int32_t (*pCvUnlock)(void *, uint64_t) = nullptr;
                        static void *(*pCvBaseP)(void *, size_t) = nullptr;
                        static size_t (*pCvRowP)(void *, size_t) = nullptr;
                        static size_t (*pCvW)(void *) = nullptr;
                        static size_t (*pCvH)(void *) = nullptr;
                        static size_t (*pCvWP)(void *, size_t) = nullptr;
                        static size_t (*pCvHP)(void *, size_t) = nullptr;
                        static void (*pCvRelease)(void *) = nullptr;
                        static int32_t (*pPoolCreate)(CFAllocatorRef, CFDictionaryRef, CFDictionaryRef, void **) = nullptr;
                        static int32_t (*pPoolAlloc)(CFAllocatorRef, void *, void **) = nullptr;
                        static void (*pPoolRelease)(void *) = nullptr;
                        static const void *sKeyMtx = nullptr;
                        static const void *sVal709 = nullptr;
                        static const void *sKeyPixFmt = nullptr;
                        static const void *sKeyWidth = nullptr;
                        static const void *sKeyHeight = nullptr;
                        static const void *sKeyIosProps = nullptr;
                        static const void *sKeyMetalCompat = nullptr;
                        static pthread_mutex_t sPoolMu = PTHREAD_MUTEX_INITIALIZER;
                        static void *sNv12Pool = nullptr;
                        static size_t sPoolW = 0, sPoolH = 0;
                        static uint32_t sPoolFmt = 0;
                        static dispatch_once_t sMtlCvOnce;
                        dispatch_once(&sMtlCvOnce, ^{
                            void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY);
                            if (cv) {
                                pCvFmt = reinterpret_cast<uint32_t (*)(void *)>(dlsym(cv, "CVPixelBufferGetPixelFormatType"));
                                pCvSurf = reinterpret_cast<void *(*)(void *)>(dlsym(cv, "CVPixelBufferGetIOSurface"));
                                pCvGetAtt = reinterpret_cast<const void *(*)(void *, const void *, int32_t *)>(dlsym(cv, "CVBufferGetAttachment"));
                                pCvSetAtt = reinterpret_cast<void (*)(void *, const void *, const void *, uint32_t)>(dlsym(cv, "CVBufferSetAttachment"));
                                pCvLock = reinterpret_cast<int32_t (*)(void *, uint64_t)>(dlsym(cv, "CVPixelBufferLockBaseAddress"));
                                pCvUnlock = reinterpret_cast<int32_t (*)(void *, uint64_t)>(dlsym(cv, "CVPixelBufferUnlockBaseAddress"));
                                pCvBaseP = reinterpret_cast<void *(*)(void *, size_t)>(dlsym(cv, "CVPixelBufferGetBaseAddressOfPlane"));
                                pCvRowP = reinterpret_cast<size_t (*)(void *, size_t)>(dlsym(cv, "CVPixelBufferGetBytesPerRowOfPlane"));
                                pCvW = reinterpret_cast<size_t (*)(void *)>(dlsym(cv, "CVPixelBufferGetWidth"));
                                pCvH = reinterpret_cast<size_t (*)(void *)>(dlsym(cv, "CVPixelBufferGetHeight"));
                                pCvWP = reinterpret_cast<size_t (*)(void *, size_t)>(dlsym(cv, "CVPixelBufferGetWidthOfPlane"));
                                pCvHP = reinterpret_cast<size_t (*)(void *, size_t)>(dlsym(cv, "CVPixelBufferGetHeightOfPlane"));
                                pCvRelease = reinterpret_cast<void (*)(void *)>(dlsym(cv, "CVPixelBufferRelease"));
                                pPoolCreate = reinterpret_cast<int32_t (*)(CFAllocatorRef, CFDictionaryRef, CFDictionaryRef, void **)>(dlsym(cv, "CVPixelBufferPoolCreate"));
                                pPoolAlloc = reinterpret_cast<int32_t (*)(CFAllocatorRef, void *, void **)>(dlsym(cv, "CVPixelBufferPoolCreatePixelBuffer"));
                                pPoolRelease = reinterpret_cast<void (*)(void *)>(dlsym(cv, "CVPixelBufferPoolRelease"));
                                auto loadKey = [&](const char *sym) -> const void * {
                                    auto *p = reinterpret_cast<const void *const *>(dlsym(cv, sym));
                                    return p ? *p : nullptr;
                                };
                                sKeyMtx = loadKey("kCVImageBufferYCbCrMatrixKey");
                                sVal709 = loadKey("kCVImageBufferYCbCrMatrix_ITU_R_709_2");
                                sKeyPixFmt = loadKey("kCVPixelBufferPixelFormatTypeKey");
                                sKeyWidth = loadKey("kCVPixelBufferWidthKey");
                                sKeyHeight = loadKey("kCVPixelBufferHeightKey");
                                sKeyIosProps = loadKey("kCVPixelBufferIOSurfacePropertiesKey");
                                sKeyMetalCompat = loadKey("kCVPixelBufferMetalCompatibilityKey");
                            }
                        });

                        auto allocNv12FromPool = [&](size_t w, size_t h, uint32_t fmt) -> void * {
                            if (!pPoolCreate || !pPoolAlloc || !sKeyPixFmt || !sKeyWidth || !sKeyHeight || !sKeyIosProps) return nullptr;
                            if (w < 2 || h < 2 || w > 8192 || h > 8192) return nullptr;
                            void *outPb = nullptr;
                            pthread_mutex_lock(&sPoolMu);
                            if (!sNv12Pool || sPoolW != w || sPoolH != h || sPoolFmt != fmt) {
                                if (sNv12Pool && pPoolRelease) {
                                    pPoolRelease(sNv12Pool);
                                    sNv12Pool = nullptr;
                                }
                                NSMutableDictionary *attrs = [NSMutableDictionary dictionaryWithCapacity:5];
                                attrs[(__bridge id)sKeyPixFmt] = @(fmt);
                                attrs[(__bridge id)sKeyWidth] = @(w);
                                attrs[(__bridge id)sKeyHeight] = @(h);
                                attrs[(__bridge id)sKeyIosProps] = @{};
                                if (sKeyMetalCompat) attrs[(__bridge id)sKeyMetalCompat] = @YES;
                                if (pPoolCreate(kCFAllocatorDefault, nullptr, (__bridge CFDictionaryRef)attrs, &sNv12Pool) == 0 && sNv12Pool) {
                                    sPoolW = w; sPoolH = h; sPoolFmt = fmt;
                                } else {
                                    sNv12Pool = nullptr;
                                }
                            }
                            if (sNv12Pool) {
                                if (pPoolAlloc(kCFAllocatorDefault, sNv12Pool, &outPb) != 0) outPb = nullptr;
                            }
                            pthread_mutex_unlock(&sPoolMu);
                            return outPb;
                        };

                        auto packI420ToNv12 = [](const uint8_t *srcY, size_t syR,
                                                 const uint8_t *srcU, size_t suR,
                                                 const uint8_t *srcV, size_t svR,
                                                 uint8_t *dstY, size_t dyR,
                                                 uint8_t *dstUV, size_t duvR,
                                                 size_t w, size_t h, size_t cw, size_t ch) {
                            const size_t yCopy = (w < dyR) ? w : dyR;
                            for (size_t y = 0; y < h; ++y) {
                                memcpy(dstY + y * dyR, srcY + y * syR, yCopy);
                            }
                            const size_t cCopy = (cw * 2 <= duvR) ? cw : (duvR / 2);
                            for (size_t y = 0; y < ch; ++y) {
                                const uint8_t *u = srcU + y * suR;
                                const uint8_t *v = srcV + y * svR;
                                uint8_t *d = dstUV + y * duvR;
                                size_t x = 0;
#if defined(__aarch64__)
                                for (; x + 16 <= cCopy; x += 16) {
                                    uint8x16x2_t uvPair;
                                    uvPair.val[0] = vld1q_u8(u + x);
                                    uvPair.val[1] = vld1q_u8(v + x);
                                    vst2q_u8(d + x * 2, uvPair);
                                }
#endif
                                for (; x < cCopy; ++x) {
                                    d[x * 2] = u[x];
                                    d[x * 2 + 1] = v[x];
                                }
                            }
                        };

                        if (overlay) {
                            const int32_t *iv = reinterpret_cast<const int32_t *>(overlay);
                            void *pb = reinterpret_cast<void *>(uv[6]);
                            origPbWord = uv[6];
                            uint32_t ovFmt = static_cast<uint32_t>(iv[2]);
                            uint32_t inCvFmt = (pb && pCvFmt) ? pCvFmt(pb) : 0u;
                            int didConv = 0;

                            // v20g: IJKMetalRenderer::display_pixels: ONLY accepts 2-plane '420v'/'420f'/'x420'
                            // CVPixelBuffers! FFmpeg software decode outputs 3-plane I420 ('y420'/'f420' CVPB
                            // from vout_display_overlay_l, or raw pixels/pitches with pb==NULL). Convert to a
                            // pooled IOSurface-backed NV12 ('420v'/'420f') CVPixelBuffer via ARM64 NEON vst2q_u8.
                            if (pb && (inCvFmt == 0x79343230u /*'y420'*/ || inCvFmt == 0x66343230u /*'f420'*/) &&
                                pCvLock && pCvUnlock && pCvBaseP && pCvRowP && pCvW && pCvH && pCvWP && pCvHP) {
                                size_t pw = pCvW(pb), ph = pCvH(pb);
                                uint32_t dstFmt = (inCvFmt == 0x66343230u) ? 0x34323066u /*'420f'*/ : 0x34323076u /*'420v'*/;
                                void *dstPb = allocNv12FromPool(pw, ph, dstFmt);
                                if (dstPb && pCvLock(pb, 1ULL) == 0) {
                                    if (pCvLock(dstPb, 0ULL) == 0) {
                                        const uint8_t *sY = static_cast<const uint8_t *>(pCvBaseP(pb, 0));
                                        const uint8_t *sU = static_cast<const uint8_t *>(pCvBaseP(pb, 1));
                                        const uint8_t *sV = static_cast<const uint8_t *>(pCvBaseP(pb, 2));
                                        uint8_t *dY = static_cast<uint8_t *>(pCvBaseP(dstPb, 0));
                                        uint8_t *dUV = static_cast<uint8_t *>(pCvBaseP(dstPb, 1));
                                        if (sY && sU && sV && dY && dUV) {
                                            packI420ToNv12(sY, pCvRowP(pb, 0), sU, pCvRowP(pb, 1), sV, pCvRowP(pb, 2),
                                                           dY, pCvRowP(dstPb, 0), dUV, pCvRowP(dstPb, 1),
                                                           pw, ph, pCvWP(pb, 1), pCvHP(pb, 1));
                                            didConv = 1;
                                        }
                                        pCvUnlock(dstPb, 0ULL);
                                    }
                                    pCvUnlock(pb, 1ULL);
                                    if (didConv) {
                                        const void *srcMtx = (pCvGetAtt && sKeyMtx) ? pCvGetAtt(pb, sKeyMtx, nullptr) : nullptr;
                                        if (pCvSetAtt && sKeyMtx) {
                                            pCvSetAtt(dstPb, sKeyMtx, srcMtx ? srcMtx : sVal709, 1u);
                                        }
                                        convPb = dstPb;
                                        pb = dstPb;
                                        uv[6] = reinterpret_cast<uint64_t>(dstPb);
                                    } else if (pCvRelease) {
                                        pCvRelease(dstPb);
                                    }
                                }
                            } else if (!pb && iv[0] >= 2 && iv[1] >= 2 && uv[2] && uv[3] &&
                                       pCvLock && pCvUnlock && pCvBaseP && pCvRowP) {
                                size_t pw = static_cast<size_t>(iv[0]);
                                size_t ph = static_cast<size_t>(iv[1]);
                                size_t cw = (pw + 1u) / 2u, ch = (ph + 1u) / 2u;
                                const uint16_t *pitches = reinterpret_cast<const uint16_t *>(uv[2]);
                                const uint8_t *const *pixels = reinterpret_cast<const uint8_t *const *>(uv[3]);
                                uint32_t dstFmt = 0x34323076u; // '420v'
                                if ((ovFmt == 0x30323449u /*'I420'*/ || ovFmt == 0x32315659u /*'YV12'*/ ||
                                     ovFmt == 0x3231564eu /*'NV12'*/ || ovFmt == 0x4c413449u /*'I4AL'*/) &&
                                    pixels[0] && pixels[1] && pitches[0] >= pw) {
                                    void *dstPb = allocNv12FromPool(pw, ph, dstFmt);
                                    if (dstPb && pCvLock(dstPb, 0ULL) == 0) {
                                        uint8_t *dY = static_cast<uint8_t *>(pCvBaseP(dstPb, 0));
                                        uint8_t *dUV = static_cast<uint8_t *>(pCvBaseP(dstPb, 1));
                                        size_t dyR = pCvRowP(dstPb, 0), duvR = pCvRowP(dstPb, 1);
                                        if (dY && dUV) {
                                            if (ovFmt == 0x3231564eu /*'NV12'*/) {
                                                for (size_t y = 0; y < ph; ++y)
                                                    memcpy(dY + y * dyR, pixels[0] + y * pitches[0], pw);
                                                size_t uvW = (cw * 2 <= duvR) ? cw * 2 : duvR;
                                                for (size_t y = 0; y < ch; ++y)
                                                    memcpy(dUV + y * duvR, pixels[1] + y * pitches[1], uvW);
                                                didConv = 2;
                                            } else if ((ovFmt == 0x30323449u || ovFmt == 0x32315659u) && pixels[2]) {
                                                const uint8_t *sU = (ovFmt == 0x32315659u) ? pixels[2] : pixels[1];
                                                const uint8_t *sV = (ovFmt == 0x32315659u) ? pixels[1] : pixels[2];
                                                size_t suR = (ovFmt == 0x32315659u) ? pitches[2] : pitches[1];
                                                size_t svR = (ovFmt == 0x32315659u) ? pitches[1] : pitches[2];
                                                packI420ToNv12(pixels[0], pitches[0], sU, suR, sV, svR,
                                                               dY, dyR, dUV, duvR, pw, ph, cw, ch);
                                                didConv = 3;
                                            } else if (ovFmt == 0x4c413449u /*'I4AL' 10-bit*/ && pixels[2]) {
                                                for (size_t y = 0; y < ph; ++y) {
                                                    const uint16_t *sy = reinterpret_cast<const uint16_t *>(pixels[0] + y * pitches[0]);
                                                    uint8_t *dy = dY + y * dyR;
                                                    for (size_t x = 0; x < pw; ++x) dy[x] = static_cast<uint8_t>(sy[x] >> 2);
                                                }
                                                for (size_t y = 0; y < ch; ++y) {
                                                    const uint16_t *su = reinterpret_cast<const uint16_t *>(pixels[1] + y * pitches[1]);
                                                    const uint16_t *sv = reinterpret_cast<const uint16_t *>(pixels[2] + y * pitches[2]);
                                                    uint8_t *duv = dUV + y * duvR;
                                                    for (size_t x = 0; x < cw; ++x) {
                                                        duv[x * 2] = static_cast<uint8_t>(su[x] >> 2);
                                                        duv[x * 2 + 1] = static_cast<uint8_t>(sv[x] >> 2);
                                                    }
                                                }
                                                didConv = 4;
                                            }
                                        }
                                        pCvUnlock(dstPb, 0ULL);
                                        if (didConv) {
                                            if (pCvSetAtt && sKeyMtx && sVal709) pCvSetAtt(dstPb, sKeyMtx, sVal709, 1u);
                                            convPb = dstPb;
                                            pb = dstPb;
                                            uv[6] = reinterpret_cast<uint64_t>(dstPb);
                                        } else if (pCvRelease) {
                                            pCvRelease(dstPb);
                                        }
                                    }
                                }
                            }

                            const void *mtx = (pb && pCvGetAtt && sKeyMtx) ? pCvGetAtt(pb, sKeyMtx, nullptr) : nullptr;
                            int attached709 = 0;
                            if (pb && !mtx && pCvSetAtt && sKeyMtx && sVal709) {
                                pCvSetAtt(pb, sKeyMtx, sVal709, 1u);
                                attached709 = 1;
                            }
                            if (n <= 5 || n == 30 || n == 60 || n == 120) {
                                uint32_t outCvFmt = (pb && pCvFmt) ? pCvFmt(pb) : 0;
                                void *surf = (pb && pCvSurf) ? pCvSurf(pb) : nullptr;
                                maliKernelLog("[mali-ijk] metal display_pixels #%d %dx%d ovFmt=0x%08x cv=0x%08x->0x%08x(conv=%d) pl=%d surf=%p set709=%d",
                                              n, iv[0], iv[1], ovFmt, inCvFmt, outCvFmt, didConv, iv[3], surf, attached709);
                            }
                        }
                        if (sOrigMtlDisp) sOrigMtlDisp(self, cmd, overlay);
                        if (convPb && uv) {
                            uv[6] = origPbWord;
                            if (pCvRelease) pCvRelease(convPb);
                        }
                    });
                    sOrigMtlDisp = reinterpret_cast<void (*)(__unsafe_unretained id, SEL, void *)>(
                        method_setImplementation(mDisp, fn));
                    mask |= (1u << 9);
                }
            }
            Method mDraw = class_getInstanceMethod(mtlRendCls, sel_registerName("drawInMTKView:"));
            if (mDraw && method_getNumberOfArguments(mDraw) == 3) {
                char a2[16] = {};
                method_getArgumentType(mDraw, 2, a2, sizeof(a2));
                if (a2[0] == '@') {
                    IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, __unsafe_unretained id view) {
                        int n = ++sMtlDrawLogs;
                        if (n <= 5 || n == 30 || n == 60 || n == 120) {
                            maliKernelLog("[mali-ijk] metal drawInMTKView #%d view=%p", n, (__bridge void *)view);
                        }
                        if (sOrigMtlDraw) sOrigMtlDraw(self, cmd, view);
                    });
                    sOrigMtlDraw = reinterpret_cast<void (*)(__unsafe_unretained id, SEL, __unsafe_unretained id)>(
                        method_setImplementation(mDraw, fn));
                    mask |= (1u << 10);
                }
            }
        }

        Class mtlLayerCls = objc_getClass("IJKMetalLayer");
        if (mtlLayerCls) {
            static void (*sOrigDrawFrame)(__unsafe_unretained id, SEL, __unsafe_unretained id, void *, void *) = nullptr;
            static std::atomic<int> sDrawFrameLogs{0};
            Method mDF = class_getInstanceMethod(mtlLayerCls, sel_registerName("drawFrame:texCache:pixelBuf:"));
            if (mDF && method_getNumberOfArguments(mDF) == 5) {
                IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd,
                                                   __unsafe_unretained id enc, void *texCache, void *pb) {
                    if (sOrigDrawFrame) sOrigDrawFrame(self, cmd, enc, texCache, pb);
                    int n = ++sDrawFrameLogs;
                    if (n <= 5 || n == 30 || n == 60) {
                        const uint64_t *raw = reinterpret_cast<const uint64_t *>((__bridge void *)self);
                        id yTex = (__bridge id)reinterpret_cast<void *>(raw[4]);
                        id uvTex = (__bridge id)reinterpret_cast<void *>(raw[5]);
                        id matBuf = (__bridge id)reinterpret_cast<void *>(raw[6]);
                        maliKernelLog("[mali-ijk] metal drawFrame #%d yTex=%p uvTex=%p mat=%p pb=%p",
                                      n, (__bridge void *)yTex, (__bridge void *)uvTex,
                                      (__bridge void *)matBuf, pb);
                        if ((n == 1 || n == 2 || n == 30) && pb) {
                            static int32_t (*pCvLock)(void *, uint64_t) = nullptr;
                            static int32_t (*pCvUnlock)(void *, uint64_t) = nullptr;
                            static void *(*pCvBaseP)(void *, size_t) = nullptr;
                            static size_t (*pCvRowP)(void *, size_t) = nullptr;
                            static size_t (*pCvWP)(void *, size_t) = nullptr;
                            static size_t (*pCvHP)(void *, size_t) = nullptr;
                            static void *(*pCvSurf)(void *) = nullptr;
                            static void *(*pIosBase)(void *) = nullptr;
                            static size_t (*pIosAlloc)(void *) = nullptr;
                            static uint32_t (*pIosId)(void *) = nullptr;
                            static uint32_t (*pIosSeed)(void *) = nullptr;
                            static dispatch_once_t sDfCvOnce;
                            dispatch_once(&sDfCvOnce, ^{
                                if (void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY)) {
                                    pCvLock = reinterpret_cast<int32_t (*)(void *, uint64_t)>(dlsym(cv, "CVPixelBufferLockBaseAddress"));
                                    pCvUnlock = reinterpret_cast<int32_t (*)(void *, uint64_t)>(dlsym(cv, "CVPixelBufferUnlockBaseAddress"));
                                    pCvBaseP = reinterpret_cast<void *(*)(void *, size_t)>(dlsym(cv, "CVPixelBufferGetBaseAddressOfPlane"));
                                    pCvRowP = reinterpret_cast<size_t (*)(void *, size_t)>(dlsym(cv, "CVPixelBufferGetBytesPerRowOfPlane"));
                                    pCvWP = reinterpret_cast<size_t (*)(void *, size_t)>(dlsym(cv, "CVPixelBufferGetWidthOfPlane"));
                                    pCvHP = reinterpret_cast<size_t (*)(void *, size_t)>(dlsym(cv, "CVPixelBufferGetHeightOfPlane"));
                                    pCvSurf = reinterpret_cast<void *(*)(void *)>(dlsym(cv, "CVPixelBufferGetIOSurface"));
                                }
                                if (void *ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_LAZY)) {
                                    pIosBase = reinterpret_cast<void *(*)(void *)>(dlsym(ios, "IOSurfaceGetBaseAddress"));
                                    pIosAlloc = reinterpret_cast<size_t (*)(void *)>(dlsym(ios, "IOSurfaceGetAllocSize"));
                                    pIosId = reinterpret_cast<uint32_t (*)(void *)>(dlsym(ios, "IOSurfaceGetID"));
                                    pIosSeed = reinterpret_cast<uint32_t (*)(void *)>(dlsym(ios, "IOSurfaceGetSeed"));
                                }
                            });
                            if (pCvLock && pCvUnlock && pCvLock(pb, 1ULL) == 0) {
                                const uint8_t *b0 = pCvBaseP ? static_cast<const uint8_t *>(pCvBaseP(pb, 0)) : nullptr;
                                const uint8_t *b1 = pCvBaseP ? static_cast<const uint8_t *>(pCvBaseP(pb, 1)) : nullptr;
                                size_t r0 = pCvRowP ? pCvRowP(pb, 0) : 0, r1 = pCvRowP ? pCvRowP(pb, 1) : 0;
                                size_t w0 = pCvWP ? pCvWP(pb, 0) : 0, h0 = pCvHP ? pCvHP(pb, 0) : 0;
                                size_t w1 = pCvWP ? pCvWP(pb, 1) : 0, h1 = pCvHP ? pCvHP(pb, 1) : 0;
                                void *surf = pCvSurf ? pCvSurf(pb) : nullptr;
                                const uint8_t *sb = (surf && pIosBase) ? static_cast<const uint8_t *>(pIosBase(surf)) : nullptr;
                                size_t salloc = (surf && pIosAlloc) ? pIosAlloc(surf) : 0;
                                uint32_t sid = (surf && pIosId) ? pIosId(surf) : 0;
                                uint32_t ssd = (surf && pIosSeed) ? pIosSeed(surf) : 0;
                                uint32_t minY = 255, maxY = 0, nzY = 0; uint64_t sumY = 0;
                                if (b0 && w0 > 0 && h0 > 0 && r0 >= w0) {
                                    for (size_t y = 0; y < h0; ++y) {
                                        const uint8_t *row = b0 + y * r0;
                                        for (size_t x = 0; x < w0; ++x) {
                                            uint8_t v = row[x];
                                            if (v < minY) minY = v;
                                            if (v > maxY) maxY = v;
                                            if (v != 0) ++nzY;
                                            sumY += v;
                                        }
                                    }
                                }
                                uint32_t minU = 255, maxU = 0, minV = 255, maxV = 0, nzUV = 0; uint64_t sumU = 0, sumV = 0;
                                if (b1 && w1 > 0 && h1 > 0 && r1 >= w1 * 2) {
                                    for (size_t y = 0; y < h1; ++y) {
                                        const uint8_t *row = b1 + y * r1;
                                        for (size_t x = 0; x < w1; ++x) {
                                            uint8_t u = row[x * 2], v = row[x * 2 + 1];
                                            if (u < minU) minU = u;
                                            if (u > maxU) maxU = u;
                                            if (v < minV) minV = v;
                                            if (v > maxV) maxV = v;
                                            if (u != 0 || v != 0) ++nzUV;
                                            sumU += u; sumV += v;
                                        }
                                    }
                                }
                                pCvUnlock(pb, 1ULL);
                                size_t nY = w0 * h0, nUV = w1 * h1;
                                maliKernelLog("[mali-ijk] df#%d surf=%u/sd=%u alloc=%zu p0off=%td p1off=%td r=%zu/%zu Y[%u..%u avg=%llu nz=%u/%zu] U[%u..%u avg=%llu] V[%u..%u avg=%llu nz=%u/%zu]",
                                              n, sid, ssd, salloc,
                                              (sb && b0) ? (ptrdiff_t)(b0 - sb) : (ptrdiff_t)-1,
                                              (sb && b1) ? (ptrdiff_t)(b1 - sb) : (ptrdiff_t)-1,
                                              r0, r1, minY, maxY, nY ? (unsigned long long)(sumY / nY) : 0ULL, nzY, nY,
                                              minU, maxU, nUV ? (unsigned long long)(sumU / nUV) : 0ULL,
                                              minV, maxV, nUV ? (unsigned long long)(sumV / nUV) : 0ULL, nzUV, nUV);
                            }
                            if (n == 1 && matBuf && [matBuf respondsToSelector:@selector(contents)]) {
                                const float *mf = static_cast<const float *>(((void *(*)(id, SEL))objc_msgSend)(matBuf, @selector(contents)));
                                NSUInteger mlen = [matBuf respondsToSelector:@selector(length)]
                                    ? ((NSUInteger (*)(id, SEL))objc_msgSend)(matBuf, @selector(length)) : 0;
                                if (mf && mlen >= 64) {
                                    maliKernelLog("[mali-ijk] mat(%luB) c0=(%.3f,%.3f,%.3f) c1=(%.3f,%.3f,%.3f) c2=(%.3f,%.3f,%.3f) off=(%.4f,%.3f,%.3f)",
                                                  (unsigned long)mlen, mf[0], mf[1], mf[2], mf[4], mf[5], mf[6], mf[8], mf[9], mf[10], mf[12], mf[13], mf[14]);
                                }
                            }
                        }
                    }
                });
                sOrigDrawFrame = reinterpret_cast<void (*)(__unsafe_unretained id, SEL, __unsafe_unretained id, void *, void *)>(
                    method_setImplementation(mDF, fn));
                mask |= (1u << 12);
            }
        }

        Class stCls = objc_getClass("IJKStratifyRenderView");
        if (stCls) {
            struct IjkRect { double x, y, w, h; };
            static id (*sOrigStratifyInit)(__unsafe_unretained id, SEL, IjkRect, BOOL) = nullptr;
            static void (*sOrigStratifyDisp)(__unsafe_unretained id, SEL, void *) = nullptr;
            static std::atomic<int> sStDispLogs{0};

            Method mStInit = class_getInstanceMethod(stCls, sel_registerName("initWithFrame:useMetal:"));
            if (mStInit && method_getNumberOfArguments(mStInit) == 4) {
                char a2[32] = {}, a3[16] = {}, rt[16] = {};
                method_getArgumentType(mStInit, 2, a2, sizeof(a2));
                method_getArgumentType(mStInit, 3, a3, sizeof(a3));
                method_getReturnType(mStInit, rt, sizeof(rt));
                if (rt[0] == '@' && a2[0] == '{' && a3[0] && strchr("BcCsSiI", a3[0])) {
                    IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, IjkRect frame, BOOL useMetal) -> id {
                        maliKernelLog("[mali-ijk] IJKStratifyRenderView initWithFrame:(%.0fx%.0f) useMetal:YES (orig=%d)",
                                      frame.w, frame.h, (int)useMetal);
                        return sOrigStratifyInit ? sOrigStratifyInit(self, cmd, frame, YES) : nil;
                    });
                    sOrigStratifyInit = reinterpret_cast<id (*)(__unsafe_unretained id, SEL, IjkRect, BOOL)>(
                        method_setImplementation(mStInit, fn));
                    mask |= (1u << 6);
                }
            }

            Method mStDisp = class_getInstanceMethod(stCls, sel_registerName("display_pixels:"));
            if (mStDisp && method_getNumberOfArguments(mStDisp) == 3) {
                char a2[32] = {};
                method_getArgumentType(mStDisp, 2, a2, sizeof(a2));
                if (a2[0] == '^') {
                    IMP fn = reinterpret_cast<IMP>(+[](__unsafe_unretained id self, SEL cmd, void *overlay) {
                        int n = ++sStDispLogs;
                        if ((n <= 5 || n == 30 || n == 60) && overlay) {
                            const int32_t *iv = reinterpret_cast<const int32_t *>(overlay);
                            const uint64_t *uv = reinterpret_cast<const uint64_t *>(overlay);
                            void *pb = reinterpret_cast<void *>(uv[6]);
                            maliKernelLog("[mali-ijk] stratify display_pixels #%d %dx%d fmt=0x%08x planes=%d pb=%p",
                                          n, iv[0], iv[1], (unsigned)iv[2], iv[3], pb);
                            if (pb) {
                                static void *sCv = nullptr;
                                static uint32_t (*pCvFmt)(void *) = nullptr;
                                static size_t (*pCvW)(void *) = nullptr;
                                static size_t (*pCvH)(void *) = nullptr;
                                static size_t (*pCvPlanes)(void *) = nullptr;
                                static size_t (*pCvRowP)(void *, size_t) = nullptr;
                                static void *(*pCvBaseP)(void *, size_t) = nullptr;
                                static int32_t (*pCvLock)(void *, uint64_t) = nullptr;
                                static int32_t (*pCvUnlock)(void *, uint64_t) = nullptr;
                                static void *(*pCvSurf)(void *) = nullptr;
                                static uint32_t (*pIosId)(void *) = nullptr;
                                static uint32_t (*pIosSeed)(void *) = nullptr;
                                static size_t (*pIosAlloc)(void *) = nullptr;
                                static dispatch_once_t sCvOnce;
                                dispatch_once(&sCvOnce, ^{
                                    sCv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY);
                                    if (sCv) {
                                        pCvFmt = reinterpret_cast<uint32_t (*)(void *)>(dlsym(sCv, "CVPixelBufferGetPixelFormatType"));
                                        pCvW = reinterpret_cast<size_t (*)(void *)>(dlsym(sCv, "CVPixelBufferGetWidth"));
                                        pCvH = reinterpret_cast<size_t (*)(void *)>(dlsym(sCv, "CVPixelBufferGetHeight"));
                                        pCvPlanes = reinterpret_cast<size_t (*)(void *)>(dlsym(sCv, "CVPixelBufferGetPlaneCount"));
                                        pCvRowP = reinterpret_cast<size_t (*)(void *, size_t)>(dlsym(sCv, "CVPixelBufferGetBytesPerRowOfPlane"));
                                        pCvBaseP = reinterpret_cast<void *(*)(void *, size_t)>(dlsym(sCv, "CVPixelBufferGetBaseAddressOfPlane"));
                                        pCvLock = reinterpret_cast<int32_t (*)(void *, uint64_t)>(dlsym(sCv, "CVPixelBufferLockBaseAddress"));
                                        pCvUnlock = reinterpret_cast<int32_t (*)(void *, uint64_t)>(dlsym(sCv, "CVPixelBufferUnlockBaseAddress"));
                                        pCvSurf = reinterpret_cast<void *(*)(void *)>(dlsym(sCv, "CVPixelBufferGetIOSurface"));
                                    }
                                    void *ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_LAZY);
                                    if (ios) {
                                        pIosId = reinterpret_cast<uint32_t (*)(void *)>(dlsym(ios, "IOSurfaceGetID"));
                                        pIosSeed = reinterpret_cast<uint32_t (*)(void *)>(dlsym(ios, "IOSurfaceGetSeed"));
                                        pIosAlloc = reinterpret_cast<size_t (*)(void *)>(dlsym(ios, "IOSurfaceGetAllocSize"));
                                    }
                                });
                                if (pCvFmt && pCvW && pCvH && pCvPlanes && pCvLock && pCvUnlock) {
                                    uint32_t pfmt = pCvFmt(pb);
                                    size_t pw = pCvW(pb), ph = pCvH(pb), pc = pCvPlanes(pb);
                                    void *surf = pCvSurf ? pCvSurf(pb) : nullptr;
                                    uint32_t sid = (surf && pIosId) ? pIosId(surf) : 0;
                                    uint32_t sseed = (surf && pIosSeed) ? pIosSeed(surf) : 0;
                                    size_t salloc = (surf && pIosAlloc) ? pIosAlloc(surf) : 0;
                                    int32_t lrc = pCvLock(pb, 1ULL);
                                    size_t r0 = (pc >= 1 && pCvRowP) ? pCvRowP(pb, 0) : 0;
                                    size_t r1 = (pc >= 2 && pCvRowP) ? pCvRowP(pb, 1) : 0;
                                    const uint8_t *b0 = (lrc == 0 && pc >= 1 && pCvBaseP) ? static_cast<const uint8_t *>(pCvBaseP(pb, 0)) : nullptr;
                                    const uint8_t *b1 = (lrc == 0 && pc >= 2 && pCvBaseP) ? static_cast<const uint8_t *>(pCvBaseP(pb, 1)) : nullptr;
                                    uint8_t y0 = 0, y1 = 0, y2 = 0, y3 = 0, ym0 = 0, ym1 = 0;
                                    uint8_t u0 = 0, u1 = 0, u2 = 0, u3 = 0, um0 = 0, um1 = 0;
                                    if (b0 && r0 >= 8 && ph >= 4) {
                                        y0 = b0[0]; y1 = b0[1]; y2 = b0[2]; y3 = b0[3];
                                        const uint8_t *mid0 = b0 + (ph / 2) * r0 + (pw / 2);
                                        ym0 = mid0[0]; ym1 = mid0[1];
                                    }
                                    if (b1 && r1 >= 8 && ph >= 4) {
                                        u0 = b1[0]; u1 = b1[1]; u2 = b1[2]; u3 = b1[3];
                                        const uint8_t *mid1 = b1 + (ph / 4) * r1 + ((pw / 2) & ~1u);
                                        um0 = mid1[0]; um1 = mid1[1];
                                    }
                                    if (lrc == 0) pCvUnlock(pb, 1ULL);
                                    maliKernelLog("[mali-ijk] pb#%d fmt=0x%08x %zux%zu pl=%zu surf=%u/%zu/sd=%u r0=%zu r1=%zu Y=%02x%02x%02x%02x(m=%02x%02x) UV=%02x%02x%02x%02x(m=%02x%02x)",
                                                  n, pfmt, pw, ph, pc, sid, salloc, sseed, r0, r1,
                                                  y0, y1, y2, y3, ym0, ym1, u0, u1, u2, u3, um0, um1);
                                }
                            }
                        }
                        if (sOrigStratifyDisp) sOrigStratifyDisp(self, cmd, overlay);
                    });
                    sOrigStratifyDisp = reinterpret_cast<void (*)(__unsafe_unretained id, SEL, void *)>(
                        method_setImplementation(mStDisp, fn));
                    mask |= (1u << 7);
                }
            }
        }

        const char *prog = getprogname();
        maliKernelLog("[mali-ijk] software-decode+metal hooks armed mask=0x%x proc=%.28s",
                      mask, prog ? prog : "?");
    }
}

// Run 32h: Comprehensive read-only Safari/AVFoundation/MSE/VideoToolbox diagnostic inside
// mediaplaybackd and com.apple.WebKit.GPU to capture full NSUnderlyingErrorKey chains and
// AVSampleBufferDisplayLayer / AVSampleBufferVideoRenderer / AVSampleBufferAudioRenderer state.
#pragma pack(push, 4)
struct MaliCMTime {
    int64_t value;
    int32_t timescale;
    uint32_t flags;
    int64_t epoch;
};
#pragma pack(pop)
static_assert(sizeof(MaliCMTime) == 24u, "MaliCMTime must be 24 bytes");
static_assert(alignof(MaliCMTime) == 4u, "MaliCMTime must be 4-byte aligned");

static void maliFourCCStr(uint32_t fcc, char out[5]) {
    unsigned char b[4] = {
        (unsigned char)((fcc >> 24) & 0xff),
        (unsigned char)((fcc >> 16) & 0xff),
        (unsigned char)((fcc >> 8) & 0xff),
        (unsigned char)(fcc & 0xff),
    };
    for (int i = 0; i < 4; ++i) out[i] = (b[i] >= 32 && b[i] <= 126) ? (char)b[i] : '?';
    out[4] = '\0';
}

static void maliLogNSErrorChain(const char *proc, const char *tag, NSError *err) {
    if (!err || ![err isKindOfClass:[NSError class]]) {
        maliKernelLog("[mali-media:%.16s] %s err=nil", proc, tag);
        return;
    }
    NSError *cur = err;
    for (int depth = 0; cur && depth < 5; ++depth) {
        NSString *dom = cur.domain ?: @"?";
        long code = (long)cur.code;
        NSString *desc = cur.localizedDescription ?: @"";
        maliKernelLog("[mali-media:%.16s] %s L%d dom=%.36s code=%ld desc=%.48s",
                      proc, tag, depth, dom.UTF8String, code, desc.UTF8String);
        NSDictionary *ui = cur.userInfo;
        if ([ui isKindOfClass:[NSDictionary class]]) {
            NSString *dbg = ui[@"NSDebugDescription"];
            NSString *rsn = ui[NSLocalizedFailureReasonErrorKey];
            if ([dbg isKindOfClass:[NSString class]] && dbg.length > 0) {
                maliKernelLog("[mali-media:%.16s] %s L%d dbg=%.88s", proc, tag, depth, dbg.UTF8String);
            } else if ([rsn isKindOfClass:[NSString class]] && rsn.length > 0) {
                maliKernelLog("[mali-media:%.16s] %s L%d rsn=%.88s", proc, tag, depth, rsn.UTF8String);
            }
            id next = ui[NSUnderlyingErrorKey];
            cur = [next isKindOfClass:[NSError class]] ? (NSError *)next : nil;
        } else {
            cur = nil;
        }
    }
}

using MaliCMSBGetFmtFn = const void *(*)(const void *);
using MaliCMFmtGetSubTypeFn = uint32_t (*)(const void *);
using MaliCMTimebaseGetRateFn = double (*)(const void *);
using MaliCMTimebaseGetTimeFn = MaliCMTime (*)(const void *);
using MaliCMTimebaseCopySrcClkFn = const void *(*)(const void *);
using MaliCMClockGetTimeFn = MaliCMTime (*)(const void *);
using MaliCMAudioClockCreateFn = int32_t (*)(CFAllocatorRef, const void **);

struct MaliASBD {
    double mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
};

struct MaliACD {
    uint32_t componentType;
    uint32_t componentSubType;
    uint32_t componentManufacturer;
    uint32_t componentFlags;
    uint32_t componentFlagsMask;
};

static MaliCMSBGetFmtFn gMaliCMSBGetFmt = nullptr;
static MaliCMFmtGetSubTypeFn gMaliCMFmtGetSubType = nullptr;
static MaliCMTimebaseGetRateFn gMaliCMTimebaseGetRate = nullptr;
static MaliCMTimebaseGetRateFn gMaliCMTimebaseGetEffRate = nullptr;
static MaliCMTimebaseGetTimeFn gMaliCMTimebaseGetTime = nullptr;
static MaliCMTimebaseCopySrcClkFn gMaliCMTimebaseCopySrcClk = nullptr;
using MaliCMTimebaseSetRateFn = int32_t (*)(const void *, double);
static MaliCMTimebaseSetRateFn gMaliCMTimebaseSetRate = nullptr;
static MaliCMTimebaseCopySrcClkFn gMaliCMTimebaseCopyUltClk = nullptr;
static MaliCMTimebaseCopySrcClkFn gMaliCMTimebaseGetMasterClk = nullptr;
static MaliCMClockGetTimeFn gMaliCMClockGetTime = nullptr;
static MaliCMAudioClockCreateFn gMaliCMAudioClockCreate = nullptr;
static char gMaliMediaProc[24] = {};

static double maliCMTimeSec(MaliCMTime t) {
    if ((t.flags & 1u) == 0 || t.timescale <= 0) return -999.0;
    return (double)t.value / (double)t.timescale;
}

static double maliClockSec(const void *clk) {
    if (!clk || !gMaliCMClockGetTime) return -999.0;
    return maliCMTimeSec(gMaliCMClockGetTime(clk));
}

static void maliLogAVASState(const char *tag) {
    @try {
        Class cls = objc_getClass("AVAudioSession");
        if (!cls) return;
        id s = ((id (*)(id, SEL))objc_msgSend)(cls, sel_registerName("sharedInstance"));
        if (!s) return;
        NSString *cat = ((NSString *(*)(id, SEL))objc_msgSend)(s, sel_registerName("category"));
        NSString *mode = ((NSString *(*)(id, SEL))objc_msgSend)(s, sel_registerName("mode"));
        double sr = ((double (*)(id, SEL))objc_msgSend)(s, sel_registerName("sampleRate"));
        double iod = ((double (*)(id, SEL))objc_msgSend)(s, sel_registerName("IOBufferDuration"));
        double lat = ((double (*)(id, SEL))objc_msgSend)(s, sel_registerName("outputLatency"));
        float vol = ((float (*)(id, SEL))objc_msgSend)(s, sel_registerName("outputVolume"));
        BOOL oth = ((BOOL (*)(id, SEL))objc_msgSend)(s, sel_registerName("isOtherAudioPlaying"));
        id route = ((id (*)(id, SEL))objc_msgSend)(s, sel_registerName("currentRoute"));
        NSArray *outs = (route && [route respondsToSelector:sel_registerName("outputs")])
            ? ((NSArray *(*)(id, SEL))objc_msgSend)(route, sel_registerName("outputs")) : nil;
        NSString *o0 = @"none";
        if (outs.count > 0) {
            id p = outs.firstObject;
            NSString *pt = [p respondsToSelector:sel_registerName("portType")]
                ? ((NSString *(*)(id, SEL))objc_msgSend)(p, sel_registerName("portType")) : @"?";
            NSString *pn = [p respondsToSelector:sel_registerName("portName")]
                ? ((NSString *(*)(id, SEL))objc_msgSend)(p, sel_registerName("portName")) : @"?";
            o0 = [NSString stringWithFormat:@"%@/%@", pt, pn];
        }
        maliKernelLog("[mali-avas:%.14s] %s cat=%.28s mode=%.18s sr=%.0f io=%.1fms lat=%.1fms vol=%.2f oth=%d out=%lu(%.24s)",
                      gMaliMediaProc, tag,
                      cat ? cat.UTF8String : "?", mode ? mode.UTF8String : "?",
                      sr, iod * 1000.0, lat * 1000.0, vol, oth ? 1 : 0,
                      (unsigned long)outs.count, o0.UTF8String);
    } @catch (NSException *) {}
}

static void maliLogTimebase(const char *tag, const void *tb) {
    if (!tb) {
        maliKernelLog("[mali-media:%.16s] %s tb=nil", gMaliMediaProc, tag);
        return;
    }
    double r = gMaliCMTimebaseGetRate ? gMaliCMTimebaseGetRate(tb) : -1.0;
    double er = gMaliCMTimebaseGetEffRate ? gMaliCMTimebaseGetEffRate(tb) : -1.0;
    double ts = gMaliCMTimebaseGetTime ? maliCMTimeSec(gMaliCMTimebaseGetTime(tb)) : -999.0;
    const void *clk = nullptr;
    bool owned = false;
    if (gMaliCMTimebaseCopyUltClk) {
        clk = gMaliCMTimebaseCopyUltClk(tb);
        owned = (clk != nullptr);
    } else if (gMaliCMTimebaseCopySrcClk) {
        clk = gMaliCMTimebaseCopySrcClk(tb);
        owned = (clk != nullptr);
    } else if (gMaliCMTimebaseGetMasterClk) {
        clk = gMaliCMTimebaseGetMasterClk(tb);
    }
    double c0 = maliClockSec(clk);
    usleep(250000);
    double ts1 = gMaliCMTimebaseGetTime ? maliCMTimeSec(gMaliCMTimebaseGetTime(tb)) : -999.0;
    double c1 = maliClockSec(clk);
    if (owned && clk) CFRelease((CFTypeRef)clk);
    maliKernelLog("[mali-media:%.16s] %s r=%.2f er=%.2f t=%.3f->%.3f clk=%.3f->%.3f",
                  gMaliMediaProc, tag, r, er, ts, ts1, c0, c1);
}

struct MaliAQBuf {
    uint32_t mAudioDataBytesCapacity;
    void *mAudioData;
    uint32_t mAudioDataByteSize;
    void *mUserData;
    uint32_t mPacketDescriptionCapacity;
    void *mPacketDescriptions;
    uint32_t mPacketDescriptionCount;
};

struct MaliAudioBuffer {
    uint32_t mNumberChannels;
    uint32_t mDataByteSize;
    void *mData;
};

struct MaliAudioBufferList {
    uint32_t mNumberBuffers;
    MaliAudioBuffer mBuffers[2];
};

using MaliAQEnqBufFn = int32_t (*)(void *, MaliAQBuf *, uint32_t, const void *);
static MaliAQEnqBufFn gMaliAQEnqBuf = nullptr;

static void maliAQTestCallback(void *userData, void *inAQ, MaliAQBuf *inBuf) {
    auto *cnt = reinterpret_cast<std::atomic<int> *>(userData);
    int n = cnt ? (cnt->fetch_add(1, std::memory_order_relaxed) + 1) : 99;
    if (inBuf && inBuf->mAudioData && inBuf->mAudioDataBytesCapacity > 0) {
        memset(inBuf->mAudioData, 0, inBuf->mAudioDataBytesCapacity);
        inBuf->mAudioDataByteSize = inBuf->mAudioDataBytesCapacity;
        if (n <= 8 && gMaliAQEnqBuf) {
            (void)gMaliAQEnqBuf(inAQ, inBuf, 0, nullptr);
        }
    }
}

static int32_t maliRIOTestCallback(void *inRefCon, uint32_t * /*ioActionFlags*/, const void * /*inTimeStamp*/,
                                   uint32_t /*inBusNumber*/, uint32_t /*inNumberFrames*/, MaliAudioBufferList *ioData) {
    auto *cnt = reinterpret_cast<std::atomic<int> *>(inRefCon);
    if (cnt) cnt->fetch_add(1, std::memory_order_relaxed);
    if (ioData) {
        for (uint32_t i = 0; i < ioData->mNumberBuffers && i < 2; ++i) {
            if (ioData->mBuffers[i].mData && ioData->mBuffers[i].mDataByteSize > 0) {
                memset(ioData->mBuffers[i].mData, 0, ioData->mBuffers[i].mDataByteSize);
            }
        }
    }
    return 0;
}

struct MaliASPD {
    int64_t mStartOffset;
    uint32_t mVariableFramesInPacket;
    uint32_t mDataByteSize;
};

struct MaliCMTimingInfo {
    MaliCMTime duration;
    MaliCMTime presentationTimeStamp;
    MaliCMTime decodeTimeStamp;
};

static const uint8_t kTestAacEsds[39] = {
    0x03, 0x80, 0x80, 0x80, 0x22, 0x00, 0x00, 0x00, 0x04, 0x80, 0x80, 0x80,
    0x14, 0x40, 0x14, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0xf4, 0x00, 0x05, 0x80, 0x80, 0x80, 0x02, 0x12, 0x10, 0x06, 0x80, 0x80,
    0x80, 0x01, 0x02
};
static const uint8_t kTestAacFrame[93] = {
    0x21, 0x0c, 0x14, 0x4d, 0x9c, 0x04, 0xc5, 0x23, 0x20, 0x48, 0x62, 0x60,
    0x18, 0x84, 0x1c, 0xce, 0xdf, 0x9e, 0xdf, 0x8e, 0xba, 0xf8, 0xbe, 0x6e,
    0xe5, 0xcd, 0x23, 0x60, 0xc0, 0x85, 0xe9, 0x4d, 0xc8, 0xa6, 0xe4, 0x91,
    0xf7, 0x44, 0x0e, 0xb4, 0x8d, 0x8f, 0x56, 0xd0, 0x38, 0x84, 0x70, 0xa4,
    0x70, 0xa4, 0x77, 0x59, 0xbe, 0xcb, 0xac, 0xba, 0xc9, 0xe7, 0x9e, 0x79,
    0xe7, 0x9c, 0xf3, 0xcf, 0x3c, 0xf3, 0xcf, 0x3d, 0xec, 0xf8, 0xa4, 0xf3,
    0xcf, 0x39, 0xd5, 0x3c, 0xf3, 0xab, 0x9a, 0x63, 0x80, 0x88, 0x10, 0x52,
    0xe5, 0x00, 0x00, 0x28, 0x5c, 0x09, 0xe0, 0xfc, 0x47
};

struct MaliAacFeedCtx {
    int left;
    MaliASPD pd;
};

static int32_t maliAacInputProc(void * /*conv*/, uint32_t *ioNumPkts, MaliAudioBufferList *ioData,
                                MaliASPD **outPktDesc, void *inUserData) {
    auto *ctx = reinterpret_cast<MaliAacFeedCtx *>(inUserData);
    if (!ctx || ctx->left <= 0) {
        *ioNumPkts = 0;
        return 0;
    }
    ctx->left--;
    *ioNumPkts = 1;
    ioData->mNumberBuffers = 1;
    ioData->mBuffers[0].mNumberChannels = 2;
    ioData->mBuffers[0].mDataByteSize = sizeof(kTestAacFrame);
    ioData->mBuffers[0].mData = const_cast<uint8_t *>(kTestAacFrame);
    ctx->pd = {0, 0, sizeof(kTestAacFrame)};
    if (outPktDesc) *outPktDesc = &ctx->pd;
    return 0;
}

static void maliRunAudioSelfTestOnce(const char *proc) {
    // v20: Opt-in ONLY (media-selftest=1). Running synthetic SBAR tests inside WebKit.GPU at
    // startup raced WebKit's own AVAudioSession configuration and stalled Safari MSE playback!
    if (!bootArgIsOne("media-selftest=")) return;
    static std::atomic<bool> sRan{false};
    if (sRan.exchange(true)) return;
    const bool isMpbd = (strcmp(proc, "mediaplaybackd") == 0);
    @autoreleasepool {
        @try {
            void *at = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_LAZY);
            void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
            void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY);
            if (!at || !cm) {
                maliKernelLog("[mali-ast:%.14s] dlopen failed at=%p cm=%p", proc, at, cm);
                return;
            }
            if (isMpbd) {
                // In mediaplaybackd: test real AAC-LC decode via AudioConverterFillComplexBuffer (no AVAudioSession side effects!)
                using ACNewFn = int32_t (*)(const MaliASBD *, const MaliASBD *, void **);
                using ACSetPropFn = int32_t (*)(void *, uint32_t, uint32_t, const void *);
                using ACFillFn = int32_t (*)(void *,
                    int32_t (*)(void *, uint32_t *, MaliAudioBufferList *, MaliASPD **, void *),
                    void *, uint32_t *, MaliAudioBufferList *, MaliASPD *);
                using ACDispFn = int32_t (*)(void *);
                auto acNew = reinterpret_cast<ACNewFn>(dlsym(at, "AudioConverterNew"));
                auto acSetProp = reinterpret_cast<ACSetPropFn>(dlsym(at, "AudioConverterSetProperty"));
                auto acFill = reinterpret_cast<ACFillFn>(dlsym(at, "AudioConverterFillComplexBuffer"));
                auto acDisp = reinterpret_cast<ACDispFn>(dlsym(at, "AudioConverterDispose"));
                int32_t rcNew = -999, rcCk = -999, rcFill = -999;
                uint32_t outPkts = 1024;
                float peak = 0.0f;
                if (acNew && acSetProp && acFill && acDisp) {
                    MaliASBD inAac = {44100.0, 0x61616320u, 0, 0, 1024, 0, 2, 0, 0};
                    MaliASBD outPcm = {44100.0, 0x6c70636du, 0x9u /*Float|Packed*/, 8, 1, 8, 2, 32, 0};
                    void *conv = nullptr;
                    rcNew = acNew(&inAac, &outPcm, &conv);
                    if (rcNew == 0 && conv) {
                        rcCk = acSetProp(conv, 0x6d676963u /*'mgic'*/, sizeof(kTestAacEsds), kTestAacEsds);
                        float pcmBuf[2048] = {};
                        MaliAudioBufferList abl = {};
                        abl.mNumberBuffers = 1;
                        abl.mBuffers[0] = {2, sizeof(pcmBuf), pcmBuf};
                        MaliAacFeedCtx ctx = {3, {}};
                        rcFill = acFill(conv, maliAacInputProc, &ctx, &outPkts, &abl, nullptr);
                        for (uint32_t i = 0; i < outPkts * 2 && i < 2048; ++i) {
                            float a = pcmBuf[i] < 0 ? -pcmBuf[i] : pcmBuf[i];
                            if (a > peak) peak = a;
                        }
                        acDisp(conv);
                    }
                }
                maliKernelLog("[mali-ast:%.14s] AAC_DEC new=%d ck=%d fill=%d pkts=%u peak=%.3f",
                              proc, rcNew, rcCk, rcFill, outPkts, (double)peak);
                return;
            }

            // In com.apple.WebKit.GPU: 3-way SBAR isolation matrix (44.1k LPCM, 44.1k AAC-LC, 48k LPCM + SBVR)
            Class sbarCls = objc_getClass("AVSampleBufferAudioRenderer");
            Class sbvrCls = objc_getClass("AVSampleBufferVideoRenderer");
            Class syncCls = objc_getClass("AVSampleBufferRenderSynchronizer");
            using CMAudFmtFn = int32_t (*)(CFAllocatorRef, const MaliASBD *, size_t, const void *, size_t, const void *, CFDictionaryRef, const void **);
            using CMBBufFn = int32_t (*)(CFAllocatorRef, void *, size_t, CFAllocatorRef, const void *, size_t, size_t, uint32_t, const void **);
            using CMBReplFn = int32_t (*)(const void *, const void *, size_t, size_t);
            using CMBFillFn = int32_t (*)(uint8_t, const void *, size_t, size_t);
            using CMAudSBFn = int32_t (*)(CFAllocatorRef, const void *, const void *, long, MaliCMTime, const MaliASPD *, const void **);
            auto cmFmt = reinterpret_cast<CMAudFmtFn>(dlsym(cm, "CMAudioFormatDescriptionCreate"));
            auto cmBB = reinterpret_cast<CMBBufFn>(dlsym(cm, "CMBlockBufferCreateWithMemoryBlock"));
            auto cmRepl = reinterpret_cast<CMBReplFn>(dlsym(cm, "CMBlockBufferReplaceDataBytes"));
            auto cmFill = reinterpret_cast<CMBFillFn>(dlsym(cm, "CMBlockBufferFillDataBytes"));
            auto cmSB = reinterpret_cast<CMAudSBFn>(dlsym(cm, "CMAudioSampleBufferCreateReadyWithPacketDescriptions"));
            if (!sbarCls || !syncCls || !cmFmt || !cmBB || !cmRepl || !cmFill || !cmSB) {
                maliKernelLog("[mali-ast:%.14s] missing CM/AVF symbols", proc);
                return;
            }

            // Test A: SBAR_LPCM44 (44.1 kHz LPCM)
            {
                MaliASBD fmt = {44100.0, 0x6c70636du, 0xCu, 4, 1, 4, 2, 16, 0};
                const void *fdesc = nullptr;
                int32_t rcFmt = cmFmt(kCFAllocatorDefault, &fmt, 0, nullptr, 0, nullptr, nullptr, &fdesc);
                id sbar = [[sbarCls alloc] init];
                id sync = [[syncCls alloc] init];
                int enqOk = 0;
                int32_t lastRc = rcFmt;
                if (rcFmt == 0 && fdesc && sbar && sync) {
                    ((void (*)(id, SEL, id))objc_msgSend)(sync, sel_registerName("addRenderer:"), sbar);
                    for (int k = 0; k < 16; ++k) {
                        const void *bb = nullptr;
                        lastRc = cmBB(kCFAllocatorDefault, nullptr, 4096, kCFAllocatorDefault, nullptr, 0, 4096, 1u, &bb);
                        if (lastRc != 0 || !bb) break;
                        (void)cmFill(0, bb, 0, 4096);
                        const void *sb = nullptr;
                        MaliCMTime pts = {(int64_t)k * 1024LL, 44100, 1u, 0};
                        lastRc = cmSB(kCFAllocatorDefault, bb, fdesc, 1024, pts, nullptr, &sb);
                        CFRelease((CFTypeRef)bb);
                        if (lastRc != 0 || !sb) break;
                        ((void (*)(id, SEL, const void *))objc_msgSend)(sbar, @selector(enqueueSampleBuffer:), sb);
                        CFRelease((CFTypeRef)sb);
                        ++enqOk;
                    }
                    ((void (*)(id, SEL, float))objc_msgSend)(sync, @selector(setRate:), 1.0f);
                    usleep(350000);
                    long st = ((NSInteger (*)(id, SEL))objc_msgSend)(sbar, @selector(status));
                    NSError *err = ((NSError *(*)(id, SEL))objc_msgSend)(sbar, @selector(error));
                    const void *tb = ((const void *(*)(id, SEL))objc_msgSend)(sync, @selector(timebase));
                    double r = (tb && gMaliCMTimebaseGetRate) ? gMaliCMTimebaseGetRate(tb) : -1.0;
                    double er = (tb && gMaliCMTimebaseGetEffRate) ? gMaliCMTimebaseGetEffRate(tb) : -1.0;
                    double ts = (tb && gMaliCMTimebaseGetTime) ? maliCMTimeSec(gMaliCMTimebaseGetTime(tb)) : -999.0;
                    maliKernelLog("[mali-ast:%.14s] SBAR_LPCM44 fmt=%d enq=%d rc=%d st=%ld r=%.2f er=%.2f t=%.3f err=%ld",
                                  proc, rcFmt, enqOk, lastRc, st, r, er, ts, err ? (long)err.code : 0L);
                    ((void (*)(id, SEL, float))objc_msgSend)(sync, @selector(setRate:), 0.0f);
                    ((void (*)(id, SEL))objc_msgSend)(sbar, sel_registerName("flush"));
                }
                if (fdesc) CFRelease((CFTypeRef)fdesc);
            }

            // Test B: SBAR_AAC44 (real Apple-encoded 44.1 kHz stereo AAC-LC + esds magic cookie)
            {
                MaliASBD fmt = {44100.0, 0x61616320u /*'aac '*/, 0, 0, 1024, 0, 2, 0, 0};
                const void *fdesc = nullptr;
                int32_t rcFmt = cmFmt(kCFAllocatorDefault, &fmt, 0, nullptr, sizeof(kTestAacEsds), kTestAacEsds, nullptr, &fdesc);
                id sbar = [[sbarCls alloc] init];
                id sync = [[syncCls alloc] init];
                int enqOk = 0;
                int32_t lastRc = rcFmt;
                if (rcFmt == 0 && fdesc && sbar && sync) {
                    ((void (*)(id, SEL, id))objc_msgSend)(sync, sel_registerName("addRenderer:"), sbar);
                    for (int k = 0; k < 24; ++k) {
                        const void *bb = nullptr;
                        lastRc = cmBB(kCFAllocatorDefault, nullptr, sizeof(kTestAacFrame), kCFAllocatorDefault, nullptr, 0, sizeof(kTestAacFrame), 1u, &bb);
                        if (lastRc != 0 || !bb) break;
                        (void)cmRepl(kTestAacFrame, bb, 0, sizeof(kTestAacFrame));
                        const void *sb = nullptr;
                        MaliCMTime pts = {(int64_t)k * 1024LL, 44100, 1u, 0};
                        MaliASPD pd = {0, 0, sizeof(kTestAacFrame)};
                        lastRc = cmSB(kCFAllocatorDefault, bb, fdesc, 1, pts, &pd, &sb);
                        CFRelease((CFTypeRef)bb);
                        if (lastRc != 0 || !sb) break;
                        ((void (*)(id, SEL, const void *))objc_msgSend)(sbar, @selector(enqueueSampleBuffer:), sb);
                        CFRelease((CFTypeRef)sb);
                        ++enqOk;
                    }
                    ((void (*)(id, SEL, float))objc_msgSend)(sync, @selector(setRate:), 1.0f);
                    usleep(500000);
                    long st = ((NSInteger (*)(id, SEL))objc_msgSend)(sbar, @selector(status));
                    BOOL rdy = ((BOOL (*)(id, SEL))objc_msgSend)(sbar, @selector(isReadyForMoreMediaData));
                    NSError *err = ((NSError *(*)(id, SEL))objc_msgSend)(sbar, @selector(error));
                    const void *tb = ((const void *(*)(id, SEL))objc_msgSend)(sync, @selector(timebase));
                    double r = (tb && gMaliCMTimebaseGetRate) ? gMaliCMTimebaseGetRate(tb) : -1.0;
                    double er = (tb && gMaliCMTimebaseGetEffRate) ? gMaliCMTimebaseGetEffRate(tb) : -1.0;
                    double ts = (tb && gMaliCMTimebaseGetTime) ? maliCMTimeSec(gMaliCMTimebaseGetTime(tb)) : -999.0;
                    maliKernelLog("[mali-ast:%.14s] SBAR_AAC44 fmt=%d enq=%d rc=%d st=%ld rdy=%d r=%.2f er=%.2f t=%.3f err=%ld",
                                  proc, rcFmt, enqOk, lastRc, st, rdy ? 1 : 0, r, er, ts, err ? (long)err.code : 0L);
                    if (err) maliLogNSErrorChain(proc, "AST_AAC44", err);
                    ((void (*)(id, SEL, float))objc_msgSend)(sync, @selector(setRate:), 0.0f);
                    ((void (*)(id, SEL))objc_msgSend)(sbar, sel_registerName("flush"));
                } else {
                    maliKernelLog("[mali-ast:%.14s] SBAR_AAC44 init fail fmt=%d sbar=%p sync=%p", proc, rcFmt, sbar, sync);
                }
                if (fdesc) CFRelease((CFTypeRef)fdesc);
            }

            // Test C: SBAR_LPCM_2R (48 kHz LPCM + SBVR 420v video together on same Synchronizer)
            if (cv && sbvrCls) {
                using CVPBCreateFn = int32_t (*)(CFAllocatorRef, size_t, size_t, uint32_t, CFDictionaryRef, void **);
                using CMVidFmtFn = int32_t (*)(CFAllocatorRef, void *, const void **);
                using CMVidSBFn = int32_t (*)(CFAllocatorRef, void *, uint8_t, void *, void *, const void *, const MaliCMTimingInfo *, const void **);
                auto cvCreate = reinterpret_cast<CVPBCreateFn>(dlsym(cv, "CVPixelBufferCreate"));
                auto cmVFmt = reinterpret_cast<CMVidFmtFn>(dlsym(cm, "CMVideoFormatDescriptionCreateForImageBuffer"));
                auto cmVSB = reinterpret_cast<CMVidSBFn>(dlsym(cm, "CMSampleBufferCreateReadyWithImageBuffer"));
                MaliASBD fmt = {48000.0, 0x6c70636du, 0xCu, 4, 1, 4, 2, 16, 0};
                const void *fdesc = nullptr;
                int32_t rcFmt = cmFmt(kCFAllocatorDefault, &fmt, 0, nullptr, 0, nullptr, nullptr, &fdesc);
                id sbar = [[sbarCls alloc] init];
                id sbvr = [[sbvrCls alloc] init];
                id sync = [[syncCls alloc] init];
                int aEnq = 0, vEnq = 0;
                if (cvCreate && cmVFmt && cmVSB && rcFmt == 0 && fdesc && sbar && sbvr && sync) {
                    ((void (*)(id, SEL, id))objc_msgSend)(sync, sel_registerName("addRenderer:"), sbar);
                    ((void (*)(id, SEL, id))objc_msgSend)(sync, sel_registerName("addRenderer:"), sbvr);
                    for (int k = 0; k < 16; ++k) {
                        const void *bb = nullptr;
                        if (cmBB(kCFAllocatorDefault, nullptr, 4096, kCFAllocatorDefault, nullptr, 0, 4096, 1u, &bb) != 0 || !bb) break;
                        (void)cmFill(0, bb, 0, 4096);
                        const void *sb = nullptr;
                        MaliCMTime pts = {(int64_t)k * 1024LL, 48000, 1u, 0};
                        int32_t rc = cmSB(kCFAllocatorDefault, bb, fdesc, 1024, pts, nullptr, &sb);
                        CFRelease((CFTypeRef)bb);
                        if (rc != 0 || !sb) break;
                        ((void (*)(id, SEL, const void *))objc_msgSend)(sbar, @selector(enqueueSampleBuffer:), sb);
                        CFRelease((CFTypeRef)sb);
                        ++aEnq;
                    }
                    void *pb = nullptr;
                    const void *vfdesc = nullptr;
                    if (cvCreate(kCFAllocatorDefault, 64, 64, 0x34323076u /*'420v'*/, nullptr, &pb) == 0 && pb) {
                        if (cmVFmt(kCFAllocatorDefault, pb, &vfdesc) == 0 && vfdesc) {
                            for (int k = 0; k < 10; ++k) {
                                MaliCMTimingInfo ti = {{1, 30, 1u, 0}, {(int64_t)k, 30, 1u, 0}, {0, 0, 0u, 0}};
                                const void *vsb = nullptr;
                                if (cmVSB(kCFAllocatorDefault, pb, 1, nullptr, nullptr, vfdesc, &ti, &vsb) == 0 && vsb) {
                                    ((void (*)(id, SEL, const void *))objc_msgSend)(sbvr, @selector(enqueueSampleBuffer:), vsb);
                                    CFRelease((CFTypeRef)vsb);
                                    ++vEnq;
                                }
                            }
                            CFRelease((CFTypeRef)vfdesc);
                        }
                        CFRelease((CFTypeRef)pb);
                    }
                    ((void (*)(id, SEL, float))objc_msgSend)(sync, @selector(setRate:), 1.0f);
                    usleep(400000);
                    long ast = ((NSInteger (*)(id, SEL))objc_msgSend)(sbar, @selector(status));
                    long vst = ((NSInteger (*)(id, SEL))objc_msgSend)(sbvr, @selector(status));
                    const void *tb = ((const void *(*)(id, SEL))objc_msgSend)(sync, @selector(timebase));
                    double r = (tb && gMaliCMTimebaseGetRate) ? gMaliCMTimebaseGetRate(tb) : -1.0;
                    double er = (tb && gMaliCMTimebaseGetEffRate) ? gMaliCMTimebaseGetEffRate(tb) : -1.0;
                    double ts = (tb && gMaliCMTimebaseGetTime) ? maliCMTimeSec(gMaliCMTimebaseGetTime(tb)) : -999.0;
                    maliKernelLog("[mali-ast:%.14s] SBAR_2R a=%d v=%d ast=%ld vst=%ld r=%.2f er=%.2f t=%.3f",
                                  proc, aEnq, vEnq, ast, vst, r, er, ts);
                    ((void (*)(id, SEL, float))objc_msgSend)(sync, @selector(setRate:), 0.0f);
                    ((void (*)(id, SEL))objc_msgSend)(sbar, sel_registerName("flush"));
                    ((void (*)(id, SEL))objc_msgSend)(sbvr, sel_registerName("flush"));
                }
                if (fdesc) CFRelease((CFTypeRef)fdesc);
            }
        } @catch (NSException *ex) {
            maliKernelLog("[mali-ast:%.14s] exc=%.64s", proc, ex.description.UTF8String);
        }
    }
}

static uint32_t maliSampleBufFourCC(const void *sbuf) {
    if (!sbuf || !gMaliCMSBGetFmt || !gMaliCMFmtGetSubType) return 0;
    const void *fmt = gMaliCMSBGetFmt(sbuf);
    return fmt ? gMaliCMFmtGetSubType(fmt) : 0;
}

static void maliLogRendererState(const char *tag, id obj) {
    if (!obj) return;
    const char *cls = object_getClassName(obj);
    long st = -1;
    BOOL ready = NO;
    NSError *err = nil;
    if ([obj respondsToSelector:@selector(status)]) {
        st = ((NSInteger (*)(id, SEL))objc_msgSend)(obj, @selector(status));
    }
    if ([obj respondsToSelector:@selector(isReadyForMoreMediaData)]) {
        ready = ((BOOL (*)(id, SEL))objc_msgSend)(obj, @selector(isReadyForMoreMediaData));
    }
    if ([obj respondsToSelector:@selector(error)]) {
        err = ((NSError *(*)(id, SEL))objc_msgSend)(obj, @selector(error));
    }
    int mut = -1;
    float vol = -1.0f;
    if ([obj respondsToSelector:@selector(isMuted)]) {
        mut = ((BOOL (*)(id, SEL))objc_msgSend)(obj, @selector(isMuted)) ? 1 : 0;
    }
    if ([obj respondsToSelector:@selector(volume)]) {
        vol = ((float (*)(id, SEL))objc_msgSend)(obj, @selector(volume));
    }
    maliKernelLog("[mali-media:%.16s] %s cls=%.28s st=%ld rdy=%d mut=%d vol=%.2f hasErr=%d",
                  gMaliMediaProc, tag, cls ? cls : "?", st, ready ? 1 : 0, mut, vol, err ? 1 : 0);
    if (err) maliLogNSErrorChain(gMaliMediaProc, tag, err);
}

__attribute__((constructor)) static void tb375fcMediaPlaybackDiag(void) {
    const char *prog = getprogname();
    if (!prog) return;
    const bool isMediaDaemon = (strcmp(prog, "mediaplaybackd") == 0 || strstr(prog, "WebKit.GPU") != nullptr);
    const bool isAudioClient = (isMediaDaemon || strcmp(prog, "MobileSafari") == 0 || strcmp(prog, "bili-universal") == 0);
    if (!isAudioClient) return;
    snprintf(gMaliMediaProc, sizeof(gMaliMediaProc), "%s", prog);
    std::string procCopy(prog);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(200 * NSEC_PER_MSEC)),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            @try {
                // Hook AVAudioSession across MobileSafari, WebKit.GPU, mediaplaybackd, and bili-universal
                (void)dlopen("/System/Library/Frameworks/AVFAudio.framework/AVFAudio", RTLD_LAZY);
                Class avasCls = objc_getClass("AVAudioSession");
                uint32_t avasMask = 0;
                if (avasCls) {
                    static std::atomic<uint32_t> sAvasLogs{0};
                    const bool isWebKitGpuAvas = (strstr(gMaliMediaProc, "WebKit.GPU") != nullptr);
                    auto sanitizePlaybackOpts = [](NSUInteger opts) -> NSUInteger {
                        /* Only MixWithOthers(0x1), DuckOthers(0x2), InterruptSpokenAudioAndMixWithOthers(0x11)
                         * are valid with AVAudioSessionCategoryPlayback; strip PlayAndRecord/mic-only bits. */
                        NSUInteger clean = opts & 0x13UL;
                        if ((clean & 0x10UL) != 0UL && (clean & 0x1UL) == 0UL) {
                            clean &= ~0x10UL;
                        }
                        return clean;
                    };
                    auto sanitizePlaybackMode = [](NSString *mode) -> NSString * {
                        if (mode && ([mode isEqualToString:@"AVAudioSessionModeVoiceChat"] ||
                                     [mode isEqualToString:@"AVAudioSessionModeVideoChat"] ||
                                     [mode isEqualToString:@"AVAudioSessionModeVideoRecording"] ||
                                     [mode isEqualToString:@"AVAudioSessionModeGameChat"])) {
                            return @"AVAudioSessionModeDefault";
                        }
                        return mode;
                    };
                    if (Method m = class_getInstanceMethod(avasCls, sel_registerName("setCategory:mode:options:error:"))) {
                        using Fn = BOOL (*)(id, SEL, NSString *, NSString *, NSUInteger, NSError **);
                        static Fn orig = nullptr;
                        orig = reinterpret_cast<Fn>(method_getImplementation(m));
                        method_setImplementation(m, imp_implementationWithBlock(
                            ^BOOL(id selfObj, NSString *cat, NSString *mode, NSUInteger opts, NSError **errOut) {
                                NSString *effCat = cat;
                                NSString *effMode = mode;
                                NSUInteger effOpts = opts;
                                if (isWebKitGpuAvas && cat && [cat isEqualToString:@"AVAudioSessionCategoryPlayAndRecord"]) {
                                    effCat = @"AVAudioSessionCategoryPlayback";
                                    effMode = sanitizePlaybackMode(mode);
                                    effOpts = sanitizePlaybackOpts(opts);
                                    maliKernelLog("[mali-avas:WebKit.GPU] PlayAndRecord -> Playback rewrite (mode=%.28s->%.28s opt=0x%lx->0x%lx)",
                                                  mode ? mode.UTF8String : "nil",
                                                  effMode ? effMode.UTF8String : "nil",
                                                  (unsigned long)opts, (unsigned long)effOpts);
                                }
                                NSError *localErr = nil;
                                BOOL ok = orig(selfObj, sel_registerName("setCategory:mode:options:error:"), effCat, effMode, effOpts, &localErr);
                                if (errOut) *errOut = localErr;
                                if (!ok || sAvasLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                                    maliKernelLog("[mali-avas:%.14s] setCatMO cat=%.36s mode=%.36s opt=0x%lx ok=%d err=%ld",
                                                  gMaliMediaProc, effCat ? effCat.UTF8String : "nil",
                                                  effMode ? effMode.UTF8String : "nil", (unsigned long)effOpts,
                                                  ok ? 1 : 0, localErr ? (long)localErr.code : 0L);
                                    if (localErr) maliLogNSErrorChain(gMaliMediaProc, "AVAS_CATMO", localErr);
                                }
                                return ok;
                            }));
                        avasMask |= 1u;
                    }
                    if (Method m = class_getInstanceMethod(avasCls, sel_registerName("setCategory:withOptions:error:"))) {
                        using Fn = BOOL (*)(id, SEL, NSString *, NSUInteger, NSError **);
                        static Fn orig = nullptr;
                        orig = reinterpret_cast<Fn>(method_getImplementation(m));
                        method_setImplementation(m, imp_implementationWithBlock(
                            ^BOOL(id selfObj, NSString *cat, NSUInteger opts, NSError **errOut) {
                                NSString *effCat = cat;
                                NSUInteger effOpts = opts;
                                if (isWebKitGpuAvas && cat && [cat isEqualToString:@"AVAudioSessionCategoryPlayAndRecord"]) {
                                    effCat = @"AVAudioSessionCategoryPlayback";
                                    effOpts = sanitizePlaybackOpts(opts);
                                    maliKernelLog("[mali-avas:WebKit.GPU] PlayAndRecord -> Playback rewrite (opt=0x%lx->0x%lx)",
                                                  (unsigned long)opts, (unsigned long)effOpts);
                                }
                                NSError *localErr = nil;
                                BOOL ok = orig(selfObj, sel_registerName("setCategory:withOptions:error:"), effCat, effOpts, &localErr);
                                if (errOut) *errOut = localErr;
                                if (!ok || sAvasLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                                    maliKernelLog("[mali-avas:%.14s] setCatO cat=%.24s opt=0x%lx ok=%d err=%ld",
                                                  gMaliMediaProc, effCat ? effCat.UTF8String : "nil", (unsigned long)effOpts,
                                                  ok ? 1 : 0, localErr ? (long)localErr.code : 0L);
                                    if (localErr) maliLogNSErrorChain(gMaliMediaProc, "AVAS_CATO", localErr);
                                }
                                return ok;
                            }));
                        avasMask |= 2u;
                    }
                    if (Method m = class_getInstanceMethod(avasCls, sel_registerName("setCategory:error:"))) {
                        using Fn = BOOL (*)(id, SEL, NSString *, NSError **);
                        static Fn orig = nullptr;
                        orig = reinterpret_cast<Fn>(method_getImplementation(m));
                        method_setImplementation(m, imp_implementationWithBlock(
                            ^BOOL(id selfObj, NSString *cat, NSError **errOut) {
                                NSString *effCat = cat;
                                if (isWebKitGpuAvas && cat && [cat isEqualToString:@"AVAudioSessionCategoryPlayAndRecord"]) {
                                    effCat = @"AVAudioSessionCategoryPlayback";
                                    maliKernelLog("[mali-avas:WebKit.GPU] PlayAndRecord -> Playback rewrite");
                                }
                                NSError *localErr = nil;
                                BOOL ok = orig(selfObj, sel_registerName("setCategory:error:"), effCat, &localErr);
                                if (errOut) *errOut = localErr;
                                if (!ok || sAvasLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                                    maliKernelLog("[mali-avas:%.14s] setCat cat=%.24s ok=%d err=%ld",
                                                  gMaliMediaProc, effCat ? effCat.UTF8String : "nil",
                                                  ok ? 1 : 0, localErr ? (long)localErr.code : 0L);
                                    if (localErr) maliLogNSErrorChain(gMaliMediaProc, "AVAS_CAT", localErr);
                                }
                                return ok;
                            }));
                        avasMask |= 4u;
                    }
                    if (Method m = class_getInstanceMethod(avasCls, sel_registerName("setActive:withOptions:error:"))) {
                        using Fn = BOOL (*)(id, SEL, BOOL, NSUInteger, NSError **);
                        static Fn orig = nullptr;
                        orig = reinterpret_cast<Fn>(method_getImplementation(m));
                        method_setImplementation(m, imp_implementationWithBlock(
                            ^BOOL(id selfObj, BOOL act, NSUInteger opts, NSError **errOut) {
                                NSError *localErr = nil;
                                BOOL ok = orig(selfObj, sel_registerName("setActive:withOptions:error:"), act, opts, &localErr);
                                if (errOut) *errOut = localErr;
                                if (!ok || sAvasLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                                    maliKernelLog("[mali-avas:%.14s] setActO act=%d opt=0x%lx ok=%d err=%ld",
                                                  gMaliMediaProc, act ? 1 : 0, (unsigned long)opts,
                                                  ok ? 1 : 0, localErr ? (long)localErr.code : 0L);
                                    if (localErr) maliLogNSErrorChain(gMaliMediaProc, "AVAS_ACTO", localErr);
                                }
                                return ok;
                            }));
                        avasMask |= 8u;
                    }
                    if (Method m = class_getInstanceMethod(avasCls, sel_registerName("setActive:error:"))) {
                        using Fn = BOOL (*)(id, SEL, BOOL, NSError **);
                        static Fn orig = nullptr;
                        orig = reinterpret_cast<Fn>(method_getImplementation(m));
                        method_setImplementation(m, imp_implementationWithBlock(
                            ^BOOL(id selfObj, BOOL act, NSError **errOut) {
                                NSError *localErr = nil;
                                BOOL ok = orig(selfObj, sel_registerName("setActive:error:"), act, &localErr);
                                if (errOut) *errOut = localErr;
                                if (!ok || sAvasLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                                    maliKernelLog("[mali-avas:%.14s] setAct act=%d ok=%d err=%ld",
                                                  gMaliMediaProc, act ? 1 : 0,
                                                  ok ? 1 : 0, localErr ? (long)localErr.code : 0L);
                                    if (localErr) maliLogNSErrorChain(gMaliMediaProc, "AVAS_ACT", localErr);
                                }
                                return ok;
                            }));
                        avasMask |= 16u;
                    }
                    NSNotificationCenter *ncA = [NSNotificationCenter defaultCenter];
                    [ncA addObserverForName:@"AVAudioSessionInterruptionNotification" object:nil queue:nil
                                 usingBlock:^(NSNotification *n) {
                        NSNumber *t = n.userInfo[@"AVAudioSessionInterruptionTypeKey"];
                        NSNumber *r = n.userInfo[@"AVAudioSessionInterruptionReasonKey"];
                        maliKernelLog("[mali-avas:%.14s] INTERRUPT type=%ld reason=%ld",
                                      gMaliMediaProc, t ? t.longValue : -1L, r ? r.longValue : -1L);
                    }];
                    [ncA addObserverForName:@"AVAudioSessionRouteChangeNotification" object:nil queue:nil
                                 usingBlock:^(NSNotification *n) {
                        NSNumber *r = n.userInfo[@"AVAudioSessionRouteChangeReasonKey"];
                        maliKernelLog("[mali-avas:%.14s] ROUTE_CHG reason=%ld",
                                      gMaliMediaProc, r ? r.longValue : -1L);
                        maliLogAVASState("route");
                    }];
                    [ncA addObserverForName:@"AVAudioSessionMediaServicesWereResetNotification" object:nil queue:nil
                                 usingBlock:^(NSNotification *) {
                        maliKernelLog("[mali-avas:%.14s] MEDIA_SERVICES_RESET!", gMaliMediaProc);
                    }];
                    maliKernelLog("[mali-avas:%.14s] hooks armed mask=0x%x", gMaliMediaProc, avasMask);
                }
                if (!isMediaDaemon) return;

                void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
                if (cm) {
                    gMaliCMSBGetFmt = reinterpret_cast<MaliCMSBGetFmtFn>(dlsym(cm, "CMSampleBufferGetFormatDescription"));
                    gMaliCMFmtGetSubType = reinterpret_cast<MaliCMFmtGetSubTypeFn>(dlsym(cm, "CMFormatDescriptionGetMediaSubType"));
                    gMaliCMTimebaseGetRate = reinterpret_cast<MaliCMTimebaseGetRateFn>(dlsym(cm, "CMTimebaseGetRate"));
                    gMaliCMTimebaseSetRate = reinterpret_cast<MaliCMTimebaseSetRateFn>(dlsym(cm, "CMTimebaseSetRate"));
                    gMaliCMTimebaseGetEffRate = reinterpret_cast<MaliCMTimebaseGetRateFn>(dlsym(cm, "CMTimebaseGetEffectiveRate"));
                    gMaliCMTimebaseGetTime = reinterpret_cast<MaliCMTimebaseGetTimeFn>(dlsym(cm, "CMTimebaseGetTime"));
                    gMaliCMTimebaseCopySrcClk = reinterpret_cast<MaliCMTimebaseCopySrcClkFn>(dlsym(cm, "CMTimebaseCopySourceClock"));
                    gMaliCMTimebaseCopyUltClk = reinterpret_cast<MaliCMTimebaseCopySrcClkFn>(dlsym(cm, "CMTimebaseCopyUltimateSourceClock"));
                    gMaliCMTimebaseGetMasterClk = reinterpret_cast<MaliCMTimebaseCopySrcClkFn>(dlsym(cm, "CMTimebaseGetMasterClock"));
                    gMaliCMClockGetTime = reinterpret_cast<MaliCMClockGetTimeFn>(dlsym(cm, "CMClockGetTime"));
                    gMaliCMAudioClockCreate = reinterpret_cast<MaliCMAudioClockCreateFn>(dlsym(cm, "CMAudioClockCreate"));
                }
                (void)dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
                void *ca = dlopen("/System/Library/Frameworks/CoreAudio.framework/CoreAudio", RTLD_LAZY);

                // Run 32j: Read-only verification of CoreAudio host clock + 13MHz fixups
                double hostClkHz = -1.0;
                uint64_t ht1sNs = 0;
                using HostClkFn = double (*)(void);
                using HtToNsFn = uint64_t (*)(uint64_t);
                auto getHostClk = reinterpret_cast<HostClkFn>(dlsym(ca ? ca : RTLD_DEFAULT, "AudioGetHostClockFrequency"));
                auto htToNs = reinterpret_cast<HtToNsFn>(dlsym(ca ? ca : RTLD_DEFAULT, "AudioConvertHostTimeToNanos"));
                if (getHostClk) hostClkHz = getHostClk();
                if (htToNs) ht1sNs = htToNs(13000000ULL);
                int32_t cmClkRc = -999;
                double cmC0 = -999.0, cmC1 = -999.0;
                if (gMaliCMAudioClockCreate) {
                    const void *aclk = nullptr;
                    cmClkRc = gMaliCMAudioClockCreate(kCFAllocatorDefault, &aclk);
                    if (cmClkRc == 0 && aclk) {
                        cmC0 = maliClockSec(aclk);
                        usleep(150000);
                        cmC1 = maliClockSec(aclk);
                        CFRelease((CFTypeRef)aclk);
                    }
                }
                maliKernelLog("[mali-aud:%.16s] hz=%.0f 1s=%lluns cmClk=%d(%.3f->%.3f)",
                              gMaliMediaProc, hostClkHz, (unsigned long long)ht1sNs, cmClkRc, cmC0, cmC1);

                void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
                int hwAvc = -1, hwHevc = -1, hwAv1 = -1;
                long decCnt = -1;
                char decTypes[112] = {};
                if (vt) {
                    using IsHwFn = Boolean (*)(uint32_t);
                    using CopyListFn = int32_t (*)(CFDictionaryRef, CFArrayRef *);
                    auto isHw = reinterpret_cast<IsHwFn>(dlsym(vt, "VTIsHardwareDecodeSupported"));
                    auto copyList = reinterpret_cast<CopyListFn>(dlsym(vt, "VTCopyVideoDecoderList"));
                    if (isHw) {
                        hwAvc = isHw(0x61766331u) ? 1 : 0;
                        hwHevc = isHw(0x68766331u) ? 1 : 0;
                        hwAv1 = isHw(0x61763031u) ? 1 : 0;
                    }
                    if (copyList) {
                        CFArrayRef arr = nullptr;
                        if (copyList(nullptr, &arr) == 0 && arr) {
                            decCnt = (long)CFArrayGetCount(arr);
                            size_t pos = 0;
                            for (CFIndex i = 0; i < CFArrayGetCount(arr) && pos + 8 < sizeof(decTypes); ++i) {
                                NSDictionary *d = (__bridge NSDictionary *)CFArrayGetValueAtIndex(arr, i);
                                NSNumber *ct = [d isKindOfClass:[NSDictionary class]] ? d[@"CodecType"] : nil;
                                if ([ct isKindOfClass:[NSNumber class]]) {
                                    char fcc[5];
                                    maliFourCCStr(ct.unsignedIntValue, fcc);
                                    int w = snprintf(decTypes + pos, sizeof(decTypes) - pos, "%s%s",
                                                     pos ? "," : "", fcc);
                                    if (w > 0) pos += (size_t)w;
                                }
                            }
                            CFRelease(arr);
                        }
                    }
                }
                maliKernelLog("[mali-vt:%.18s] hw(avc1=%d,hvc1=%d,av01=%d) dec=%ld [%.92s]",
                              procCopy.c_str(), hwAvc, hwHevc, hwAv1, decCnt, decTypes);

                NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
                [nc addObserverForName:@"AVPlayerItemFailedToPlayToEndTimeNotification"
                                object:nil queue:nil usingBlock:^(NSNotification *n) {
                    NSError *err = n.userInfo[@"AVPlayerItemFailedToPlayToEndTimeErrorKey"];
                    maliLogNSErrorChain(gMaliMediaProc, "FAIL_END", err);
                }];
                [nc addObserverForName:@"AVPlayerItemPlaybackStalledNotification"
                                object:nil queue:nil usingBlock:^(NSNotification *n) {
                    id item = n.object;
                    NSError *err = (item && [item respondsToSelector:@selector(error)])
                        ? ((NSError *(*)(id, SEL))objc_msgSend)(item, @selector(error)) : nil;
                    maliKernelLog("[mali-media:%.16s] STALLED hasErr=%d", gMaliMediaProc, err ? 1 : 0);
                    if (err) maliLogNSErrorChain(gMaliMediaProc, "STALLED", err);
                }];
                [nc addObserverForName:@"AVPlayerItemNewErrorLogEntryNotification"
                                object:nil queue:nil usingBlock:^(NSNotification *n) {
                    id item = n.object;
                    if (item && [item respondsToSelector:@selector(errorLog)]) {
                        id elog = ((id (*)(id, SEL))objc_msgSend)(item, @selector(errorLog));
                        NSArray *evts = (elog && [elog respondsToSelector:@selector(events)])
                            ? ((NSArray *(*)(id, SEL))objc_msgSend)(elog, @selector(events)) : nil;
                        id last = evts.lastObject;
                        if (last) {
                            NSString *dom = [last valueForKey:@"errorDomain"];
                            NSNumber *sc = [last valueForKey:@"errorStatusCode"];
                            NSString *cmt = [last valueForKey:@"errorComment"];
                            maliKernelLog("[mali-media:%.16s] ERRLOG dom=%.32s code=%ld cmt=%.48s",
                                          gMaliMediaProc,
                                          [dom isKindOfClass:[NSString class]] ? dom.UTF8String : "?",
                                          [sc isKindOfClass:[NSNumber class]] ? sc.longValue : 0L,
                                          [cmt isKindOfClass:[NSString class]] ? cmt.UTF8String : "");
                        }
                    }
                }];
                [nc addObserverForName:@"AVSampleBufferDisplayLayerFailedToDecodeNotification"
                                object:nil queue:nil usingBlock:^(NSNotification *n) {
                    NSError *err = n.userInfo[@"AVSampleBufferDisplayLayerFailedToDecodeNotificationErrorKey"];
                    maliLogNSErrorChain(gMaliMediaProc, "SBDL_DEC", err);
                }];
                [nc addObserverForName:@"AVSampleBufferVideoRendererDidFailToDecodeNotification"
                                object:nil queue:nil usingBlock:^(NSNotification *n) {
                    NSError *err = n.userInfo[@"AVSampleBufferVideoRendererDidFailToDecodeNotificationErrorKey"];
                    maliLogNSErrorChain(gMaliMediaProc, "SBVR_DEC", err);
                }];
                [nc addObserverForName:@"AVSampleBufferAudioRendererWasFlushedAutomaticallyNotification"
                                object:nil queue:nil usingBlock:^(NSNotification *n) {
                    maliKernelLog("[mali-media:%.16s] SBAR_FLUSHED obj=%.32s",
                                  gMaliMediaProc, n.object ? object_getClassName(n.object) : "nil");
                }];

                // Hook AVPlayer setRate:
                uint32_t hookMask = 0;
                Class avPlayerCls = objc_getClass("AVPlayer");
                if (avPlayerCls) {
                    SEL sel = @selector(setRate:);
                    Method m = class_getInstanceMethod(avPlayerCls, sel);
                    if (m) {
                        using Fn = void (*)(id, SEL, float);
                        static Fn origSetRate = nullptr;
                        origSetRate = reinterpret_cast<Fn>(method_getImplementation(m));
                        static std::atomic<uint32_t> sRateLogs{0};
                        static std::atomic<uint32_t> sCheckScheduled{0};
                        IMP repl = imp_implementationWithBlock(^(id selfObj, float rate) {
                            origSetRate(selfObj, sel, rate);
                            if (rate > 0.0f) {
                                uint32_t n = sRateLogs.fetch_add(1, std::memory_order_relaxed) + 1;
                                if (n <= 20) {
                                    long tcs = [selfObj respondsToSelector:@selector(timeControlStatus)]
                                        ? ((NSInteger (*)(id, SEL))objc_msgSend)(selfObj, @selector(timeControlStatus)) : -1;
                                    NSString *wait = [selfObj respondsToSelector:@selector(reasonForWaitingToPlay)]
                                        ? ((NSString *(*)(id, SEL))objc_msgSend)(selfObj, @selector(reasonForWaitingToPlay)) : nil;
                                    id item = [selfObj respondsToSelector:@selector(currentItem)]
                                        ? ((id (*)(id, SEL))objc_msgSend)(selfObj, @selector(currentItem)) : nil;
                                    long ist = (item && [item respondsToSelector:@selector(status)])
                                        ? ((NSInteger (*)(id, SEL))objc_msgSend)(item, @selector(status)) : -1;
                                    maliKernelLog("[mali-media:%.16s] AVP setRate=%.1f #%u tcs=%ld ist=%ld wait=%.36s",
                                                  gMaliMediaProc, rate, n, tcs, ist,
                                                  wait ? wait.UTF8String : "none");
                                    if (sCheckScheduled.fetch_add(1, std::memory_order_relaxed) < 10) {
                                        __weak id weakP = selfObj;
                                        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)),
                                                       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                                            @autoreleasepool {
                                                id p = weakP;
                                                if (!p) return;
                                                long tcs2 = [p respondsToSelector:@selector(timeControlStatus)]
                                                    ? ((NSInteger (*)(id, SEL))objc_msgSend)(p, @selector(timeControlStatus)) : -1;
                                                NSString *wait2 = [p respondsToSelector:@selector(reasonForWaitingToPlay)]
                                                    ? ((NSString *(*)(id, SEL))objc_msgSend)(p, @selector(reasonForWaitingToPlay)) : nil;
                                                id it2 = [p respondsToSelector:@selector(currentItem)]
                                                    ? ((id (*)(id, SEL))objc_msgSend)(p, @selector(currentItem)) : nil;
                                                long ist2 = (it2 && [it2 respondsToSelector:@selector(status)])
                                                    ? ((NSInteger (*)(id, SEL))objc_msgSend)(it2, @selector(status)) : -1;
                                                NSError *ierr = (it2 && [it2 respondsToSelector:@selector(error)])
                                                    ? ((NSError *(*)(id, SEL))objc_msgSend)(it2, @selector(error)) : nil;
                                                NSError *perr = [p respondsToSelector:@selector(error)]
                                                    ? ((NSError *(*)(id, SEL))objc_msgSend)(p, @selector(error)) : nil;
                                                float prate = [p respondsToSelector:@selector(rate)]
                                                    ? ((float (*)(id, SEL))objc_msgSend)(p, @selector(rate)) : -1.0f;
                                                float pvol = [p respondsToSelector:@selector(volume)]
                                                    ? ((float (*)(id, SEL))objc_msgSend)(p, @selector(volume)) : -1.0f;
                                                BOOL pmut = [p respondsToSelector:@selector(isMuted)]
                                                    ? ((BOOL (*)(id, SEL))objc_msgSend)(p, @selector(isMuted)) : NO;
                                                maliKernelLog("[mali-media:%.16s] AVP+3s tcs=%ld r=%.1f v=%.2f m=%d ist=%ld wait=%.28s e=%d/%d",
                                                              gMaliMediaProc, tcs2, prate, pvol, pmut ? 1 : 0, ist2,
                                                              wait2 ? wait2.UTF8String : "none",
                                                              ierr ? 1 : 0, perr ? 1 : 0);
                                                if (it2 && [it2 respondsToSelector:@selector(timebase)]) {
                                                    const void *itb = ((const void *(*)(id, SEL))objc_msgSend)(it2, @selector(timebase));
                                                    maliLogTimebase("AVP_TB", itb);
                                                }
                                                maliLogAVASState("avp+3s");
                                                if ([p respondsToSelector:@selector(sourceClock)]) {
                                                    const void *sc = ((const void *(*)(id, SEL))objc_msgSend)(p, @selector(sourceClock));
                                                    double c0 = maliClockSec(sc);
                                                    usleep(200000);
                                                    double c1 = maliClockSec(sc);
                                                    maliKernelLog("[mali-media:%.16s] AVP_SCLK ptr=%p %.3f->%.3f",
                                                                  gMaliMediaProc, sc, c0, c1);
                                                }
                                                if (ierr) maliLogNSErrorChain(gMaliMediaProc, "AVP_IERR", ierr);
                                                if (perr) maliLogNSErrorChain(gMaliMediaProc, "AVP_PERR", perr);
                                            }
                                        });
                                    }
                                }
                            }
                        });
                        method_setImplementation(m, repl);
                        hookMask |= 1u;
                    }
                    if (Method mm = class_getInstanceMethod(avPlayerCls, sel_registerName("setMuted:"))) {
                        using FnM = void (*)(id, SEL, BOOL);
                        static FnM origMuted = nullptr;
                        origMuted = reinterpret_cast<FnM>(method_getImplementation(mm));
                        static std::atomic<uint32_t> sMuteLogs{0};
                        method_setImplementation(mm, imp_implementationWithBlock(^(id selfObj, BOOL muted) {
                            origMuted(selfObj, sel_registerName("setMuted:"), muted);
                            uint32_t n = sMuteLogs.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (n <= 16) {
                                float vol = [selfObj respondsToSelector:@selector(volume)]
                                    ? ((float (*)(id, SEL))objc_msgSend)(selfObj, @selector(volume)) : -1.0f;
                                float pr = [selfObj respondsToSelector:@selector(rate)]
                                    ? ((float (*)(id, SEL))objc_msgSend)(selfObj, @selector(rate)) : -1.0f;
                                maliKernelLog("[mali-media:%.16s] AVP setMuted=%d #%u r=%.1f v=%.2f",
                                              gMaliMediaProc, muted ? 1 : 0, n, pr, vol);
                                if (!muted) {
                                    __weak id weakP = selfObj;
                                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)),
                                                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                                        @autoreleasepool {
                                            id p = weakP;
                                            if (!p) return;
                                            long tcs2 = [p respondsToSelector:@selector(timeControlStatus)]
                                                ? ((NSInteger (*)(id, SEL))objc_msgSend)(p, @selector(timeControlStatus)) : -1;
                                            NSString *wait2 = [p respondsToSelector:@selector(reasonForWaitingToPlay)]
                                                ? ((NSString *(*)(id, SEL))objc_msgSend)(p, @selector(reasonForWaitingToPlay)) : nil;
                                            id it2 = [p respondsToSelector:@selector(currentItem)]
                                                ? ((id (*)(id, SEL))objc_msgSend)(p, @selector(currentItem)) : nil;
                                            long ist2 = (it2 && [it2 respondsToSelector:@selector(status)])
                                                ? ((NSInteger (*)(id, SEL))objc_msgSend)(it2, @selector(status)) : -1;
                                            float prate = [p respondsToSelector:@selector(rate)]
                                                ? ((float (*)(id, SEL))objc_msgSend)(p, @selector(rate)) : -1.0f;
                                            float pvol = [p respondsToSelector:@selector(volume)]
                                                ? ((float (*)(id, SEL))objc_msgSend)(p, @selector(volume)) : -1.0f;
                                            BOOL pmut = [p respondsToSelector:@selector(isMuted)]
                                                ? ((BOOL (*)(id, SEL))objc_msgSend)(p, @selector(isMuted)) : NO;
                                            NSError *ierr = (it2 && [it2 respondsToSelector:@selector(error)])
                                                ? ((NSError *(*)(id, SEL))objc_msgSend)(it2, @selector(error)) : nil;
                                            NSError *perr = [p respondsToSelector:@selector(error)]
                                                ? ((NSError *(*)(id, SEL))objc_msgSend)(p, @selector(error)) : nil;
                                            maliKernelLog("[mali-media:%.16s] AVP_UNM+2s tcs=%ld r=%.1f v=%.2f m=%d ist=%ld wait=%.28s e=%d/%d",
                                                          gMaliMediaProc, tcs2, prate, pvol, pmut ? 1 : 0, ist2,
                                                          wait2 ? wait2.UTF8String : "none",
                                                          ierr ? 1 : 0, perr ? 1 : 0);
                                            if (it2 && [it2 respondsToSelector:@selector(timebase)]) {
                                                const void *itb = ((const void *(*)(id, SEL))objc_msgSend)(it2, @selector(timebase));
                                                maliLogTimebase("AVP_UNM_TB", itb);
                                            }
                                            maliLogAVASState("avp_unm");
                                            if (ierr) maliLogNSErrorChain(gMaliMediaProc, "AVP_UNM_IE", ierr);
                                            if (perr) maliLogNSErrorChain(gMaliMediaProc, "AVP_UNM_PE", perr);
                                        }
                                    });
                                }
                            }
                        }));
                        hookMask |= (1u << 6);
                    }
                    if (Method mv = class_getInstanceMethod(avPlayerCls, sel_registerName("setVolume:"))) {
                        using FnV = void (*)(id, SEL, float);
                        static FnV origVol = nullptr;
                        origVol = reinterpret_cast<FnV>(method_getImplementation(mv));
                        static std::atomic<uint32_t> sVolLogs{0};
                        method_setImplementation(mv, imp_implementationWithBlock(^(id selfObj, float vol) {
                            origVol(selfObj, sel_registerName("setVolume:"), vol);
                            uint32_t n = sVolLogs.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (n <= 12) {
                                maliKernelLog("[mali-media:%.16s] AVP setVol=%.2f #%u", gMaliMediaProc, vol, n);
                            }
                        }));
                        hookMask |= (1u << 7);
                    }
                }
                if (Class sbarCls = objc_getClass("AVSampleBufferAudioRenderer")) {
                    static std::atomic<uint32_t> sSbarCtlLogs{0};
                    if (Method m = class_getInstanceMethod(sbarCls, sel_registerName("setMuted:"))) {
                        using Fn = void (*)(id, SEL, BOOL);
                        static Fn orig = nullptr;
                        orig = reinterpret_cast<Fn>(method_getImplementation(m));
                        method_setImplementation(m, imp_implementationWithBlock(^(id selfObj, BOOL muted) {
                            orig(selfObj, sel_registerName("setMuted:"), muted);
                            if (sSbarCtlLogs.fetch_add(1, std::memory_order_relaxed) < 20) {
                                maliKernelLog("[mali-media:%.16s] SBAR setMuted=%d", gMaliMediaProc, muted ? 1 : 0);
                            }
                        }));
                        hookMask |= (1u << 8);
                    }
                    if (Method m = class_getInstanceMethod(sbarCls, sel_registerName("flush"))) {
                        using Fn = void (*)(id, SEL);
                        static Fn orig = nullptr;
                        orig = reinterpret_cast<Fn>(method_getImplementation(m));
                        method_setImplementation(m, imp_implementationWithBlock(^(id selfObj) {
                            orig(selfObj, sel_registerName("flush"));
                            if (sSbarCtlLogs.fetch_add(1, std::memory_order_relaxed) < 20) {
                                maliKernelLog("[mali-media:%.16s] SBAR flush", gMaliMediaProc);
                            }
                        }));
                        hookMask |= (1u << 9);
                    }
                }

                // Hook enqueueSampleBuffer: on AVSampleBufferDisplayLayer, AVSampleBufferVideoRenderer, AVSampleBufferAudioRenderer
                const char *enqClasses[3] = {
                    "AVSampleBufferDisplayLayer",
                    "AVSampleBufferVideoRenderer",
                    "AVSampleBufferAudioRenderer",
                };
                const char *enqTags[3] = {"SBDL", "SBVR", "SBAR"};
                using EnqFn = void (*)(id, SEL, const void *);
                static EnqFn origEnq[3] = {nullptr, nullptr, nullptr};
                static std::atomic<uint32_t> enqCnt[3] = {0, 0, 0};
                static std::atomic<uint32_t> enqFailCnt[3] = {0, 0, 0};
                for (int idx = 0; idx < 3; ++idx) {
                    Class c = objc_getClass(enqClasses[idx]);
                    if (!c) continue;
                    SEL sel = @selector(enqueueSampleBuffer:);
                    Method m = class_getInstanceMethod(c, sel);
                    if (!m) continue;
                    origEnq[idx] = reinterpret_cast<EnqFn>(method_getImplementation(m));
                    const char *tag = enqTags[idx];
                    IMP repl = imp_implementationWithBlock(^(id selfObj, const void *sbuf) {
                        origEnq[idx](selfObj, sel, sbuf);
                        uint32_t n = enqCnt[idx].fetch_add(1, std::memory_order_relaxed) + 1;
                        long st = [selfObj respondsToSelector:@selector(status)]
                            ? ((NSInteger (*)(id, SEL))objc_msgSend)(selfObj, @selector(status)) : -1;
                        if (n <= 8 || (st == 2 && enqFailCnt[idx].fetch_add(1, std::memory_order_relaxed) < 5)) {
                            char fcc[5];
                            maliFourCCStr(maliSampleBufFourCC(sbuf), fcc);
                            BOOL rdy = [selfObj respondsToSelector:@selector(isReadyForMoreMediaData)]
                                ? ((BOOL (*)(id, SEL))objc_msgSend)(selfObj, @selector(isReadyForMoreMediaData)) : NO;
                            NSError *err = [selfObj respondsToSelector:@selector(error)]
                                ? ((NSError *(*)(id, SEL))objc_msgSend)(selfObj, @selector(error)) : nil;
                            maliKernelLog("[mali-media:%.16s] %s enq #%u fcc=%s st=%ld rdy=%d err=%d",
                                          gMaliMediaProc, tag, n, fcc, st, rdy ? 1 : 0, err ? 1 : 0);
                            if (err) maliLogNSErrorChain(gMaliMediaProc, tag, err);
                        }
                    });
                    method_setImplementation(m, repl);
                    hookMask |= (1u << (idx + 1));
                }

                // Hook AVSampleBufferRenderSynchronizer setRate:, setRate:time:, and setRate:time:atHostTime:
                Class syncCls = objc_getClass("AVSampleBufferRenderSynchronizer");
                if (syncCls) {
                    using Fn1 = void (*)(id, SEL, float);
                    using Fn2 = void (*)(id, SEL, float, MaliCMTime);
                    using Fn3 = void (*)(id, SEL, float, MaliCMTime, MaliCMTime);
                    static Fn1 origSync1 = nullptr;
                    static Fn2 origSync2 = nullptr;
                    static Fn3 origSync3 = nullptr;
                    static std::atomic<uint32_t> sSyncLogs{0};
                    static std::atomic<uint32_t> sSyncChecks{0};
                    static std::atomic<uint32_t> sUnstallLogs{0};
                    const bool isWebKitGpu = (strstr(gMaliMediaProc, "WebKit.GPU") != nullptr);
                    auto scheduleUnstall = ^(id syncObj, int64_t delayMs) {
                        if (!isWebKitGpu) return;
                        __weak id weakS = syncObj;
                        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayMs * NSEC_PER_MSEC),
                                       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                            @autoreleasepool {
                                id s = weakS;
                                if (!s) return;
                                float sr = [s respondsToSelector:@selector(rate)]
                                    ? ((float (*)(id, SEL))objc_msgSend)(s, @selector(rate)) : 0.0f;
                                if (sr <= 0.0f) return;
                                const void *tb2 = [s respondsToSelector:@selector(timebase)]
                                    ? ((const void *(*)(id, SEL))objc_msgSend)(s, @selector(timebase)) : nullptr;
                                double rtb0 = (tb2 && gMaliCMTimebaseGetRate) ? gMaliCMTimebaseGetRate(tb2) : -1.0;
                                if (rtb0 > 0.01) return; /* Already advancing cleanly! */
                                NSArray *r2 = [s respondsToSelector:@selector(renderers)]
                                    ? ((NSArray *(*)(id, SEL))objc_msgSend)(s, @selector(renderers)) : nil;
                                if (!r2 || r2.count == 0) return;
                                bool anyRendering = false;
                                bool anyFailed = false;
                                for (id r in r2) {
                                    long st = [r respondsToSelector:@selector(status)]
                                        ? ((NSInteger (*)(id, SEL))objc_msgSend)(r, @selector(status)) : -1;
                                    NSError *e = [r respondsToSelector:@selector(error)]
                                        ? ((NSError *(*)(id, SEL))objc_msgSend)(r, @selector(error)) : nil;
                                    if (st == 2 || e != nil) { anyFailed = true; break; }
                                    if (st == 1) anyRendering = true;
                                }
                                if (anyFailed || !anyRendering) return;
                                BOOL del = [s respondsToSelector:@selector(delaysRateChangeUntilHasSufficientMediaData)]
                                    ? ((BOOL (*)(id, SEL))objc_msgSend)(s, @selector(delaysRateChangeUntilHasSufficientMediaData)) : NO;
                                if (del && [s respondsToSelector:@selector(setDelaysRateChangeUntilHasSufficientMediaData:)]) {
                                    ((void (*)(id, SEL, BOOL))objc_msgSend)(s, @selector(setDelaysRateChangeUntilHasSufficientMediaData:), NO);
                                }
                                double rtb1 = (tb2 && gMaliCMTimebaseGetRate) ? gMaliCMTimebaseGetRate(tb2) : -1.0;
                                double rtb2 = rtb1;
                                if (rtb1 <= 0.01 && origSync1) {
                                    origSync1(s, @selector(setRate:), sr);
                                    rtb2 = (tb2 && gMaliCMTimebaseGetRate) ? gMaliCMTimebaseGetRate(tb2) : -1.0;
                                }
                                double rtb3 = rtb2;
                                int32_t tbRc = 0;
                                if (rtb2 <= 0.01 && tb2 && gMaliCMTimebaseSetRate) {
                                    tbRc = gMaliCMTimebaseSetRate(tb2, (double)sr);
                                    rtb3 = gMaliCMTimebaseGetRate ? gMaliCMTimebaseGetRate(tb2) : -1.0;
                                }
                                if (sUnstallLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
                                    maliKernelLog("[mali-media:%.16s] SYNC_UNSTALL(%lldms) del=%d->0 sr=%.1f tb=%.2f->%.2f/%.2f/%.2f(rc=%d) nR=%lu",
                                                  gMaliMediaProc, (long long)delayMs, del ? 1 : 0, sr,
                                                  rtb0, rtb1, rtb2, rtb3, tbRc, (unsigned long)r2.count);
                                }
                            }
                        });
                    };
                    auto logSync = ^(id selfObj, const char *which, float rate) {
                        if (rate > 0.0f && isWebKitGpu) {
                            scheduleUnstall(selfObj, 450);
                            scheduleUnstall(selfObj, 1400);
                        }
                        uint32_t n = sSyncLogs.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (n > 32 && rate <= 0.0f) return;
                        if (n > 64) return;
                        NSArray *rends = [selfObj respondsToSelector:@selector(renderers)]
                            ? ((NSArray *(*)(id, SEL))objc_msgSend)(selfObj, @selector(renderers)) : nil;
                        const void *tb = [selfObj respondsToSelector:@selector(timebase)]
                            ? ((const void *(*)(id, SEL))objc_msgSend)(selfObj, @selector(timebase)) : nullptr;
                        double tbRate = (tb && gMaliCMTimebaseGetRate) ? gMaliCMTimebaseGetRate(tb) : -1.0;
                        maliKernelLog("[mali-media:%.16s] SYNC %s=%.1f #%u nR=%lu tbRate=%.2f",
                                      gMaliMediaProc, which, rate, n, (unsigned long)rends.count, tbRate);
                        for (id r in rends) maliLogRendererState("SYNC_R", r);
                        if (rate > 0.0f && sSyncChecks.fetch_add(1, std::memory_order_relaxed) < 10) {
                            __weak id weakS = selfObj;
                            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)),
                                           dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                                @autoreleasepool {
                                    id s = weakS;
                                    if (!s) return;
                                    NSArray *r2 = [s respondsToSelector:@selector(renderers)]
                                        ? ((NSArray *(*)(id, SEL))objc_msgSend)(s, @selector(renderers)) : nil;
                                    const void *tb2 = [s respondsToSelector:@selector(timebase)]
                                        ? ((const void *(*)(id, SEL))objc_msgSend)(s, @selector(timebase)) : nullptr;
                                    double rtb = (tb2 && gMaliCMTimebaseGetRate) ? gMaliCMTimebaseGetRate(tb2) : -1.0;
                                    double tsec = -1.0;
                                    if (tb2 && gMaliCMTimebaseGetTime) {
                                        MaliCMTime t = gMaliCMTimebaseGetTime(tb2);
                                        if (t.timescale > 0) tsec = (double)t.value / (double)t.timescale;
                                    }
                                    BOOL del = [s respondsToSelector:@selector(delaysRateChangeUntilHasSufficientMediaData)]
                                        ? ((BOOL (*)(id, SEL))objc_msgSend)(s, @selector(delaysRateChangeUntilHasSufficientMediaData)) : NO;
                                    float sr = [s respondsToSelector:@selector(rate)]
                                        ? ((float (*)(id, SEL))objc_msgSend)(s, @selector(rate)) : -1.0f;
                                    maliKernelLog("[mali-media:%.16s] SYNC+3s nR=%lu sr=%.1f del=%d tbRate=%.2f t=%.2fs",
                                                  gMaliMediaProc, (unsigned long)r2.count, sr, del ? 1 : 0, rtb, tsec);
                                    maliLogTimebase("SYNC_TB", tb2);
                                    maliLogAVASState("sync+3s");
                                    for (id r in r2) maliLogRendererState("SYNC+3_R", r);
                                }
                            });
                        }
                    };
                    SEL sel1 = @selector(setRate:);
                    Method m1 = class_getInstanceMethod(syncCls, sel1);
                    if (m1) {
                        origSync1 = reinterpret_cast<Fn1>(method_getImplementation(m1));
                        method_setImplementation(m1, imp_implementationWithBlock(^(id selfObj, float rate) {
                            origSync1(selfObj, sel1, rate);
                            logSync(selfObj, "setRate", rate);
                        }));
                        hookMask |= (1u << 4);
                    }
                    SEL sel2 = @selector(setRate:time:);
                    Method m2 = class_getInstanceMethod(syncCls, sel2);
                    if (m2) {
                        origSync2 = reinterpret_cast<Fn2>(method_getImplementation(m2));
                        method_setImplementation(m2, imp_implementationWithBlock(^(id selfObj, float rate, MaliCMTime tm) {
                            origSync2(selfObj, sel2, rate, tm);
                            logSync(selfObj, "setRateT", rate);
                        }));
                        hookMask |= (1u << 5);
                    }
                    SEL sel3 = sel_registerName("setRate:time:atHostTime:");
                    Method m3 = class_getInstanceMethod(syncCls, sel3);
                    if (m3) {
                        origSync3 = reinterpret_cast<Fn3>(method_getImplementation(m3));
                        method_setImplementation(m3, imp_implementationWithBlock(^(id selfObj, float rate, MaliCMTime tm, MaliCMTime hostTm) {
                            origSync3(selfObj, sel3, rate, tm, hostTm);
                            logSync(selfObj, "setRateTH", rate);
                        }));
                        hookMask |= (1u << 10);
                    }
                }
                maliKernelLog("[mali-media:%.16s] diag hooks armed mask=0x%x", gMaliMediaProc, hookMask);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1200 * NSEC_PER_MSEC)),
                               dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                    maliRunAudioSelfTestOnce(gMaliMediaProc);
                });
            } @catch (NSException *ex) {
                maliKernelLog("[mali-vt:%.18s] exc=%.64s", procCopy.c_str(), ex.description.UTF8String);
            }
        }
    });
}

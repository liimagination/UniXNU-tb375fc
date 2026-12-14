#define NATIVE_GPU_TRACE_OPTIONAL
#include "NativeGpuTrace.h"
#include "NativeLegacyRequest.h"
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the unchanged original generic framebuffer implementation. Unknown
// backend leaves stop; this class is not yet a published system display.
#include "OriginalLegacyFramebufferABI.h"
#include "NativeGOPWire.h"
#include "NativeHalfCodes.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#endif
extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);
extern "C" void native_legacy_registration_observed(IOService *);
extern "C" void native_legacy_swap_stage(unsigned);
extern "C" void native_legacy_client_enter(task_t,uint32_t);
extern "C" void native_legacy_client_observed(IOReturn,IOUserClient *);
extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy);
extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);
extern "C" void native_legacy_swap_validation_observed(bool,unsigned,const void *,const void *);
// The surface of a rejected swap, as the validator read it: width, height, format, planes, stride, allocation, descriptor length.
extern "C" void native_legacy_surface_rejected(uint64_t,uint64_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);
extern "C" bool native_legacy_prepare_scanout(void);
extern "C" void native_legacy_transfer_observed(IOReturn,const void *,uint64_t);
extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);
extern "C" void native_legacy_retirement_observed(IOService *);
// GPU hand-off (boot-arg fb-gpu=1): the frame is offered to the privileged GPU client instead of being copied; the swap retires when the
// client reports the GPU copy done (native_legacy_gpu_complete). A refused offer or a failed copy uses the CPU copy below and is counted.
// format: NGP_BGRX8888, or for a half-float surface NGP_RGBA16F_LINEAR / NGP_RGBA16F_ENCODED (the client converts it on the GPU).
extern "C" bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
// The compositor's swapped surfaces, for a display that fetches them itself: [0] distinct surfaces seen, [1] swaps checked; for the first four, at
// [2 + 3 * k]: allocation bytes, physical segments, largest segment (KiB). The pages are wired for the count and released.
extern "C" {volatile uint32_t native_legacy_surfaces[14];}
// Direct scanout (dpu-scanout=2): the display's two pipes fetch the compositor's surface through the display bank's window
// (NativeUfs native_ufs_dpu_map). [0] flips, [1] surfaces mapped, [2] map failures, [3] latches that took over 50 ms, [4] longest latch (us),
// [5] latch total (us, for the mean), [6] surfaces let go, [7] swaps that fell back to the copy, [8] flips back to the boot memory,
// [9] swaps held back until the GPU had written the frame (the compositor submits the swap when the command buffer is scheduled), [10] total
// and [11] longest wait (us), [12] waits that reached 250 ms, [13] waits of 8 ms or more (longer than a refresh at 120 Hz: the frame missed a flip).
extern "C" {volatile uint32_t native_legacy_direct[14];}
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) __attribute__((weak_import));
extern "C" bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *) __attribute__((weak_import));
// The swap lifecycle: native_legacy_ring holds the newest native_legacy_ring_cap events (allocated at start: a static array of this size no longer fits the kernel's data segment), {[0] microseconds since boot (64 bit), [1] event << 56 | slot + 1 << 48 |
// swaps validated and not retired << 40 | GPU fences outstanding << 24 | the request's tag (24 bits)}. Events: 1 swap validated, 2 fence wait
// begun, 3 fence passed, 4 flipped to a slot, 5 latched, 6 retired, 7 offered to the GPU copy, 8 blank frame. native_legacy_snap is the 64
// events before the first swap whose validation to flip took over 100 ms (native_legacy_snap_count 1 once taken). native_legacy_swapstat:
// [0] swaps validated, [1] kicks, [2] kicks refused for a swap in flight (transferred), [3] refused while the display is not ready, [4] with no
// validated head, [5] direct flips refused for a latch in flight, [6] fence waits begun, [7] swaps that took the copy path, [8] blank frames,
// [9] flips, [10] latches, [11] retires, [12] validation to flip over 100 ms, [13] the longest (us), [14] their total (us), [15] most swaps
// validated and not yet retired.
extern "C" {volatile uint64_t native_legacy_center_half[2];}
extern "C" {volatile uint64_t (*native_legacy_ring)[2]=nullptr;volatile uint32_t native_legacy_ring_cap=0;volatile uint32_t native_legacy_ring_count;volatile uint64_t native_legacy_snap[64][2];volatile uint32_t native_legacy_snap_count;volatile uint32_t native_legacy_swapstat[16];}
// What the compositor presents and where each frame goes: swaps accepted with [0] plain 'BGRA', [1] one-plane compressed '&BGA', [2] half-float
// 'RGhA'; [3] swaps refused for the surface's format and [4] that format (the last one); frames [5] the display pipes fetch themselves (8-bit
// only), handed to the GPU client as [6] 8-bit and [7] half float, converted by the CPU as [8] 8-bit and [9] half float. A render server
// that takes the device for a virtual machine draws half float (QuartzCore's IOMFBDisplay::framebuffer_pixel_format), which the display pipes
// cannot fetch: every such frame costs one more full-screen pass.
extern "C" {volatile uint32_t native_legacy_formats[10];}
static inline void countFormat(unsigned index) {native_legacy_formats[index]=native_legacy_formats[index]+1;}
extern "C" uint32_t native_ufs_dpu_map(unsigned slot,const uint64_t *pages,unsigned count) __attribute__((weak_import));
extern "C" volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
static void noteSurface(OSObject *surface,IOMemoryDescriptor *memory)
{
    static OSObject *seen[4];
    native_legacy_surfaces[1]=native_legacy_surfaces[1]+1;
    for(OSObject *known:seen)if(known==surface)return;
    const unsigned k=native_legacy_surfaces[0];
    native_legacy_surfaces[0]=k+1;
    if(k>=4)return;
    seen[k]=surface;
    if(memory->prepare()!=kIOReturnSuccess)return;
    uint32_t segments=0;uint64_t largest=0;
    for(IOByteCount offset=0,length=0;offset<memory->getLength() && segments<100000;offset+=length,++segments) {
        if(!memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone) || !length)break;
        if(length>largest)largest=length;
    }
    memory->complete();
    native_legacy_surfaces[2+3*k]=uint32_t(memory->getLength());native_legacy_surfaces[3+3*k]=segments;native_legacy_surfaces[4+3*k]=uint32_t(largest>>10);
}
extern "C" void native_legacy_gpu_fallback_observed(int status);
// Swaps retired when the GPU client took the frame (before its copy finished), and copies that then failed after such a retirement.
extern "C" {volatile uint64_t native_legacy_early_retires,native_legacy_early_failures;}
// Swaps the family gave up on after waiting 5 s for them (cancelSwapsAfterTimeout).
extern "C" {volatile uint64_t native_legacy_swap_timeouts;}
// Display refresh tick (boot-arg vsync=<Hz>, 0 or absent: off). The original family sends the compositor's vsync message (type 5)
// through native_legacy_vsync_notify, the unchanged original sender, but only a platform subclass calls it from the panel's vblank and
// that subclass is not part of this port: without it the render server never saw a vsync. The GOP scanout has no vblank interrupt, so a
// work-loop timer stands in for it while at least one client has vsync notifications enabled. Events: 0 armed, 1 sent, 2 idle (no client),
// 3 late (deadline passed, cadence restarted), 4 started, 5 refresh properties reported at that rate.
extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);
extern "C" void tb375fc_backlight_display_power(bool on);
extern "C" void tb375fc_backlight_on_frame_presented(void);
extern "C" void delay_for_interval(uint32_t interval, uint32_t scale_factor);
static inline uint64_t tbTicksToUs(uint64_t ticks) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000ULL;
}
// The panel's refresh rate in Hz for the tick and the refresh properties below (0: none, the render server's own 1/60 s). By default
// boot-arg vsync; a platform may answer otherwise (its display device's mode).
extern "C" __attribute__((weak)) unsigned native_legacy_refresh_hz(void) {
    unsigned hz=0;
    if(PE_parse_boot_argn("disp-hz",&hz,sizeof(hz)) && hz>0 && hz<=240) return hz;
    PE_parse_boot_argn("vsync",&hz,sizeof(hz));
    return hz;
}
// The unchanged original setDisplayRefreshProperties: publishes IOMFBDisplayRefresh from slot 301 (getRefreshAttributes below).
extern "C" bool native_legacy_set_refresh_properties(void *display);
extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);
extern "C" uint64_t mach_continuous_time(void);
extern "C" void flush_dcache64(addr64_t addr,unsigned count,int phys);
extern "C" uint64_t tb375fc_mali_ws_submitted_seq(void) __attribute__((weak_import));
extern "C" uint32_t tb375fc_mali_wait_ws_seq(uint64_t wantSeq, uint32_t max_us) __attribute__((weak_import));
extern "C" uint32_t tb375fc_mali_wait_ws_idle(uint32_t max_us) __attribute__((weak_import));
// 32-bit BGRA, plain ('BGRA') or in Apple's lossless-compressed spelling ('&BGA', one plane): the GPU that renders the surface here writes plain rows
// either way (no compression is implemented), so the bytes are the same.
static inline bool nativeBgra(uint32_t format,uint32_t planes) {
    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);
}
// 64-bit RGBA half float ('RGhA', one plane): iPadOS 27's render server picks it for this panel's framebuffer once a Metal device renders
// (every Metal frame was refused while only BGRA was taken). The copy converts it to the scanout's BGRA (convertHalfRows below).
static inline bool nativeHalf(uint32_t format,uint32_t planes) {return format==0x52476841 && !planes;}
static inline bool nativeScanoutFormat(uint32_t format,uint32_t planes) {return nativeBgra(format,planes) || nativeHalf(format,planes);}
// One byte per 16-bit half-float bit pattern (65536 entries: 0..32767 positive, 32768..65535 negative/NaN -> 0).
// Eliminates all 3 sign-bit branches per pixel in the inner half-float conversion loop!
static uint8_t *halfTable() {
    static uint8_t *table;
    if(table)return table;
    uint8_t *made=static_cast<uint8_t *>(IOMalloc(65536));
    if(!made)return nullptr;
    unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
    const uint16_t *thresholds=mode==2?native_half::kEncoded:native_half::kLinear;
    unsigned code=0;
    for(unsigned bits=0;bits<32768;++bits) {
        while(code<255 && bits>=thresholds[code])++code;
        made[bits]=(bits>=0x7c00)?(bits==0x7c00?255:0):uint8_t(code);
    }
    bzero(made + 32768, 32768);
    if(!__sync_bool_compare_and_swap(&table,(uint8_t *)nullptr,made))IOFree(made,65536);
    return table;
}
// Compact 4 KiB L1-resident LUT indexed by (half >> 2) for [0x0000 .. 0x3fff] (0.0 .. <2.0):
// fits in 64 cache lines (1/16 of A715 L1d) vs 64 KiB (100% of L1d), max quantization error <= 1 LSB.
static uint8_t *halfTable4k() {
    static uint8_t *table4k;
    if (table4k) return table4k;
    const uint8_t *full = halfTable();
    if (!full) return nullptr;
    uint8_t *made = static_cast<uint8_t *>(IOMalloc(4096));
    if (!made) return nullptr;
    for (unsigned i = 0; i < 4096; ++i) {
        made[i] = full[(i << 2) + 2u];
    }
    made[0] = 0;
    if (!__sync_bool_compare_and_swap(&table4k, (uint8_t *)nullptr, made)) IOFree(made, 4096);
    return table4k;
}

static inline uint32_t decodeHalf4k(const uint8_t *lut4k, uint16_t h) {
    if (__builtin_expect(h < 0x4000u, 1)) return lut4k[h >> 2];
    return (h <= 0x7c00u) ? 255u : 0u;
}

// 4-thread unbound work-stealing 16-row contiguous stripe helper (presenter + 3 workers, P-core hinted):
// Matches 4x A715 P-cores and uses dynamic atomic stripe stealing so if WindowServer preempts any core,
// the remaining threads immediately steal its stripes with ZERO barrier stall!
static constexpr uint32_t kHalfWorkers = 3u;
struct HalfBandJob {
    volatile void *dst;
    uint64_t dstStride;
    const void *src;
    uint64_t srcStride;
    const uint8_t *table;
    uint64_t *prevH1;
    uint64_t *prevH2;
    uint32_t width;
    uint32_t height;
    uint32_t stripeRows;   /* 16 rows per stripe */
    bool doFlush;
    bool forceFull;
    bool isHalf;
    bool is1x;
};
struct alignas(64) HalfWorkerSlot {
    uint32_t dirtyOut;
    uint32_t sleeping;
    uint64_t *rowBuf;
};
static IOLock *gHalfLock = nullptr;
static HalfBandJob gHalfShared = {};
static HalfWorkerSlot gHalfSlots[kHalfWorkers] = {};
static volatile uint32_t gHalfEpoch = 0;
static volatile uint32_t gHalfNextRow = 0;
static volatile uint32_t gHalfDoneCount = 0;
static uint32_t gHalfWorkerCount = 0;
static bool gHalfWorkersInit = false;
static uint64_t *gHalfRowBufMain = nullptr;

static uint32_t convertHalfSteal2x(const HalfBandJob &j, uint64_t *rowBuf) {
    const size_t rowBytes = (size_t)j.width * 8u;
    uint32_t dirtyRows = 0;
    const uint8_t *lut4k = j.table;
    const uint32_t sRows = j.stripeRows ? j.stripeRows : 16u;
    for (;;) {
        const uint32_t sb = __atomic_fetch_add(&gHalfNextRow, sRows, __ATOMIC_RELAXED);
        if (sb >= j.height) break;
        const uint32_t se = (sb + sRows < j.height) ? (sb + sRows) : j.height;
        if (j.doFlush) {
            const uint64_t off = j.srcStride * sb;
            const uint64_t len = j.srcStride * (se - sb);
            flush_dcache64((addr64_t)(reinterpret_cast<uintptr_t>(j.src) + off),
                           (unsigned)len, false);
        }
        for (uint32_t y = sb; y < se; ++y) {
            const uint64_t *in = reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(j.src) + j.srcStride * y);
            uint64_t h0 = 0x100000001b3ULL, h1 = 0x9e3779b97f4a7c15ULL;
            uint64_t h2 = 0xbf58476d1ce4e5b9ULL, h3 = 0x94d049bb133111ebULL;
            /* Fast 8-pixel unrolled full-pixel hash (100% of pixels checked, LDP-friendly). */
            uint32_t x = 0;
            for (; x + 8u <= j.width; x += 8u) {
                const uint64_t p0 = in[x + 0u], p1 = in[x + 1u], p2 = in[x + 2u], p3 = in[x + 3u];
                const uint64_t p4 = in[x + 4u], p5 = in[x + 5u], p6 = in[x + 6u], p7 = in[x + 7u];
                h0 = (h0 + p0) ^ p4;
                h1 = (h1 ^ p1) + p5;
                h2 = (h2 + p2) ^ p6;
                h3 = (h3 ^ p3) + p7;
                h0 = (h0 << 7) | (h0 >> 57);
                h2 = (h2 << 13) | (h2 >> 51);
            }
            for (; x < j.width; ++x) {
                h0 = (h0 + in[x]) ^ (h0 >> 17);
            }
            const uint64_t fh1 = (h0 ^ (h2 * 0x9e3779b97f4a7c15ULL)) + (h1 >> 11);
            const uint64_t fh2 = (h1 ^ (h3 * 0xbf58476d1ce4e5b9ULL)) + (h0 >> 13);
            if (!j.forceFull && fh1 == j.prevH1[y] && fh2 == j.prevH2[y]) continue;
            j.prevH1[y] = fh1; j.prevH2[y] = fh2;
            dirtyRows++;
            /* L1-resident 4KB-LUT 4-pixel unrolled RGBA16F -> 2x BGRA8888 horizontal-doubled decode,
             * with fast flat-quad skip for solid UI backgrounds (System Settings / menus / text boxes). */
            uint32_t cx = 0;
            for (; cx + 4u <= j.width; cx += 4u) {
                const uint64_t p0 = in[cx + 0u], p1 = in[cx + 1u], p2 = in[cx + 2u], p3 = in[cx + 3u];
                const uint32_t px0 = 0xff000000u
                                   | (decodeHalf4k(lut4k, (uint16_t)p0) << 16)
                                   | (decodeHalf4k(lut4k, (uint16_t)(p0 >> 16)) << 8)
                                   | decodeHalf4k(lut4k, (uint16_t)(p0 >> 32));
                const uint64_t out0v = (uint64_t)px0 | ((uint64_t)px0 << 32);
                rowBuf[cx + 0u] = out0v;
                if (((p0 ^ p1) | (p0 ^ p2) | (p0 ^ p3)) == 0ULL) {
                    rowBuf[cx + 1u] = out0v;
                    rowBuf[cx + 2u] = out0v;
                    rowBuf[cx + 3u] = out0v;
                } else {
                    const uint32_t px1 = 0xff000000u
                                       | (decodeHalf4k(lut4k, (uint16_t)p1) << 16)
                                       | (decodeHalf4k(lut4k, (uint16_t)(p1 >> 16)) << 8)
                                       | decodeHalf4k(lut4k, (uint16_t)(p1 >> 32));
                    const uint32_t px2 = 0xff000000u
                                       | (decodeHalf4k(lut4k, (uint16_t)p2) << 16)
                                       | (decodeHalf4k(lut4k, (uint16_t)(p2 >> 16)) << 8)
                                       | decodeHalf4k(lut4k, (uint16_t)(p2 >> 32));
                    const uint32_t px3 = 0xff000000u
                                       | (decodeHalf4k(lut4k, (uint16_t)p3) << 16)
                                       | (decodeHalf4k(lut4k, (uint16_t)(p3 >> 16)) << 8)
                                       | decodeHalf4k(lut4k, (uint16_t)(p3 >> 32));
                    rowBuf[cx + 1u] = (uint64_t)px1 | ((uint64_t)px1 << 32);
                    rowBuf[cx + 2u] = (uint64_t)px2 | ((uint64_t)px2 << 32);
                    rowBuf[cx + 3u] = (uint64_t)px3 | ((uint64_t)px3 << 32);
                }
            }
            for (; cx < j.width; ++cx) {
                const uint64_t p = in[cx];
                const uint32_t px = 0xff000000u
                                  | (decodeHalf4k(lut4k, (uint16_t)p) << 16)
                                  | (decodeHalf4k(lut4k, (uint16_t)(p >> 16)) << 8)
                                  | decodeHalf4k(lut4k, (uint16_t)(p >> 32));
                rowBuf[cx] = (uint64_t)px | ((uint64_t)px << 32);
            }
            uint8_t *out0 = const_cast<uint8_t *>(static_cast<volatile uint8_t *>(j.dst)) + j.dstStride * (y * 2);
            uint8_t *out1 = const_cast<uint8_t *>(static_cast<volatile uint8_t *>(j.dst)) + j.dstStride * (y * 2 + 1);
            memcpy(out0, rowBuf, rowBytes);
            memcpy(out1, rowBuf, rowBytes);
        }
    }
    return dirtyRows;
}

static uint32_t convertBgraSteal2x(const HalfBandJob &j, uint64_t *rowBuf) {
    const size_t rowBytes = (size_t)j.width * 8u;
    uint32_t dirtyRows = 0;
    const uint32_t sRows = j.stripeRows ? j.stripeRows : 16u;
    for (;;) {
        const uint32_t sb = __atomic_fetch_add(&gHalfNextRow, sRows, __ATOMIC_RELAXED);
        if (sb >= j.height) break;
        const uint32_t se = (sb + sRows < j.height) ? (sb + sRows) : j.height;
        if (j.doFlush) {
            const uint64_t off = j.srcStride * sb;
            const uint64_t len = j.srcStride * (se - sb);
            flush_dcache64((addr64_t)(reinterpret_cast<uintptr_t>(j.src) + off),
                           (unsigned)len, false);
        }
        for (uint32_t y = sb; y < se; ++y) {
            const uint32_t *in = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(j.src) + j.srcStride * y);
            const uint64_t *in64 = reinterpret_cast<const uint64_t *>(in);
            uint64_t h0 = 0x100000001b3ULL, h1 = 0x9e3779b97f4a7c15ULL;
            uint64_t h2 = 0xbf58476d1ce4e5b9ULL, h3 = 0x94d049bb133111ebULL;
            /* Fast 8-pixel (4 x u64) unrolled full-pixel hash (100% of pixels checked). */
            uint32_t x = 0;
            for (; x + 8u <= j.width; x += 8u) {
                const uint64_t q0 = in64[(x >> 1) + 0u], q1 = in64[(x >> 1) + 1u];
                const uint64_t q2 = in64[(x >> 1) + 2u], q3 = in64[(x >> 1) + 3u];
                h0 = (h0 + q0) ^ q2;
                h1 = (h1 ^ q1) + q3;
                h2 = (h2 + q2) ^ q1;
                h3 = (h3 ^ q3) + q0;
                h0 = (h0 << 7) | (h0 >> 57);
                h2 = (h2 << 13) | (h2 >> 51);
            }
            for (; x < j.width; ++x) {
                h0 = (h0 + in[x]) ^ (h0 >> 17);
            }
            const uint64_t fh1 = (h0 ^ (h2 * 0x9e3779b97f4a7c15ULL)) + (h1 >> 11);
            const uint64_t fh2 = (h1 ^ (h3 * 0xbf58476d1ce4e5b9ULL)) + (h0 >> 13);
            if (!j.forceFull && fh1 == j.prevH1[y] && fh2 == j.prevH2[y]) continue;
            j.prevH1[y] = fh1; j.prevH2[y] = fh2;
            dirtyRows++;
            /* 4-pixel unrolled BGRA8888 (opaque alpha=0xFF) -> 2x horizontal-doubled scanline. */
            uint32_t cx = 0;
            for (; cx + 4u <= j.width; cx += 4u) {
                const uint32_t p0 = in[cx + 0u] | 0xff000000u;
                const uint32_t p1 = in[cx + 1u] | 0xff000000u;
                const uint32_t p2 = in[cx + 2u] | 0xff000000u;
                const uint32_t p3 = in[cx + 3u] | 0xff000000u;
                rowBuf[cx + 0u] = (uint64_t)p0 | ((uint64_t)p0 << 32);
                rowBuf[cx + 1u] = (uint64_t)p1 | ((uint64_t)p1 << 32);
                rowBuf[cx + 2u] = (uint64_t)p2 | ((uint64_t)p2 << 32);
                rowBuf[cx + 3u] = (uint64_t)p3 | ((uint64_t)p3 << 32);
            }
            for (; cx < j.width; ++cx) {
                const uint32_t p = in[cx] | 0xff000000u;
                rowBuf[cx] = (uint64_t)p | ((uint64_t)p << 32);
            }
            uint8_t *out0 = const_cast<uint8_t *>(static_cast<volatile uint8_t *>(j.dst)) + j.dstStride * (y * 2);
            uint8_t *out1 = const_cast<uint8_t *>(static_cast<volatile uint8_t *>(j.dst)) + j.dstStride * (y * 2 + 1);
            memcpy(out0, rowBuf, rowBytes);
            memcpy(out1, rowBuf, rowBytes);
        }
    }
    return dirtyRows;
}

static uint32_t convertBgraSteal1x(const HalfBandJob &j, uint64_t *rowBuf) {
    const size_t rowBytes = (size_t)j.width * 4u;
    const uint32_t pairs = j.width >> 1;
    uint32_t dirtyRows = 0;
    const uint32_t sRows = j.stripeRows ? j.stripeRows : 16u;
    for (;;) {
        const uint32_t sb = __atomic_fetch_add(&gHalfNextRow, sRows, __ATOMIC_RELAXED);
        if (sb >= j.height) break;
        const uint32_t se = (sb + sRows < j.height) ? (sb + sRows) : j.height;
        if (j.doFlush) {
            const uint64_t off = j.srcStride * sb;
            const uint64_t len = j.srcStride * (se - sb);
            flush_dcache64((addr64_t)(reinterpret_cast<uintptr_t>(j.src) + off), (unsigned)len, false);
        }
        for (uint32_t y = sb; y < se; ++y) {
            const uint64_t *in64 = reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(j.src) + j.srcStride * y);
            uint64_t h0 = 0x100000001b3ULL, h1 = 0x9e3779b97f4a7c15ULL;
            uint64_t h2 = 0xbf58476d1ce4e5b9ULL, h3 = 0x94d049bb133111ebULL;
            uint32_t p = 0;
            for (; p + 8u <= pairs; p += 8u) {
                h0 = (h0 + in64[p + 0u]) ^ in64[p + 4u];
                h1 = (h1 ^ in64[p + 1u]) + in64[p + 5u];
                h2 = (h2 + in64[p + 2u]) ^ in64[p + 6u];
                h3 = (h3 ^ in64[p + 3u]) + in64[p + 7u];
                h0 = (h0 << 7) | (h0 >> 57);
                h2 = (h2 << 13) | (h2 >> 51);
            }
            for (; p < pairs; ++p) h0 = (h0 + in64[p]) ^ (h0 >> 17);
            const uint64_t fh1 = (h0 ^ (h2 * 0x9e3779b97f4a7c15ULL)) + (h1 >> 11);
            const uint64_t fh2 = (h1 ^ (h3 * 0xbf58476d1ce4e5b9ULL)) + (h0 >> 13);
            if (!j.forceFull && fh1 == j.prevH1[y] && fh2 == j.prevH2[y]) continue;
            j.prevH1[y] = fh1; j.prevH2[y] = fh2;
            dirtyRows++;
            uint32_t q = 0;
            for (; q + 4u <= pairs; q += 4u) {
                rowBuf[q + 0u] = in64[q + 0u] | 0xFF000000FF000000ULL;
                rowBuf[q + 1u] = in64[q + 1u] | 0xFF000000FF000000ULL;
                rowBuf[q + 2u] = in64[q + 2u] | 0xFF000000FF000000ULL;
                rowBuf[q + 3u] = in64[q + 3u] | 0xFF000000FF000000ULL;
            }
            for (; q < pairs; ++q) rowBuf[q] = in64[q] | 0xFF000000FF000000ULL;
            uint8_t *out = const_cast<uint8_t *>(static_cast<volatile uint8_t *>(j.dst)) + j.dstStride * y;
            memcpy(out, rowBuf, rowBytes);
        }
    }
    return dirtyRows;
}

static void halfBlitWorkerLoop(void *param, wait_result_t) {
    const uint32_t idx = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param));
    extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);
    int32_t imp = 63; /* Prefer free P-cores without hard-pinning contention! */
    (void)thread_policy_set(current_thread(), 3u, &imp, 1u);
    HalfWorkerSlot &slot = gHalfSlots[idx];
    uint32_t seen = 0;
    for (;;) {
        uint32_t ep = __atomic_load_n(&gHalfEpoch, __ATOMIC_ACQUIRE);
        if (ep == seen) {
            /* Brief spin catches back-to-back 60-120Hz frames with <1us wakeup latency, then sleeps at 0% CPU. */
            for (uint32_t spin = 0; spin < 1000u && ep == seen; ++spin) {
                __asm__ volatile("yield" ::: "memory");
                ep = __atomic_load_n(&gHalfEpoch, __ATOMIC_ACQUIRE);
            }
            if (ep == seen) {
                IOLockLock(gHalfLock);
                for (;;) {
                    __atomic_store_n(&slot.sleeping, 1u, __ATOMIC_SEQ_CST);
                    ep = __atomic_load_n(&gHalfEpoch, __ATOMIC_SEQ_CST);
                    if (ep != seen) {
                        __atomic_store_n(&slot.sleeping, 0u, __ATOMIC_SEQ_CST);
                        break;
                    }
                    IOLockSleep(gHalfLock, (void *)&gHalfEpoch, THREAD_UNINT);
                    __atomic_store_n(&slot.sleeping, 0u, __ATOMIC_SEQ_CST);
                }
                IOLockUnlock(gHalfLock);
            }
        }
        slot.dirtyOut = gHalfShared.isHalf
            ? convertHalfSteal2x(gHalfShared, slot.rowBuf)
            : (gHalfShared.is1x ? convertBgraSteal1x(gHalfShared, slot.rowBuf)
                                : convertBgraSteal2x(gHalfShared, slot.rowBuf));
        seen = ep;
        __atomic_fetch_add(&gHalfDoneCount, 1u, __ATOMIC_RELEASE);
    }
}

static void ensureHalfWorkers(void) {
    if (gHalfWorkersInit) return;
    gHalfWorkersInit = true;
    if (!gHalfRowBufMain) gHalfRowBufMain = static_cast<uint64_t *>(IOMalloc(2048 * sizeof(uint64_t)));
    if (!gHalfLock) gHalfLock = IOLockAlloc();
    if (!gHalfRowBufMain || !gHalfLock) return;
    uint32_t started = 0;
    for (uint32_t i = 0; i < kHalfWorkers; ++i) {
        gHalfSlots[i].rowBuf = static_cast<uint64_t *>(IOMalloc(2048 * sizeof(uint64_t)));
        if (!gHalfSlots[i].rowBuf) break;
        thread_t th = nullptr;
        if (kernel_thread_start(halfBlitWorkerLoop, reinterpret_cast<void *>(static_cast<uintptr_t>(i)), &th) == KERN_SUCCESS && th) {
            thread_deallocate(th);
            ++started;
        } else {
            break;
        }
    }
    gHalfWorkerCount = started;
    IOLog("NativeLegacyDisplay: half-blit work-stealing pool ready (main + %u unbound P-hint workers)\n", started);
}

static uint64_t gBlitPrevH1[2048] = {0}, gBlitPrevH2[2048] = {0};
static uint32_t gBlitPrevW = 0, gBlitPrevH = 0;
static int      gBlitPrevMode = -1; /* 0 = BGRA, 1 = RGhA */

// Rows of RGBA half floats to the scanout's BGRA rows (alpha opaque), supporting 1x and 2x full-screen scale.
// Optimized with 4-thread dynamic work-stealing flush+convert, 4KB L1 LUT, and 100%-pixel dirty-row skip.
static bool convertHalfRows(volatile void *dst,uint64_t dstLength,uint64_t dstStride,const void *src,uint64_t srcLength,uint64_t srcStride,
                            uint32_t width,uint32_t height,uint32_t fbScale,uint64_t flushAllocation) {
    const uint8_t *table=halfTable();
    const uint8_t *lut4k=halfTable4k();
    const uint32_t outW=width*fbScale, outH=height*fbScale;
    if(!table || dstStride<uint64_t(outW)*4 || srcStride<uint64_t(width)*8 || !height ||
       dstStride*(outH-1)+uint64_t(outW)*4>dstLength || srcStride*(height-1)+uint64_t(width)*8>srcLength)return false;
    static uint32_t halfFrames=0;
    ensureHalfWorkers();
    const bool forceFull = (halfFrames < 4) || (gBlitPrevMode != 1) || (width != gBlitPrevW) || (height != gBlitPrevH) || (height > 1024) || !gHalfRowBufMain;
    gBlitPrevMode = 1; gBlitPrevW = width; gBlitPrevH = height;
    const uint64_t t0 = mach_continuous_time();
    uint32_t dirtyRows = 0;
    if (fbScale == 2 && lut4k && gHalfRowBufMain && width <= 2048 && height <= 1024) {
        const uint32_t nWorkers = gHalfWorkerCount;
        if (nWorkers > 0u && height >= 64u) {
            const bool needFlush = (flushAllocation > 0);
            gHalfShared = { dst, dstStride, src, srcStride, lut4k, gBlitPrevH1, gBlitPrevH2, width, height,
                            16u, needFlush, forceFull, true, false };
            __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&gHalfDoneCount, 0u, __ATOMIC_RELAXED);
            uint32_t nextEp = gHalfEpoch + 1u;
            __atomic_store_n(&gHalfEpoch, nextEp, __ATOMIC_SEQ_CST);
            bool anySleeping = false;
            for (uint32_t i = 0; i < nWorkers; ++i) {
                if (__atomic_load_n(&gHalfSlots[i].sleeping, __ATOMIC_SEQ_CST)) { anySleeping = true; break; }
            }
            if (anySleeping) {
                IOLockLock(gHalfLock);
                IOLockWakeup(gHalfLock, (void *)&gHalfEpoch, false);
                IOLockUnlock(gHalfLock);
            }
            uint32_t d = convertHalfSteal2x(gHalfShared, gHalfRowBufMain);
            while (__atomic_load_n(&gHalfDoneCount, __ATOMIC_ACQUIRE) < nWorkers) {
                __asm__ volatile("yield" ::: "memory");
            }
            dirtyRows = d;
            for (uint32_t i = 0; i < nWorkers; ++i) dirtyRows += gHalfSlots[i].dirtyOut;
        } else {
            gHalfShared = { dst, dstStride, src, srcStride, lut4k, gBlitPrevH1, gBlitPrevH2, width, height, 16u, (flushAllocation > 0), forceFull, true, false };
            __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);
            dirtyRows = convertHalfSteal2x(gHalfShared, gHalfRowBufMain);
        }
    } else if (fbScale == 2) {
        if (flushAllocation > 0) flush_dcache64((addr64_t)src, (unsigned)flushAllocation, false);
        for(uint32_t y=0;y<height;++y) {
            const uint64_t *in=reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src)+srcStride*y);
            volatile uint64_t *out0=reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst)+dstStride*(y*2));
            volatile uint64_t *out1=reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst)+dstStride*(y*2+1));
            for(uint32_t x=0;x<width;++x) {
                const uint64_t p=in[x];
                const uint32_t r=uint32_t(p)&0xffff,g=uint32_t(p>>16)&0xffff,b=uint32_t(p>>32)&0xffff;
                const uint32_t rv=(r&0x8000)?0:table[r],gv=(g&0x8000)?0:table[g],bv=(b&0x8000)?0:table[b];
                const uint32_t px=0xff000000u|(rv<<16)|(gv<<8)|bv;
                const uint64_t pair=(uint64_t)px | ((uint64_t)px << 32);
                out0[x]=pair;
                out1[x]=pair;
            }
        }
        dirtyRows = height;
    } else {
        if (flushAllocation > 0) flush_dcache64((addr64_t)src, (unsigned)flushAllocation, false);
        for(uint32_t y=0;y<height;++y) {
            const uint64_t *in=reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src)+srcStride*y);
            volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(dst)+dstStride*y);
            for(uint32_t x=0;x<width;++x) {
                const uint64_t p=in[x];
                const uint32_t r=uint32_t(p)&0xffff,g=uint32_t(p>>16)&0xffff,b=uint32_t(p>>32)&0xffff;
                const uint32_t rv=(r&0x8000)?0:table[r],gv=(g&0x8000)?0:table[g],bv=(b&0x8000)?0:table[b];
                const uint32_t px=0xff000000u|(rv<<16)|(gv<<8)|bv;
                out[x]=px;
            }
        }
        dirtyRows = height;
    }
    const uint64_t dtUs = tbTicksToUs(mach_continuous_time() - t0);
    ++halfFrames;
    if (halfFrames <= 12 || (halfFrames % 60 == 0)) {
        auto decodePx = [&](uint32_t sx, uint32_t sy) -> uint32_t {
            if (sx >= width || sy >= height) return 0;
            const uint64_t *row = reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src) + srcStride * sy);
            const uint64_t p = row[sx];
            const uint32_t r = uint32_t(p) & 0xffff, g = uint32_t(p >> 16) & 0xffff, b = uint32_t(p >> 32) & 0xffff;
            const uint32_t rv = (r & 0x8000) ? 0 : table[r], gv = (g & 0x8000) ? 0 : table[g], bv = (b & 0x8000) ? 0 : table[b];
            return 0xff000000u | (rv << 16) | (gv << 8) | bv;
        };
        uint32_t nonBlack = 0;
        for (uint32_t gy = 0; gy < 16; ++gy) {
            const uint32_t sy = (gy * height + height / 32u) / 16u;
            const uint64_t *row = reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src) + srcStride * sy);
            for (uint32_t gx = 0; gx < 16; ++gx) {
                const uint32_t sx = (gx * width + width / 32u) / 16u;
                if ((row[sx] & 0x00007fff7fff7fffULL) != 0ULL) ++nonBlack;
            }
        }
        IOLog("NativeLegacyDisplay: half blit #%u scale=%u dirty=%u/%u time=%lluus nonblack=%u/256 center=0x%08x menu=0x%08x\n",
              halfFrames, fbScale, dirtyRows, height, (unsigned long long)dtUs,
              nonBlack, decodePx(width / 2u, height / 2u), decodePx(48u < width ? 48u : 0u, 12u < height ? 12u : 0u));
    }
    return true;
}

// Fast 4-thread work-stealing dirty-row 2x BGRA8888 scanout presenter (alpha forced opaque 0xFF).
static bool convertBgraRows(volatile void *dst, uint64_t dstLength, uint64_t dstStride,
                            const void *src, uint64_t srcLength, uint64_t srcStride,
                            uint32_t width, uint32_t height, uint32_t fbScale, uint64_t flushAllocation) {
    const uint32_t outW = width * fbScale, outH = height * fbScale;
    if ((fbScale != 1 && fbScale != 2) || dstStride < uint64_t(outW) * 4 || srcStride < uint64_t(width) * 4 || !height ||
        dstStride * (outH - 1) + uint64_t(outW) * 4 > dstLength ||
        srcStride * (height - 1) + uint64_t(width) * 4 > srcLength) return false;
    static uint32_t bgraFrames = 0;
    ensureHalfWorkers();
    const bool is1x = (fbScale == 1);
    const int modeId = is1x ? 2 : 0;
    const uint32_t maxW = is1x ? 4096u : 2048u;
    const uint32_t maxH = is1x ? 2048u : 1024u;
    const bool forceFull = (bgraFrames < 4) || (gBlitPrevMode != modeId) || (width != gBlitPrevW) || (height != gBlitPrevH) || (height > maxH) || !gHalfRowBufMain;
    gBlitPrevMode = modeId; gBlitPrevW = width; gBlitPrevH = height;
    const uint64_t t0 = mach_continuous_time();
    uint32_t dirtyRows = 0;
    if (gHalfRowBufMain && width <= maxW && height <= maxH) {
        const uint32_t nWorkers = gHalfWorkerCount;
        if (nWorkers > 0u && height >= 64u) {
            gHalfShared = { dst, dstStride, src, srcStride, nullptr, gBlitPrevH1, gBlitPrevH2, width, height,
                            16u, (flushAllocation > 0), forceFull, false, is1x };
            __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&gHalfDoneCount, 0u, __ATOMIC_RELAXED);
            uint32_t nextEp = gHalfEpoch + 1u;
            __atomic_store_n(&gHalfEpoch, nextEp, __ATOMIC_SEQ_CST);
            bool anySleeping = false;
            for (uint32_t i = 0; i < nWorkers; ++i) {
                if (__atomic_load_n(&gHalfSlots[i].sleeping, __ATOMIC_SEQ_CST)) { anySleeping = true; break; }
            }
            if (anySleeping) {
                IOLockLock(gHalfLock);
                IOLockWakeup(gHalfLock, (void *)&gHalfEpoch, false);
                IOLockUnlock(gHalfLock);
            }
            uint32_t d = is1x ? convertBgraSteal1x(gHalfShared, gHalfRowBufMain) : convertBgraSteal2x(gHalfShared, gHalfRowBufMain);
            while (__atomic_load_n(&gHalfDoneCount, __ATOMIC_ACQUIRE) < nWorkers) {
                __asm__ volatile("yield" ::: "memory");
            }
            dirtyRows = d;
            for (uint32_t i = 0; i < nWorkers; ++i) dirtyRows += gHalfSlots[i].dirtyOut;
        } else {
            gHalfShared = { dst, dstStride, src, srcStride, nullptr, gBlitPrevH1, gBlitPrevH2, width, height,
                            16u, (flushAllocation > 0), forceFull, false, is1x };
            __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);
            dirtyRows = is1x ? convertBgraSteal1x(gHalfShared, gHalfRowBufMain) : convertBgraSteal2x(gHalfShared, gHalfRowBufMain);
        }
    } else {
        if (flushAllocation > 0) flush_dcache64((addr64_t)src, (unsigned)flushAllocation, false);
        if (is1x) {
            const uint32_t pairs = width >> 1;
            for (uint32_t y = 0; y < height; ++y) {
                const uint64_t *in64 = reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src) + srcStride * y);
                volatile uint64_t *out64 = reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst) + dstStride * y);
                for (uint32_t p = 0; p < pairs; ++p) out64[p] = in64[p] | 0xFF000000FF000000ULL;
            }
        } else {
            for (uint32_t y = 0; y < height; ++y) {
                const uint32_t *in = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(src) + srcStride * y);
                volatile uint64_t *out0 = reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst) + dstStride * (y * 2));
                volatile uint64_t *out1 = reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst) + dstStride * (y * 2 + 1));
                for (uint32_t x = 0; x < width; ++x) {
                    const uint32_t p = in[x] | 0xff000000u;
                    const uint64_t pair = (uint64_t)p | ((uint64_t)p << 32);
                    out0[x] = pair;
                    out1[x] = pair;
                }
            }
        }
        dirtyRows = height;
    }
    const uint64_t dtUs = tbTicksToUs(mach_continuous_time() - t0);
    ++bgraFrames;
    if (bgraFrames <= 12 || (bgraFrames % 60 == 0)) {
        auto samplePx = [&](uint32_t sx, uint32_t sy) -> uint32_t {
            if (sx >= width || sy >= height) return 0;
            const uint32_t *row = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(src) + srcStride * sy);
            return row[sx] | 0xff000000u;
        };
        uint32_t nonBlack = 0;
        for (uint32_t gy = 0; gy < 16; ++gy) {
            const uint32_t sy = (gy * height + height / 32u) / 16u;
            const uint32_t *row = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(src) + srcStride * sy);
            for (uint32_t gx = 0; gx < 16; ++gx) {
                const uint32_t sx = (gx * width + width / 32u) / 16u;
                if ((row[sx] & 0x00ffffffu) != 0u) ++nonBlack;
            }
        }
        IOLog("NativeLegacyDisplay: bgra blit #%u scale=%u dirty=%u/%u time=%lluus nonblack=%u/256 center=0x%08x menu=0x%08x\n",
              bgraFrames, fbScale, dirtyRows, height, (unsigned long long)dtUs,
              nonBlack, samplePx(width / 2u, height / 2u), samplePx(48u < width ? 48u : 0u, 12u < height ? 12u : 0u));
    }
    return true;
}
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
// macOS: the family's swap-info sender (swap_info_notify_dispatch_gated, bound by the build) and this kernel's own async result
// sender (protected in IOUserClient.h).
extern "C" void native_legacy_swap_info_dispatch(void *display,void *blob);
IOReturn nativeSendAsyncResult(io_user_reference_t *reference,IOReturn result,io_user_reference_t *args,UInt32 count,IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");
// macOS reads the display's modes from its timing and color elements (CoreDisplay, WindowServer): IOAVFamily's constructors, bound
// by the build (IOAVVideoTimingElement::withData, ::setColorElements, IOAVVideoColorElement::withCapabilities). The enumerations
// are passed as their integer values.
extern "C" OSObject *native_legacy_ioav_timing(const void *data,uint32_t standardType,uint32_t timingStandard);
extern "C" void native_legacy_ioav_timing_colors(OSObject *timing,OSArray *colors);
// IOMobileFramebufferLegacy::hotPlug_notify(unsigned long long) (macOS): the digital out state IOMobileFramebufferGetDigitalOutState answers.
extern "C" void native_legacy_hotplug_notify(void *display,uint64_t state);
// The request fields validateSwap reads (rectangles, layer masks, options, dimensions, surfaces), for the rejection report of the board probe.
extern "C" const unsigned native_legacy_request_layout[6]={kRequestRect0,kRequestRect1,kRequestMasks,kRequestOptions,kRequestDims,kRequestSurfaces};
extern "C" OSObject *native_legacy_ioav_color(uint32_t standardType,uint32_t depth,uint32_t encoding,uint32_t range,uint32_t eotf,
    uint32_t colorimetry,bool,const OSDictionary *,const OSDictionary *,const OSDictionary *,const OSSet *);
// IOAVElement: its ID (u64) and score (u32); the byte after the score marks an invalid score (IOAVElement::init clears the ID,
// copyProperties reads all three, hasValidScore tests the byte, 26C5035r).
static constexpr unsigned kIOAVElementID=16,kIOAVElementScore=24;
static constexpr uint64_t kDisplayColorID=100,kDisplayTimingID=1000;
#endif
class NativeLegacyDisplay;
static NativeLegacyDisplay *gDirectDisplay=nullptr;
struct HalfPresentJob {
    NativeLegacyDisplay *display;
    const OriginalLegacySwapRequest *request;
    IOMemoryMap *bootMap;
    IOMemoryDescriptor *memory;
    IOMemoryMap *source;
    uint64_t dstStride;
    uint64_t srcStride;
    uint64_t allocation;
    uint64_t length;
    uint64_t wantWsSeq;
    uint64_t mapUs;
    uint32_t width;
    uint32_t height;
    uint32_t fbScale;
    bool earlyRetired;
    bool isHalf;
    int zcSlot;
    uint32_t zcPhys;
    bool isMtkZeroCopy;
};
static IOLock *gHalfPresLock = nullptr;
static HalfPresentJob gHalfPresJob = {};
static bool gHalfPresPending = false;
static bool gHalfPresReady = false;
static bool gHalfPresInit = false;
extern "C" void native_legacy_direct_snapshot(void);

/* MT6897 Dual-Pipe DISP_OVL Hardware Zero-Copy Scanout (mtk-zerocopy=1)
 * Verified live on TB375FC Run 32l:
 *   disp0-ovl0 = 0x14402000 (left  1483x1840 @ pa + 0x0000)
 *   disp1-ovl0 = 0x14602000 (right 1483x1840 @ pa + 0x16d4, 1461*4 overlap=22px)
 *   omutx0     = 0x14401000 (intsta +0x04 = 0x00010001, DSI video-mode SOF/EOF)
 *   mutex0     = 0x14001000 (intsta +0x04 = 0x00010001)
 *   L0_CON(+0x030)=0x20ff (CLRFMT=2 ARGB/BGRA, AEN=0, ALPHA=0xff)
 *   L0_PITCH(+0x044)=0x10000000|stride (OVL_CONST_BLEND BIT(28) ignores alpha byte!)
 *   SRC_CON(+0x02C)=0x1 (Layer 0 only -> disables Layer 1, halves EMI bandwidth!)
 */
extern "C" uint32_t tb375fc_mali_cur_gpu_mhz(void) __attribute__((weak_import));
struct MtkZcSlot {
    OSObject *surface;
    IOMemoryDescriptor *memory;
    IOMemoryMap *hudMap;
    uint32_t phys;
    uint32_t stride;
    uint64_t used;
};
static constexpr unsigned kMtkZcSlots = 4u;
static constexpr uint32_t kMtkRightOff = 0x16d4u;
static MtkZcSlot gMtkZcSlots[kMtkZcSlots] = {};
static IOLock *gMtkZcLock = nullptr;
static volatile bool gMtkHudEn = true;
static constexpr uint32_t kHudRing = 64u;
static uint64_t gMtkHudFlipUs[kHudRing] = {};
static uint32_t gMtkHudDtUs[kHudRing] = {};
static uint32_t gMtkHudHead = 0u;
static uint32_t gMtkHudSamples = 0u;
static void mtkHudRecordFlip(uint64_t nowTicks, uint64_t dtUs) {
    const uint64_t nowUs = tbTicksToUs(nowTicks);
    const uint32_t idx = gMtkHudHead & (kHudRing - 1u);
    gMtkHudFlipUs[idx] = nowUs;
    gMtkHudDtUs[idx] = (dtUs > 250000ULL) ? 250000u : (uint32_t)dtUs;
    gMtkHudHead++;
    if (gMtkHudSamples < kHudRing) gMtkHudSamples++;
}
static void mtkHudComputeStats(uint32_t *outFps10, uint32_t *outLastDtUs) {
    const uint32_t n = gMtkHudSamples;
    if (n == 0u) { *outFps10 = 0u; *outLastDtUs = 0u; return; }
    const uint32_t lastIdx = (gMtkHudHead - 1u) & (kHudRing - 1u);
    const uint64_t newestUs = gMtkHudFlipUs[lastIdx];
    const uint32_t lastDt = gMtkHudDtUs[lastIdx];
    *outLastDtUs = lastDt;
    uint64_t oldestUs = newestUs;
    uint32_t winCnt = 1u;
    for (uint32_t k = 1u; k < n; ++k) {
        const uint64_t ts = gMtkHudFlipUs[(gMtkHudHead - 1u - k) & (kHudRing - 1u)];
        if (ts > newestUs || (newestUs - ts) > 500000ULL) break;
        oldestUs = ts;
        winCnt++;
    }
    uint32_t fps10 = 0u;
    if (winCnt >= 2u && newestUs > oldestUs) {
        const uint64_t span = newestUs - oldestUs;
        fps10 = (uint32_t)((((uint64_t)(winCnt - 1u) * 10000000ULL) + (span >> 1)) / span);
    } else if (lastDt > 0u && lastDt < 200000u) {
        fps10 = (uint32_t)((10000000ULL + (lastDt >> 1)) / lastDt);
    }
    if (fps10 > 1440u) fps10 = 1440u;
    *outFps10 = fps10;
}
static const uint8_t *mtkHudGlyph5x7(char c) {
    static const uint8_t kBlank[7] = {0,0,0,0,0,0,0};
    static const uint8_t kDig[10][7] = {
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, /* 0 */
        {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* 1 */
        {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, /* 2 */
        {0x0E,0x11,0x01,0x06,0x01,0x11,0x0E}, /* 3 */
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, /* 4 */
        {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, /* 5 */
        {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, /* 6 */
        {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, /* 7 */
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* 8 */
        {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, /* 9 */
    };
    static const uint8_t kDot[7] = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
    static const uint8_t kF[7]   = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
    static const uint8_t kP[7]   = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
    static const uint8_t kS[7]   = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
    static const uint8_t km[7]   = {0x00,0x00,0x1A,0x15,0x15,0x15,0x15};
    static const uint8_t ks[7]   = {0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E};
    static const uint8_t kM[7]   = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
    static const uint8_t kH[7]   = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t kz[7]   = {0x00,0x00,0x1F,0x02,0x04,0x08,0x1F};
    static const uint8_t kBar[7] = {0x04,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t kDsh[7] = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
    if (c >= '0' && c <= '9') return kDig[c - '0'];
    switch (c) {
        case '.': return kDot; case 'F': return kF; case 'P': return kP;
        case 'S': return kS; case 'm': return km; case 's': return ks;
        case 'M': return kM; case 'H': return kH; case 'z': return kz;
        case '|': return kBar; case '-': return kDsh; default: return kBlank;
    }
}
static void mtkHudDrawStr(uint8_t *fbBase, uint32_t stride, uint32_t x0, uint32_t y0, const char *str, uint32_t color) {
    for (uint32_t ci = 0u; str[ci] != '\0'; ++ci) {
        const uint8_t *g = mtkHudGlyph5x7(str[ci]);
        const uint32_t gx = x0 + ci * 12u;
        for (uint32_t row = 0u; row < 7u; ++row) {
            const uint8_t bits = g[row];
            if (!bits) continue;
            uint32_t *r0 = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(y0 + row * 2u) * stride);
            uint32_t *r1 = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(y0 + row * 2u + 1u) * stride);
            for (uint32_t col = 0u; col < 5u; ++col) {
                if (bits & (1u << (4u - col))) {
                    const uint32_t px = gx + col * 2u;
                    r0[px] = color; r0[px + 1u] = color;
                    r1[px] = color; r1[px + 1u] = color;
                }
            }
        }
    }
}
static void mtkDrawFpsHud(int slot, uint32_t stride) {
    if (!gMtkHudEn || slot < 0 || slot >= (int)kMtkZcSlots || stride < 2944u * 4u) return;
    IOMemoryMap *hmap = nullptr;
    if (gMtkZcLock) IOLockLock(gMtkZcLock);
    if (gMtkZcSlots[slot].hudMap) { hmap = gMtkZcSlots[slot].hudMap; hmap->retain(); }
    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);
    if (!hmap) return;
    static constexpr uint32_t kHudX = 1952u;
    static constexpr uint32_t kHudY = 8u;
    static constexpr uint32_t kHudW = 464u;
    static constexpr uint32_t kHudH = 36u;
    const uint64_t needBytes = (uint64_t)(kHudY + kHudH) * (uint64_t)stride;
    uint8_t *fbBase = reinterpret_cast<uint8_t *>(hmap->getVirtualAddress());
    if (!fbBase || hmap->getLength() < needBytes) { hmap->release(); return; }
    /* 1. Fill opaque dark pill background + 1px border */
    static constexpr uint32_t kBg = 0xFF141820u;
    static constexpr uint32_t kBd = 0xFF3E4A5Eu;
    for (uint32_t dy = 0u; dy < kHudH; ++dy) {
        uint32_t *row = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(kHudY + dy) * stride) + kHudX;
        const bool edgeY = (dy == 0u || dy == kHudH - 1u);
        const uint32_t fill = edgeY ? kBd : kBg;
        for (uint32_t dx = 0u; dx < kHudW; ++dx) row[dx] = fill;
        row[0] = kBd; row[kHudW - 1u] = kBd;
    }
    /* 2. Compute rolling 500ms hardware flip FPS + last frame dt + live GPU MHz */
    uint32_t fps10 = 0u, lastDtUs = 0u;
    mtkHudComputeStats(&fps10, &lastDtUs);
    const uint32_t gpuMhz = (&tb375fc_mali_cur_gpu_mhz) ? tb375fc_mali_cur_gpu_mhz() : 0u;
    const uint32_t fpsColor = (fps10 >= 1000u) ? 0xFF34E878u
                            : (fps10 >= 550u)  ? 0xFFFFC840u
                            : (fps10 >= 200u)  ? 0xFF66D8FFu : 0xFFA0AABBu;
    char fpsStr[16];
    snprintf(fpsStr, sizeof(fpsStr), "%3u.%u FPS", fps10 / 10u, fps10 % 10u);
    mtkHudDrawStr(fbBase, stride, kHudX + 10u, kHudY + 11u, fpsStr, fpsColor);
    char dtStr[20];
    uint32_t dt10 = (lastDtUs + 50u) / 100u;
    if (dt10 > 999u) dt10 = 999u;
    snprintf(dtStr, sizeof(dtStr), "%2u.%ums", dt10 / 10u, dt10 % 10u);
    mtkHudDrawStr(fbBase, stride, kHudX + 130u, kHudY + 11u, dtStr, 0xFFD8E0EAu);
    char gpuStr[16];
    snprintf(gpuStr, sizeof(gpuStr), "%4uM", gpuMhz);
    mtkHudDrawStr(fbBase, stride, kHudX + 216u, kHudY + 11u, gpuStr, 0xFF7CC4FFu);
    /* 3. Right-side 60-frame live frame-time sparkline (120x26 px, clamped to 33ms) */
    static constexpr uint32_t kGx = kHudX + 332u;
    static constexpr uint32_t kGy = kHudY + 5u;
    static constexpr uint32_t kGw = 120u;
    static constexpr uint32_t kGh = 26u;
    for (uint32_t gy = 0u; gy < kGh; ++gy) {
        uint32_t *r = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(kGy + gy) * stride) + kGx;
        const uint32_t c = (gy == 19u || gy == 13u) ? 0xFF283242u : 0xFF0C1016u;
        for (uint32_t gx = 0u; gx < kGw; ++gx) r[gx] = c;
    }
    const uint32_t bars = (gMtkHudSamples < 60u) ? gMtkHudSamples : 60u;
    for (uint32_t bi = 0u; bi < bars; ++bi) {
        const uint32_t idx = (gMtkHudHead - bars + bi) & (kHudRing - 1u);
        const uint32_t dt = gMtkHudDtUs[idx];
        uint32_t bh = (dt * kGh + 16500u) / 33000u;
        if (bh < 2u) bh = 2u;
        if (bh > kGh) bh = kGh;
        const uint32_t bc = (dt <= 10500u) ? 0xFF34E878u
                          : (dt <= 18500u) ? 0xFFFFC840u : 0xFFFF5A5Fu;
        const uint32_t bx = kGx + (60u - bars + bi) * 2u;
        for (uint32_t gy = kGh - bh; gy < kGh; ++gy) {
            uint32_t *r = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(kGy + gy) * stride);
            r[bx] = bc; r[bx + 1u] = bc;
        }
    }
    /* 4. Flush ONLY the 36x464 HUD strip (66 KB = 1044 cache lines, ~5us) to DRAM for OVL DMA */
    for (uint32_t dy = 0u; dy < kHudH; ++dy) {
        flush_dcache64(reinterpret_cast<addr64_t>(fbBase + (uint64_t)(kHudY + dy) * stride + (uint64_t)kHudX * 4ULL),
                       kHudW * 4u, false);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    hmap->release();
}
static IOMemoryMap *gMtkOvl0Map = nullptr, *gMtkOvl1Map = nullptr;
static IOMemoryMap *gMtkOmutx0Map = nullptr, *gMtkDmutx0Map = nullptr;
static IOMemoryMap *gMtkOmutx1Map = nullptr, *gMtkDmutx1Map = nullptr;
static IOMemoryMap *gMtkDsi0Map = nullptr, *gMtkDsi1Map = nullptr;
static volatile uint32_t *gMtkOvl0 = nullptr, *gMtkOvl1 = nullptr;
static volatile uint32_t *gMtkOmutx0 = nullptr, *gMtkDmutx0 = nullptr;
static volatile uint32_t *gMtkOmutx1 = nullptr, *gMtkDmutx1 = nullptr;
static volatile uint32_t *gMtkDsi0 = nullptr, *gMtkDsi1 = nullptr;
static uint32_t gMtkDsiBootMode0 = 0, gMtkDsiBootMode1 = 0;
static uint32_t gMtkDsiBootCon0 = 0, gMtkDsiBootCon1 = 0;
static uint32_t gMtkDsiBootHsa0 = 0, gMtkDsiBootHbp0 = 0, gMtkDsiBootHfp0 = 0, gMtkDsiBootVfp0 = 0;
static uint32_t gMtkDsiBootHsa1 = 0, gMtkDsiBootHbp1 = 0, gMtkDsiBootHfp1 = 0, gMtkDsiBootVfp1 = 0;
static bool gMtkDsiSaved = false;
static uint32_t gMtkDsiCurHz = 144u;
extern "C" int sysctl_thread_bind_cpuid(int cpuid);
extern "C" int cpu_number(void);
extern "C" volatile uint32_t native_legacy_panel_off = 0u;
static volatile uint64_t gMtkDsiPeriodNs = 0ULL;
static IOLock *gMtkDsiOpLock = nullptr;
static IOLock *gMtkStandbyLock = nullptr;
static bool gMtkStandbyInit = false;
static uint32_t gMtkBootTargetHz = 120u;
static uint32_t gMtkDispOff60HzEn = 1u;
static volatile uint32_t gMtkDsiSleepMode = 0u;
static volatile uint32_t gMtkDsiInSleep = 0u;
static volatile uint32_t gMtkStandbyWantOff = 0u;
static volatile uint32_t gMtkStandbySeq = 0u;
static void mtkDsiExitSleep(const char *why);
static volatile uint64_t gMtkLastSofAbs = 0ULL;
static volatile uint64_t gMtkLastSofCont = 0ULL;
static volatile uint32_t gMtkVsyncLockLogs = 0u;
/* v20ak (Issue #3a): Live 64-frame telescoping PeriodEstimator on FME_SOF timestamps
 * (only accepts contiguous 1-frame deltas within +-5% of gMtkDsiPeriodNs, shrinking
 *  polling jitter by 1/64 -> <0.16us precision). */
struct MtkPeriodEstimator {
    static constexpr uint32_t kCap = 64u;
    uint64_t ringNs[kCap];
    uint32_t head;
    uint32_t count;
    uint32_t gen;
    uint32_t updateLogs;
    uint64_t lastSofNs;
    bool converged;
};
static MtkPeriodEstimator gMtkPeriodEst = {};
static volatile uint32_t gMtkPeriodEstGen = 0u;
static inline void mtkPeriodEstReset() {
    __atomic_fetch_add(&gMtkPeriodEstGen, 1u, __ATOMIC_RELEASE);
}
static void mtkRecordSofTimestamp(uint64_t sofCont, uint64_t sofAbs) {
    __atomic_store_n(&gMtkLastSofCont, sofCont, __ATOMIC_RELEASE);
    __atomic_store_n(&gMtkLastSofAbs, sofAbs, __ATOMIC_RELEASE);
    const uint64_t refNs = __atomic_load_n(&gMtkDsiPeriodNs, __ATOMIC_ACQUIRE);
    if (refNs < 4000000ULL || refNs > 40000000ULL) return;
    uint64_t nowNs = 0ULL;
    absolutetime_to_nanoseconds(sofCont, &nowNs);
    const uint32_t curGen = __atomic_load_n(&gMtkPeriodEstGen, __ATOMIC_ACQUIRE);
    if (gMtkPeriodEst.gen != curGen) {
        gMtkPeriodEst.gen = curGen;
        gMtkPeriodEst.head = 0u;
        gMtkPeriodEst.count = 0u;
        gMtkPeriodEst.lastSofNs = 0ULL;
        gMtkPeriodEst.converged = false;
    }
    const uint64_t loNs = (refNs * 19ULL) / 20ULL;
    const uint64_t hiNs = (refNs * 21ULL) / 20ULL;
    const uint64_t dtNs = (gMtkPeriodEst.lastSofNs != 0ULL && nowNs > gMtkPeriodEst.lastSofNs)
        ? (nowNs - gMtkPeriodEst.lastSofNs) : 0ULL;
    if (gMtkPeriodEst.count == 0u || dtNs < loNs || dtNs > hiNs) {
        gMtkPeriodEst.ringNs[0] = nowNs;
        gMtkPeriodEst.head = 1u;
        gMtkPeriodEst.count = 1u;
        gMtkPeriodEst.lastSofNs = nowNs;
        return;
    }
    const uint32_t slot = gMtkPeriodEst.head & (MtkPeriodEstimator::kCap - 1u);
    const uint64_t oldestNs = gMtkPeriodEst.ringNs[slot];
    gMtkPeriodEst.ringNs[slot] = nowNs;
    gMtkPeriodEst.head++;
    gMtkPeriodEst.lastSofNs = nowNs;
    if (gMtkPeriodEst.count < MtkPeriodEstimator::kCap) {
        gMtkPeriodEst.count++;
        return;
    }
    if (nowNs <= oldestNs) return;
    const uint64_t estNs = ((nowNs - oldestNs) + 32ULL) >> 6;
    if (estNs < loNs || estNs > hiNs) return;
    const bool firstConv = !gMtkPeriodEst.converged;
    if (firstConv || ((gMtkPeriodEst.head & 31u) == 0u)) {
        const uint64_t newNs = firstConv ? estNs : ((refNs * 3ULL + estNs + 2ULL) >> 2);
        gMtkPeriodEst.converged = true;
        if (newNs != refNs) {
            __atomic_store_n(&gMtkDsiPeriodNs, newNs, __ATOMIC_RELEASE);
            if (gMtkPeriodEst.updateLogs < 8u) {
                gMtkPeriodEst.updateLogs++;
                IOLog("NativeLegacyDisplay: PeriodEstimator #%u ref=%lluns est64=%lluns -> %lluns\n",
                      gMtkPeriodEst.updateLogs,
                      (unsigned long long)refNs, (unsigned long long)estNs, (unsigned long long)newNs);
            }
        }
    }
}
static int gMtkVbWaitEvt = 0;
static inline void mtkSleepCriticalUs(uint32_t us) {
    assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&gMtkVbWaitEvt),
                                    THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,
                                    us, 0u, kMicrosecondScale);
    thread_block(THREAD_CONTINUE_NULL);
}
static inline void mtkSleepAbsCritical(uint64_t deadlineAbs) {
    assert_wait_deadline_with_leeway(reinterpret_cast<event_t>(&gMtkVbWaitEvt),
                                     THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,
                                     deadlineAbs, 0ULL);
    thread_block(THREAD_CONTINUE_NULL);
}
static bool gMtkZcOn = false;
static bool gMtkDirectBoot = true;
static bool gMtkZcWaitEn = true;
static bool gMtkZcPipeEn = false;
static bool gMtkClearW1C = false;
static bool gMtkSofReady = false;
static bool gMtkOvl1Ready = false;
static uint32_t gMtkWaitMode = 0; /* 0=none, 1=ovl0_intsta(bit1), 2=omutx0(bit16), 3=omutx0(bit0), 4=dmutx0(bit0) */
static int gMtkShownSlot = -1, gMtkPendingSlot = -1;
static uint32_t gMtkShownStride = 0;
static uint64_t gMtkClock = 0;
static uint32_t gMtkFlipCount = 0, gMtkNonContigLogs = 0, gMtkVbTimeouts = 0;
static uint32_t gMtkPinnedCount = 0, gMtkPipeStalls = 0;
static volatile uint32_t gMtkTraceLeft = 0;
static uint64_t gMtkLastFlipTicks = 0;
struct MtkFlipReq {
    int slot;
    uint32_t phys;
    uint32_t stride;
    uint32_t wsWaitUs;
    uint32_t stallUs;
    uint64_t wantWsSeq;
};
static IOLock *gMtkFlipLock = nullptr;
static MtkFlipReq gMtkFlipReq = {};
static bool gMtkFlipPending = false;
static bool gMtkFlipBusy = false;
static bool gMtkFlipReady = false;
static bool gMtkFlipInit = false;
static uint32_t gMtkBootSrc0 = 0x3u, gMtkBootSrc1 = 0x3u;
static uint32_t gMtkBootL0Con0 = 0x21ffu, gMtkBootL0Con1 = 0x21ffu;
static uint32_t gMtkBootL0Pit0 = 0x2e00u, gMtkBootL0Pit1 = 0x2e00u;
static uint32_t gMtkBootL0Addr0 = 0xfc16f000u, gMtkBootL0Addr1 = 0xfc1706d4u;
static uint32_t gMtkBootPeBase = 0xfd619000u;

static IOMemoryMap *mtkMapPage(uint64_t pa) {
    IODeviceMemory *dm = IODeviceMemory::withRange(pa, 0x1000u);
    if (!dm) return nullptr;
    IOMemoryMap *m = dm->map(kIOMapAnywhere | kIOMapInhibitCache);
    dm->release();
    return m;
}

static inline void mtkClearIntsta(volatile uint32_t *reg, uint32_t cur) {
    *reg = gMtkClearW1C ? cur : 0u;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void mtkProbeVblankSource() {
    /* Non-destructive 16ms hardware VBlank/SOF probe: auto-detects W0C vs W1C and live refresh period! */
    auto testReg = [](volatile uint32_t *reg, uint32_t mask, const char *name, bool &outW1c, uint32_t &outPeriodUs) -> bool {
        if (!reg) return false;
        uint32_t init = *reg;
        bool w1c = false;
        *reg = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
        uint32_t after0 = *reg;
        if ((after0 & mask) != 0u) {
            *reg = mask;
            __asm__ volatile("dsb sy" ::: "memory");
            uint32_t after1 = *reg;
            if ((after1 & mask) == 0u) w1c = true;
            else return false;
        }
        uint64_t t0 = mach_continuous_time();
        uint64_t t1 = 0, t2 = 0;
        for (uint32_t i = 0; i < 160u; ++i) {
            if ((*reg & mask) != 0u) {
                t1 = mach_continuous_time();
                *reg = w1c ? mask : 0u;
                __asm__ volatile("dsb sy" ::: "memory");
                break;
            }
            IODelay(100);
        }
        if (!t1) return false;
        for (uint32_t i = 0; i < 160u; ++i) {
            if ((*reg & mask) != 0u) {
                t2 = mach_continuous_time();
                break;
            }
            IODelay(100);
        }
        uint32_t e1 = (uint32_t)tbTicksToUs(t1 - t0);
        uint32_t per = t2 ? (uint32_t)tbTicksToUs(t2 - t1) : 0u;
        IOLog("NativeLegacyDisplay: MT6897 ZC vblank probe %s init=0x%x w1c=%u edge1=%uus period=%uus\n",
              name, init, w1c ? 1u : 0u, e1, per);
        if (per >= 3000u && per <= 25000u) {
            outW1c = w1c;
            outPeriodUs = per;
            return true;
        }
        return false;
    };
    bool w1c = false;
    uint32_t per = 0;
    if (testReg(&gMtkOvl0[0x008 / 4], 0x2u, "ovl0_fme_cpl", w1c, per)) {
        gMtkWaitMode = 1u; gMtkClearW1C = w1c;
        bool sofW1c = false; uint32_t sofPer = 0;
        gMtkSofReady = testReg(&gMtkOvl0[0x008 / 4], 0x1u, "ovl0_fme_sof", sofW1c, sofPer);
        bool o1cW1c = false, o1sW1c = false; uint32_t o1cPer = 0, o1sPer = 0;
        if (gMtkOvl1 &&
            testReg(&gMtkOvl1[0x008 / 4], 0x2u, "ovl1_fme_cpl", o1cW1c, o1cPer) &&
            testReg(&gMtkOvl1[0x008 / 4], 0x1u, "ovl1_fme_sof", o1sW1c, o1sPer) &&
            o1cW1c == w1c && o1sW1c == w1c) {
            gMtkOvl1Ready = true;
        }
    } else if (testReg(&gMtkOmutx0[0x004 / 4], 0x10000u, "omutx0_eof", w1c, per)) {
        gMtkWaitMode = 2u; gMtkClearW1C = w1c;
    } else if (testReg(&gMtkOmutx0[0x004 / 4], 0x1u, "omutx0_sof", w1c, per)) {
        gMtkWaitMode = 3u; gMtkClearW1C = w1c;
    } else if (testReg(&gMtkDmutx0[0x004 / 4], 0x1u, "dmutx0_sof", w1c, per)) {
        gMtkWaitMode = 4u; gMtkClearW1C = w1c;
    } else {
        gMtkWaitMode = 0u;
    }
    IOLog("NativeLegacyDisplay: MT6897 ZC vblank mode=%u sof=%u ovl1=%u w1c=%u period=%uus (~%uHz) waitEn=%u pipe=%u\n",
          gMtkWaitMode, gMtkSofReady ? 1u : 0u, gMtkOvl1Ready ? 1u : 0u, gMtkClearW1C ? 1u : 0u, per, per ? (1000000u / per) : 0u,
          gMtkZcWaitEn ? 1u : 0u, gMtkZcPipeEn ? 1u : 0u);
}

static uint32_t mtkWaitVblank() {
    if (!gMtkZcWaitEn || gMtkWaitMode == 0u) return 0u;
    volatile uint32_t *reg = nullptr;
    uint32_t mask = 0u;
    switch (gMtkWaitMode) {
        case 1u: reg = &gMtkOvl0[0x008 / 4]; mask = 0x2u; break;
        case 2u: reg = &gMtkOmutx0[0x004 / 4]; mask = 0x10000u; break;
        case 3u: reg = &gMtkOmutx0[0x004 / 4]; mask = 0x1u; break;
        case 4u: reg = &gMtkDmutx0[0x004 / 4]; mask = 0x1u; break;
        default: return 0u;
    }
    const bool waitOvl1 = (gMtkWaitMode == 1u && gMtkOvl1Ready && gMtkOvl1 != nullptr);
    volatile uint32_t *reg1 = waitOvl1 ? &gMtkOvl1[0x008 / 4] : nullptr;
    uint64_t t0 = mach_continuous_time();
    /* v20al: Zero-leeway TIMEOUT_URGENCY_SYS_CRITICAL modulo-phase VBlank wait.
     * Eliminates XNU delay_for_interval() +12.5% (+922us) timer coalescing overshoot
     * that caused 23/245 (85.7% of Bilibili->Home) missed FME_SOF latches (16.75ms cascades)! */
    const uint64_t lastSof = __atomic_load_n(&gMtkLastSofCont, __ATOMIC_ACQUIRE);
    if (gMtkWaitMode == 1u && gMtkSofReady && lastSof != 0ULL && t0 >= lastSof) {
        uint64_t perNs = __atomic_load_n(&gMtkDsiPeriodNs, __ATOMIC_ACQUIRE);
        if (perNs == 0ULL) perNs = 8379620ULL;
        if (perNs < 6500000ULL) perNs = 6500000ULL;
        if (perNs > 17000000ULL) perNs = 17000000ULL;
        const uint64_t periodUs = perNs / 1000ULL;
        const uint64_t sinceSofUs = tbTicksToUs(t0 - lastSof);
        if (sinceSofUs <= 1000000ULL) {
            uint64_t sinceSofNs = 0ULL;
            absolutetime_to_nanoseconds(t0 - lastSof, &sinceSofNs);
            const uint64_t phaseNs = sinceSofNs % perNs;
            const uint64_t phaseUs = phaseNs / 1000ULL;
            if (phaseUs >= (periodUs - 750ULL) && phaseUs <= (periodUs - 60ULL) &&
                ((*reg & 0x3u) == 0x2u) && (!reg1 || ((*reg1 & 0x3u) == 0x2u))) {
                mtkClearIntsta(reg, mask);
                if (reg1) mtkClearIntsta(reg1, mask);
                return 0u;
            }
            mtkClearIntsta(reg, mask);
            if (reg1) mtkClearIntsta(reg1, mask);
            const uint64_t targetPhaseNs = perNs - 1050000ULL; /* 1.05ms before SOF = ~710us before FME_CPL */
            if (phaseNs < targetPhaseNs) {
                const uint64_t remNs = targetPhaseNs - phaseNs;
                if (remNs >= 200000ULL) {
                    uint64_t remTicks = 0ULL;
                    nanoseconds_to_absolutetime(remNs, &remTicks);
                    mtkSleepAbsCritical(mach_absolute_time() + remTicks);
                }
            }
        } else {
            mtkClearIntsta(reg, mask);
            if (reg1) mtkClearIntsta(reg1, mask);
        }
    } else {
        mtkClearIntsta(reg, mask);
        if (reg1) mtkClearIntsta(reg1, mask);
    }
    for (uint32_t i = 0; i < 1200u; ++i) {
        if (((*reg & mask) != 0u) && (!reg1 || ((*reg1 & mask) != 0u))) {
            return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);
        }
        mtkSleepCriticalUs(15u);
    }
    if (++gMtkVbTimeouts <= 8u) {
        IOLog("NativeLegacyDisplay: MT6897 ZC vblank wait timeout #%u (mode=%u reg=0x%x reg1=0x%x)\n",
              gMtkVbTimeouts, gMtkWaitMode, *reg, reg1 ? *reg1 : 0u);
    }
    return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);
}

static uint32_t mtkWaitSofLatch() {
    if (!gMtkZcWaitEn || gMtkWaitMode != 1u || !gMtkSofReady || !gMtkOvl0) return 0u;
    volatile uint32_t *reg = &gMtkOvl0[0x008 / 4];
    volatile uint32_t *reg1 = (gMtkOvl1Ready && gMtkOvl1) ? &gMtkOvl1[0x008 / 4] : nullptr;
    uint64_t t0 = mach_continuous_time();
    for (uint32_t i = 0; i < 1000u; ++i) {
        if (((*reg & 0x1u) != 0u) && (!reg1 || ((*reg1 & 0x1u) != 0u))) {
            const uint32_t waited = (uint32_t)tbTicksToUs(mach_continuous_time() - t0);
            mtkClearIntsta(reg, 0x3u);
            if (reg1) mtkClearIntsta(reg1, 0x3u);
            return waited;
        }
        mtkSleepCriticalUs(10u);
    }
    return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);
}

static void mtkFlipPhys(uint32_t pa, uint32_t stride) {
    const uint32_t con0 = gMtkBootL0Con0 & ~0x100u; /* Clear OVL_CON_AEN (bit 8) */
    const uint32_t con1 = gMtkBootL0Con1 & ~0x100u;
    const uint32_t pit  = 0x10000000u | (stride & 0xFFFFu); /* OVL_CONST_BLEND BIT(28) | stride */
    const uint32_t paL  = pa;
    const uint32_t paR  = pa + kMtkRightOff;
    gMtkOvl0[0x030 / 4] = con0;
    gMtkOvl0[0x044 / 4] = pit;
    gMtkOvl0[0xF40 / 4] = paL;
    gMtkOvl0[0x02C / 4] = 0x1u; /* Layer 0 only */
    gMtkOvl1[0x030 / 4] = con1;
    gMtkOvl1[0x044 / 4] = pit;
    gMtkOvl1[0xF40 / 4] = paR;
    gMtkOvl1[0x02C / 4] = 0x1u;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void mtkDrainFlipThread() {
    if (!gMtkFlipReady || !gMtkFlipLock) return;
    uint64_t t0 = mach_continuous_time();
    IOLockLock(gMtkFlipLock);
    while (gMtkFlipBusy && tbTicksToUs(mach_continuous_time() - t0) < 20000ULL) {
        IOLockUnlock(gMtkFlipLock);
        delay_for_interval(200u, 1000u);
        IOLockLock(gMtkFlipLock);
    }
    IOLockUnlock(gMtkFlipLock);
}

static void mtkVblankFlipLoop(void *, wait_result_t) {
    extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);
    int32_t imp = 63;
    (void)thread_policy_set(current_thread(), 3u, &imp, 1u);
    {
        extern int cpu_number(void);
        int c0 = cpu_number();
        int brc = sysctl_thread_bind_cpuid(5);
        IOLog("NativeLegacyDisplay: [pcore] mtkVblankFlipLoop cpu %d->5(now=%d) rc=%d\n", c0, cpu_number(), brc);
    }
    for (;;) {
        IOLockLock(gMtkFlipLock);
        while (!gMtkFlipPending) {
            IOLockSleep(gMtkFlipLock, (void *)&gMtkFlipPending, THREAD_UNINT);
        }
        MtkFlipReq req = gMtkFlipReq;
        gMtkFlipPending = false;
        IOLockUnlock(gMtkFlipLock);
        /* v20al: Pinned to P-core cpu=5 at imp=63 with zero-leeway SYS_CRITICAL VBlank waits!
         * Draw HUD BEFORE mtkWaitVblank so 66KB cache flush never eats into 300us FME_CPL->FME_SOF window! */
        if (gMtkZcOn) {
            mtkDrawFpsHud(req.slot, req.stride);
        }
        if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {
            mtkDsiExitSleep("flip-pipe1");
        }
        const uint32_t vbUs = mtkWaitVblank();
        if (gMtkWaitMode == 1u && gMtkSofReady && gMtkOvl0) {
            mtkClearIntsta(&gMtkOvl0[0x008 / 4], 0x1u);
            if (gMtkOvl1Ready && gMtkOvl1) mtkClearIntsta(&gMtkOvl1[0x008 / 4], 0x1u);
        }
        const uint64_t tFlip0 = mach_continuous_time();
        uint32_t sofUs = 0u;
        uint64_t flipUsInner = 0ULL;
        uint64_t dtPrevUs = 0ULL;
        if (gMtkZcOn) {
            mtkFlipPhys(req.phys, req.stride);
            flipUsInner = tbTicksToUs(mach_continuous_time() - tFlip0);
            sofUs = mtkWaitSofLatch();
            const uint64_t tNowFlip = mach_continuous_time();
            mtkRecordSofTimestamp(tNowFlip, mach_absolute_time());
            dtPrevUs = gMtkLastFlipTicks ? tbTicksToUs(tNowFlip - gMtkLastFlipTicks) : 0ULL;
            gMtkLastFlipTicks = tNowFlip;
            mtkHudRecordFlip(tNowFlip, dtPrevUs);
            if (gMtkZcLock) IOLockLock(gMtkZcLock);
            gMtkShownSlot = req.slot;
            gMtkDirectBoot = false;
            gMtkShownStride = req.stride;
            if (gMtkZcLock) IOLockUnlock(gMtkZcLock);
            tb375fc_backlight_on_frame_presented();
        }
        IOLockLock(gMtkFlipLock);
        gMtkFlipBusy = false;
        IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipBusy, false);
        IOLockUnlock(gMtkFlipLock);

        const uint32_t nFlip = ++gMtkFlipCount;
        bool traceNow = false;
        if (gMtkTraceLeft > 0u) { gMtkTraceLeft = gMtkTraceLeft - 1u; traceNow = true; }
        if (traceNow || nFlip <= 16u || (nFlip % 120u) == 0u) {
            IOLog("NativeLegacyDisplay: ZC flip #%u pipe=1 slot=%d pa=0x%08x stride=%u want=%llu wsWait=%uus stall=%uus vbWait=%uus flip=%lluus sofWait=%uus dt=%lluus\n",
                  nFlip, req.slot, req.phys, req.stride, (unsigned long long)req.wantWsSeq,
                  req.wsWaitUs, req.stallUs, vbUs, (unsigned long long)flipUsInner, sofUs, (unsigned long long)dtPrevUs);
        }
    }
}

static bool mtkEnsureFlipThread() {
    if (gMtkFlipInit) return gMtkFlipReady;
    gMtkFlipInit = true;
    if (!gMtkFlipLock) gMtkFlipLock = IOLockAlloc();
    if (!gMtkFlipLock) return false;
    thread_t th = nullptr;
    if (kernel_thread_start(mtkVblankFlipLoop, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
        gMtkFlipReady = true;
        IOLog("NativeLegacyDisplay: MT6897 ZC Stage-2 VBlank flip thread ready (pipe=%u)\n", gMtkZcPipeEn ? 1u : 0u);
    }
    return gMtkFlipReady;
}

static void mtkDirectToBoot() {
    if (!gMtkZcOn || gMtkDirectBoot) return;
    mtkDrainFlipThread();
    mtkFlipPhys(gMtkBootPeBase, 0x2e00u);
    if (gMtkZcLock) IOLockLock(gMtkZcLock);
    gMtkDirectBoot = true;
    gMtkShownSlot = -1;
    gMtkShownStride = 0;
    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);
}

static void mtkDumpDsiRegs(const char *tag) {
    if (gMtkDsi0) {
        IOLog("NativeLegacyDisplay: MT6897 DSI0[%s] st=0x%x int=0x%x con=0x%x mode=0x%x txrx=0x%x ps=0x%x cphy=0x%x | "
              "v=%u/%u/%u/%u hsa=0x%x hbp=0x%x hfp=0x%x bllp=0x%x csz=0x%x vm=0x%x\n",
              tag, gMtkDsi0[0x000/4], gMtkDsi0[0x00C/4], gMtkDsi0[0x010/4], gMtkDsi0[0x014/4],
              gMtkDsi0[0x018/4], gMtkDsi0[0x01C/4], gMtkDsi0[0x120/4],
              gMtkDsi0[0x020/4], gMtkDsi0[0x024/4], gMtkDsi0[0x028/4], gMtkDsi0[0x02C/4],
              gMtkDsi0[0x050/4], gMtkDsi0[0x054/4], gMtkDsi0[0x058/4], gMtkDsi0[0x05C/4],
              gMtkDsi0[0x060/4], gMtkDsi0[0x200/4]);
    }
    if (gMtkDsi1) {
        IOLog("NativeLegacyDisplay: MT6897 DSI1[%s] st=0x%x int=0x%x con=0x%x mode=0x%x txrx=0x%x ps=0x%x cphy=0x%x | "
              "v=%u/%u/%u/%u hsa=0x%x hbp=0x%x hfp=0x%x bllp=0x%x csz=0x%x vm=0x%x\n",
              tag, gMtkDsi1[0x000/4], gMtkDsi1[0x00C/4], gMtkDsi1[0x010/4], gMtkDsi1[0x014/4],
              gMtkDsi1[0x018/4], gMtkDsi1[0x01C/4], gMtkDsi1[0x120/4],
              gMtkDsi1[0x020/4], gMtkDsi1[0x024/4], gMtkDsi1[0x028/4], gMtkDsi1[0x02C/4],
              gMtkDsi1[0x050/4], gMtkDsi1[0x054/4], gMtkDsi1[0x058/4], gMtkDsi1[0x05C/4],
              gMtkDsi1[0x060/4], gMtkDsi1[0x200/4]);
    }
    IOLog("NativeLegacyDisplay: MT6897 MUTEX[%s] en=(d0=0x%x d1=0x%x o0=0x%x o1=0x%x) curHz=%u pipe=%u\n",
          tag, gMtkDmutx0 ? gMtkDmutx0[0x020/4] : 0u, gMtkDmutx1 ? gMtkDmutx1[0x020/4] : 0u,
          gMtkOmutx0 ? gMtkOmutx0[0x020/4] : 0u, gMtkOmutx1 ? gMtkOmutx1[0x020/4] : 0u,
          gMtkDsiCurHz, gMtkZcPipeEn ? 1u : 0u);
}

static uint64_t mtkMeasureRefreshNs(uint32_t frames = 24u) {
    if (!gMtkOvl0 || frames == 0u) return 0ULL;
    volatile uint32_t *reg = &gMtkOvl0[0x008 / 4];
    mtkClearIntsta(reg, 0x2u);
    uint64_t tStart = 0ULL, tPrev = 0ULL, tLast = 0ULL;
    uint64_t minStepNs = ~0ULL;
    uint32_t edges = 0u;
    for (uint32_t i = 0u; i < 8000u; ++i) {
        if ((*reg & 0x2u) != 0u) {
            tStart = mach_continuous_time();
            tPrev = tStart;
            mtkClearIntsta(reg, 0x2u);
            break;
        }
        delay_for_interval(5u, 1000u);
    }
    if (!tStart) return 0ULL;
    const uint32_t maxAttempts = frames + 12u;
    for (uint32_t k = 0u; k < maxAttempts && edges < frames; ++k) {
        bool got = false;
        for (uint32_t i = 0u; i < 8000u; ++i) {
            if ((*reg & 0x2u) != 0u) {
                const uint64_t tNow = mach_continuous_time();
                mtkClearIntsta(reg, 0x2u);
                uint64_t stepNs = 0ULL;
                absolutetime_to_nanoseconds(tNow - tPrev, &stepNs);
                const uint64_t tPrevEdge = tPrev;
                tPrev = tNow;
                if (stepNs >= 4000000ULL && stepNs <= 40000000ULL) {
                    if (minStepNs != ~0ULL && stepNs > (minStepNs * 3ULL) / 2ULL) {
                        tStart = tNow;
                        tLast = 0ULL;
                        edges = 0u;
                    } else if (minStepNs != ~0ULL && stepNs * 3ULL < minStepNs * 2ULL) {
                        minStepNs = stepNs;
                        tStart = tPrevEdge;
                        tLast = tNow;
                        edges = 1u;
                    } else {
                        if (stepNs < minStepNs) minStepNs = stepNs;
                        tLast = tNow;
                        ++edges;
                    }
                } else {
                    tStart = tNow;
                    tLast = 0ULL;
                    edges = 0u;
                }
                got = true;
                break;
            }
            delay_for_interval(5u, 1000u);
        }
        if (!got) break;
    }
    if (edges == 0u || tLast <= tStart) return 0ULL;
    uint64_t spanNs = 0ULL;
    absolutetime_to_nanoseconds(tLast - tStart, &spanNs);
    return (spanNs + (edges >> 1)) / edges;
}
static uint32_t mtkMeasureRefreshUs() {
    const uint64_t ns = mtkMeasureRefreshNs(24u);
    return ns ? (uint32_t)((ns + 500ULL) / 1000ULL) : 0u;
}

static uint32_t mtkDsiPollIdle(volatile uint32_t *dsi, uint32_t maxUs) {
    if (!dsi) return 0u;
    uint64_t t0 = mach_continuous_time();
    const uint32_t steps = (maxUs + 24u) / 25u;
    for (uint32_t i = 0; i <= steps; ++i) {
        if ((dsi[0x00C / 4] & 0x80000000u) == 0u) {
            return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);
        }
        delay_for_interval(25u, 1000u);
    }
    return 0xFFFFFFFFu;
}

static bool mtkDsiSendCmdDual(uint8_t dataId, uint8_t p0, uint8_t p1) {
    if (!gMtkDsi0 || !gMtkDsi1) return false;
    (void)mtkDsiPollIdle(gMtkDsi0, 20000u);
    (void)mtkDsiPollIdle(gMtkDsi1, 20000u);
    const uint32_t word = ((uint32_t)p1 << 24) | ((uint32_t)p0 << 16) | ((uint32_t)dataId << 8) | 0x00u;
    gMtkDsi0[0xD00 / 4] = word;
    gMtkDsi1[0xD00 / 4] = word;
    gMtkDsi0[0x060 / 4] = (gMtkDsi0[0x060 / 4] & ~0xFFu) | 1u | 0x8000u;
    gMtkDsi1[0x060 / 4] = (gMtkDsi1[0x060 / 4] & ~0xFFu) | 1u | 0x8000u;
    gMtkDsi1[0x010 / 4] |= 0x10u; /* DSI_DUAL_EN */
    __asm__ volatile("dsb sy" ::: "memory");
    gMtkDsi0[0x000 / 4] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    gMtkDsi0[0x000 / 4] = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    gMtkDsi0[0x000 / 4] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t u0 = mtkDsiPollIdle(gMtkDsi0, 20000u);
    uint32_t u1 = mtkDsiPollIdle(gMtkDsi1, 20000u);
    return (u0 != 0xFFFFFFFFu && u1 != 0xFFFFFFFFu);
}

static bool mtkDsiSendVmCmdDual(uint8_t dataId, uint8_t p0, uint8_t p1) {
    if (!gMtkDsi0 || !gMtkDsi1) return false;
    const uint32_t val = ((uint32_t)p1 << 24) | ((uint32_t)p0 << 16) | ((uint32_t)dataId << 8) | 0x21u;
    gMtkDsi0[0x200 / 4] = val;
    gMtkDsi1[0x200 / 4] = val;
    gMtkDsi0[0x00C / 4] &= ~0x20u;
    gMtkDsi1[0x00C / 4] &= ~0x20u;
    __asm__ volatile("dsb sy" ::: "memory");
    gMtkDsi0[0x000 / 4] &= ~0x10000u;
    gMtkDsi1[0x000 / 4] &= ~0x10000u;
    __asm__ volatile("dsb sy" ::: "memory");
    gMtkDsi0[0x000 / 4] |= 0x10000u;
    gMtkDsi1[0x000 / 4] |= 0x10000u;
    __asm__ volatile("dsb sy" ::: "memory");
    bool ok = false;
    for (uint32_t i = 0; i < 1200u; ++i) {
        if ((gMtkDsi0[0x00C / 4] & 0x20u) != 0u) { ok = true; break; }
        delay_for_interval(25u, 1000u);
    }
    gMtkDsi0[0x000 / 4] &= ~0x10000u;
    gMtkDsi1[0x000 / 4] &= ~0x10000u;
    gMtkDsi0[0x00C / 4] &= ~0x20u;
    gMtkDsi1[0x00C / 4] &= ~0x20u;
    __asm__ volatile("dsb sy" ::: "memory");
    return ok;
}

static void mtkApplyDsiTimingsAndPanelHz(uint32_t targetHz, uint8_t cmdDataId, uint32_t *outCmdOk) {
    uint32_t hsa0, hbp0, hfp0, vfp0, hsa1, hbp1, hfp1, vfp1;
    if (targetHz == 144u) {
        hsa0 = gMtkDsiBootHsa0; hbp0 = gMtkDsiBootHbp0; hfp0 = gMtkDsiBootHfp0; vfp0 = gMtkDsiBootVfp0;
        hsa1 = gMtkDsiBootHsa1; hbp1 = gMtkDsiBootHbp1; hfp1 = gMtkDsiBootHfp1; vfp1 = gMtkDsiBootVfp1;
    } else {
        const bool isSyncPulse = ((gMtkDsiBootMode0 & 3u) == 1u);
        const uint32_t newHsa = isSyncPulse ? 20u : 28u;
        const uint32_t newHbp = isSyncPulse ? 256u : 284u;
        const uint32_t newHfp = 260u;
        const uint32_t newVfp = (targetHz == 60u) ? 2076u : 26u;
        hsa0 = newHsa; hbp0 = newHbp; hfp0 = (gMtkDsiBootHfp0 & ~0x7FFFu) | (newHfp & 0x7FFFu); vfp0 = newVfp;
        hsa1 = newHsa; hbp1 = newHbp; hfp1 = (gMtkDsiBootHfp1 & ~0x7FFFu) | (newHfp & 0x7FFFu); vfp1 = newVfp;
    }
    gMtkDsi0[0x050 / 4] = hsa0; gMtkDsi1[0x050 / 4] = hsa1;
    gMtkDsi0[0x054 / 4] = hbp0; gMtkDsi1[0x054 / 4] = hbp1;
    gMtkDsi0[0x058 / 4] = hfp0; gMtkDsi1[0x058 / 4] = hfp1;
    gMtkDsi0[0x028 / 4] = vfp0; gMtkDsi1[0x028 / 4] = vfp1;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint8_t b2 = (targetHz == 144u) ? 0x80u : 0x91u;
    const uint8_t b3 = (targetHz == 144u) ? 0x00u : 0x40u;
    uint32_t cmdOk = 0u;
    if (mtkDsiSendCmdDual(cmdDataId, 0xFFu, 0x10u)) cmdOk |= 1u;
    if (mtkDsiSendCmdDual(cmdDataId, 0xFBu, 0x01u)) cmdOk |= 2u;
    if (mtkDsiSendCmdDual(cmdDataId, 0xB2u, b2))    cmdOk |= 4u;
    if (mtkDsiSendCmdDual(cmdDataId, 0xB3u, b3))    cmdOk |= 8u;
    if (outCmdOk) *outCmdOk = cmdOk;
}
static void mtkDsiStartVdoRegs(void) {
    gMtkDsi0[0x000 / 4] = 0u;
    gMtkDsi1[0x000 / 4] = 0u;
    gMtkDsi0[0x014 / 4] = gMtkDsiBootMode0;
    gMtkDsi1[0x014 / 4] = gMtkDsiBootMode1;
    gMtkDsi1[0x010 / 4] = gMtkDsiBootCon1;
    __asm__ volatile("dsb sy" ::: "memory");
    if (gMtkDmutx0) gMtkDmutx0[0x020 / 4] = 1u;
    if (gMtkOmutx0) gMtkOmutx0[0x020 / 4] = 1u;
    if (gMtkDmutx1) gMtkDmutx1[0x020 / 4] = 1u;
    if (gMtkOmutx1) gMtkOmutx1[0x020 / 4] = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    gMtkDsi0[0x000 / 4] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    gMtkDsi0[0x000 / 4] = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
}
static void mtkDsiExitSleepLocked(const char *why, uint32_t targetHz) {
    if (!__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE)) return;
    if (!gMtkZcOn || !gMtkDsi0 || !gMtkDsi1 || !gMtkDsiSaved) {
        __atomic_store_n(&gMtkDsiInSleep, 0u, __ATOMIC_RELEASE);
        return;
    }
    uint32_t slpOk = 0u, hzOk = 0u;
    if (mtkDsiSendCmdDual(0x05u, 0x11u, 0x00u)) slpOk |= 1u;
    IOSleep(120);
    if (mtkDsiSendCmdDual(0x05u, 0x29u, 0x00u)) slpOk |= 2u;
    IOSleep(20);
    mtkApplyDsiTimingsAndPanelHz(targetHz, 0x15u, &hzOk);
    mtkDsiStartVdoRegs();
    __atomic_store_n(&gMtkDsiInSleep, 0u, __ATOMIC_RELEASE);
    IOSleep(25);
    const uint64_t perNs = mtkMeasureRefreshNs(12u);
    const uint32_t perUs = perNs ? (uint32_t)((perNs + 500ULL) / 1000ULL) : 0u;
    if (perNs >= 4000000ULL && perNs <= 40000000ULL) {
        gMtkDsiCurHz = (1000000u + perUs / 2u) / perUs;
        __atomic_store_n(&gMtkDsiPeriodNs, perNs, __ATOMIC_RELEASE);
        mtkPeriodEstReset();
    }
    IOLog("NativeLegacyDisplay: [dsi-sleep] EXIT(%s) -> %uHz slpOk=0x%x hzOk=0x%x per=%lluns(~%uHz)\n",
          why ? why : "?", targetHz, slpOk, hzOk, (unsigned long long)perNs, gMtkDsiCurHz);
}
static void mtkDsiExitSleep(const char *why) {
    if (!__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE)) return;
    if (gMtkDsiOpLock) IOLockLock(gMtkDsiOpLock);
    mtkDsiExitSleepLocked(why, gMtkBootTargetHz);
    if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);
}
static void mtkDsiEnterSleep(const char *why) {
    if (!gMtkZcOn || !gMtkDsi0 || !gMtkDsi1 || !gMtkDsiSaved) return;
    if (gMtkDsiOpLock) IOLockLock(gMtkDsiOpLock);
    if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {
        if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);
        return;
    }
    bool lockedFlip = false;
    if (gMtkFlipLock) {
        uint64_t tWait = mach_continuous_time();
        IOLockLock(gMtkFlipLock);
        while (gMtkFlipBusy && tbTicksToUs(mach_continuous_time() - tWait) < 25000ULL) {
            IOLockUnlock(gMtkFlipLock);
            delay_for_interval(200u, 1000u);
            IOLockLock(gMtkFlipLock);
        }
        gMtkFlipBusy = true;
        IOLockUnlock(gMtkFlipLock);
        lockedFlip = true;
    }
    (void)mtkWaitVblank();
    gMtkDsi0[0x014 / 4] = 0u;
    gMtkDsi1[0x014 / 4] = 0u;
    gMtkDsi0[0x000 / 4] = 0u;
    gMtkDsi1[0x000 / 4] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t stopUs0 = mtkDsiPollIdle(gMtkDsi0, 50000u);
    const uint32_t stopUs1 = mtkDsiPollIdle(gMtkDsi1, 50000u);
    /* Send MIPI DCS 0x28 (Display Off) + 0x10 (Sleep In) — keep reset/bias/vddio HIGH! */
    uint32_t slpOk = 0u;
    if (mtkDsiSendCmdDual(0x05u, 0x28u, 0x00u)) slpOk |= 1u;
    IOSleep(20);
    if (mtkDsiSendCmdDual(0x05u, 0x10u, 0x00u)) slpOk |= 2u;
    IOSleep(120);
    __atomic_store_n(&gMtkDsiInSleep, 1u, __ATOMIC_RELEASE);
    if (lockedFlip) {
        IOLockLock(gMtkFlipLock);
        gMtkFlipBusy = false;
        IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipBusy, false);
        IOLockUnlock(gMtkFlipLock);
    }
    IOLog("NativeLegacyDisplay: [dsi-sleep] ENTER(%s) stopUs=(%u,%u) cmdOk=0x%x (CMD mode halted, rails kept HIGH)\n",
          why ? why : "?", stopUs0, stopUs1, slpOk);
    if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);
}
static void mtkSwitchDsiRefresh(uint32_t targetHz, uint8_t cmdDataId) {
    if (!gMtkZcOn || !gMtkDsi0 || !gMtkDsi1 || !gMtkDsiSaved) {
        IOLog("NativeLegacyDisplay: MT6897 DSI switch skipped (zc=%u dsi=%p/%p saved=%u)\n",
              gMtkZcOn ? 1u : 0u, (const void *)gMtkDsi0, (const void *)gMtkDsi1, gMtkDsiSaved ? 1u : 0u);
        return;
    }
    if (gMtkDsiOpLock) IOLockLock(gMtkDsiOpLock);
    if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {
        mtkDsiExitSleepLocked("switch-hz", targetHz);
        if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);
        return;
    }
    const uint32_t perBefore = mtkMeasureRefreshUs();
    /* Pause flip thread cleanly during ~2ms VDO stop/restart */
    bool lockedFlip = false;
    if (gMtkFlipLock) {
        uint64_t tWait = mach_continuous_time();
        IOLockLock(gMtkFlipLock);
        while (gMtkFlipBusy && tbTicksToUs(mach_continuous_time() - tWait) < 25000ULL) {
            IOLockUnlock(gMtkFlipLock);
            delay_for_interval(200u, 1000u);
            IOLockLock(gMtkFlipLock);
        }
        gMtkFlipBusy = true;
        IOLockUnlock(gMtkFlipLock);
        lockedFlip = true;
    }
    (void)mtkWaitVblank();
    /* 1. mtk_dsi_stop_vdo_mode: CMD_MODE + START=0 + poll DSI_BUSY==0 */
    gMtkDsi0[0x014 / 4] = 0u;
    gMtkDsi1[0x014 / 4] = 0u;
    gMtkDsi0[0x000 / 4] = 0u;
    gMtkDsi1[0x000 / 4] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t stopUs0 = mtkDsiPollIdle(gMtkDsi0, 50000u);
    const uint32_t stopUs1 = mtkDsiPollIdle(gMtkDsi1, 50000u);
    /* 2. Update HFP/HBP/HSA/VFP (exact stock panel-nt36532-dsi-vdo-tianma.ko timings, same 502MHz PLL!) */
    uint32_t hsa0, hbp0, hfp0, vfp0, hsa1, hbp1, hfp1, vfp1;
    if (targetHz == 144u) {
        hsa0 = gMtkDsiBootHsa0; hbp0 = gMtkDsiBootHbp0; hfp0 = gMtkDsiBootHfp0; vfp0 = gMtkDsiBootVfp0;
        hsa1 = gMtkDsiBootHsa1; hbp1 = gMtkDsiBootHbp1; hfp1 = gMtkDsiBootHfp1; vfp1 = gMtkDsiBootVfp1;
    } else {
        const bool isSyncPulse = ((gMtkDsiBootMode0 & 3u) == 1u);
        const uint32_t newHsa = isSyncPulse ? 20u : 28u;
        const uint32_t newHbp = isSyncPulse ? 256u : 284u;
        const uint32_t newHfp = 260u;
        const uint32_t newVfp = (targetHz == 60u) ? 2076u : 26u;
        hsa0 = newHsa; hbp0 = newHbp; hfp0 = (gMtkDsiBootHfp0 & ~0x7FFFu) | (newHfp & 0x7FFFu); vfp0 = newVfp;
        hsa1 = newHsa; hbp1 = newHbp; hfp1 = (gMtkDsiBootHfp1 & ~0x7FFFu) | (newHfp & 0x7FFFu); vfp1 = newVfp;
    }
    gMtkDsi0[0x050 / 4] = hsa0; gMtkDsi1[0x050 / 4] = hsa1;
    gMtkDsi0[0x054 / 4] = hbp0; gMtkDsi1[0x054 / 4] = hbp1;
    gMtkDsi0[0x058 / 4] = hfp0; gMtkDsi1[0x058 / 4] = hfp1;
    gMtkDsi0[0x028 / 4] = vfp0; gMtkDsi1[0x028 / 4] = vfp1;
    __asm__ volatile("dsb sy" ::: "memory");
    /* 3. Send 4 NT36532 panel switch cmds simultaneously on dual-port (MTK_PANEL_DUAL_PORT) */
    const uint8_t b2 = (targetHz == 144u) ? 0x80u : 0x91u;
    const uint8_t b3 = (targetHz == 144u) ? 0x00u : 0x40u;
    uint32_t cmdOk = 0u;
    if (mtkDsiSendCmdDual(cmdDataId, 0xFFu, 0x10u)) cmdOk |= 1u;
    if (mtkDsiSendCmdDual(cmdDataId, 0xFBu, 0x01u)) cmdOk |= 2u;
    if (mtkDsiSendCmdDual(cmdDataId, 0xB2u, b2))    cmdOk |= 4u;
    if (mtkDsiSendCmdDual(cmdDataId, 0xB3u, b3))    cmdOk |= 8u;
    /* 4. mtk_dsi_start_vdo_mode + mtk_disp_mutex_trigger(4 mutexes) + mtk_dsi_trigger(dsi0) */
    gMtkDsi0[0x000 / 4] = 0u;
    gMtkDsi1[0x000 / 4] = 0u;
    gMtkDsi0[0x014 / 4] = gMtkDsiBootMode0;
    gMtkDsi1[0x014 / 4] = gMtkDsiBootMode1;
    gMtkDsi1[0x010 / 4] = gMtkDsiBootCon1;
    __asm__ volatile("dsb sy" ::: "memory");
    if (gMtkDmutx0) gMtkDmutx0[0x020 / 4] = 1u;
    if (gMtkOmutx0) gMtkOmutx0[0x020 / 4] = 1u;
    if (gMtkDmutx1) gMtkDmutx1[0x020 / 4] = 1u;
    if (gMtkOmutx1) gMtkOmutx1[0x020 / 4] = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    gMtkDsi0[0x000 / 4] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    gMtkDsi0[0x000 / 4] = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    if (lockedFlip) {
        IOLockLock(gMtkFlipLock);
        gMtkFlipBusy = false;
        IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipBusy, false);
        IOLockUnlock(gMtkFlipLock);
    }
    IOSleep(35);
    const uint64_t perAfterNs = mtkMeasureRefreshNs(24u);
    const uint32_t perAfter = perAfterNs ? (uint32_t)((perAfterNs + 500ULL) / 1000ULL) : 0u;
    if (perAfterNs >= 4000000ULL && perAfterNs <= 40000000ULL) {
        gMtkDsiCurHz = (1000000u + perAfter / 2u) / perAfter;
        __atomic_store_n(&gMtkDsiPeriodNs, perAfterNs, __ATOMIC_RELEASE);
        mtkPeriodEstReset();
    }
    IOLog("NativeLegacyDisplay: MT6897 DSI switch -> %uHz (dt=0x%02x) stopUs=(%u,%u) cmdOk=0x%x | period %uus(~%uHz) -> %lluns(%uus,~%uHz)\n",
          targetHz, (unsigned)cmdDataId, stopUs0, stopUs1, cmdOk,
          perBefore, perBefore ? (1000000u / perBefore) : 0u,
          (unsigned long long)perAfterNs, perAfter, perAfter ? (1000000u / perAfter) : 0u);
    mtkDumpDsiRegs("after");
    if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);
}
static void mtkStandbyWorker(void *, wait_result_t) {
    uint32_t seenSeq = 0u;
    for (;;) {
        IOLockLock(gMtkStandbyLock);
        while (seenSeq == __atomic_load_n(&gMtkStandbySeq, __ATOMIC_ACQUIRE)) {
            IOLockSleep(gMtkStandbyLock, (void *)&gMtkStandbySeq, THREAD_UNINT);
        }
        seenSeq = __atomic_load_n(&gMtkStandbySeq, __ATOMIC_ACQUIRE);
        const bool wantOff = (__atomic_load_n(&gMtkStandbyWantOff, __ATOMIC_ACQUIRE) != 0u);
        IOLockUnlock(gMtkStandbyLock);
        if (!gMtkZcOn || !gMtkDsiSaved) continue;
        if (wantOff) {
            /* Wait 300ms for final lock fade-out frames to complete at 120Hz before downclocking/sleeping */
            for (uint32_t w = 0u; w < 15u; ++w) {
                if (__atomic_load_n(&gMtkStandbyWantOff, __ATOMIC_ACQUIRE) == 0u) break;
                IOSleep(20);
            }
            if (__atomic_load_n(&gMtkStandbyWantOff, __ATOMIC_ACQUIRE) == 0u) continue;
            const bool useDsiSleep = (__atomic_load_n(&gMtkDsiSleepMode, __ATOMIC_ACQUIRE) != 0u);
            if (useDsiSleep) {
                mtkDsiEnterSleep("standby");
            } else {
                if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {
                    if (gMtkDsiOpLock) IOLockLock(gMtkDsiOpLock);
                    mtkDsiExitSleepLocked("sleep-mode-off", gMtkDispOff60HzEn ? 60u : gMtkBootTargetHz);
                    if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);
                } else if (gMtkDispOff60HzEn && gMtkDsiCurHz > 65u) {
                    mtkSwitchDsiRefresh(60u, 0x15u);
                }
            }
        } else {
            if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {
                mtkDsiExitSleep("standby-wake");
            } else if (gMtkDsiCurHz < (gMtkBootTargetHz - 5u) || gMtkDsiCurHz > (gMtkBootTargetHz + 5u)) {
                mtkSwitchDsiRefresh(gMtkBootTargetHz, 0x15u);
            }
        }
    }
}
extern "C" void tb375fc_display_standby_notify(bool off);
extern "C" void tb375fc_display_standby_notify(bool off) {
    __atomic_store_n(&native_legacy_panel_off, off ? 1u : 0u, __ATOMIC_RELEASE);
    if (!gMtkStandbyLock) return;
    IOLockLock(gMtkStandbyLock);
    __atomic_store_n(&gMtkStandbyWantOff, off ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gMtkStandbySeq, 1u, __ATOMIC_ACQ_REL);
    IOLockWakeup(gMtkStandbyLock, (void *)&gMtkStandbySeq, false);
    IOLockUnlock(gMtkStandbyLock);
}
extern "C" void tb375fc_dsi_set_sleep_mode(uint32_t on);
extern "C" void tb375fc_dsi_set_sleep_mode(uint32_t on) {
    const uint32_t en = (on != 0u) ? 1u : 0u;
    __atomic_store_n(&gMtkDsiSleepMode, en, __ATOMIC_RELEASE);
    IOLog("NativeLegacyDisplay: [dsi-sleep] mode -> %u (panel_off=%u in_sleep=%u curHz=%u)\n",
          en, (unsigned)__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE),
          (unsigned)__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE), gMtkDsiCurHz);
    if (gMtkStandbyLock && __atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0u) {
        IOLockLock(gMtkStandbyLock);
        __atomic_add_fetch(&gMtkStandbySeq, 1u, __ATOMIC_ACQ_REL);
        IOLockWakeup(gMtkStandbyLock, (void *)&gMtkStandbySeq, false);
        IOLockUnlock(gMtkStandbyLock);
    }
}

extern "C" void tb375fc_dsi_control(uint32_t cmd);
extern "C" void tb375fc_dsi_control(uint32_t cmd) {
    switch (cmd) {
        case 'D': case 'd': {
            const uint32_t per = mtkMeasureRefreshUs();
            IOLog("NativeLegacyDisplay: MT6897 DSI diag period=%uus (~%uHz) pipe=%u\n",
                  per, per ? (1000000u / per) : 0u, gMtkZcPipeEn ? 1u : 0u);
            mtkDumpDsiRegs("diag");
            break;
        }
        case '2': mtkSwitchDsiRefresh(120u, 0x15u); break;
        case 'G': case 'g': mtkSwitchDsiRefresh(120u, 0x23u); break;
        case '6': mtkSwitchDsiRefresh(60u, 0x15u); break;
        case '4': mtkSwitchDsiRefresh(144u, 0x15u); break;
        case 'V': case 'v': {
            uint32_t ok = 0u;
            if (mtkDsiSendVmCmdDual(0x23u, 0xFFu, 0x10u)) ok |= 1u;
            if (mtkDsiSendVmCmdDual(0x23u, 0xFBu, 0x01u)) ok |= 2u;
            if (mtkDsiSendVmCmdDual(0x23u, 0xB2u, 0x91u)) ok |= 4u;
            if (mtkDsiSendVmCmdDual(0x23u, 0xB3u, 0x40u)) ok |= 8u;
            IOLog("NativeLegacyDisplay: MT6897 DSI VM_CMD 120Hz panel cmds ok=0x%x\n", ok);
            mtkDumpDsiRegs("vmcmd");
            break;
        }
        case 'P': case 'p':
            gMtkZcPipeEn = !gMtkZcPipeEn;
            IOLog("NativeLegacyDisplay: MT6897 ZC pipe toggled -> %u\n", gMtkZcPipeEn ? 1u : 0u);
            break;
        case '0':
            gMtkZcPipeEn = false;
            IOLog("NativeLegacyDisplay: MT6897 ZC pipe set -> 0\n");
            break;
        case '1':
            gMtkZcPipeEn = true;
            IOLog("NativeLegacyDisplay: MT6897 ZC pipe set -> 1\n");
            break;
        case 'T': case 't':
            gMtkTraceLeft = 48u;
            IOLog("NativeLegacyDisplay: MT6897 ZC flip trace armed (next 48 flips)\n");
            break;
        case 'H':
            gMtkHudEn = !gMtkHudEn;
            IOLog("NativeLegacyDisplay: [fps-hud] toggled -> %u\n", gMtkHudEn ? 1u : 0u);
            break;
        case 'h': {
            uint32_t fps10 = 0u, lastDt = 0u;
            mtkHudComputeStats(&fps10, &lastDt);
            uint32_t gmhz = (&tb375fc_mali_cur_gpu_mhz) ? tb375fc_mali_cur_gpu_mhz() : 0u;
            IOLog("NativeLegacyDisplay: [fps-hud] en=%u fps=%u.%u dt=%u.%ums gpu=%uMHz flips=%u\n",
                  gMtkHudEn ? 1u : 0u, fps10 / 10u, fps10 % 10u, lastDt / 1000u, (lastDt % 1000u) / 100u,
                  gmhz, gMtkFlipCount);
            break;
        }

        default:
            IOLog("NativeLegacyDisplay: MT6897 DSI unknown cmd=0x%x\n", cmd);
            break;
    }
}

static bool mtkStartDirect(IOMemoryMap *bootMapping) {
    unsigned en = 0;
    PE_parse_boot_argn("mtk-zerocopy", &en, sizeof(en));
    if (en != 1u || !bootMapping) return false;
    unsigned waitArg = 1u;
    PE_parse_boot_argn("mtk-zc-wait", &waitArg, sizeof(waitArg));
    gMtkZcWaitEn = (waitArg != 0u);
    /* v20i: Default Stage-2 VBlank pipelined ZC flip ON (override via mtk-zc-pipe=0) so
     * backboardd renders Frame N+1 in parallel while mtkVblankFlipLoop waits vbWait for Frame N! */
    unsigned pipeArg = 1u;
    PE_parse_boot_argn("mtk-zc-pipe", &pipeArg, sizeof(pipeArg));
    gMtkZcPipeEn = (pipeArg != 0u);
    unsigned hudArg = 1u;
    PE_parse_boot_argn("fps-hud", &hudArg, sizeof(hudArg));
    gMtkHudEn = (hudArg != 0u);
    gMtkOvl0Map = mtkMapPage(0x14402000ULL);
    gMtkOvl1Map = mtkMapPage(0x14602000ULL);
    gMtkOmutx0Map = mtkMapPage(0x14401000ULL);
    gMtkDmutx0Map = mtkMapPage(0x14001000ULL);
    gMtkOmutx1Map = mtkMapPage(0x14601000ULL);
    gMtkDmutx1Map = mtkMapPage(0x14201000ULL);
    gMtkDsi0Map   = mtkMapPage(0x1400D000ULL);
    gMtkDsi1Map   = mtkMapPage(0x1420D000ULL);
    if (!gMtkOvl0Map || !gMtkOvl1Map) {
        IOLog("NativeLegacyDisplay: MT6897 ZC MMIO map failed\n");
        OSSafeReleaseNULL(gMtkOvl0Map); OSSafeReleaseNULL(gMtkOvl1Map);
        OSSafeReleaseNULL(gMtkOmutx0Map); OSSafeReleaseNULL(gMtkDmutx0Map);
        OSSafeReleaseNULL(gMtkOmutx1Map); OSSafeReleaseNULL(gMtkDmutx1Map);
        OSSafeReleaseNULL(gMtkDsi0Map); OSSafeReleaseNULL(gMtkDsi1Map);
        return false;
    }
    gMtkOvl0 = reinterpret_cast<volatile uint32_t *>(gMtkOvl0Map->getVirtualAddress());
    gMtkOvl1 = reinterpret_cast<volatile uint32_t *>(gMtkOvl1Map->getVirtualAddress());
    gMtkOmutx0 = gMtkOmutx0Map ? reinterpret_cast<volatile uint32_t *>(gMtkOmutx0Map->getVirtualAddress()) : nullptr;
    gMtkDmutx0 = gMtkDmutx0Map ? reinterpret_cast<volatile uint32_t *>(gMtkDmutx0Map->getVirtualAddress()) : nullptr;
    gMtkOmutx1 = gMtkOmutx1Map ? reinterpret_cast<volatile uint32_t *>(gMtkOmutx1Map->getVirtualAddress()) : nullptr;
    gMtkDmutx1 = gMtkDmutx1Map ? reinterpret_cast<volatile uint32_t *>(gMtkDmutx1Map->getVirtualAddress()) : nullptr;
    gMtkDsi0   = gMtkDsi0Map   ? reinterpret_cast<volatile uint32_t *>(gMtkDsi0Map->getVirtualAddress())   : nullptr;
    gMtkDsi1   = gMtkDsi1Map   ? reinterpret_cast<volatile uint32_t *>(gMtkDsi1Map->getVirtualAddress())   : nullptr;
    if (gMtkDsi0 && gMtkDsi1) {
        gMtkDsiBootMode0 = gMtkDsi0[0x014 / 4]; gMtkDsiBootMode1 = gMtkDsi1[0x014 / 4];
        gMtkDsiBootCon0  = gMtkDsi0[0x010 / 4]; gMtkDsiBootCon1  = gMtkDsi1[0x010 / 4];
        gMtkDsiBootHsa0  = gMtkDsi0[0x050 / 4]; gMtkDsiBootHbp0  = gMtkDsi0[0x054 / 4];
        gMtkDsiBootHfp0  = gMtkDsi0[0x058 / 4]; gMtkDsiBootVfp0  = gMtkDsi0[0x028 / 4];
        gMtkDsiBootHsa1  = gMtkDsi1[0x050 / 4]; gMtkDsiBootHbp1  = gMtkDsi1[0x054 / 4];
        gMtkDsiBootHfp1  = gMtkDsi1[0x058 / 4]; gMtkDsiBootVfp1  = gMtkDsi1[0x028 / 4];
        gMtkDsiSaved = true;
        mtkDumpDsiRegs("boot");
    }
    uint32_t en0 = gMtkOvl0[0x00C / 4], en1 = gMtkOvl1[0x00C / 4];
    uint32_t roi0 = gMtkOvl0[0x020 / 4], roi1 = gMtkOvl1[0x020 / 4];
    gMtkBootSrc0 = gMtkOvl0[0x02C / 4]; gMtkBootSrc1 = gMtkOvl1[0x02C / 4];
    gMtkBootL0Con0 = gMtkOvl0[0x030 / 4]; gMtkBootL0Con1 = gMtkOvl1[0x030 / 4];
    gMtkBootL0Pit0 = gMtkOvl0[0x044 / 4]; gMtkBootL0Pit1 = gMtkOvl1[0x044 / 4];
    gMtkBootL0Addr0 = gMtkOvl0[0xF40 / 4]; gMtkBootL0Addr1 = gMtkOvl1[0xF40 / 4];
    uint32_t l1Con0 = gMtkOvl0[0x050 / 4], l1Sz0 = gMtkOvl0[0x058 / 4];
    uint32_t l1Off0 = gMtkOvl0[0x05C / 4], l1Pit0 = gMtkOvl0[0x064 / 4];
    uint32_t l1Addr0 = gMtkOvl0[0xF60 / 4], l1Addr1 = gMtkOvl1[0xF60 / 4];
    uint32_t f30_0 = gMtkOvl0[0xF30 / 4], f30_1 = gMtkOvl1[0xF30 / 4];
    gMtkBootPeBase = (uint32_t)bootMapping->getPhysicalAddress();
    IOLog("NativeLegacyDisplay: MT6897 ZC probe en=(0x%x,0x%x) roi=(0x%x,0x%x) src=(0x%x,0x%x) L0(con=0x%x pit=0x%x a=0x%x/0x%x f30=0x%x/0x%x) L1(con=0x%x sz=0x%x off=0x%x pit=0x%x a=0x%x/0x%x) pe=0x%x\n",
          en0, en1, roi0, roi1, gMtkBootSrc0, gMtkBootSrc1,
          gMtkBootL0Con0, gMtkBootL0Pit0, gMtkBootL0Addr0, gMtkBootL0Addr1, f30_0, f30_1,
          l1Con0, l1Sz0, l1Off0, l1Pit0, l1Addr0, l1Addr1, gMtkBootPeBase);
    if (!(en0 & 1u) || !(en1 & 1u) || roi0 != 0x073005cbu || roi1 != 0x073005cbu ||
        (gMtkBootL0Addr1 - gMtkBootL0Addr0) != kMtkRightOff || f30_0 != 0u || f30_1 != 0u) {
        IOLog("NativeLegacyDisplay: MT6897 ZC signature mismatch — keeping CPU blit\n");
        OSSafeReleaseNULL(gMtkOvl0Map); OSSafeReleaseNULL(gMtkOvl1Map);
        OSSafeReleaseNULL(gMtkOmutx0Map); OSSafeReleaseNULL(gMtkDmutx0Map);
        OSSafeReleaseNULL(gMtkOmutx1Map); OSSafeReleaseNULL(gMtkDmutx1Map);
        OSSafeReleaseNULL(gMtkDsi0Map); OSSafeReleaseNULL(gMtkDsi1Map);
        gMtkOvl0 = gMtkOvl1 = gMtkOmutx0 = gMtkDmutx0 = gMtkOmutx1 = gMtkDmutx1 = gMtkDsi0 = gMtkDsi1 = nullptr;
        gMtkDsiSaved = false;
        return false;
    }
    if (!gMtkZcLock) gMtkZcLock = IOLockAlloc();
    if (!gMtkDsiOpLock) gMtkDsiOpLock = IOLockAlloc();
    if (!gMtkStandbyLock) gMtkStandbyLock = IOLockAlloc();
    unsigned off60Arg = 1u;
    PE_parse_boot_argn("disp-off-60hz", &off60Arg, sizeof(off60Arg));
    gMtkDispOff60HzEn = (off60Arg != 0u) ? 1u : 0u;
    unsigned dsiSlpArg = 1u;
    PE_parse_boot_argn("dsi-sleep", &dsiSlpArg, sizeof(dsiSlpArg));
    __atomic_store_n(&gMtkDsiSleepMode, (dsiSlpArg != 0u) ? 1u : 0u, __ATOMIC_RELEASE);
    if (!gMtkStandbyInit && gMtkStandbyLock) {
        gMtkStandbyInit = true;
        thread_t sth = nullptr;
        if (kernel_thread_start(mtkStandbyWorker, nullptr, &sth) == KERN_SUCCESS && sth) {
            thread_deallocate(sth);
        }
    }
    mtkProbeVblankSource();
    gMtkZcOn = true;
    gMtkDirectBoot = true;
    gMtkShownSlot = -1;
    gMtkPendingSlot = -1;
    /* Run 33g: auto-switch dual-DSI NT36532 panel from 144Hz -> native 120Hz at boot
     * (expands H-blanking 2.6x for AP500U/AP501U WGP stylus + 1:1 iPadOS ProMotion match;
     * pass dsi-144hz=1 to keep 144Hz or toggle live via @@TB375FC_DSI:2/6/4@@). */
    unsigned dsi144 = 0u;
    PE_parse_boot_argn("dsi-144hz", &dsi144, sizeof(dsi144));
    gMtkBootTargetHz = (dsi144 != 0u) ? 144u : 120u;
    IOLog("NativeLegacyDisplay: [standby] disp-off-60hz=%u dsi-sleep=%u bootTargetHz=%u\n",
          gMtkDispOff60HzEn, (unsigned)gMtkDsiSleepMode, gMtkBootTargetHz);
    if (dsi144 == 0u && gMtkDsiSaved) {
        mtkSwitchDsiRefresh(120u, 0x15u);
    }
    return true;
}

static void mtkStopDirect() {
    if (!gMtkZcOn) return;
    gMtkZcOn = false;
    mtkDrainFlipThread();
    if (gMtkOvl0 && gMtkOvl1) {
        gMtkOvl0[0x030 / 4] = gMtkBootL0Con0;
        gMtkOvl0[0x044 / 4] = gMtkBootL0Pit0;
        gMtkOvl0[0xF40 / 4] = gMtkBootL0Addr0;
        gMtkOvl0[0x02C / 4] = gMtkBootSrc0;
        gMtkOvl1[0x030 / 4] = gMtkBootL0Con1;
        gMtkOvl1[0x044 / 4] = gMtkBootL0Pit1;
        gMtkOvl1[0xF40 / 4] = gMtkBootL0Addr1;
        gMtkOvl1[0x02C / 4] = gMtkBootSrc1;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if (gMtkZcLock) IOLockLock(gMtkZcLock);
    gMtkShownSlot = -1; gMtkPendingSlot = -1; gMtkDirectBoot = true;
    MtkZcSlot old[kMtkZcSlots];
    for (unsigned k = 0; k < kMtkZcSlots; ++k) { old[k] = gMtkZcSlots[k]; gMtkZcSlots[k] = {}; }
    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);
    for (unsigned k = 0; k < kMtkZcSlots; ++k) {
        if (old[k].hudMap) old[k].hudMap->release();
        if (old[k].memory) { old[k].memory->complete(); old[k].memory->release(); }
        if (old[k].surface) old[k].surface->release();
    }
    OSSafeReleaseNULL(gMtkOvl0Map); OSSafeReleaseNULL(gMtkOvl1Map);
    OSSafeReleaseNULL(gMtkOmutx0Map); OSSafeReleaseNULL(gMtkDmutx0Map);
    OSSafeReleaseNULL(gMtkOmutx1Map); OSSafeReleaseNULL(gMtkDmutx1Map);
    OSSafeReleaseNULL(gMtkDsi0Map); OSSafeReleaseNULL(gMtkDsi1Map);
    gMtkOvl0 = gMtkOvl1 = gMtkOmutx0 = gMtkDmutx0 = gMtkOmutx1 = gMtkDmutx1 = gMtkDsi0 = gMtkDsi1 = nullptr;
    gMtkDsiSaved = false;
}

static int mtkDirectSlot(OSObject *surface, IOMemoryDescriptor *memory, uint32_t stride, uint64_t allocation) {
    ++gMtkClock;
    for (unsigned k = 0; k < kMtkZcSlots; ++k) {
        if (gMtkZcSlots[k].surface == surface && gMtkZcSlots[k].memory == memory) {
            gMtkZcSlots[k].used = gMtkClock;
            gMtkZcSlots[k].stride = stride;
            return (int)k;
        }
    }
    int pick = -1;
    for (unsigned k = 0; k < kMtkZcSlots; ++k) {
        if ((int)k == gMtkShownSlot || (int)k == gMtkPendingSlot) continue;
        if (pick < 0 || !gMtkZcSlots[k].surface ||
            (gMtkZcSlots[pick].surface && gMtkZcSlots[k].used < gMtkZcSlots[pick].used)) {
            pick = (int)k;
        }
    }
    if (pick < 0) return -1;
    if (memory->prepare() != kIOReturnSuccess) return -1;
    IOByteCount segLen = 0;
    const addr64_t pa = memory->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (pa < 0x40000000ULL || (pa & 0xFFFULL) != 0ULL || segLen < allocation || (pa + allocation) > 0x100000000ULL) {
        memory->complete();
        if (++gMtkNonContigLogs <= 12u) {
            IOLog("NativeLegacyDisplay: MT6897 ZC skip non-contig surf=%p pa=0x%llx segLen=%llu need=%llu (CPU blit fallback)\n",
                  surface, (unsigned long long)pa, (unsigned long long)segLen, (unsigned long long)allocation);
        }
        return -1;
    }
    surface->retain();
    memory->retain();
    IOMemoryMap *hudMap = memory->map(kIOMapAnywhere | kIOMapCopybackCache);
    OSObject *oldSurf = nullptr;
    IOMemoryDescriptor *oldMem = nullptr;
    IOMemoryMap *oldHudMap = nullptr;
    if (gMtkZcLock) IOLockLock(gMtkZcLock);
    oldSurf = gMtkZcSlots[pick].surface;
    oldMem = gMtkZcSlots[pick].memory;
    oldHudMap = gMtkZcSlots[pick].hudMap;
    gMtkZcSlots[pick] = { surface, memory, hudMap, (uint32_t)pa, stride, gMtkClock };
    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);
    if (oldHudMap) oldHudMap->release();
    if (oldMem) { oldMem->complete(); oldMem->release(); }
    if (oldSurf) oldSurf->release();
    if (!oldSurf) ++gMtkPinnedCount;
    IOLog("NativeLegacyDisplay: MT6897 ZC pinned slot[%d] surf=%p pa=0x%08x segLen=%llu stride=%u pinned=%u\n",
          pick, surface, (uint32_t)pa, (unsigned long long)segLen, stride, gMtkPinnedCount);
    return pick;
}

static bool mtkSnapshot(IOMemoryMap *bootMapping, uint32_t width, uint32_t height) {
    if (!gMtkZcOn || gMtkDirectBoot || !bootMapping || !gMtkZcLock) return false;
    IOMemoryDescriptor *srcMem = nullptr;
    uint32_t srcStride = 0;
    IOLockLock(gMtkZcLock);
    if (!gMtkDirectBoot && gMtkShownSlot >= 0 && gMtkShownSlot < (int)kMtkZcSlots && gMtkZcSlots[gMtkShownSlot].memory) {
        srcMem = gMtkZcSlots[gMtkShownSlot].memory;
        srcStride = gMtkShownStride ? gMtkShownStride : gMtkZcSlots[gMtkShownSlot].stride;
        srcMem->retain();
    }
    IOLockUnlock(gMtkZcLock);
    if (!srcMem || !srcStride) return false;
    PE_Video video = {};
    if (PE_current_console(&video) || video.v_width != width || video.v_height != height) {
        srcMem->release();
        return false;
    }
    uint64_t needBytes = (uint64_t)srcStride * height;
    IOMemoryMap *srcMap = srcMem->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
    if (srcMap && srcMap->getVirtualAddress() && srcMap->getLength() >= needBytes) {
        flush_dcache64((addr64_t)srcMap->getVirtualAddress(), (unsigned)needBytes, false);
        const uint8_t *inBase = reinterpret_cast<const uint8_t *>(srcMap->getVirtualAddress());
        uint8_t *outBase = reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress());
        const uint32_t pairs = width >> 1;
        for (uint32_t y = 0; y < height && (uint64_t)(y + 1u) * video.v_rowBytes <= bootMapping->getLength(); ++y) {
            const uint64_t *in64 = reinterpret_cast<const uint64_t *>(inBase + (uint64_t)y * srcStride);
            uint64_t *out64 = reinterpret_cast<uint64_t *>(outBase + (uint64_t)y * video.v_rowBytes);
            for (uint32_t p = 0; p < pairs; ++p) out64[p] = in64[p] | 0xFF000000FF000000ULL;
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }
    OSSafeReleaseNULL(srcMap);
    srcMem->release();
    return true;
}
class NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeLegacyDisplay)
    IOMemoryMap *bootMapping=nullptr;
    void *shadow=nullptr;uint64_t shadowBytes=0;bool shadowValid=false;
    bool primary=false;
    bool logicalPM=false;
    bool transferred=false;
    // Every request the validator accepted and the family has not retired yet. A client may submit swap N+1 while swap N is still on the GPU
    // (int-131: swap 3 was validated during swap 2's GPU copy and one remembered pointer lost swap 2, which then never retired and left
    // every wait on it busy), so more than one can be pending.
    const OriginalLegacySwapRequest *validated[8]={};
    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if(!request)return false;
        for(auto entry: validated)if(entry==request)return true;
        return false;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {for(unsigned i=0;i<8;++i)if(validated[i]==request){validated[i]=nullptr;validatedAt[i]=0;validatedWsSeq[i]=0;traceRequestIds[i]=0;}}
    uint64_t traceRequestIds[8];
    uint64_t traceNextRequest=0;
    uint64_t traceId(const OriginalLegacySwapRequest *r) {for(unsigned i=0;i<8;++i)if(validated[i]==r){if(!traceRequestIds[i])traceRequestIds[i]=++traceNextRequest;return traceRequestIds[i];}return 0;}
    uint64_t validatedAt[8];   // no initializer: IOKit objects are allocated zeroed, and a member memset would push the constructor's call to the original C2 out of the binding check's window
    uint64_t validatedWsSeq[8];
    const OriginalLegacySwapRequest *halfRequest;
    uint64_t halfLength;
    bool halfRetired;
    uint64_t validatedSeq(const OriginalLegacySwapRequest *request) const {
        for(unsigned i=0;i<8;++i)if(validated[i]==request)return validatedWsSeq[i];
        return 0;
    }
    static uint64_t nowUs() {uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
    unsigned validatedCount() const {unsigned n=0;for(auto entry: validated)if(entry)++n;return n;}
    void stat(unsigned index) {native_legacy_swapstat[index]=native_legacy_swapstat[index]+1;}
    void note(unsigned event,int slot,const OriginalLegacySwapRequest *request) {
        if(&native_gpu_trace_enabled && native_gpu_trace_enabled()) {
            OSObject *surface=nullptr;
            if(request)memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
            IOMemoryDescriptor *memory=surface?native_legacy_surface_descriptor(surface):nullptr;
            uint64_t physical=0;
            // Validation precedes prepare(). Only a retained direct slot owns wired pages.
            for(const auto &wired:directSlots)if(wired.surface==surface && wired.memory==memory){physical=wired.physical;break;}
            gpuTraceEvent(GpuTraceDisplay,0,traceId(request),event,uint64_t(uintptr_t(request)),uint64_t(uintptr_t(surface)),physical,
                          slot,shownSlot,pendingSlot,validatedCount());
            if(surface && (event==1 || event==4))gpuTraceEvent(GpuTraceDisplaySurface,0,traceId(request),physical,native_legacy_surface_width(surface),
                native_legacy_surface_height(surface),native_legacy_surface_stride(surface),native_legacy_surface_format(surface),
                native_legacy_surface_allocation(surface),memory?memory->getLength():0);
        }
        uint32_t submitted=0,retired=0;uint32_t outstanding=0;
        if(&native_adreno_fences && native_adreno_fences(&submitted,&retired)){const int32_t d=int32_t(submitted-retired);outstanding=d>0?(d>255?255:uint32_t(d)):0;}
        if(!native_legacy_ring_cap)return;
        const uint32_t n=native_legacy_ring_count;volatile uint64_t *at=native_legacy_ring[n&(native_legacy_ring_cap-1)];
        at[0]=nowUs();
        at[1]=uint64_t(event)<<56|uint64_t(slot+1)<<48|uint64_t(validatedCount()&255)<<40|uint64_t(outstanding)<<24|((uintptr_t(request)>>4)&0xffffff);
        native_legacy_ring_count=n+1;
    }
    // Microseconds since this request was validated, 0 when it is not tracked.
    uint64_t sinceValidated(const OriginalLegacySwapRequest *request) const {
        for(unsigned i=0;i<8;++i)if(validated[i]==request && validatedAt[i])return nowUs()-validatedAt[i];
        return 0;
    }
    void noteFlipDelay(const OriginalLegacySwapRequest *request) {
        const uint64_t us=sinceValidated(request);
        if(!us)return;
        native_legacy_swapstat[14]=native_legacy_swapstat[14]+uint32_t(us);
        if(us>native_legacy_swapstat[13])native_legacy_swapstat[13]=uint32_t(us>0xffffffffull?0xffffffffull:us);
        if(us>100000) {
            stat(12);
            if(!native_legacy_snap_count && native_legacy_ring_cap) {
                const uint32_t n=native_legacy_ring_count;
                for(unsigned i=0;i<64;++i) {
                    const uint32_t from=n>=64?n-64+i:i;
                    const uint32_t mask=native_legacy_ring_cap-1;native_legacy_snap[i][0]=from<n?native_legacy_ring[from&mask][0]:0;native_legacy_snap[i][1]=from<n?native_legacy_ring[from&mask][1]:0;
                }
                native_legacy_snap_count=1;
            }
        }
    }
    void addValidated(const OriginalLegacySwapRequest *request) {
        if(isValidated(request))return;
        const uint64_t wsSeq = (&tb375fc_mali_ws_submitted_seq) ? tb375fc_mali_ws_submitted_seq() : 0ULL;
        for(unsigned i=0;i<8;++i)if(!validated[i]){validated[i]=request;validatedAt[i]=nowUs();validatedWsSeq[i]=wsSeq;return;}
        validated[0]=request;validatedAt[0]=nowUs();validatedWsSeq[0]=wsSeq;
    }
    const OriginalLegacySwapRequest *gpuRequest=nullptr;
    uint64_t gpuTraceRequest=0;
    uint64_t gpuLength=0;
    bool gpuBypass=false;
    // The swap of the frame the GPU client is copying already retired (boot-arg early-retire, default 1). Retiring the offered
    // swap releases the frame shown before it, whose copy has finished (transferred held this one back); the offered frame itself stays
    // in use until the next swap retires, so the compositor never writes a frame the GPU is still reading.
    bool gpuRetired=false;
    // How a half-float surface is encoded (boot-arg fb-half=2: values already sRGB-encoded), as the GPU client converts it.
    static uint32_t halfOfferFormat() {
        unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
        return mode==2?NGP_RGBA16F_ENCODED:NGP_RGBA16F_LINEAR;
    }
    // The refresh tick runs on the family's work loop, the loop of the command gate that registers and removes the vsync clients, so the
    // client queue (kLegacyVsyncClients) never changes while the sender walks it.
    IOTimerEventSource *vsyncTimer=nullptr;
    uint64_t vsyncInterval=0,vsyncNext=0;
    unsigned vsyncHz=0;
    bool vsyncArmed=false;
    // Direct scanout state, used on the work loop only. DPU 9.2 inside the MDP block (0xae01000): VIG 0 and 1 at 0x4000 and 0x6000 (source
    // address 0 at +0x14, stride 0 at +0x24; VIG 1 takes the right half through its own source x), CTL 0 at 0x15000 (flush at +0x18, VIG 0
    // and 1 are bits 0 and 1). i562: a flush of the two pipes latched within 5.4 ms with no start (the panel refreshes by itself).
    struct DirectSlot {OSObject *surface;IOMemoryDescriptor *memory;uint32_t iova;uint64_t used,physical;};
    static constexpr unsigned kDirectSlots=4;
    DirectSlot directSlots[kDirectSlots]={};
    IOMemoryMap *mdpMap=nullptr;
    volatile uint32_t *mdp=nullptr;
    uint64_t *directPages=nullptr;
    IOTimerEventSource *latchTimer=nullptr;
    const OriginalLegacySwapRequest *latchRequest=nullptr;
    uint64_t latchStart=0,directClock=0;
    int shownSlot=-1,pendingSlot=-1;
    uint32_t shownStride=0;
    // Keep the first successful fence snapshot for this request across pending and busy polls.
    const OriginalLegacySwapRequest *fenceFor=nullptr;
    uint32_t fenceTarget=0;
    uint64_t fenceSince=0;
    bool fenceCaptured=false,fenceSlow=false;
    IOTimerEventSource *fenceTimer=nullptr;
    bool directOn=false,directBoot=true;
    static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018,kBootIova=0xb8000000U,kBootStride=0x2fa0;
    void startDirect() {
        if (primary && mtkStartDirect(bootMapping)) { gDirectDisplay = this; return; }
        unsigned mode=0;PE_parse_boot_argn("dpu-scanout",&mode,sizeof(mode));
        if(mode<2 || !&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state>>31) || !primary)return;
        IODeviceMemory *memory=IODeviceMemory::withRange(0xae01000,0x8f000);
        mdpMap=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(memory)memory->release();
        directPages=static_cast<uint64_t *>(IOMallocData(8192*sizeof(uint64_t)));
        IOWorkLoop *loop=getWorkLoop();
        latchTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::latchFired):nullptr;
        fenceTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;
        if(!mdpMap || !directPages || !latchTimer || !fenceTimer || loop->addEventSource(fenceTimer)!=kIOReturnSuccess || loop->addEventSource(latchTimer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(mdpMap);OSSafeReleaseNULL(latchTimer);OSSafeReleaseNULL(fenceTimer);
            if(directPages){IOFreeData(directPages,8192*sizeof(uint64_t));directPages=nullptr;}
            return;
        }
        mdp=reinterpret_cast<volatile uint32_t *>(mdpMap->getVirtualAddress());
        directOn=true;gDirectDisplay=this;
    }
    // The diagnostic screenshot reads the boot memory, which the display no longer scans: draw the surface on screen into it (rows of the
    // visible width) so the picture shows what the panel shows.
    friend void native_legacy_direct_snapshot(void);
    void snapshot() {
        if (gMtkZcOn && !gMtkDirectBoot && bootMapping) {
            uint32_t w = 0, h = 0; getDisplayDimensions(&w, &h);
            if (mtkSnapshot(bootMapping, w, h)) return;
        }
        if(!directOn || directBoot || shownSlot<0 || !bootMapping || !shownStride)return;
        IOMemoryDescriptor *source=directSlots[shownSlot].memory;
        PE_Video video={};uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        if(!source || PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() || video.v_width!=width || video.v_height!=height)return;
        uint8_t *out=reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress());
        for(uint32_t y=0;y<height && uint64_t(y+1)*video.v_rowBytes<=bootMapping->getLength();++y)
            if(source->readBytes(uint64_t(y)*shownStride,out+uint64_t(y)*video.v_rowBytes,uint64_t(width)*4)!=uint64_t(width)*4)return;
    }
    void flip(uint32_t iova,uint32_t stride) {
        shownStride=stride;
        for(uint32_t vig:kVig){mdp[(vig+0x14)/4]=iova;mdp[(vig+0x24)/4]=stride&0xffff;}
        __asm__ volatile("dsb sy" ::: "memory");
        mdp[kCtlFlush/4]=0x3;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    // The slot that holds this surface, mapping it into a free one (never the one on screen or the one waiting to latch) the first time.
    int directSlot(OSObject *surface,IOMemoryDescriptor *memory) {
        ++directClock;
        int pick=-1;
        for(unsigned k=0;k<kDirectSlots;++k)if(directSlots[k].surface==surface && directSlots[k].memory==memory){directSlots[k].used=directClock;return int(k);}
        for(unsigned k=0;k<kDirectSlots;++k) {
            if(int(k)==shownSlot || int(k)==pendingSlot)continue;
            if(pick<0 || !directSlots[k].surface || (directSlots[pick].surface && directSlots[k].used<directSlots[pick].used))pick=int(k);
        }
        if(pick<0)return -1;
        DirectSlot &slot=directSlots[pick];
        if(slot.surface) {
            slot.memory->complete();OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);
            native_legacy_direct[6]=native_legacy_direct[6]+1;
        }
        if(memory->getLength()>8192ull*4096 || memory->prepare()!=kIOReturnSuccess){native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        unsigned count=0;bool ok=true;
        for(IOByteCount offset=0;offset<memory->getLength() && ok;) {
            IOByteCount length=0;
            const addr64_t pa=memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!pa || (pa&0xfff) || !length){ok=false;break;}
            for(IOByteCount at=0;at<length && offset+at<memory->getLength();at+=4096)directPages[count++]=pa+at;
            offset+=length;
        }
        const uint32_t iova=ok?native_ufs_dpu_map(unsigned(pick),directPages,count):0;
        if(!iova){memory->complete();native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        surface->retain();memory->retain();
        slot={surface,memory,iova,directClock,directPages[0]};
        native_legacy_direct[1]=native_legacy_direct[1]+1;
        return pick;
    }
    // A provider's failed query is not completion. Poll without blocking the display work loop;
    // a slow GPU leaves the previous frame on screen until completion or family cancellation.
    bool traceGpuComplete=false;
    bool gpuWrote(const OriginalLegacySwapRequest *request) {
        traceGpuComplete=false;
        if(fenceFor!=request) {
            fenceFor=request;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;
        }
        uint32_t submitted=0,retired=0,detail[3]={0,0,4};
        // Preserve the CPU-only backend when no GPU fence interface is linked.
        if(!&native_adreno_fences_detail && !&native_adreno_fences) {
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),0,0,0,0,0,0,0,4);return true;
        }
        const bool known=&native_adreno_fences_detail?native_adreno_fences_detail(&submitted,&retired,detail):
            (&native_adreno_fences && native_adreno_fences(&submitted,&retired));
        if(known && !fenceCaptured) {
            fenceTarget=submitted;fenceCaptured=true;
        }
        if(known && int32_t(retired-fenceTarget)>=0) {
            traceGpuComplete=true;
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),1,fenceTarget,submitted,retired,0,detail[0],detail[1],detail[2]);
            if(fenceSince)note(3,-1,request);
            if(fenceSince) {
                uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
                const uint32_t us=uint32_t(ns/1000);
                native_legacy_direct[10]=native_legacy_direct[10]+us;
                if(us>native_legacy_direct[11])native_legacy_direct[11]=us;
                if(us>=8000)native_legacy_direct[13]=native_legacy_direct[13]+1;
            }
            fenceFor=nullptr;return true;
        }
        if(!fenceSince) {fenceSince=mach_absolute_time();native_legacy_direct[9]=native_legacy_direct[9]+1;stat(6);note(2,-1,request);}
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
        if(ns>=250000000ull && !fenceSlow) {
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),2,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
            native_legacy_direct[12]=native_legacy_direct[12]+1;
            fenceSlow=true;
        }
        gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),known?3:4,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
        fenceTimer->setTimeoutUS(200);
        return false;
    }
    static void fenceFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->fenceTick();}
    void fenceTick() {transferred=false;NativeLegacyDisplay::kickSwapQueue();}
    static void latchFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->latchTick();}
    void latchTick() {
        if(!latchRequest)return;
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-latchStart,&ns);
        gpuTraceEvent(GpuTraceDisplayLatch,0,traceId(latchRequest),mdp[kCtlFlush/4],ns,shownSlot,pendingSlot);
        if((mdp[kCtlFlush/4]&0x3) && ns<50000000ull){latchTimer->setTimeoutUS(500);return;}
        if(ns>=50000000ull)native_legacy_direct[3]=native_legacy_direct[3]+1;
        const uint32_t us=uint32_t(ns/1000);
        if(us>native_legacy_direct[4])native_legacy_direct[4]=us;
        native_legacy_direct[5]=native_legacy_direct[5]+us;
        shownSlot=pendingSlot;pendingSlot=-1;
        stat(10);note(5,shownSlot,latchRequest);
        const OriginalLegacySwapRequest *request=latchRequest;latchRequest=nullptr;
        finishTransfer(request,true);
    }
    // Back to the boot loader's memory (the blank frame and the copy are drawn there).
    void directToBoot() {
        if(!directOn || directBoot)return;
        flip(kBootIova,kBootStride);directBoot=true;shownSlot=-1;
        native_legacy_direct[8]=native_legacy_direct[8]+1;
    }
    bool vsyncWanted() const {
        const void *head=nullptr;memcpy(&head,reinterpret_cast<const unsigned char *>(this)+kLegacyVsyncClients,sizeof(head));return head;
    }
    // Selector 72's registration of a vsync client ends in kickSwapQueue (slot 290), which arms the tick; the tick stops by itself once
    // the last client is removed.
    void syncHwVsyncInterval() {
        if (!gMtkZcOn || vsyncHz != 120u || gMtkDsiCurHz < 115u || gMtkDsiCurHz > 125u) return;
        const uint64_t perNs = __atomic_load_n(&gMtkDsiPeriodNs, __ATOMIC_ACQUIRE);
        if (perNs >= 7800000ULL && perNs <= 9000000ULL) {
            uint64_t hwInt = 0;
            nanoseconds_to_absolutetime(perNs, &hwInt);
            if (hwInt > 0 && hwInt != vsyncInterval) {
                vsyncInterval = hwInt;
                if (__atomic_fetch_add(&gMtkVsyncLockLogs, 1u, __ATOMIC_RELAXED) < 4u) {
                    IOLog("NativeLegacyDisplay: VSync HW-locked period=%lluns (abs=%llu, hz=%u)\n",
                          (unsigned long long)perNs, (unsigned long long)hwInt, vsyncHz);
                }
            }
        }
    }
    uint64_t phaseLockVsyncNext(uint64_t now, uint64_t next) const {
        if (!gMtkZcOn || vsyncHz != 120u || gMtkDsiCurHz < 115u || gMtkDsiCurHz > 125u || vsyncInterval == 0) return next;
        const uint64_t sof = __atomic_load_n(&gMtkLastSofAbs, __ATOMIC_ACQUIRE);
        if (sof == 0 || now < sof || (now - sof) > vsyncInterval * 12ULL) return next;
        /* v20: Wake backboardd 1.8ms BEFORE FME_SOF (~1.45ms before FME_CPL, tunable via
         * vsync-lead-us=0..3500) so CPU prep overlaps OVL scanout of Swap N-1, giving heavy
         * blur GPU passes (5.0-7.2ms) +1.8ms headroom to hit 120Hz with zero tearing/race! */
        static uint32_t sLeadUs = 0xFFFFFFFFu;
        if (sLeadUs == 0xFFFFFFFFu) {
            uint32_t lv = 1800u;
            if (PE_parse_boot_argn("vsync-lead-us", &lv, sizeof(lv)) && lv <= 3500u) sLeadUs = lv;
            else sLeadUs = 1800u;
            IOLog("NativeLegacyDisplay: VSync phase lead=%uus\n", sLeadUs);
        }
        uint64_t offAbs = 0;
        uint64_t phaseOrigin = sof;
        if (sLeadUs > 0u) {
            nanoseconds_to_absolutetime((uint64_t)sLeadUs * 1000ULL, &offAbs);
            phaseOrigin = (sof > offAbs) ? (sof - offAbs) : sof;
        } else {
            nanoseconds_to_absolutetime(250000ULL, &offAbs);
            phaseOrigin = sof + offAbs;
        }
        if (next < phaseOrigin) return next;
        const uint64_t rem = (next - phaseOrigin) % vsyncInterval;
        int64_t err = (rem <= (vsyncInterval >> 1))
            ? -(int64_t)rem
            : (int64_t)(vsyncInterval - rem);
        const int64_t maxStep = (int64_t)(vsyncInterval >> 2);
        if (err > maxStep) err = maxStep;
        if (err < -maxStep) err = -maxStep;
        const uint64_t adj = (uint64_t)((int64_t)next + err);
        return (adj >= now + (vsyncInterval >> 1)) ? adj : next;
    }
    void armVsync() {
        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;
        syncHwVsyncInterval();
        const uint64_t now=mach_absolute_time();
        vsyncArmed=true;vsyncNext=phaseLockVsyncNext(now,now+vsyncInterval);
        vsyncTimer->wakeAtTime(vsyncNext);native_legacy_vsync_observed(0,vsyncHz);
    }
    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}
    void vsyncTick() {
        vsyncArmed=false;
        if(!vsyncTimer)return;
        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}
        syncHwVsyncInterval();
        const uint64_t now=mach_absolute_time();
        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);
        native_legacy_vsync_observed(1,vsyncHz);
        vsyncNext+=vsyncInterval;
        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}
        vsyncNext=phaseLockVsyncNext(now,vsyncNext);
        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);
    }
    void startVsync() {
        unsigned hz=native_legacy_refresh_hz();
        if(!hz || hz>240 || !primary || !bootMapping || vsyncTimer)return;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return;
        IOTimerEventSource *timer=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::vsyncFired);
        if(!timer)return;
        if(loop->addEventSource(timer)!=kIOReturnSuccess){timer->release();return;}
        nanoseconds_to_absolutetime(1000000000ull/hz,&vsyncInterval);
        vsyncHz=hz;vsyncTimer=timer;native_legacy_vsync_observed(4,hz);
        // A client may already have registered: arm under the gate, like the registration does.
        loop->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->armVsync();return kIOReturnSuccess;
        },this);
    }
    void stopVsync() {
        if(!vsyncTimer)return;
        vsyncTimer->cancelTimeout();
        if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vsyncTimer);
        OSSafeReleaseNULL(vsyncTimer);vsyncArmed=false;
    }
public:
    // Called by the GPU client's completion (any thread): the swap is finished on the framebuffer's work loop.
    void kickVsyncFromWake() { armVsync(); }
    void gpuComplete(int status) {
        struct Args {NativeLegacyDisplay *display;int status;} args={this,status};
        IOWorkLoop *loop=getWorkLoop();
        auto action=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            Args *a=static_cast<Args *>(a0);a->display->finishGpuSwap(a->status);return kIOReturnSuccess;
        };
        if(loop)loop->runAction(action,this,&args);else finishGpuSwap(status);
    }
    static void halfPresenterLoop(void *, wait_result_t) {
        extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);
        int32_t imp = 63; /* Prefer P-cores without hard-pinning contention */
        (void)thread_policy_set(current_thread(), 3u, &imp, 1u);
        uint32_t timingLogs = 0;
        for (;;) {
            IOLockLock(gHalfPresLock);
            while (!gHalfPresPending) {
                IOLockSleep(gHalfPresLock, (void *)&gHalfPresPending, THREAD_UNINT);
            }
            HalfPresentJob job = gHalfPresJob;
            gHalfPresPending = false;
            IOLockUnlock(gHalfPresLock);
            static bool sDispBoundPcore = false;
            if (!sDispBoundPcore) {
                sDispBoundPcore = true;
                int c0 = cpu_number();
                int brc = sysctl_thread_bind_cpuid(6);
                IOLog("NativeLegacyDisplay: [pcore] halfPresenterLoop cpu %d->6(now=%d) rc=%d\n",
                      c0, cpu_number(), brc);
            }

            const uint32_t wsWaitUs = (&tb375fc_mali_wait_ws_seq)
                ? tb375fc_mali_wait_ws_seq(job.wantWsSeq, 80000u)
                : ((&tb375fc_mali_wait_ws_idle) ? tb375fc_mali_wait_ws_idle(80000u) : 0u);
            const uint64_t tConv0 = mach_continuous_time();
            uint64_t copyStart;
            __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(copyStart));
            bool ok = false;
            bool completedEarly = false;
            if (job.isMtkZeroCopy) {
                if (gMtkZcPipeEn && gMtkPinnedCount >= 3u && mtkEnsureFlipThread()) {
                    /* Stage-2 pipelined zero-copy: wait only if previous VBlank flip has not latched yet
                     * (at 120Hz = 8.33ms vs 144Hz panel = 6.95ms, stall is 0us in steady state -> locked 120 FPS
                     * with 0% tearing and 0% buffer-reuse flicker!). */
                    uint64_t tStall0 = mach_continuous_time();
                    IOLockLock(gMtkFlipLock);
                    while (gMtkFlipBusy) {
                        ++gMtkPipeStalls;
                        IOLockSleep(gMtkFlipLock, (void *)&gMtkFlipBusy, THREAD_UNINT);
                    }
                    uint32_t stallUs = (uint32_t)tbTicksToUs(mach_continuous_time() - tStall0);
                    gMtkFlipReq = { job.zcSlot, job.zcPhys, (uint32_t)job.srcStride, wsWaitUs, stallUs, job.wantWsSeq };
                    gMtkFlipPending = true;
                    gMtkFlipBusy = true;
                    IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipPending, true);
                    IOLockUnlock(gMtkFlipLock);
                    ok = true;
                } else {
                    /* Run 33e ghosting-free strict VBlank+SOF latch:
                     *  1. Wait for FME_CPL (40us poll -> catches VBlank cleanly).
                     *  2. Clear FME_SOF, write both OVL0 & OVL1 L0_ADDR (1us inside VBlank).
                     *  3. Wait for FME_SOF (~50-150us later) proving OVL latched slot_N and
                     *     previous slot_{N-1} is 100% off-screen BEFORE retiring to WindowServer! */
                    mtkDrawFpsHud(job.zcSlot, (uint32_t)job.srcStride);
                    if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {
                        mtkDsiExitSleep("flip-pipe0");
                    }
                    const uint32_t vbUs = mtkWaitVblank();
                    if (gMtkWaitMode == 1u && gMtkSofReady && gMtkOvl0) {
                        mtkClearIntsta(&gMtkOvl0[0x008 / 4], 0x1u);
                        if (gMtkOvl1Ready && gMtkOvl1) mtkClearIntsta(&gMtkOvl1[0x008 / 4], 0x1u);
                    }
                    const uint64_t tFlip0 = mach_continuous_time();
                    mtkFlipPhys(job.zcPhys, (uint32_t)job.srcStride);
                    const uint64_t flipUs = tbTicksToUs(mach_continuous_time() - tFlip0);
                    if (gMtkZcLock) IOLockLock(gMtkZcLock);
                    gMtkShownSlot = job.zcSlot;
                    gMtkDirectBoot = false;
                    gMtkShownStride = (uint32_t)job.srcStride;
                    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);
                    ok = true;
                    /* FME_CPL already confirmed OVL0+OVL1 finished 100% of slot_{N-1}, and
                     * mtkFlipPhys programmed slot_N for the upcoming FME_SOF (~340us away).
                     * Retire Swap N BEFORE mtkWaitSofLatch + IOLog + OSSafeReleaseNULL (~650us
                     * earlier) so backboardd never loses its 120Hz tick race by 150us, while
                     * still waiting for FME_SOF before starting Swap N+1! */
                    uint64_t copyEndEarly;
                    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(copyEndEarly));
                    job.display->halfPresentComplete(job.request, true, job.length, copyEndEarly - copyStart, false);
                    completedEarly = true;
                    const uint32_t sofUs = mtkWaitSofLatch();
                    const uint64_t tNowFlip = mach_continuous_time();
                    mtkRecordSofTimestamp(tNowFlip, mach_absolute_time());
                    const uint64_t dtPrevUs = gMtkLastFlipTicks ? tbTicksToUs(tNowFlip - gMtkLastFlipTicks) : 0ULL;
                    gMtkLastFlipTicks = tNowFlip;
                    mtkHudRecordFlip(tNowFlip, dtPrevUs);
                    tb375fc_backlight_on_frame_presented();
                    const uint32_t nFlip = ++gMtkFlipCount;
                    bool traceNow = false;
                    if (gMtkTraceLeft > 0u) { gMtkTraceLeft = gMtkTraceLeft - 1u; traceNow = true; }
                    if (traceNow || nFlip <= 16u || (nFlip % 120u) == 0u) {
                        IOLog("NativeLegacyDisplay: ZC flip #%u pipe=0 slot=%d pa=0x%08x stride=%llu want=%llu wsWait=%uus vbWait=%uus flip=%lluus sofWait=%uus total=%lluus dt=%lluus\n",
                              nFlip, job.zcSlot, job.zcPhys, (unsigned long long)job.srcStride,
                              (unsigned long long)job.wantWsSeq,
                              wsWaitUs, vbUs, (unsigned long long)flipUs, sofUs,
                              (unsigned long long)tbTicksToUs(tNowFlip - tConv0),
                              (unsigned long long)dtPrevUs);
                    }
                }
            } else {
                ok = job.isHalf
                    ? convertHalfRows(
                        reinterpret_cast<volatile void *>(job.bootMap->getVirtualAddress()),
                        job.bootMap->getLength(), job.dstStride,
                        reinterpret_cast<const void *>(job.source->getVirtualAddress()),
                        job.source->getLength(), job.srcStride,
                        job.width, job.height, job.fbScale, job.allocation)
                    : convertBgraRows(
                        reinterpret_cast<volatile void *>(job.bootMap->getVirtualAddress()),
                        job.bootMap->getLength(), job.dstStride,
                        reinterpret_cast<const void *>(job.source->getVirtualAddress()),
                        job.source->getLength(), job.srcStride,
                        job.width, job.height, job.fbScale, job.allocation);
                if (ok) {
                    __asm__ volatile("dsb sy" ::: "memory");
                    tb375fc_backlight_on_frame_presented();
                }
            }
            uint64_t copyEnd;
            __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(copyEnd));
            const uint64_t tDone = mach_continuous_time();

            if (!job.isMtkZeroCopy && (++timingLogs <= 16 || (timingLogs % 120u) == 0u)) {
                IOLog("NativeLegacyDisplay: timing #%u fmt=%s async=1 early=%u map=%lluus wsWait=%uus flush+conv=%lluus\n",
                      timingLogs, job.isHalf ? "RGhA" : "BGRA", job.earlyRetired ? 1u : 0u,
                      (unsigned long long)job.mapUs, wsWaitUs,
                      (unsigned long long)tbTicksToUs(tDone - tConv0));
            }

            OSSafeReleaseNULL(job.source);
            OSSafeReleaseNULL(job.memory);
            OSSafeReleaseNULL(job.bootMap);
            if (!completedEarly) {
                job.display->halfPresentComplete(job.request, ok, job.length, copyEnd - copyStart, job.isHalf);
            }
            job.display->release();
        }
    }
    static bool ensureHalfPresenter() {
        if (gHalfPresInit) return gHalfPresReady;
        gHalfPresInit = true;
        if (!gHalfPresLock) gHalfPresLock = IOLockAlloc();
        if (!gHalfPresLock) return false;
        thread_t th = nullptr;
        if (kernel_thread_start(halfPresenterLoop, nullptr, &th) == KERN_SUCCESS && th) {
            thread_deallocate(th);
            gHalfPresReady = true;
            unsigned early = 1;
            PE_parse_boot_argn("early-retire", &early, sizeof(early));
            IOLog("NativeLegacyDisplay: async presenter ready (BGRA+RGhA early-retire=%u workers=1+%u)\n",
                  early, kHalfWorkers);
        }
        return gHalfPresReady;
    }
    void halfPresentComplete(const OriginalLegacySwapRequest *request, bool ok, uint64_t length, uint64_t copyTicks, bool isHalf) {
        struct Args {
            NativeLegacyDisplay *display;
            const OriginalLegacySwapRequest *request;
            bool ok;
            uint64_t length;
            uint64_t copyTicks;
            bool isHalf;
        } args = { this, request, ok, length, copyTicks, isHalf };
        IOWorkLoop *loop = getWorkLoop();
        auto action = [](OSObject *, void *a0, void *, void *, void *) -> IOReturn {
            Args *a = static_cast<Args *>(a0);
            a->display->finishAsyncHalfSwap(a->request, a->ok, a->length, a->copyTicks, a->isHalf);
            return kIOReturnSuccess;
        };
        if (loop) loop->runAction(action, this, &args);
        else finishAsyncHalfSwap(request, ok, length, copyTicks, isHalf);
    }
    void free() override {stopVsync();if(logicalPM){PMstop();logicalPM=false;}primary=false;OSSafeReleaseNULL(bootMapping);IOMobileFramebufferLegacy::free();}
    void stop(IOService *provider) override {
        stopVsync();
        transferred=false;for(auto &entry: validated)entry=nullptr;gpuRequest=nullptr;gpuRetired=false;halfRequest=nullptr;halfRetired=false;
        directToBoot();mtkStopDirect();latchRequest=nullptr;pendingSlot=-1;
        if(fenceTimer){fenceTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceTimer);OSSafeReleaseNULL(fenceTimer);}
        if(latchTimer){latchTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(latchTimer);OSSafeReleaseNULL(latchTimer);}
        directOn=false;
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;IOMobileFramebufferLegacy::stop(provider);OSSafeReleaseNULL(bootMapping);
    }
    // The panel is already lit by the firmware's GOP framebuffer, which is the one thing the original code's power-state word (the "powered" word
    // of the state pair) is meant to say; the platform subclass that normally writes it is not part of this
    // port, so without it the user client's wait (selector 6) answers kIOReturnBusy forever and the compositor never presents. This is the
    // original state setter (the virtual the original code calls with this same request shape) with only the powered word named.
    void announcePoweredByFirmware() {
        OriginalLegacyStateRequest request={1,0,0,1,1,{}};
        applyStateRequest(&request,false);
    }
    bool start(IOService *provider) override {
        if(!startDisplay(provider))return false;
        publishOneLayer();
        startDirect();startVsync();return true;
    }
    // CoreAnimation reads how many layers the display scans out from IOMFBNumLayers (MaxNumLayers). Without the property it may hand a
    // full-screen layer (an app's Metal layer) to the display as a detached layer of its own, copied through the IOSurfaceAccelerator
    // scaler, which does not exist here (backboardd aborts: "Failed to create IOSurfaceAccelerator"). This display scans out one layer.
    void publishOneLayer() {
        OSDictionary *layers=OSDictionary::withCapacity(1);
        OSNumber *count=OSNumber::withNumber(1ULL,32);
        if(layers && count && layers->setObject("MaxNumLayers",count))setProperty("IOMFBNumLayers",layers);
        OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
    }
    bool startDisplay(IOService *provider) {
        if(!IOMobileFramebufferLegacy::start(provider))return false;
        if(!native_legacy_ring) {
            const uint32_t cap=65536;
            volatile uint64_t (*memory)[2]=(volatile uint64_t (*)[2])IOMallocZero(sizeof(uint64_t)*2*cap);
            if(memory) {native_legacy_ring=memory;native_legacy_ring_cap=cap;}
        }
        if(primary && bootMapping)announcePoweredByFirmware();
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-pm",&enabled,sizeof(enabled));
        if(!enabled)return true;
        unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {
            native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;
        }
        // Actual IOKit PM lifecycle for logical scanout scheduling only. GOP
        // provides no panel power switch: neither state advertises physical
        // power output, power control or a hardware power transition.
        static IOPMPowerState states[2]={};
        states[0].version=states[1].version=1;
        states[1].capabilityFlags=kIOPMDeviceUsable;
        PMinit();logicalPM=initialized;
        if(!logicalPM){native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;}
        provider->joinPMtree(this);
        IOReturn status=registerPowerDriver(this,states,2);native_legacy_pm_observed(1,status,0);
        if(status==kIOReturnSuccess){status=changePowerStateToPriv(1);native_legacy_pm_observed(2,status,1);}
        if(status!=kIOReturnSuccess){PMstop();logicalPM=false;IOMobileFramebufferLegacy::stop(provider);return false;}
        return true;
    }
    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {
        IOLog("NativeLegacyDisplay: setPowerState(%lu) logicalPM=%u\n", ordinal, logicalPM ? 1u : 0u);
        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}
        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);
        IOReturn status=IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        native_legacy_pm_observed(4,status,ordinal);
        IOLog("NativeLegacyDisplay: setPowerState(%lu) done rc=0x%x\n", ordinal, status);
        if(status==kIOReturnSuccess){
            __atomic_store_n(&native_legacy_panel_off, (ordinal == 0) ? 1u : 0u, __ATOMIC_RELEASE);
            if(ordinal==1){
                gBlitPrevMode = -1;
                armVsync();
                tb375fc_backlight_display_power(true);
            }else{
                tb375fc_backlight_display_power(false);
            }
        }
        return status;
    }
    // The explicit offline system-client experiment publishes only the real
    // GOP mode. Unknown backend calls retain their stop-with-caller guards.
    void registerService(IOOptionBits options=0) override {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-register",&enabled,sizeof(enabled));
        if(enabled!=1)native_legacy_backend_guard(84,this,__builtin_return_address(0));
        // Nothing in the family publishes IOMFBDisplayRefresh (its platform subclass does), and without it the render server keeps its own
        // 1/60 s heartbeat (int-210: refresh=0). Publish it before any client can find the display, only when vsync asks for more.
        unsigned hz=native_legacy_refresh_hz();
        if(primary && hz>=60 && hz<=240)native_legacy_set_refresh_properties(this);
        IOService::registerService(options);native_legacy_registration_observed(this);
    }
    bool isMainDisplay() override {return primary;}
    // The render server paces its display timer by the minimum refresh interval in IOMFBDisplayRefresh (int-209: no vsync client ever
    // registered, frames came every 16.7 ms), and the generic slot 301 fixes it at 1/60 s. With vsync=<Hz> it reports the panel's
    // own rate instead; the maximum interval and the step keep the original values. Words in 32.32 seconds, then their mach times.
    // The original maximum interval is 1/24 s (int-240), which offers the render server a 24 to vsync Hz range. The panel has no
    // variable refresh, so vsync-fixed=1 reports the maximum interval equal to the minimum: one fixed rate.
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        if(!IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed) || !words)return false;
        unsigned hz=native_legacy_refresh_hz();
        if(hz<60 || hz>240)return true;
        /* NT36532 dual-DSI panel is fixed-refresh 120Hz (no VRR). Default locked=1 so
         * QuartzCore ProMotion does not downclock decelerating animations to 80Hz/60Hz
         * (2:1 judder 16.8/8.4ms on a fixed 120Hz LCD!). Override via vsync-fixed=0. */
        unsigned locked = (gMtkZcOn && hz == 120u) ? 1u : 0u;
        PE_parse_boot_argn("vsync-fixed", &locked, sizeof(locked));
        uint64_t interval=(1ull<<32)/hz;
        uint64_t machTime=0;
        if (gMtkZcOn && hz == 120u) {
            const uint64_t perNs = __atomic_load_n(&gMtkDsiPeriodNs, __ATOMIC_ACQUIRE);
            if (perNs >= 7800000ULL && perNs <= 9000000ULL) {
                interval = ((perNs << 32) + 500000000ULL) / 1000000000ULL;
                nanoseconds_to_absolutetime(perNs, &machTime);
                static uint32_t sRefAttrLogs = 0u;
                if (__atomic_fetch_add(&sRefAttrLogs, 1u, __ATOMIC_RELAXED) < 4u) {
                    IOLog("NativeLegacyDisplay: getRefreshAttributes HW-locked perNs=%llu interval=0x%llx mach=%llu fixed=%u locked=%u\n",
                          (unsigned long long)perNs, (unsigned long long)interval, (unsigned long long)machTime, fixed ? 1u : 0u, locked);
                }
            }
        }
        if (machTime == 0) nanoseconds_to_absolutetime((interval * 1000000000ull) >> 32, &machTime);
        words[0]=interval;words[1]=machTime;
        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}
        native_legacy_vsync_observed(5,hz);
        return true;
    }
    // A swap the client submitted while the previous one was still on its way (transferred) is not kicked by the family again: without the
    // re-kick after each retirement it waited for the next submission (int-143: every offer came one frame late, a still screen showed the
    // previous frame until the user touched it again). A retirement inside a kick only asks the running kick to loop.
    bool kicking=false,rekick=false;
    void kickSwapQueue() override {
        armVsync();
        if(kicking){rekick=true;return;}
        kicking=true;
        do {
            rekick=false;
            kickOnce();
            gpuBypass=false;
        } while(rekick && !transferred);
        kicking=false;
    }
    void kickOnce() {
        static bool prioBoosted = false;
        if (!prioBoosted) {
            prioBoosted = true;
            extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);
            int32_t imp = 63; /* THREAD_PRECEDENCE_POLICY (flavor=3): prefer P-cores without hard-pinning! */
            (void)thread_policy_set(current_thread(), 3u, &imp, 1u);
        }
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-transfer",&enabled,sizeof(enabled));
        stat(1);
        if(enabled!=1 || !logicalPM || !bootMapping || !primary){stat(3);return;}
        if(transferred){stat(2);return;}
        const OriginalLegacySwapRequest *request=pendingSwapRequest();
        if(!request || !isValidated(request)){stat(4);return;}
        // This bounded first-frame transfer preserves the original queue's
        // resource ownership. Separately gated retirement follows the copy;
        // neither path signals a hardware fence, announces a vblank or
        // claims general producer synchronization.
        // The owned GPU instrument completes its work before submission.
        // The separate original software-renderer experiment uses completed
        // synchronous CPU surfaces, with no GPU or display fence fabricated.
        OSObject *surface=nullptr;
        memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
        if(!surface) {
            // Validated blank swap (all layers disabled over black): solid-fill the actual GOP.
            PE_Video blank={};
            uint32_t bw=0,bh=0;getDisplayDimensions(&bw,&bh);
            if(PE_current_console(&blank) || blank.v_baseAddr!=bootMapping->getPhysicalAddress() ||
               blank.v_depth!=32 || blank.v_rotate) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            uint32_t bscale=(blank.v_width==bw*2 && blank.v_height==bh*2)?2u:1u;
            uint64_t blankLength=(uint64_t)blank.v_width*blank.v_height*4;
            if(blank.v_width!=bw*bscale || blank.v_height!=bh*bscale ||
               !native_legacy_surface_bounds(blank.v_width,blank.v_height,blank.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            directToBoot();mtkDirectToBoot();
            if(!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),blank.v_rowBytes,(uint32_t)blank.v_width,(uint32_t)blank.v_height,0xff000000U)) {
                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            gBlitPrevMode = -1;
            shadowValid=false;
            transferred=true;
            native_legacy_frame_observed(1,0,0,0,0,0);
            stat(8);note(8,-1,request);
            {const uint32_t colors[4]={0xff000000U,0,0,0};const uint64_t counts[4]={(uint64_t)bw*bh,0,0,0};native_legacy_frame_colors_observed(colors,counts,0);}
            native_legacy_transfer_observed(kIOReturnSuccess,request,blankLength);
            finishTransfer(request);
            return;
        }
        if(!surface->metaCast("IOSurface"))return;
        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
        PE_Video video={};
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        uint64_t length=(uint64_t)width*height*4;
        uint64_t sourceStride=native_legacy_surface_stride(surface);
        uint64_t allocation=native_legacy_surface_allocation(surface);
        if(!memory || !memory->metaCast("IOMemoryDescriptor") || !native_legacy_surface_bounds(width,height,sourceStride,allocation,memory->getLength()) ||
           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||
           !nativeScanoutFormat(native_legacy_surface_format(surface),native_legacy_surface_planes(surface)) ||
           PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_depth!=32 || video.v_rotate) {
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        const uint32_t fbScale=(video.v_width==width*2 && video.v_height==height*2)?2u:1u;
        if(video.v_width!=width*fbScale || video.v_height!=height*fbScale ||
           !native_legacy_surface_bounds(video.v_width,video.v_height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much
        // as the CPU copy (int-093: accepted swaps were GPU-copied under a page that kept drawing).
        if(!gpuBypass) {
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
        }
        noteSurface(surface,memory);
        const bool half=nativeHalf(native_legacy_surface_format(surface),native_legacy_surface_planes(surface));
        if(half) {
            // Every 32nd half-float frame: the centre pixel's four raw components and the sample count, for the boot log. They tell
            // whether a compositor writes linear or encoded values (a mid grey is 0.214 linear and 0.5 encoded).
            static uint32_t tick;
            if((tick++&31)==0) {
                uint16_t pixel[4]={};
                IOMemoryDescriptor *descriptor=OSDynamicCast(IOMemoryDescriptor,memory);
                const uint64_t offset=(uint64_t)(height/2)*sourceStride+(uint64_t)(width/2)*8;
                if(descriptor && offset+8<=descriptor->getLength() && descriptor->readBytes(offset,pixel,8)==8) {
                    native_legacy_center_half[0]=(uint64_t)pixel[0]|(uint64_t)pixel[1]<<16|(uint64_t)pixel[2]<<32|(uint64_t)pixel[3]<<48;
                    native_legacy_center_half[1]=native_legacy_center_half[1]+1;
                }
            }
        }
        if(directOn && !half && !gpuBypass && latchRequest)stat(5);
        if(directOn && !half && !gpuBypass && !latchRequest) {
            if(!gpuWrote(request)) {transferred=true;return;}
            const int slot=directSlot(surface,memory);
            if(slot>=0) {
                native_legacy_swap_stage(1);
                flip(directSlots[slot].iova,uint32_t(sourceStride));directBoot=false;
                native_legacy_direct[0]=native_legacy_direct[0]+1;countFormat(5);
                stat(9);note(4,slot,request);noteFlipDelay(request);
                shadowValid=false;pendingSlot=slot;latchRequest=request;transferred=true;
                latchStart=mach_absolute_time();latchTimer->setTimeoutUS(500);
                return;
            }
            native_legacy_direct[7]=native_legacy_direct[7]+1;
        }
        directToBoot();
        stat(7);note(7,-1,request);
        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {
            // The GPU writes the scanout memory behind the CPU's back: the differential copy's picture of it is stale from now on.
            native_legacy_swap_stage(1);countFormat(half?7:6);
            shadowValid=false;gpuRequest=request;gpuTraceRequest=traceId(request);gpuLength=length;transferred=true;
            // The compositor renders the next frame only after this swap retires, so retiring at the end of the copy serialized render and
            // copy (int-243: about 4.4 ms render then about 3 ms copy per frame). Retire now: the presenter holds its own reference to this
            // frame's memory, the previous frame's copy has finished (transferred held this one back), and the next swap still waits for
            // the copy because transferred stays set until finishGpuSwap.
            unsigned early=1;PE_parse_boot_argn("early-retire",&early,sizeof(early));
            if(early==1 && retireSwap(request,true)) {
                gpuRetired=true;native_legacy_early_retires=native_legacy_early_retires+1;
            }
            return;
        }
        // Surfaces may be write-combined (iPadOS 27 display surfaces are): reading them uncached costs seconds per frame. Read through
        // a cacheable view, after cleaning and invalidating it so lines from the previous frame are not reused.
        // Cache up to 3 swapchain mappings (exact match for triple-buffered CA_FORCE_TRIPLE_BUFFERED_LATENCY,
        // saving 10.8 MiB of kmem_io vs 4 slots while still eliminating per-frame map/unmap TLB shootdowns).
        if (gMtkZcOn && !half && !gpuBypass && fbScale == 1 && width == 2944u && height == 1840u &&
            sourceStride >= 11776u && sourceStride <= 0xFFFFu) {
            const int zcSlot = mtkDirectSlot(surface, memory, (uint32_t)sourceStride, allocation);
            if (zcSlot >= 0 && ensureHalfPresenter()) {
                const uint64_t wantWsSeqZc = validatedSeq(request);
                unsigned earlyZc = 0;
                PE_parse_boot_argn("early-retire", &earlyZc, sizeof(earlyZc));
                this->retain();
                bootMapping->retain();
                memory->retain();
                HalfPresentJob job = {
                    this, request, bootMapping, memory, nullptr,
                    video.v_rowBytes, sourceStride, allocation, length,
                    wantWsSeqZc, 0ULL,
                    width, height, fbScale, false, false,
                    zcSlot, gMtkZcSlots[zcSlot].phys, true
                };
                shadowValid = false;
                halfRequest = request;
                halfLength = length;
                halfRetired = false;
                gMtkPendingSlot = zcSlot;
                transferred = true;
                if (earlyZc == 1 && retireSwap(request, true)) {
                    halfRetired = true;
                    job.earlyRetired = true;
                    native_legacy_early_retires = native_legacy_early_retires + 1;
                }
                IOLockLock(gHalfPresLock);
                if (gHalfPresPending) {
                    HalfPresentJob stale = gHalfPresJob;
                    gHalfPresJob = job;
                    IOLockUnlock(gHalfPresLock);
                    OSSafeReleaseNULL(stale.source);
                    OSSafeReleaseNULL(stale.memory);
                    OSSafeReleaseNULL(stale.bootMap);
                    if (stale.display) stale.display->release();
                } else {
                    gHalfPresJob = job;
                    gHalfPresPending = true;
                    IOLockWakeup(gHalfPresLock, (void *)&gHalfPresPending, true);
                    IOLockUnlock(gHalfPresLock);
                }
                return;
            }
            mtkDirectToBoot();
        } else if (gMtkZcOn) {
            mtkDirectToBoot();
        }
        static IOMemoryDescriptor *cachedDesc[3] = {};
        static IOMemoryMap        *cachedMap[3]  = {};
        static uint32_t            cacheNext     = 0;
        const uint64_t tMap0 = mach_continuous_time();
        IOMemoryMap *source = nullptr;
        for (int ci = 0; ci < 3; ++ci) {
            if (cachedDesc[ci] == memory && cachedMap[ci] && cachedMap[ci]->getLength() >= allocation) {
                source = cachedMap[ci];
                break;
            }
        }
        bool sourceOwned = false;
        if (!source) {
            source = memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
            if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;
            }
            if (source->getLength() <= (24ULL << 20)) {
                uint32_t slot = cacheNext;
                cacheNext = (cacheNext + 1u) % 3u;
                OSSafeReleaseNULL(cachedMap[slot]);
                OSSafeReleaseNULL(cachedDesc[slot]);
                memory->retain();
                cachedDesc[slot] = memory;
                cachedMap[slot]  = source;
            } else {
                sourceOwned = true;
            }
        }
        const uint64_t tMapEnd = mach_continuous_time();
        const uint64_t wantWsSeq = validatedSeq(request);
        if (half || fbScale == 2 || fbScale == 1) {
            if (!native_legacy_prepare_scanout()) { if (sourceOwned) OSSafeReleaseNULL(source); native_legacy_transfer_observed(kIOReturnNotReady, request, 0); return; }
            /* Async pipelined presenter + early-retire (boot-arg async-half, default 1):
             * Offloads GPU fence wait + 4-thread work-stealing dirty-row scanout copy (both
             * 8-bit BGRA8 and 64-bit RGhA) off IOWorkLoop so 120 Hz vsyncTick never stalls and
             * WindowServer renders Frame N+1 in parallel under triple buffering! */
            unsigned asyncHalf = 1;
            PE_parse_boot_argn("async-half", &asyncHalf, sizeof(asyncHalf));
            if (asyncHalf == 1 && ensureHalfPresenter()) {
                unsigned early = 1;
                PE_parse_boot_argn("early-retire", &early, sizeof(early));
                this->retain();
                bootMapping->retain();
                memory->retain();
                if (!sourceOwned) source->retain();
                HalfPresentJob job = {
                    this, request, bootMapping, memory, source,
                    video.v_rowBytes, sourceStride, allocation, length,
                    wantWsSeq, (tMapEnd - tMap0) / 24ULL,
                    width, height, fbScale, false, half,
                    -1, 0u, false
                };
                shadowValid = false;
                halfRequest = request;
                halfLength = length;
                halfRetired = false;
                transferred = true;
                if (early == 1 && retireSwap(request, true)) {
                    halfRetired = true;
                    job.earlyRetired = true;
                    native_legacy_early_retires = native_legacy_early_retires + 1;
                }
                IOLockLock(gHalfPresLock);
                if (gHalfPresPending) {
                    HalfPresentJob stale = gHalfPresJob;
                    gHalfPresJob = job;
                    IOLockUnlock(gHalfPresLock);
                    OSSafeReleaseNULL(stale.source);
                    OSSafeReleaseNULL(stale.memory);
                    OSSafeReleaseNULL(stale.bootMap);
                    if (stale.display) stale.display->release();
                } else {
                    gHalfPresJob = job;
                    gHalfPresPending = true;
                    IOLockWakeup(gHalfPresLock, (void *)&gHalfPresPending, true);
                    IOLockUnlock(gHalfPresLock);
                }
                return;
            }
            if (half) {
                /* Synchronous RGhA fallback (async-half=0) */
                const uint32_t wsWaitUs = (&tb375fc_mali_wait_ws_seq)
                    ? tb375fc_mali_wait_ws_seq(wantWsSeq, 80000u)
                    : ((&tb375fc_mali_wait_ws_idle) ? tb375fc_mali_wait_ws_idle(80000u) : 0u);
                const uint64_t tConv0 = mach_continuous_time();
                uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
                if(!convertHalfRows(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,
                    reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height,fbScale,allocation)) {
                    if(sourceOwned)OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
                }
                __asm__ volatile("dsb sy" ::: "memory");
                {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,length);}
                const uint64_t tDone = mach_continuous_time();
                static uint32_t timingLogs = 0;
                if (++timingLogs <= 16) {
                    IOLog("NativeLegacyDisplay: timing #%u fmt=RGhA async=0 map=%lluus wsWait=%uus flush+conv=%lluus\n",
                          timingLogs,
                          (unsigned long long)((tMapEnd - tMap0) / 24ULL),
                          wsWaitUs,
                          (unsigned long long)((tDone - tConv0) / 24ULL));
                }
                shadowValid=false;if(sourceOwned)OSSafeReleaseNULL(source);transferred=true;countFormat(9);
                native_legacy_transfer_observed(kIOReturnSuccess,request,length);
                finishTransfer(request);
                return;
            }
        }
        (void)((&tb375fc_mali_wait_ws_seq)
            ? tb375fc_mali_wait_ws_seq(wantWsSeq, 80000u)
            : ((&tb375fc_mali_wait_ws_idle) ? tb375fc_mali_wait_ws_idle(80000u) : 0u));
        if(fbScale!=1) flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)allocation,false);
        if(fbScale==1 && !native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
            bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
            source->getLength(),sourceStride,width,height)) {
            if(sourceOwned)OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
        }
        if(!native_legacy_prepare_scanout()) {
            if(sourceOwned)OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
        uint64_t stored=UINT64_MAX;
        if(fbScale==1) {
            // Store only what changed since the previous frame (the scanout memory is slow device memory).
            uint64_t need=(uint64_t)width*height*4;
            // Differential copy is opt-in (fb-diff=1): on hardware it reads the whole source every frame and was not faster
            // than the plain copy (143-285 ms per swap either way), and the first boots with it were followed by an unresponsive
            // lock screen that disappeared with the plain copy (int-005).
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!diffOff && !shadow && need<=(64ull<<20)){shadow=IOMallocAligned((vm_size_t)need,16384);if(shadow){shadowBytes=need;shadowValid=false;}}
            if(!diffOff && shadow && shadowBytes>=need)
                stored=native_legacy_copy_diff(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                    source->getLength(),sourceStride,width,height,shadow,shadowValid);
            if(stored!=UINT64_MAX)shadowValid=true;
        }
        if(stored==UINT64_MAX) {
            shadowValid=false;
            // MT6897 DISP_OVL blends Layer 1 (0xfd619000) over Layer 0 (Lenovo/Android logo at 0xfc16f000)
            // using the alpha byte! BGRX8888 surfaces often leave alpha=0x00, making macOS 100% transparent.
            // Force alpha=0xFF on every pixel and log sample pixels on the first 5 frames!
            uintptr_t dst=(uintptr_t)bootMapping->getVirtualAddress();
            uintptr_t src=(uintptr_t)source->getVirtualAddress();
            uint64_t dstStride=video.v_rowBytes;
            uint32_t px0=0, pxMid=0, nonZeroRgb=0;
            if (fbScale == 2) {
                for (uint32_t r=0; r<height; ++r) {
                    volatile uint64_t *out0=(volatile uint64_t *)(dst + (uint64_t)(r*2)*dstStride);
                    volatile uint64_t *out1=(volatile uint64_t *)(dst + (uint64_t)(r*2+1)*dstStride);
                    const uint32_t *in=(const uint32_t *)(src + (uint64_t)r*sourceStride);
                    for (uint32_t c=0; c<width; ++c) {
                        uint32_t p = in[c];
                        if ((p & 0x00FFFFFFU) != 0) nonZeroRgb++;
                        if (r==0 && c==0) px0=p;
                        if (r==height/2 && c==width/2) pxMid=p;
                        uint64_t pair = (uint64_t)p | ((uint64_t)p << 32) | 0xFF000000FF000000ULL;
                        out0[c] = pair;
                        out1[c] = pair;
                    }
                }
            } else {
                static uint32_t s1xCount = 0;
                ensureHalfWorkers();
                const bool forceFull = (s1xCount < 4u) || (gBlitPrevMode != 2) || (width != gBlitPrevW) || (height != gBlitPrevH) || (height > 2048u) || !gHalfRowBufMain;
                gBlitPrevMode = 2; gBlitPrevW = width; gBlitPrevH = height;
                const uint64_t t1x0 = mach_continuous_time();
                uint32_t dirtyRows = 0;
                if (gHalfRowBufMain && width <= 4096u && height <= 2048u) {
                    const uint32_t nWorkers = gHalfWorkerCount;
                    gHalfShared = { (volatile void *)dst, dstStride, (const void *)src, sourceStride, nullptr,
                                    gBlitPrevH1, gBlitPrevH2, width, height, 16u, (allocation > 0), forceFull, false, true };
                    __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);
                    if (nWorkers > 0u && height >= 64u) {
                        __atomic_store_n(&gHalfDoneCount, 0u, __ATOMIC_RELAXED);
                        __atomic_fetch_add(&gHalfEpoch, 1u, __ATOMIC_SEQ_CST);
                        bool needWake = false;
                        for (uint32_t i = 0; i < nWorkers; ++i) {
                            if (__atomic_load_n(&gHalfSlots[i].sleeping, __ATOMIC_SEQ_CST)) { needWake = true; break; }
                        }
                        if (needWake) {
                            IOLockLock(gHalfLock);
                            IOLockWakeup(gHalfLock, (void *)&gHalfEpoch, false);
                            IOLockUnlock(gHalfLock);
                        }
                        uint32_t d = convertBgraSteal1x(gHalfShared, gHalfRowBufMain);
                        while (__atomic_load_n(&gHalfDoneCount, __ATOMIC_ACQUIRE) < nWorkers) {
                            __asm__ volatile("yield" ::: "memory");
                        }
                        dirtyRows = d;
                        for (uint32_t i = 0; i < nWorkers; ++i) dirtyRows += gHalfSlots[i].dirtyOut;
                    } else {
                        dirtyRows = convertBgraSteal1x(gHalfShared, gHalfRowBufMain);
                    }
                } else {
                    if (allocation > 0) flush_dcache64((addr64_t)src, (unsigned)allocation, false);
                    const uint32_t pairs = width >> 1;
                    for (uint32_t r=0; r<height; ++r) {
                        volatile uint64_t *out64=(volatile uint64_t *)(dst + (uint64_t)r*dstStride);
                        const uint64_t *in64=(const uint64_t *)(src + (uint64_t)r*sourceStride);
                        for (uint32_t p=0; p<pairs; ++p) out64[p] = in64[p] | 0xFF000000FF000000ULL;
                    }
                    dirtyRows = height;
                }
                const uint64_t dt1xUs = (mach_continuous_time() - t1x0) / 24ULL;
                ++s1xCount;
                if (s1xCount <= 12u || (s1xCount % 120u) == 0u) {
                    if (height > 0 && width > 0) {
                        __builtin_memcpy(&px0, (const unsigned char *)src, 4);
                        __builtin_memcpy(&pxMid, (const unsigned char *)(src + (uint64_t)(height/2)*sourceStride + (uint64_t)(width/2)*4), 4);
                    }
                    IOLog("NativeLegacyDisplay: bgra1x blit #%u dirty=%u/%u time=%lluus px0=0x%08x mid=0x%08x\n",
                          s1xCount, dirtyRows, height, (unsigned long long)dt1xUs, px0, pxMid);
                }
            }
            static uint32_t dbgFrames = 0;
            static uint32_t dbgNonZeroFrames = 0;
            static uint32_t dbgBigFrames = 0;
            ++dbgFrames;
            if (dbgFrames <= 16 || (nonZeroRgb > 0 && ++dbgNonZeroFrames <= 16) || (nonZeroRgb > 5000 && ++dbgBigFrames <= 16)) {
                IOLog("NativeLegacyDisplay: opaque blit #%u px0=0x%08x mid=0x%08x nonZeroPairs=%u\n",
                      dbgFrames, px0, pxMid, nonZeroRgb);
            }
            stored=(uint64_t)video.v_width*video.v_height*4;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}
        if(sourceOwned)OSSafeReleaseNULL(source);transferred=true;countFormat(8);
        native_legacy_transfer_observed(kIOReturnSuccess,request,length);
        finishTransfer(request);
    }
    // The GPU client reported its copy (status 0) or lost it. Success retires the swap like a finished copy; anything else uses the CPU copy.
    void finishGpuSwap(int status) {
        const OriginalLegacySwapRequest *request=gpuRequest;
        if(!request)return;
        gpuRequest=nullptr;
        if(gpuRetired) {
            // The swap retired when the client took it; its copy ending only releases the next frame. A failed copy loses this frame
            // (the next one takes the CPU copy).
            gpuRetired=false;
            if(status==0)native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            else {native_legacy_early_failures=native_legacy_early_failures+1;native_legacy_gpu_fallback_observed(status);gpuBypass=true;}
            transferred=false;NativeLegacyDisplay::kickSwapQueue();return;
        }
        if(status==0) {
            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            finishTransfer(request,true);return;
        }
        native_legacy_gpu_fallback_observed(status);
        transferred=false;gpuBypass=true;NativeLegacyDisplay::kickSwapQueue();
    }
    void finishAsyncHalfSwap(const OriginalLegacySwapRequest *request, bool ok, uint64_t length, uint64_t copyTicks, bool isHalf) {
        gMtkPendingSlot = -1;
        if (halfRequest != request) return;
        halfRequest = nullptr;
        if (ok) {
            native_legacy_copy_timing_observed(copyTicks, length);
            countFormat(isHalf ? 9 : 8);
        }
        if (halfRetired) {
            halfRetired = false;
            if (ok) native_legacy_transfer_observed(kIOReturnSuccess, request, length);
            else native_legacy_early_failures = native_legacy_early_failures + 1;
            transferred = false;
            NativeLegacyDisplay::kickSwapQueue();
            return;
        }
        if (ok) {
            native_legacy_transfer_observed(kIOReturnSuccess, request, length);
            finishTransfer(request, true);
        } else {
            native_legacy_transfer_observed(kIOReturnBadArgument, request, 0);
            transferred = false;
            NativeLegacyDisplay::kickSwapQueue();
        }
    }
    // Dequeue the pending head into kLegacyCurrentSwap WITHOUT calling updateDisplayedDataFromPendingSwap_gated:
    // IOMobileFramebufferLegacy::completeCurrentSwap() (swap_complete_gated(true)) ALREADY calls
    // updateDisplayedDataFromPendingSwap_gated() at 0xfffffff00ac27214! Calling it twice per swap caused
    // surface_complete(DisplayedData, 0) to prematurely release the current swap's IOSurface* and leave a
    // dangling pointer in DisplayedData+1064, triggering an autda x16=0 PAC panic on the next swap!
    bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
        if (!request) return false;
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        const OriginalLegacySwapRequest *current = nullptr;
        const OriginalLegacySwapRequest *head = nullptr;
        memcpy(&current, self + kLegacyCurrentSwap, sizeof(current));
        memcpy(&head, self + kLegacyPendingHead, sizeof(head));
        if (current || head != request) return false;
        uint8_t *reqBytes = const_cast<uint8_t *>(reinterpret_cast<const uint8_t *>(request));
        uint8_t *next = nullptr;
        uint8_t **prev = nullptr;
        memcpy(&next, reqBytes + kRequestQueueNext, sizeof(next));
        memcpy(&prev, reqBytes + kRequestQueuePrev, sizeof(prev));
        if (!prev) return false;
        if (next) {
            memcpy(next + kRequestQueuePrev, &prev, sizeof(prev));
        } else {
            memcpy(self + kLegacyPendingTail, &prev, sizeof(prev));
        }
        memcpy(prev, &next, sizeof(next));
        uint8_t *zero = nullptr;
        memcpy(reqBytes + kRequestQueueNext, &zero, sizeof(zero));
        memcpy(reqBytes + kRequestQueuePrev, &zero, sizeof(zero));
        memcpy(self + kLegacyCurrentSwap, &request, sizeof(request));
        return true;
    }
    // Hands the pending head to the unchanged family's completion. Leaves transferred alone: the callers decide when the next frame may go.
    bool retireSwap(const OriginalLegacySwapRequest *request,bool force) {
        unsigned retire=0,cpuPresent=0;
        PE_parse_boot_argn("offline-legacy-retire",&retire,sizeof(retire));
        PE_parse_boot_argn("offline-legacy-cpu-present",&cpuPresent,sizeof(cpuPresent));
        if(!(retire==1 || cpuPresent==1 || force))return false;
        if(!activateOnlyPendingSwap(request))return false;
        stat(11);note(6,-1,request);
        removeValidated(request);
        IOMobileFramebufferLegacy::completeCurrentSwap();
        native_legacy_retirement_observed(this);
        return true;
    }
    // Separately gated retirement after a real scanout store, shared by copied and blank frames.
    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false) {
        // Only after the real copy and store barrier: select the actual pending head and let the unchanged family release it and wake
        // waiters. This reports memory scanout completion, not a panel vblank or hardware fence.
        if(!retireSwap(request,force))return;
        // The unchanged family has retired this generation and released its current reference. Permit the next independently validated
        // single pending frame. Keep the latch set while completion can reenter this method, and whenever retirement remains disabled.
        transferred=false;
        NativeLegacyDisplay::kickSwapQueue();
    }
#if defined(NATIVE_LEGACY_CANCEL_SWAPS) && NATIVE_LEGACY_CANCEL_SWAPS
    // swap_wait_gated gives up on a swap that has not completed in 5 s ("CommandWake didn't happen even after 5 seconds ... cancelling
    // swaps") and calls this first, then cancels its own queue. Forget the swaps this class tracks: a GPU copy that ends later finds no
    // request (finishGpuSwap), a request the family cancelled is no longer its queue's head, so nothing completes twice and the next
    // frame is not held behind the cancelled one. The family only logs the result; the slot used to be a guard that panicked.
    bool cancelSwapsAfterTimeout() override {
        native_legacy_swap_timeouts=native_legacy_swap_timeouts+1;
        if(fenceTimer)fenceTimer->cancelTimeout();
        fenceFor=nullptr;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;traceGpuComplete=false;
        for(auto &entry: validated)entry=nullptr;
        gpuRequest=nullptr;gpuRetired=false;halfRequest=nullptr;halfRetired=false;gMtkPendingSlot=-1;transferred=false;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        // macOS names this slot are_timings_enabled: disp_has_no_clients_gated reprograms the display with a dummy swap when it is
        // true. The virtual-machine display answers false, as a display with no timing generator does.
        return false;
#else
        return true;
#endif
    }
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    // macOS: the family calls this slot (notify_swap_done_gated) as the current swap completes. Its swap info goes to the clients
    // that asked for it (swap_info_notify_dispatch_gated, which calls doSwapInfoNotify per request) unless notifications are held,
    // then the held ones go first. Layout and words as the virtual-machine display fills them: swap ID, then the family's swap time,
    // 0, and the swap's two completion words.
    struct SwapInfo {uint32_t swapID,pad;uint64_t words[5];};
    static_assert(sizeof(SwapInfo)==48,"IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing=6;
    SwapInfo swapInfo[kSwapInfoRing];   // no initializers: IOKit objects are allocated zeroed (see validatedAt)
    unsigned swapInfoRead,swapInfoWrite;
    IOReturn collectCompletionReports(uint32_t swapID,void *,uint32_t *,uint32_t) override {
        auto self=reinterpret_cast<unsigned char *>(this);
        const unsigned char *swap=nullptr;memcpy(&swap,self+kLegacyCurrentSwap,sizeof(swap));
        uint32_t dropped=0;
        if(swap)memcpy(&dropped,swap+kRequestDropReasons,4);
        if(!swap || dropped)return kIOReturnUnsupported;
        SwapInfo &info=swapInfo[swapInfoWrite];
        info={};info.swapID=swapID;
        memcpy(&info.words[0],self+kLegacySwapInfoTime,8);
        memcpy(&info.words[2],swap+kRequestSwapInfoA,8);
        uint32_t second=0;memcpy(&second,swap+kRequestSwapInfoB,4);info.words[3]=second;
        uint16_t held=0;memcpy(&held,self+kLegacySwapInfoHeld,2);
        if(held){swapInfoWrite=(swapInfoWrite+1)%kSwapInfoRing;return kIOReturnSuccess;}
        for(;swapInfoRead!=swapInfoWrite;swapInfoRead=(swapInfoRead+1)%kSwapInfoRing)native_legacy_swap_info_dispatch(this,&swapInfo[swapInfoRead]);
        native_legacy_swap_info_dispatch(this,&info);
        return kIOReturnSuccess;
    }
    // The client's async result: the mask, the swap ID and each word the mask asks for (word 1 is the time since its previous
    // notification), as 64-bit values or, with mask bit 31, 32-bit halves; at most 12 values.
    IOReturn doSwapInfoNotify(void *request,const void *blob) override {
        auto r=static_cast<unsigned char *>(request);
        auto info=static_cast<const SwapInfo *>(blob);
        uint32_t mask=0;memcpy(&mask,r+kNotifyMask,4);
        uint64_t last=0;memcpy(&last,r+kNotifyLastTime,8);
        io_user_reference_t args[12]={mask,info->swapID};
        unsigned count=2;
        for(unsigned word=0;word<5;++word) {
            if(!(mask>>word&1))continue;
            const uint64_t value=word==1?info->words[0]-last:info->words[word];
            const unsigned need=mask>>31?2:1;
            if(count+need>12){IOLog("IOMFB Packer put: ran out of space\n");continue;}
            if(need==2){args[count++]=uint32_t(value);args[count++]=value>>32;}
            else args[count++]=value;
        }
        memcpy(r+kNotifyLastTime,&info->words[0],8);
        return nativeSendAsyncResult(reinterpret_cast<io_user_reference_t *>(r+kNotifyAsyncReference),kIOReturnSuccess,args,count,
                                     kIOUserNotifyOptionCanDrop);
    }
    // Swap info notifications (type 3) keep their word mask in the request; the display has no other notification type.
    IOReturn setNotifyTagMaskGated(uint32_t type,void *request,uint32_t mask) override {
        if(type!=3)return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request)+kNotifyMask,&mask,4);return kIOReturnSuccess;
    }
    // No factory calibration, frame-info trace or CRC on a GOP scanout.
    IOReturn factoryPortal(void *,task_t) override {return kIOReturnUnsupported;}
    IOReturn executeFactoryConfigurations() override {return kIOReturnUnsupported;}
    IOReturn setFrameInfoNotificationState(void *,bool) override {return kIOReturnSuccess;}
    IOReturn notifyCrcReady(uint32_t) override {return kIOReturnSuccess;}
#else
    IOReturn collectCompletionReports(uint32_t,void *,uint32_t *count,uint32_t) override {
        // The original completion helper passes null optional outputs and
        // ignores this IOReturn. GOP exposes no hardware completion telemetry.
        if(count)*count=0;
        return kIOReturnUnsupported;
    }
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    bool consoleReleased=false;
#endif
    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        // Qualified original request fields are packed; use memcpy for each
        // access. Accept only one full-frame, untransformed, nonplanar BGRA
        // surface with real original backing memory. No generic capability
        // or success is supplied for other layer/format/geometry contracts.
        auto bytes=reinterpret_cast<const unsigned char *>(request);
        auto word=[&](unsigned offset){uint32_t value=0;memcpy(&value,bytes+offset,4);return value;};
        OSObject *surface=nullptr;unsigned reason=1;bool accepted=false;
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-validate",&enabled,sizeof(enabled));
        if(enabled==1 && logicalPM && primary && bootMapping && request) {
            reason=2;OSObject *surfaces[4]={};memcpy(surfaces,bytes+kRequestSurfaces,sizeof(surfaces));surface=surfaces[0];
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            if(surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3] &&
               native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=3;bool rectangles=true;
                const unsigned rectOffsets[]={kRequestRect0,kRequestRect1};
                for(unsigned offset: rectOffsets) {
                    uint32_t rect[4]={};memcpy(rect,bytes+offset,sizeof(rect));
                    rectangles=rectangles && rect[0]==0 && rect[1]==0 && rect[2]==width && rect[3]==height;
                }
                bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
                if(width && height && rectangles && options && word(kRequestDims)==width && word(kRequestDims+4)==height) {
                    reason=4;
                    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
                    // A surface larger than the display (rows or lines padded to the GPU's alignment) is accepted: only the visible rectangle,
                    // which the request's rectangles already name as the whole display, is copied.
                    const uint32_t format=native_legacy_surface_format(surface),planes=native_legacy_surface_planes(surface);
                    if(native_legacy_surface_width(surface)>=width && native_legacy_surface_height(surface)>=height &&
                       nativeScanoutFormat(format,planes) &&
                       memory && memory->metaCast("IOMemoryDescriptor") &&
                       native_legacy_surface_bounds(width,height,native_legacy_surface_stride(surface),
                           native_legacy_surface_allocation(surface),memory->getLength())) {
                        reason=0;accepted=true;
                        countFormat(nativeHalf(format,planes)?2:format==0x26424741?1:0);
                    } else {
                        if(!nativeScanoutFormat(format,planes)) {countFormat(3);native_legacy_formats[4]=format;}
                        native_legacy_surface_rejected(native_legacy_surface_width(surface),native_legacy_surface_height(surface),
                            native_legacy_surface_format(surface),native_legacy_surface_planes(surface),native_legacy_surface_stride(surface),
                            native_legacy_surface_allocation(surface),memory?memory->getLength():0);
                    }
                }
            }
        }
        if(!accepted && reason==2 && !surface && enabled==1) {
            // No surface in any slot and every updated layer disabled over black: present a blank screen.
            OSObject *none[4]={};memcpy(none,bytes+kRequestSurfaces,sizeof(none));
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
            if(!none[0] && !none[1] && !none[2] && !none[3] && width && height && options &&
               word(kRequestDims)==width && word(kRequestDims+4)==height && native_legacy_blank_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=5;accepted=true;
            }
        }
        if(accepted){
            // The OS's compositor now owns the panel: the kernel console stops drawing into the framebuffer and stays on the serial
            // console, as IOFramebuffer does when the window server takes a Mac's display over. With vc-text=1 (text console on the
            // boot framebuffer), console lines kept landing over the compositor's frames (macOS run35).
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
            if(!consoleReleased){consoleReleased=true;PE_initialize_console(nullptr,kPEDisableScreen);}
#endif
            addValidated(request);stat(0);note(1,-1,request);const unsigned depth=validatedCount();if(depth>native_legacy_swapstat[15])native_legacy_swapstat[15]=depth;}
        else removeValidated(request);
        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;
    }
    // The original slot-188 caller passes a uint32_t output and consumes an
    // IOReturn. Its implementation assumes an AppleARMIODevice provider.
    // Query our actual generic provider instead; GOP supplies no dot pitch.
    IOReturn getDotPitch(uint32_t *pitch) override {
        if(!pitch)return kIOReturnBadArgument;
        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;
        OSObject *property=provider->getProperty("dot-pitch");
        if(!property)return kIOReturnNotFound;
        OSData *data=OSDynamicCast(OSData,property);
        if(!data || data->getLength()!=sizeof(*pitch))return kIOReturnBadArgument;
        memcpy(pitch,data->getBytesNoCopy(),sizeof(*pitch));return kIOReturnSuccess;
    }
    // Selector 74 enumerates optional frame-info trace keys, not display
    // modes. This backend implements no trace-key subscription contract.
    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key,uint32_t *mask) override {
        if(!count || !key || !mask)return kIOReturnBadArgument;
        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;
    }
    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
    bool startHardware() override {
        unsigned enabled=0;
        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));
        if(enabled!=1)return false;
        PE_Video video={};IOService *provider=getProvider();
        if(!provider || PE_current_console(&video) || !video.v_baseAddr ||
           !video.v_width || !video.v_height || video.v_depth!=32 || video.v_rotate ||
           video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4 ||
           video.v_rowBytes>UINT64_MAX/video.v_height)return false;
        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapWriteCombineCache);
        if(!mapping)mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);
        if(!mapping)return false;
        bool valid=mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr &&
                   mapping->getLength()==video.v_rowBytes*video.v_height;
        if(valid) {
            unsigned halfRes=0;
            PE_parse_boot_argn("fb-half-res",&halfRes,sizeof(halfRes));
            uint32_t scale=(halfRes && (video.v_width&1)==0 && (video.v_height&1)==0 && video.v_width>=2048)?2u:1u;
            uint32_t logicalW=(uint32_t)(video.v_width/scale);
            uint32_t logicalH=(uint32_t)(video.v_height/scale);
            IOLog("NativeLegacyDisplay: logical=%ux%u physical=%llux%llu scale=%u\n",
                  logicalW, logicalH, (unsigned long long)video.v_width, (unsigned long long)video.v_height, scale);
            installBootDimensions(logicalW,logicalH);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==logicalW && height==logicalH;
            if(valid) {
                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;mapping=nullptr;primary=video.v_display==1;
                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);
#if defined(NATIVE_LEGACY_DEFAULT_SURFACE) && NATIVE_LEGACY_DEFAULT_SURFACE
                // The family calls its void slot 316 after startHardware. Our backend supplies the client's default surface.
                if(valid)valid=installDefaultSurface(width,height);
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
                if(valid && !publishDisplayAttributes(width,height))IOLog("NativeLegacyDisplay: display attributes not published\n");
                if(valid)publishDisplayContainer(width,height);
                // The panel is always connected: reported plugged in, as Apple's virtual-machine display does in start_hardware. While the
                // state stays unplugged, WindowServer keeps this display disabled and composites a virtual main display (macOS-DroidVM).
                if(valid)native_legacy_hotplug_notify(this,1);
#endif
            }
        }
        OSSafeReleaseNULL(mapping);return valid;
    }
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    static bool putNumber(OSDictionary *d,const char *key,uint64_t value,unsigned bits=32) {
        OSNumber *n=OSNumber::withNumber(value,bits);bool ok=n && d->setObject(key,n);OSSafeReleaseNULL(n);return ok;
    }
    static bool putString(OSDictionary *d,const char *key,const char *value) {
        OSString *v=OSString::withCString(value);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    static OSDictionary *point(uint32_t x,uint32_t y) {
        OSDictionary *d=OSDictionary::withCapacity(3);
        if(d && (!putNumber(d,"X",x) || !putNumber(d,"Y",y)))OSSafeReleaseNULL(d);
        return d;
    }
    static bool putPoint(OSDictionary *d,const char *key,uint32_t x,uint32_t y) {
        OSDictionary *v=point(x,y);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    // The display as macOS reads it: one timing element and one color element, the display attributes, the transport and the
    // source and scaling limits, as the virtual-machine display (AppleParavirtDisplay) publishes them for its single mode.
    // What is measured: the active size is the GOP mode this backend scans out, the refresh rate is the rate of its own refresh
    // tick (vsync=, 60 by default). What is derived: the blanking, from the CVT reduced-blanking rule for that size (a GOP display
    // has no timing generator), and the pixel clock from it. The color element is 8-bit RGB SDR with sRGB chromaticities. The
    // physical size comes only from the provider's dot pitch; without one it is left out, as no panel size is known here.
    bool publishDisplayAttributes(uint32_t width,uint32_t height) {
        unsigned hz=60;
        if(!PE_parse_boot_argn("disp-hz",&hz,sizeof(hz)) || !hz || hz>240) {
            hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;
        }
        uint8_t timingData[80]={};
        uint32_t hTotal=width+160,vTotal=height+23;
        auto word=[&](unsigned offset,uint32_t value){memcpy(timingData+offset,&value,4);};
        word(4,hTotal);word(8,width);word(12,32);word(16,80);word(20,48);word(28,1);
        word(36,vTotal);word(40,height);word(44,6);word(48,14);word(52,3);word(56,hz<<16);
        uint32_t pclk=(uint32_t)((uint64_t)hTotal*vTotal*hz);
        word(68,pclk);
        IOLog("NativeLegacyDisplay: publishDisplayAttributes %ux%u @ %u Hz (htot=%u vtot=%u pclk=%u Hz)\n",
              width,height,hz,hTotal,vTotal,pclk);
        OSObject *timing=native_legacy_ioav_timing(timingData,2,4);
        OSObject *color=native_legacy_ioav_color(2,8,0,0,0,16,false,nullptr,nullptr,nullptr,nullptr);
        OSDictionary *attributes=OSDictionary::withCapacity(16),*product=OSDictionary::withCapacity(8),*chromaticity=OSDictionary::withCapacity(3);
        OSDictionary *white=point(20493,21561),*transport=OSDictionary::withCapacity(2),*source=OSDictionary::withCapacity(5),*scaling=OSDictionary::withCapacity(2);
        OSArray *colors=OSArray::withCapacity(1),*timings=OSArray::withCapacity(1),*timingColors=OSArray::withCapacity(1);
        bool done=false;
        do {
            if(!timing || !color || !attributes || !product || !chromaticity || !white || !transport || !source || !scaling ||
               !colors || !timings || !timingColors)break;
            auto ident=[](OSObject *element,uint64_t id){
                auto base=reinterpret_cast<uint8_t *>(element);uint32_t score=(uint32_t)id;
                memcpy(base+kIOAVElementID,&id,8);memcpy(base+kIOAVElementScore,&score,4);
            };
            ident(color,kDisplayColorID);ident(timing,kDisplayTimingID);
            if(!colors->setObject(color) || !timingColors->setObject(color) || !timings->setObject(timing))break;
            native_legacy_ioav_timing_colors(timing,timingColors);
            if(!putString(product,"ManufacturerID","UNX") || !putNumber(product,"ProductID",0) || !putNumber(product,"SerialNumber",0) ||
               !putString(product,"ProductName","UniXNU Display"))break;
            if(!putPoint(chromaticity,"Red",41943,21627) || !putPoint(chromaticity,"Green",19661,39322) ||
               !putPoint(chromaticity,"Blue",9830,3932) || !putNumber(white,"Gamma",144179))break;
            if(!attributes->setObject("SupportsPQEOTF",kOSBooleanFalse) || !attributes->setObject("ProductAttributes",product) ||
               !attributes->setObject("Chromaticity",chromaticity) || !attributes->setObject("DefaultColorSpaceIsSRGB",kOSBooleanTrue) ||
               !attributes->setObject("DefaultWhitePoint",white) || !attributes->setObject("SupportsStandby",kOSBooleanTrue) ||
               !putNumber(attributes,"ContinuousFrequencySupport",3) ||
               !putNumber(attributes,"NativeFormatHorizontalPixels",width) || !putNumber(attributes,"NativeFormatVerticalPixels",height) ||
               !putNumber(attributes,"PreciseAspectRatio",((uint64_t)width<<16)/height))break;
            uint32_t pitch=0;
            if(getDotPitch(&pitch)==kIOReturnSuccess && pitch) {
                // Dot pitch in dots per inch; image size in centimetres.
                if(!putNumber(attributes,"MaxHorizontalImageSize",(width*254ULL/pitch+50)/100) ||
                   !putNumber(attributes,"MaxVerticalImageSize",(height*254ULL/pitch+50)/100))break;
            }
            if(!putString(transport,"Upstream","Other") || !putString(transport,"Downstream","Other"))break;
            if(!putNumber(source,"MaxSrcBufferWidth",16384) || !putNumber(source,"MaxSrcBufferHeight",16384) ||
               !putNumber(source,"MaxSrcRectWidth",8192) || !putNumber(source,"MaxSrcRectTotal",0) ||
               !putNumber(source,"IOMFBMaxCompressedSizeInBytes",0))break;
            if(!putNumber(scaling,"RGBLayer_MinScaleFraction",4) || !putNumber(scaling,"RGBLayer_MaxScale",4))break;
            done=setProperty("DisplayAttributes",attributes) && setProperty("Transport",transport) && setProperty("ColorElements",colors) &&
                 setProperty("TimingElements",timings) && setProperty("IOMFBMaxSrcPixels",source) && setProperty("IOMFBScalingLimits",scaling);
        } while(false);
        OSSafeReleaseNULL(attributes);OSSafeReleaseNULL(product);OSSafeReleaseNULL(chromaticity);OSSafeReleaseNULL(white);
        OSSafeReleaseNULL(transport);OSSafeReleaseNULL(source);OSSafeReleaseNULL(scaling);OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(timings);OSSafeReleaseNULL(timingColors);OSSafeReleaseNULL(color);OSSafeReleaseNULL(timing);
        return done;
    }
    // The display's container identifier, as macOS ties a touch screen to its display: WindowServer (WSHIDDisplayEventListener) takes
    // a digitizer's kUSBContainerID string as a UUID and finds the display whose CoreDisplay container ID equals it
    // (CGXDisplayDeviceWithContainerID). CoreDisplay reads that ID (IODisplayCreateInfoDictionary, "ContainerID") from the IODisplayEDID of
    // the first IODisplay at or below the display's service: the Container ID data block (tag 0x29, revision 0, 16 bytes) of a
    // DisplayID extension (tag 0x70). So a display object of the original IOGraphicsFamily class, never started or registered (no
    // IOGraphics display behavior), sits below this framebuffer with a 256-byte EDID: a base block describing the scanned-out mode
    // (the same derived timing as the timing element) and that extension. The touch screen (ShengHidInput) publishes the same UUID.
    static void containerID(uint8_t uuid[16]) {
        // FNV-1a of /chosen/unique-chip-id, then of the label; name-based (version 5 bits), RFC 4122 variant. The touch device makes it the
        // same way (NativeHidInput.cpp); without a chip id both use the label alone.
        uint64_t seed=0;
        if(IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane)) {
            OSData *id=OSDynamicCast(OSData,chosen->getProperty("unique-chip-id"));
            if(id && id->getLength()>=sizeof(seed))memcpy(&seed,id->getBytesNoCopy(),sizeof(seed));
            chosen->release();
        }
        static const char label[]="builtin-display-container";
        uint64_t h=0xcbf29ce484222325ull;
        for(unsigned i=0;i<8;++i)h=(h^((seed>>(8*i))&0xff))*0x100000001b3ull;
        for(unsigned half=0;half<2;++half) {
            for(const char *c=label;*c;++c)h=(h^(uint8_t)*c)*0x100000001b3ull;
            h=(h^half)*0x100000001b3ull;
            for(unsigned i=0;i<8;++i)uuid[half*8+i]=(uint8_t)(h>>(8*i));
        }
        uuid[6]=(uint8_t)((uuid[6]&0x0f)|0x50);uuid[8]=(uint8_t)((uuid[8]&0x3f)|0x80);
    }
    void publishDisplayContainer(uint32_t width,uint32_t height) {
        uint8_t edid[256]={};
        static const uint8_t header[8]={0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00};
        memcpy(edid,header,8);
        edid[8]=0x55;edid[9]=0xd8;            // manufacturer "UNX", as the display attributes' ManufacturerID
        edid[10]=0x01;                         // product 1
        edid[17]=2026-1990;edid[18]=1;edid[19]=4;   // EDID 1.4
        edid[20]=0xa0;                         // digital, 8 bits per color
        uint32_t pitch=0;
        uint32_t widthMm=0,heightMm=0;
        if(getDotPitch(&pitch)==kIOReturnSuccess && pitch){widthMm=(uint32_t)(width*254ULL/pitch/10);heightMm=(uint32_t)(height*254ULL/pitch/10);}
        edid[21]=(uint8_t)((widthMm+5)/10>255?255:(widthMm+5)/10);edid[22]=(uint8_t)((heightMm+5)/10>255?255:(heightMm+5)/10);
        edid[23]=120;                          // gamma 2.2
        edid[24]=0x06;                         // sRGB default color space and preferred native timing
        static const uint8_t srgb[10]={0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,0x0f,0x50,0x54};
        memcpy(edid+25,srgb,10);
        for(unsigned i=38;i<54;++i)edid[i]=0x01;   // no standard timings
        // Detailed timing: the derived reduced-blanking timing of publishDisplayAttributes (blanking 160 x 23, sync 32 x 6, front 48 x 3).
        unsigned hz=60;
        if(!PE_parse_boot_argn("disp-hz",&hz,sizeof(hz)) || !hz || hz>240) {
            hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;
        }
        const uint32_t hBlank=160,vBlank=23,hFront=48,hSync=32,vFront=3,vSync=6;
        uint64_t clock=(uint64_t)(width+hBlank)*(height+vBlank)*hz/10000;if(clock>0xffff)clock=0xffff;
        uint8_t *d=edid+54;
        d[0]=(uint8_t)clock;d[1]=(uint8_t)(clock>>8);
        d[2]=(uint8_t)width;d[3]=(uint8_t)hBlank;d[4]=(uint8_t)(((width>>8)&0xf)<<4|((hBlank>>8)&0xf));
        d[5]=(uint8_t)height;d[6]=(uint8_t)vBlank;d[7]=(uint8_t)(((height>>8)&0xf)<<4|((vBlank>>8)&0xf));
        d[8]=(uint8_t)hFront;d[9]=(uint8_t)hSync;d[10]=(uint8_t)((vFront&0xf)<<4|(vSync&0xf));d[11]=0;
        d[12]=(uint8_t)widthMm;d[13]=(uint8_t)heightMm;d[14]=(uint8_t)(((widthMm>>8)&0xf)<<4|((heightMm>>8)&0xf));
        d[17]=0x1a;                            // digital separate sync, h- v+ (CVT reduced blanking)
        static const uint8_t name[18]={0,0,0,0xfc,0,'U','n','i','X','N','U','\n',' ',' ',' ',' ',' ',' '};
        memcpy(edid+72,name,18);
        for(unsigned at=90;at<126;at+=18)edid[at+3]=0x10;   // dummy descriptors
        edid[126]=1;
        uint8_t *x=edid+128;
        x[0]=0x70;x[1]=0x20;x[2]=19;x[3]=0;x[4]=0;   // DisplayID 2.0 section: 19 bytes of data blocks
        x[5]=0x29;x[6]=0;x[7]=16;containerID(x+8);
        unsigned sum=0;for(unsigned i=1;i<24;++i)sum+=x[i];x[24]=(uint8_t)(0x100-(sum&0xff));
        for(unsigned block=0;block<2;++block) {
            unsigned total=0;for(unsigned i=0;i<127;++i)total+=edid[block*128+i];edid[block*128+127]=(uint8_t)(0x100-(total&0xff));
        }
        // The display's UUID, read by QuartzCore's IOMFB display (IOMobileFramebufferCopyProperty "IOMFBUUID", a string) before it makes
        // one up. WindowServer ties a touch screen to the display whose UUID is the digitizer's "displayUUID" property
        // (WSHIDDisplayEventListener::handle_digitizer_added; macOS run41: "no usable displayUUID property; treating as no digitizer
        // added"), so the framebuffer gives the one the touch device publishes: the container UUID.
        {
            uint8_t u[16];containerID(u);char text[37];
            snprintf(text,sizeof(text),"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],
                     u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
            setProperty("IOMFBUUID",text);
        }
        OSData *data=OSData::withBytes(edid,sizeof(edid));
        if(!data)return;
        setProperty("NativeDisplayEDID",data);   // kept for the worker below, which attaches the display object
        data->release();
        retain();
        thread_t thread=nullptr;
        if(kernel_thread_start(attachDisplayObject,this,&thread)==KERN_SUCCESS)thread_deallocate(thread);
        else release();
    }
    // The IODisplay class is IOGraphicsFamily's, loaded here if nothing has loaded it yet (outside the framebuffer's start).
    static void attachDisplayObject(void *context,wait_result_t) {
        NativeLegacyDisplay *self=static_cast<NativeLegacyDisplay *>(context);
        const OSReturn loaded=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *object=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)?OSMetaClass::allocClassWithName("IODisplay"):nullptr;
        if (!object && (loaded == kOSReturnSuccess || loaded == kOSKextReturnStartStopError))
            object = OSMetaClass::allocClassWithName("AppleDisplay");
        IOService *display=OSDynamicCast(IOService,object);
        IOLog("NativeLegacyDisplay: display alloc=%d service=%d\n", object != nullptr, display != nullptr);
        OSData *edid=OSDynamicCast(OSData,self->getProperty("NativeDisplayEDID"));
        bool attached=false;
        if(display && edid && display->init()) {
            const uint8_t *bytes=static_cast<const uint8_t *>(edid->getBytesNoCopy());
            display->setProperty("IODisplayEDID",edid);
            display->setProperty("DisplayVendorID",(unsigned long long)(bytes[8]<<8|bytes[9]),32);
            display->setProperty("DisplayProductID",(unsigned long long)(bytes[10]|bytes[11]<<8),32);
            display->setName("NativeDisplay");
            attached=display->attach(self);
        }
        IOLog("NativeLegacyDisplay: display object %s (kext %d)\n",attached?"attached":"not attached",(int)loaded);
        OSSafeReleaseNULL(object);
        self->release();
        thread_terminate(current_thread());
    }
    // Family slots whose IOMobileFramebufferLegacy code answers kIOReturnUnsupported and that macOS's display clients call to bring
    // the display up, implemented as the virtual-machine display does. The mode is the one color and timing element published
    // above; the active size stays the GOP mode the backend scans out.
    uint32_t colorRemapMode=6;   // what the family's get_color_remap_mode answers before any change
    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {
        if(colorID!=kDisplayColorID || timingID!=kDisplayTimingID)return kIOReturnBadArgument;
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        setProperty("DisplayWidth",width,32);setProperty("DisplayHeight",height,32);setProperty("DPTimingModeId",timingID,32);
        return kIOReturnSuccess;
    }
    IOReturn setDisplayDevice(uint32_t) override {return kIOReturnSuccess;}
    // No gamma hardware: the scanout is the surface as given. The family's get_gamma_table keeps answering unsupported.
    IOReturn setGammaTable(void *) override {return kIOReturnSuccess;}
    IOReturn setColorRemapMode(uint32_t mode) override {colorRemapMode=mode;return kIOReturnSuccess;}
    IOReturn getColorRemapMode(uint32_t *mode) override {if(!mode)return kIOReturnBadArgument;*mode=colorRemapMode;return kIOReturnSuccess;}
    // No color matrix hardware either; the compositor's matrix is accepted, as the virtual-machine display accepts it.
    IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t) override {return kIOReturnSuccess;}
#endif
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override { native_legacy_backend_guard(n,this,__builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};
OSDefineMetaClassAndStructors(NativeLegacyDisplay,IOMobileFramebufferLegacy)
extern "C" void native_legacy_direct_snapshot(void) {if(gDirectDisplay)gDirectDisplay->snapshot();}
extern "C" void tb375fc_display_kick_vsync(void) {
    if (!gDirectDisplay) return;
    if (IOWorkLoop *loop = gDirectDisplay->getWorkLoop()) {
        loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->kickVsyncFromWake();
            return kIOReturnSuccess;
        }, gDirectDisplay);
    }
}
IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}
extern "C" void native_legacy_gpu_complete(void *display,int status) {if(display)static_cast<NativeLegacyDisplay *>(display)->gpuComplete(status);}

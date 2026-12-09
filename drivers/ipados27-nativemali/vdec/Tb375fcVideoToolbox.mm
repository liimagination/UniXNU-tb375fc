/* SPDX-License-Identifier: MIT
 * TB375FC / MT6897 Userspace Hardware Video Decode Bridge (M3a).
 *
 * Bridges iPadOS VideoToolbox decompression sessions (H.264 / HEVC / VP9 / AV1, 8-bit)
 * to the in-kernel MT6897 VDEC multi-session driver via MALI_SEL_VDEC_* (selectors 20..25)
 * on the existing sandbox-allowed Tb375fcMali / AGXAccelerator IOUserClient.
 *
 * Outputs IOSurface-backed NV12 ('420v') CVPixelBuffers ready for zero-copy Metal rendering
 * (IJKMetalRenderer in Bilibili, AVSampleBufferDisplayLayer / WebKit in Safari).
 * Automatically converts MediaTek MM21 (16x32 Y, 16x16 UV) to linear NV12 via NEON.
 *
 * Safety & fallback:
 *  - Dynamically resolved via dlsym() — zero extra framework links in non-video processes.
 *  - Strictly gated on kernel MALI_SEL_VDEC_QUERY reporting ready=1 AND m2_passed=1
 *    (unless overridden by boot-arg vdec-vt=1; disable anytime via vdec-vt=0).
 *  - Never activates for unsupported codecs, 10-bit/HDR streams, or >4096x2176 streams;
 *    falls through cleanly to the original VideoToolbox / FFmpeg software decoder.
 */

#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if __has_include(<ptrauth.h>)
#include <ptrauth.h>
#endif

#include "Tb375fcVdecAbi.h"
#include "mm21_detile.h"

extern "C" void nativeMaliLogLine(const char *msg);

namespace {

static void vtLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vtLog(const char *fmt, ...) {
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    nativeMaliLogLine(buf);
}

static bool getBootArgInt(const char *keyEq, int *outVal) {
    char args[2048] = {};
    size_t sz = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &sz, nullptr, 0) != 0) return false;
    const char *p = strstr(args, keyEq);
    if (!p) return false;
    if (p > args && p[-1] != ' ' && p[-1] != '\t') return false;
    p += strlen(keyEq);
    if (*p == '\0' || *p == ' ' || *p == '\t') return false;
    *outVal = atoi(p);
    return true;
}

static inline uint64_t nowUs(void) {
    static mach_timebase_info_data_t tb = {};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (mach_absolute_time() * tb.numer) / (tb.denom * 1000ULL);
}

static inline void *stripCodePtr(const void *p) {
    if (!p) return nullptr;
#if __has_feature(ptrauth_calls)
    return ptrauth_strip(const_cast<void *>(p), ptrauth_key_function_pointer);
#else
    return const_cast<void *>(p);
#endif
}

template <typename Fn>
static inline Fn signCodePtr(void *raw) {
    if (!raw) return nullptr;
#if __has_feature(ptrauth_calls)
    return reinterpret_cast<Fn>(ptrauth_sign_unauthenticated(raw, ptrauth_key_function_pointer, 0));
#else
    return reinterpret_cast<Fn>(raw);
#endif
}

/* Minimal ABI-identical CoreMedia / CoreVideo / VideoToolbox typedefs (avoids hard-linking). */
typedef uint32_t CMVideoCodecType;
typedef int32_t  OSStatus;
typedef int32_t  CVReturn;
typedef const void *CMFormatDescriptionRef;
typedef void *CMSampleBufferRef;
typedef void *CMBlockBufferRef;
typedef void *CVPixelBufferRef;
typedef void *CVPixelBufferPoolRef;
typedef void *CVImageBufferRef;
typedef void *VTDecompressionSessionRef;
typedef void *VTSessionRef;
typedef uint32_t VTDecodeFrameFlags;
typedef uint32_t VTDecodeInfoFlags;

#pragma pack(push, 4)
struct CMTimeCompat {
    int64_t  value;
    int32_t  timescale;
    uint32_t flags;
    int64_t  epoch;
};
#pragma pack(pop)
static_assert(sizeof(CMTimeCompat) == 24u, "CMTimeCompat must be 24 bytes");
static_assert(alignof(CMTimeCompat) == 4u, "CMTimeCompat must be 4-byte aligned");

static inline bool cmTimeIsValid(const CMTimeCompat &t) {
    return (t.flags & 1u) != 0u && t.timescale > 0;
}

static inline bool cmTimeLess(const CMTimeCompat &a, const CMTimeCompat &b) {
    if (a.epoch != b.epoch) return a.epoch < b.epoch;
    return (static_cast<__int128>(a.value) * b.timescale) <
           (static_cast<__int128>(b.value) * a.timescale);
}

struct CMVideoDimensionsCompat {
    int32_t width;
    int32_t height;
};

typedef void (*VTDecompressionOutputCallbackFn)(
    void *decompressionOutputRefCon,
    void *sourceFrameRefCon,
    OSStatus status,
    VTDecodeInfoFlags infoFlags,
    CVImageBufferRef imageBuffer,
    CMTimeCompat presentationTimeStamp,
    CMTimeCompat presentationDuration);

typedef void (*VTDecompressionOutputMultiImageCallbackFn)(
    void *decompressionOutputMultiImageRefCon,
    void *sourceFrameRefCon,
    OSStatus status,
    VTDecodeInfoFlags infoFlags,
    const void *taggedBufferGroup,
    CMTimeCompat presentationTimeStamp,
    CMTimeCompat presentationDuration);

struct VTDecompressionOutputCallbackRecordCompat {
    VTDecompressionOutputCallbackFn decompressionOutputCallback;
    void *decompressionOutputRefCon;
};

typedef void (^VTDecompressionOutputHandlerBlock)(
    OSStatus status,
    VTDecodeInfoFlags infoFlags,
    CVImageBufferRef imageBuffer,
    CMTimeCompat presentationTimeStamp,
    CMTimeCompat presentationDuration);

typedef void (^VTDecompressionMultiImageCapableOutputHandlerBlock)(
    OSStatus status,
    VTDecodeInfoFlags infoFlags,
    CVImageBufferRef imageBuffer,
    const void *taggedBufferGroup,
    CMTimeCompat presentationTimeStamp,
    CMTimeCompat presentationDuration);

constexpr uint32_t kFourCC_avc1 = 0x61766331u; /* 'avc1' */
constexpr uint32_t kFourCC_hvc1 = 0x68766331u; /* 'hvc1' */
constexpr uint32_t kFourCC_hev1 = 0x68657631u; /* 'hev1' */
constexpr uint32_t kFourCC_vp09 = 0x76703039u; /* 'vp09' */
constexpr uint32_t kFourCC_av01 = 0x61763031u; /* 'av01' */
constexpr uint32_t kFourCC_420v = 0x34323076u; /* kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange */
constexpr uint32_t kFourCC_BGRA = 0x42475241u; /* kCVPixelFormatType_32BGRA ('BGRA') */
constexpr uint32_t kFourCC_MM21 = 0x31324D4Du; /* 'MM21' */
constexpr uint32_t kFourCC_M21S = 0x5331324Du; /* 'M21S' */
constexpr uint32_t kFourCC_NV12 = 0x3231564Eu; /* 'NV12' */

/* Dynamic CoreMedia / CoreVideo function pointers */
struct MediaSyms {
    bool resolved = false;
    bool ok = false;
    CMVideoCodecType (*CMFormatDescriptionGetMediaSubType)(CMFormatDescriptionRef) = nullptr;
    CMVideoDimensionsCompat (*CMVideoFormatDescriptionGetDimensions)(CMFormatDescriptionRef) = nullptr;
    CFPropertyListRef (*CMFormatDescriptionGetExtension)(CMFormatDescriptionRef, CFStringRef) = nullptr;
    OSStatus (*CMVideoFormatDescriptionGetH264Param)(CMFormatDescriptionRef, size_t, const uint8_t **, size_t *, size_t *, int *) = nullptr;
    OSStatus (*CMVideoFormatDescriptionGetHEVCParam)(CMFormatDescriptionRef, size_t, const uint8_t **, size_t *, size_t *, int *) = nullptr;
    CMBlockBufferRef (*CMSampleBufferGetDataBuffer)(CMSampleBufferRef) = nullptr;
    CMFormatDescriptionRef (*CMSampleBufferGetFormatDescription)(CMSampleBufferRef) = nullptr;
    CMTimeCompat (*CMSampleBufferGetPresentationTimeStamp)(CMSampleBufferRef) = nullptr;
    CMTimeCompat (*CMSampleBufferGetDuration)(CMSampleBufferRef) = nullptr;
    CMTimeCompat (*CMSampleBufferGetOutputPresentationTimeStamp)(CMSampleBufferRef) = nullptr;
    CMTimeCompat (*CMSampleBufferGetOutputDuration)(CMSampleBufferRef) = nullptr;
    size_t (*CMBlockBufferGetDataLength)(CMBlockBufferRef) = nullptr;
    OSStatus (*CMBlockBufferCopyDataBytes)(CMBlockBufferRef, size_t, size_t, void *) = nullptr;
    CVReturn (*CVPixelBufferPoolCreate)(CFAllocatorRef, CFDictionaryRef, CFDictionaryRef, CVPixelBufferPoolRef *) = nullptr;
    CVReturn (*CVPixelBufferPoolCreatePixelBuffer)(CFAllocatorRef, CVPixelBufferPoolRef, CVPixelBufferRef *) = nullptr;
    void (*CVPixelBufferPoolRelease)(CVPixelBufferPoolRef) = nullptr;
    CVReturn (*CVPixelBufferLockBaseAddress)(CVPixelBufferRef, uint64_t) = nullptr;
    CVReturn (*CVPixelBufferUnlockBaseAddress)(CVPixelBufferRef, uint64_t) = nullptr;
    void *(*CVPixelBufferGetBaseAddress)(CVPixelBufferRef) = nullptr;
    size_t (*CVPixelBufferGetBytesPerRow)(CVPixelBufferRef) = nullptr;
    void *(*CVPixelBufferGetBaseAddressOfPlane)(CVPixelBufferRef, size_t) = nullptr;
    size_t (*CVPixelBufferGetBytesPerRowOfPlane)(CVPixelBufferRef, size_t) = nullptr;
    void (*CVBufferSetAttachment)(CVImageBufferRef, CFStringRef, CFTypeRef, uint32_t) = nullptr;
};

static MediaSyms gSym;
static std::mutex gInitMtx;

static bool resolveMediaSyms(void) {
    if (gSym.resolved) return gSym.ok;
    gSym.resolved = true;
    auto load = [](const char *name) -> void * { return dlsym(RTLD_DEFAULT, name); };
    gSym.CMFormatDescriptionGetMediaSubType    = reinterpret_cast<decltype(gSym.CMFormatDescriptionGetMediaSubType)>(load("CMFormatDescriptionGetMediaSubType"));
    gSym.CMVideoFormatDescriptionGetDimensions = reinterpret_cast<decltype(gSym.CMVideoFormatDescriptionGetDimensions)>(load("CMVideoFormatDescriptionGetDimensions"));
    gSym.CMFormatDescriptionGetExtension       = reinterpret_cast<decltype(gSym.CMFormatDescriptionGetExtension)>(load("CMFormatDescriptionGetExtension"));
    gSym.CMVideoFormatDescriptionGetH264Param  = reinterpret_cast<decltype(gSym.CMVideoFormatDescriptionGetH264Param)>(load("CMVideoFormatDescriptionGetH264ParameterSetAtIndex"));
    gSym.CMVideoFormatDescriptionGetHEVCParam  = reinterpret_cast<decltype(gSym.CMVideoFormatDescriptionGetHEVCParam)>(load("CMVideoFormatDescriptionGetHEVCParameterSetAtIndex"));
    gSym.CMSampleBufferGetDataBuffer           = reinterpret_cast<decltype(gSym.CMSampleBufferGetDataBuffer)>(load("CMSampleBufferGetDataBuffer"));
    gSym.CMSampleBufferGetFormatDescription    = reinterpret_cast<decltype(gSym.CMSampleBufferGetFormatDescription)>(load("CMSampleBufferGetFormatDescription"));
    gSym.CMSampleBufferGetPresentationTimeStamp = reinterpret_cast<decltype(gSym.CMSampleBufferGetPresentationTimeStamp)>(load("CMSampleBufferGetPresentationTimeStamp"));
    gSym.CMSampleBufferGetDuration             = reinterpret_cast<decltype(gSym.CMSampleBufferGetDuration)>(load("CMSampleBufferGetDuration"));
    gSym.CMSampleBufferGetOutputPresentationTimeStamp = reinterpret_cast<decltype(gSym.CMSampleBufferGetOutputPresentationTimeStamp)>(load("CMSampleBufferGetOutputPresentationTimeStamp"));
    gSym.CMSampleBufferGetOutputDuration       = reinterpret_cast<decltype(gSym.CMSampleBufferGetOutputDuration)>(load("CMSampleBufferGetOutputDuration"));
    gSym.CMBlockBufferGetDataLength            = reinterpret_cast<decltype(gSym.CMBlockBufferGetDataLength)>(load("CMBlockBufferGetDataLength"));
    gSym.CMBlockBufferCopyDataBytes            = reinterpret_cast<decltype(gSym.CMBlockBufferCopyDataBytes)>(load("CMBlockBufferCopyDataBytes"));
    gSym.CVPixelBufferPoolCreate               = reinterpret_cast<decltype(gSym.CVPixelBufferPoolCreate)>(load("CVPixelBufferPoolCreate"));
    gSym.CVPixelBufferPoolCreatePixelBuffer    = reinterpret_cast<decltype(gSym.CVPixelBufferPoolCreatePixelBuffer)>(load("CVPixelBufferPoolCreatePixelBuffer"));
    gSym.CVPixelBufferPoolRelease              = reinterpret_cast<decltype(gSym.CVPixelBufferPoolRelease)>(load("CVPixelBufferPoolRelease"));
    gSym.CVPixelBufferLockBaseAddress          = reinterpret_cast<decltype(gSym.CVPixelBufferLockBaseAddress)>(load("CVPixelBufferLockBaseAddress"));
    gSym.CVPixelBufferUnlockBaseAddress        = reinterpret_cast<decltype(gSym.CVPixelBufferUnlockBaseAddress)>(load("CVPixelBufferUnlockBaseAddress"));
    gSym.CVPixelBufferGetBaseAddress           = reinterpret_cast<decltype(gSym.CVPixelBufferGetBaseAddress)>(load("CVPixelBufferGetBaseAddress"));
    gSym.CVPixelBufferGetBytesPerRow           = reinterpret_cast<decltype(gSym.CVPixelBufferGetBytesPerRow)>(load("CVPixelBufferGetBytesPerRow"));
    gSym.CVPixelBufferGetBaseAddressOfPlane    = reinterpret_cast<decltype(gSym.CVPixelBufferGetBaseAddressOfPlane)>(load("CVPixelBufferGetBaseAddressOfPlane"));
    gSym.CVPixelBufferGetBytesPerRowOfPlane    = reinterpret_cast<decltype(gSym.CVPixelBufferGetBytesPerRowOfPlane)>(load("CVPixelBufferGetBytesPerRowOfPlane"));
    gSym.CVBufferSetAttachment                 = reinterpret_cast<decltype(gSym.CVBufferSetAttachment)>(load("CVBufferSetAttachment"));

    gSym.ok = gSym.CMFormatDescriptionGetMediaSubType &&
              gSym.CMVideoFormatDescriptionGetDimensions &&
              gSym.CMSampleBufferGetDataBuffer &&
              gSym.CMSampleBufferGetPresentationTimeStamp &&
              gSym.CMSampleBufferGetDuration &&
              gSym.CMBlockBufferGetDataLength &&
              gSym.CMBlockBufferCopyDataBytes &&
              gSym.CVPixelBufferPoolCreate &&
              gSym.CVPixelBufferPoolCreatePixelBuffer &&
              gSym.CVPixelBufferLockBaseAddress &&
              gSym.CVPixelBufferUnlockBaseAddress &&
              gSym.CVPixelBufferGetBaseAddress &&
              gSym.CVPixelBufferGetBytesPerRow &&
              gSym.CVPixelBufferGetBaseAddressOfPlane &&
              gSym.CVPixelBufferGetBytesPerRowOfPlane;
    return gSym.ok;
}

/* Shared IOUserClient connection to Tb375fcMali / AGXAccelerator */
static io_connect_t gVdecConn = IO_OBJECT_NULL;
static Tb375fcVdecQueryOut gQuery = {};
static std::atomic<int> gHwState{0}; /* 0=unprobed, 1=active, -1=inactive */
static std::atomic<bool> gHooksInstalled{false};
static std::atomic<bool> gHooksFailed{false};

static io_connect_t getVdecConn(void) {
    if (gVdecConn != IO_OBJECT_NULL) return gVdecConn;
    const char *names[2] = { "Tb375fcMali", "AGXAccelerator" };
    for (const char *nm : names) {
        io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(nm));
        if (svc == IO_OBJECT_NULL) continue;
        io_connect_t c = IO_OBJECT_NULL;
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &c);
        IOObjectRelease(svc);
        if (kr == KERN_SUCCESS && c != IO_OBJECT_NULL) {
            gVdecConn = c;
            return c;
        }
    }
    return IO_OBJECT_NULL;
}

static bool queryKernelVdec(Tb375fcVdecQueryOut *out) {
    io_connect_t c = getVdecConn();
    if (c == IO_OBJECT_NULL) return false;
    size_t outSz = sizeof(*out);
    memset(out, 0, sizeof(*out));
    return IOConnectCallStructMethod(c, MALI_SEL_VDEC_QUERY, nullptr, 0, out, &outSz) == KERN_SUCCESS &&
           outSz >= sizeof(*out) && out->abi_version == TB375FC_VDEC_ABI_VERSION;
}

static uint32_t mapCodecType(CMVideoCodecType ct) {
    switch (ct) {
        case kFourCC_avc1: return TB375FC_VDEC_CODEC_H264;
        case kFourCC_hvc1:
        case kFourCC_hev1: return TB375FC_VDEC_CODEC_H265;
        case kFourCC_vp09: return TB375FC_VDEC_CODEC_VP9;
        case kFourCC_av01: return TB375FC_VDEC_CODEC_AV1;
        default:           return TB375FC_VDEC_CODEC_UNKNOWN;
    }
}

struct PendingMeta {
    CMTimeCompat pts;
    CMTimeCompat dur;
    void *srcRefCon;
    VTDecompressionOutputHandlerBlock handler;
    VTDecompressionMultiImageCapableOutputHandlerBlock multiHandler;
    bool doNotOutput;
    bool hasIjkPts;
    uint64_t ijkDtsBits;
    uint64_t ijkPtsBits;
    uint32_t ijkSerial;
};

static bool extractAnnexBParamSets(CMFormatDescriptionRef fmt, CMVideoCodecType ct,
                                   std::vector<uint8_t> *outParams, int *outNalLen, bool *outIsHighBitDepth) {
    outParams->clear();
    *outNalLen = 4;
    *outIsHighBitDepth = false;
    static const uint8_t sc[4] = { 0, 0, 0, 1 };

    if (gSym.CMFormatDescriptionGetExtension) {
        CFTypeRef bpc = gSym.CMFormatDescriptionGetExtension(fmt, CFSTR("BitsPerComponent"));
        if (bpc && CFGetTypeID(bpc) == CFNumberGetTypeID()) {
            int bits = 8;
            CFNumberGetValue(static_cast<CFNumberRef>(bpc), kCFNumberIntType, &bits);
            if (bits > 8) *outIsHighBitDepth = true;
        }
    }

    if (ct == kFourCC_avc1 && gSym.CMVideoFormatDescriptionGetH264Param) {
        size_t count = 0;
        int nalLen = 4;
        if (gSym.CMVideoFormatDescriptionGetH264Param(fmt, 0, nullptr, nullptr, &count, &nalLen) == 0) {
            if (nalLen == 1 || nalLen == 2 || nalLen == 4) *outNalLen = nalLen;
            for (size_t i = 0; i < count; ++i) {
                const uint8_t *ptr = nullptr;
                size_t len = 0;
                if (gSym.CMVideoFormatDescriptionGetH264Param(fmt, i, &ptr, &len, nullptr, nullptr) == 0 && ptr && len > 0) {
                    if ((ptr[0] & 0x1Fu) == 7u && len >= 2u) {
                        uint8_t prof = ptr[1];
                        if (prof == 110u || prof == 122u || prof == 244u) *outIsHighBitDepth = true;
                    }
                    outParams->insert(outParams->end(), sc, sc + 4);
                    outParams->insert(outParams->end(), ptr, ptr + len);
                }
            }
            return !outParams->empty();
        }
    } else if ((ct == kFourCC_hvc1 || ct == kFourCC_hev1) && gSym.CMVideoFormatDescriptionGetHEVCParam) {
        size_t count = 0;
        int nalLen = 4;
        if (gSym.CMVideoFormatDescriptionGetHEVCParam(fmt, 0, nullptr, nullptr, &count, &nalLen) == 0) {
            if (nalLen == 1 || nalLen == 2 || nalLen == 4) *outNalLen = nalLen;
            for (size_t i = 0; i < count; ++i) {
                const uint8_t *ptr = nullptr;
                size_t len = 0;
                if (gSym.CMVideoFormatDescriptionGetHEVCParam(fmt, i, &ptr, &len, nullptr, nullptr) == 0 && ptr && len > 0) {
                    /* HEVC profile_idc == 2 (Main 10) sits at SPS byte offset 3 bits [4:0] (after 2B NALU hdr + 1B VPS/layer) */
                    uint8_t nalType = (ptr[0] >> 1) & 0x3Fu;
                    if (nalType == 33u && len >= 4u && (ptr[3] & 0x1Fu) == 2u) {
                        *outIsHighBitDepth = true;
                    }
                    outParams->insert(outParams->end(), sc, sc + 4);
                    outParams->insert(outParams->end(), ptr, ptr + len);
                }
            }
            return !outParams->empty();
        }
    } else if (ct == kFourCC_av01 && gSym.CMFormatDescriptionGetExtension) {
        CFTypeRef atoms = gSym.CMFormatDescriptionGetExtension(fmt, CFSTR("SampleDescriptionExtensionAtoms"));
        if (atoms && CFGetTypeID(atoms) == CFDictionaryGetTypeID()) {
            CFTypeRef av1c = CFDictionaryGetValue(static_cast<CFDictionaryRef>(atoms), CFSTR("av1C"));
            if (av1c && CFGetTypeID(av1c) == CFDataGetTypeID() && CFDataGetLength(static_cast<CFDataRef>(av1c)) >= 4) {
                const uint8_t *b = CFDataGetBytePtr(static_cast<CFDataRef>(av1c));
                /* ISO/IEC av1C byte 2: bit 6 = high_bitdepth, bit 5 = twelve_bit */
                if ((b[2] & 0x60u) != 0u) *outIsHighBitDepth = true;
            }
        }
    }
    return true; /* VP9 / AV1 don't require parameter sets */
}

/* Toll-free bridged NSObject so CFRetain/CFRelease manage our session lifetime natively! */
} // namespace

@interface Tb375fcHwVtSession : NSObject {
@public
    std::recursive_mutex mtx;
    bool invalidated;
    bool openFailed;
    uint32_t sessionId;
    uint32_t codecId;
    CMVideoCodecType codecType;
    int32_t width;
    int32_t height;
    int nalLenSize;
    bool needParams;
    bool ijkSyncPtsPatch;
    uint32_t ijkDtsOff;
    uint32_t ijkPtsOff;
    uint32_t ijkSerialOff;
    bool temporalBlockMode;
    bool outputBgra;
    uint64_t nextKey;
    uint64_t framesIn;
    uint64_t framesOut;
    uint64_t ptsHits;
    uint64_t ptsMisses;
    uint64_t ptsNonMono;
    int64_t  lastOutPtsVal;
    bool     hasLastOutPts;
    uint32_t errLogs;
    uint32_t consecutiveErrors;
    uint64_t totalDecUs;
    uint64_t totalDetileUs;
    uint64_t startUs;
    VTDecompressionOutputCallbackRecordCompat cbRec;
    VTDecompressionOutputMultiImageCallbackFn multiCb;
    void *multiRefCon;
    CVPixelBufferPoolRef pool;
    uint32_t poolW;
    uint32_t poolH;
    std::vector<uint8_t> paramSets;
    std::vector<uint8_t> annexBBuf;
    std::vector<uint8_t> scratchIn;
    std::vector<uint8_t> rawY;
    std::vector<uint8_t> rawUV;
    std::vector<uint8_t> scratchNv12Y;
    std::vector<uint8_t> scratchNv12UV;
    std::unordered_map<uint64_t, PendingMeta> pending;
}
- (void)closeHwSession;
@end

static std::mutex gSessSetMtx;
static std::unordered_set<const void *> gLiveSessions;

@implementation Tb375fcHwVtSession
- (void)closeHwSession {
    std::vector<std::pair<uint64_t, PendingMeta>> dropped;
    VTDecompressionOutputCallbackRecordCompat savedCbRec = {};
    VTDecompressionOutputMultiImageCallbackFn savedMultiCb = nullptr;
    void *savedMultiRefCon = nullptr;
    bool savedIjkPatch = false;
    uint32_t savedDtsOff = 0u, savedPtsOff = 0u, savedSerOff = 0u;
    {
        std::lock_guard<std::recursive_mutex> lk(mtx);
        if (invalidated) return;
        invalidated = true;
        savedCbRec = cbRec;
        savedMultiCb = multiCb;
        savedMultiRefCon = multiRefCon;
        savedIjkPatch = ijkSyncPtsPatch;
        savedDtsOff = ijkDtsOff;
        savedPtsOff = ijkPtsOff;
        savedSerOff = ijkSerialOff;
        if (!pending.empty()) {
            dropped.reserve(pending.size());
            for (auto &kv : pending) {
                dropped.emplace_back(kv.first, std::move(kv.second));
            }
            pending.clear();
        }
        if (sessionId != 0u && gVdecConn != IO_OBJECT_NULL) {
            Tb375fcVdecCloseIn cin = { sessionId, 0u };
            IOConnectCallStructMethod(gVdecConn, MALI_SEL_VDEC_CLOSE, &cin, sizeof(cin), nullptr, nullptr);
            uint64_t elMs = (nowUs() - startUs) / 1000ULL;
            vtLog("[mali-vt-hw] close s=%u codec=%u %dx%d in=%llu out=%llu ptsHit=%llu miss=%llu nonMono=%llu avgDec=%.2fms avgDet=%.2fms dur=%llums drop=%zu",
                  sessionId, codecId, width, height, framesIn, framesOut,
                  ptsHits, ptsMisses, ptsNonMono,
                  framesOut ? (double)totalDecUs / (1000.0 * framesOut) : 0.0,
                  framesOut ? (double)totalDetileUs / (1000.0 * framesOut) : 0.0,
                  elMs, dropped.size());
            sessionId = 0u;
        }
        if (pool && gSym.CVPixelBufferPoolRelease) {
            gSym.CVPixelBufferPoolRelease(pool);
            pool = nullptr;
        }
        scratchNv12Y.clear();
        scratchNv12UV.clear();
    }
    if (!dropped.empty()) {
        std::sort(dropped.begin(), dropped.end(),
                  [](const auto &a, const auto &b) { return a.first < b.first; });
        for (const auto &entry : dropped) {
            const PendingMeta &meta = entry.second;
            if (meta.multiHandler) {
                meta.multiHandler(-12909, 2u /* kVTDecodeInfo_FrameDropped */, nullptr, nullptr, meta.pts, meta.dur);
            } else if (meta.handler) {
                meta.handler(-12909, 2u /* kVTDecodeInfo_FrameDropped */, nullptr, meta.pts, meta.dur);
            } else if (savedCbRec.decompressionOutputCallback) {
                uint8_t *ijkCtx = nullptr;
                uint64_t savedDts = 0ULL, savedPts = 0ULL;
                uint32_t savedSerial = 0u;
                if (savedIjkPatch && meta.hasIjkPts && savedCbRec.decompressionOutputRefCon) {
                    ijkCtx = static_cast<uint8_t *>(savedCbRec.decompressionOutputRefCon);
                    memcpy(&savedDts,    ijkCtx + savedDtsOff, 8u);
                    memcpy(&savedPts,    ijkCtx + savedPtsOff, 8u);
                    memcpy(&savedSerial, ijkCtx + savedSerOff, 4u);
                    memcpy(ijkCtx + savedDtsOff, &meta.ijkDtsBits, 8u);
                    memcpy(ijkCtx + savedPtsOff, &meta.ijkPtsBits, 8u);
                    memcpy(ijkCtx + savedSerOff, &meta.ijkSerial,  4u);
                }
                savedCbRec.decompressionOutputCallback(savedCbRec.decompressionOutputRefCon, meta.srcRefCon,
                                                       -12909, 2u /* kVTDecodeInfo_FrameDropped */, nullptr,
                                                       meta.pts, meta.dur);
                if (ijkCtx) {
                    memcpy(ijkCtx + savedDtsOff, &savedDts,    8u);
                    memcpy(ijkCtx + savedPtsOff, &savedPts,    8u);
                    memcpy(ijkCtx + savedSerOff, &savedSerial, 4u);
                }
            } else if (savedMultiCb) {
                savedMultiCb(savedMultiRefCon, meta.srcRefCon,
                             -12909, 2u /* kVTDecodeInfo_FrameDropped */, nullptr,
                             meta.pts, meta.dur);
            }
        }
    }
}

- (void)dealloc {
    {
        std::lock_guard<std::mutex> lk(gSessSetMtx);
        gLiveSessions.erase((__bridge const void *)self);
    }
    [self closeHwSession];
}
@end

namespace {

static Tb375fcHwVtSession *lookupSession(const void *ref) {
    if (!ref) return nil;
    std::lock_guard<std::mutex> lk(gSessSetMtx);
    if (gLiveSessions.find(ref) == gLiveSessions.end()) return nil;
    return (__bridge Tb375fcHwVtSession *)ref;
}

static bool ensurePixelBufferPoolLocked(Tb375fcHwVtSession *s, uint32_t w, uint32_t h) {
    if (w == 0u || h == 0u) return false;
    if (!s->pool || s->poolW != w || s->poolH != h) {
        if (s->pool && gSym.CVPixelBufferPoolRelease) {
            gSym.CVPixelBufferPoolRelease(s->pool);
            s->pool = nullptr;
        }
        /* v20ai: 12-frame pool + NativeMaliMetalV2 IOSurfaceIncrementUseCount guarantees Mali-G615
         * and WindowServer never race CVPixelBufferPool recycling (eliminates video ghosting/flashing). */
        NSDictionary *poolAttr = @{ @"MinimumBufferCount": @12 };
        NSDictionary *pbAttr = s->outputBgra
            ? @{
                @"PixelFormatType": @(kFourCC_BGRA), /* kCVPixelFormatType_32BGRA ('BGRA') */
                @"Width": @(w),
                @"Height": @(h),
                @"IOSurfaceCoreAnimationCompatibility": @YES,
                @"IOSurfaceProperties": @{},
                @"MetalCompatibility": @YES,
              }
            : @{
                @"PixelFormatType": @(kFourCC_420v),
                @"Width": @(w),
                @"Height": @(h),
                @"IOSurfaceProperties": @{},
                @"MetalCompatibility": @YES,
              };
        CVPixelBufferPoolRef newPool = nullptr;
        if (gSym.CVPixelBufferPoolCreate(kCFAllocatorDefault,
                                         (__bridge CFDictionaryRef)poolAttr,
                                         (__bridge CFDictionaryRef)pbAttr,
                                         &newPool) != 0 || !newPool) {
            return false;
        }
        s->pool  = newPool;
        s->poolW = w;
        s->poolH = h;
    }
    return s->pool != nullptr;
}

static CVPixelBufferRef createPoolPixelBuffer(Tb375fcHwVtSession *s, uint32_t w, uint32_t h) {
    if (!ensurePixelBufferPoolLocked(s, w, h)) return nullptr;
    CVPixelBufferRef pb = nullptr;
    if (gSym.CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, s->pool, &pb) != 0) {
        return nullptr;
    }
    return pb;
}

static void emitDecodedFrame(Tb375fcHwVtSession *s, const Tb375fcVdecDecodeOut &dout,
                             VTDecompressionOutputHandlerBlock fallbackHandler,
                             VTDecompressionMultiImageCapableOutputHandlerBlock fallbackMultiHandler) {
    PendingMeta meta = {};
    meta.pts = { static_cast<int64_t>(dout.disp_pts_ns), 1000000000, 1u, 0 };
    meta.dur = { 0, 1, 0u, 0 };
    bool ptsHit = false;
    auto it = s->pending.find(dout.disp_pts_ns);
    if (it != s->pending.end()) {
        meta = it->second;
        s->pending.erase(it);
        ptsHit = true;
        ++s->ptsHits;
    } else {
        ++s->ptsMisses;
        /* Graceful fallback: pick the smallest PTS in s->pending (display order!) rather than
         * emitting a bogus pts=0 / key that breaks bili-universal's m_sort_queue! */
        if (!s->pending.empty()) {
            auto best = s->pending.begin();
            for (auto cur = s->pending.begin(); cur != s->pending.end(); ++cur) {
                const bool curValid = cmTimeIsValid(cur->second.pts);
                const bool bestValid = cmTimeIsValid(best->second.pts);
                if (curValid && (!bestValid || cmTimeLess(cur->second.pts, best->second.pts))) {
                    best = cur;
                }
            }
            meta = best->second;
            s->pending.erase(best);
        }
    }

    auto invokeOutput = [&](OSStatus st, VTDecodeInfoFlags infoFlags, CVPixelBufferRef buf) {
        VTDecompressionMultiImageCapableOutputHandlerBlock mblk = meta.multiHandler ? meta.multiHandler : fallbackMultiHandler;
        VTDecompressionOutputHandlerBlock blk = meta.handler ? meta.handler : fallbackHandler;
        if (mblk) {
            mblk(st, infoFlags, buf, nullptr, meta.pts, meta.dur);
        } else if (blk) {
            blk(st, infoFlags, buf, meta.pts, meta.dur);
        } else if (s->cbRec.decompressionOutputCallback) {
            uint8_t *ijkCtx = nullptr;
            uint64_t savedDts = 0ULL, savedPts = 0ULL;
            uint32_t savedSerial = 0u;
            if (s->ijkSyncPtsPatch && meta.hasIjkPts && s->cbRec.decompressionOutputRefCon) {
                ijkCtx = static_cast<uint8_t *>(s->cbRec.decompressionOutputRefCon);
                memcpy(&savedDts,    ijkCtx + s->ijkDtsOff, 8u);
                memcpy(&savedPts,    ijkCtx + s->ijkPtsOff, 8u);
                memcpy(&savedSerial, ijkCtx + s->ijkSerialOff, 4u);
                memcpy(ijkCtx + s->ijkDtsOff,    &meta.ijkDtsBits, 8u);
                memcpy(ijkCtx + s->ijkPtsOff,    &meta.ijkPtsBits, 8u);
                memcpy(ijkCtx + s->ijkSerialOff, &meta.ijkSerial,  4u);
            }
            s->cbRec.decompressionOutputCallback(s->cbRec.decompressionOutputRefCon, meta.srcRefCon,
                                                 st, infoFlags, buf, meta.pts, meta.dur);
            if (ijkCtx) {
                memcpy(ijkCtx + s->ijkDtsOff,    &savedDts,    8u);
                memcpy(ijkCtx + s->ijkPtsOff,    &savedPts,    8u);
                memcpy(ijkCtx + s->ijkSerialOff, &savedSerial, 4u);
            }
        } else if (s->multiCb) {
            s->multiCb(s->multiRefCon, meta.srcRefCon, st, infoFlags, nullptr, meta.pts, meta.dur);
        }
    };

    const bool hasSink = (meta.multiHandler != nil) || (fallbackMultiHandler != nil) ||
                         (meta.handler != nil) || (fallbackHandler != nil) ||
                         (s->cbRec.decompressionOutputCallback != nullptr) ||
                         (s->multiCb != nullptr);
    if (!hasSink) return;

    if (meta.doNotOutput) {
        ++s->framesOut;
        if (s->framesOut <= 8u) {
            vtLog("[mali-vt-hw] s=%u f#%llu key=%llu hit=%d DoNotOutput pts=%lld/%d pend=%zu",
                  s->sessionId, s->framesOut, dout.disp_pts_ns, ptsHit ? 1 : 0,
                  (long long)meta.pts.value, meta.pts.timescale, s->pending.size());
        }
        invokeOutput(0, 2u /* kVTDecodeInfo_FrameDropped */, nullptr);
        return;
    }

    const uint32_t outW = dout.crop_w ? dout.crop_w : dout.pic_w;
    const uint32_t outH = dout.crop_h ? dout.crop_h : dout.pic_h;
    const uint32_t bufW = dout.buf_w ? dout.buf_w : ((outW + 15u) & ~15u);
    const uint32_t bufH = dout.buf_h ? dout.buf_h : ((outH + 31u) & ~31u);
    if (outW == 0u || outH == 0u) {
        invokeOutput(-12909, 2u /* kVTDecodeInfo_FrameDropped */, nullptr);
        return;
    }

    CVPixelBufferRef pb = createPoolPixelBuffer(s, outW, outH);
    if (!pb) {
        invokeOutput(-12909, 2u /* kVTDecodeInfo_FrameDropped */, nullptr);
        return;
    }

    const bool isHd = (outW >= 1280u || outH >= 720u);
    const uint64_t tDet0 = nowUs();
    if (gSym.CVPixelBufferLockBaseAddress(pb, 0) == 0) {
        const uint8_t *srcY  = s->rawY.data();
        const uint8_t *srcUV = (dout.uv_bytes > 0u) ? s->rawUV.data() : (s->rawY.data() + static_cast<size_t>(bufW) * bufH);

        if (s->outputBgra) {
            uint8_t *dstBgra = static_cast<uint8_t *>(gSym.CVPixelBufferGetBaseAddress(pb));
            uint32_t bgraStr = static_cast<uint32_t>(gSym.CVPixelBufferGetBytesPerRow(pb));
            if (dstBgra && bgraStr >= outW * 4u) {
                const uint8_t *linY = srcY;
                const uint8_t *linUV = srcUV;
                uint32_t linYStr = bufW;
                uint32_t linUVStr = bufW;
                if (dout.fourcc != kFourCC_NV12) {
                    /* Detile MM21 / M21S into linear NV12 scratch planes before YUV->BGRA conversion. */
                    const uint32_t detStr = (outW + 15u) & ~15u;
                    const size_t yNeed = static_cast<size_t>(detStr) * outH;
                    const size_t uvNeed = static_cast<size_t>(detStr) * ((outH + 1u) >> 1);
                    if (s->scratchNv12Y.size() < yNeed) s->scratchNv12Y.resize(yNeed);
                    if (s->scratchNv12UV.size() < uvNeed) s->scratchNv12UV.resize(uvNeed);
                    tb375fc_detile_mm21_to_nv12(srcY, srcUV, bufW,
                                                s->scratchNv12Y.data(), detStr,
                                                s->scratchNv12UV.data(), detStr,
                                                outW, outH);
                    linY = s->scratchNv12Y.data();
                    linUV = s->scratchNv12UV.data();
                    linYStr = detStr;
                    linUVStr = detStr;
                }
                tb375fc_nv12_to_bgra(linY, linYStr, linUV, linUVStr,
                                     dstBgra, bgraStr, outW, outH, isHd);
            }
        } else {
            uint8_t *dstY  = static_cast<uint8_t *>(gSym.CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            uint8_t *dstUV = static_cast<uint8_t *>(gSym.CVPixelBufferGetBaseAddressOfPlane(pb, 1));
            uint32_t yStr  = static_cast<uint32_t>(gSym.CVPixelBufferGetBytesPerRowOfPlane(pb, 0));
            uint32_t uvStr = static_cast<uint32_t>(gSym.CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
            if (dout.fourcc == kFourCC_NV12) {
                tb375fc_copy_linear_plane(srcY, bufW, dstY, yStr, outW, outH);
                tb375fc_copy_linear_plane(srcUV, bufW, dstUV, uvStr, (outW + 1u) & ~1u, (outH + 1u) >> 1);
            } else {
                /* Default MM21 / M21S: 16x32 Y tiles + 16x16 UV byte tiles -> linear NV12 ('420v'). */
                tb375fc_detile_mm21_to_nv12(srcY, srcUV, bufW, dstY, yStr, dstUV, uvStr, outW, outH);
            }
        }
        gSym.CVPixelBufferUnlockBaseAddress(pb, 0);
    }
    s->totalDetileUs += (nowUs() - tDet0);

    if (gSym.CVBufferSetAttachment) {
        if (s->outputBgra) {
            gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferColorPrimaries"), CFSTR("ITU_R_709_2"), 1u);
            gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferTransferFunction"), CFSTR("IEC_sRGB"), 1u);
        } else {
            CFStringRef matrix = isHd ? CFSTR("ITU_R_709_2") : CFSTR("ITU_R_601_4");
            CFStringRef prim   = isHd ? CFSTR("ITU_R_709_2") : CFSTR("SMPTE_C");
            gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferYCbCrMatrix"), matrix, 1u);
            gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferColorPrimaries"), prim, 1u);
            gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferTransferFunction"), CFSTR("ITU_R_709_2"), 1u);
        }
    }

    if ((meta.pts.flags & 1u) != 0u) {
        if (s->hasLastOutPts && meta.pts.value < s->lastOutPtsVal) {
            ++s->ptsNonMono;
        }
        s->lastOutPtsVal = meta.pts.value;
        s->hasLastOutPts = true;
    }
    ++s->framesOut;
    if (s->framesOut <= 8u) {
        vtLog("[mali-vt-hw] s=%u f#%llu key=%llu hit=%d pts=%lld/%d pend=%zu",
              s->sessionId, s->framesOut, dout.disp_pts_ns, ptsHit ? 1 : 0,
              (long long)meta.pts.value, meta.pts.timescale, s->pending.size());
    }
    if (s->framesOut == 1u || (s->framesOut % 120u) == 0u) {
        vtLog("[mali-vt-hw] s=%u frame#%llu %ux%u(buf=%ux%u) fcc=0x%08x hit=%llu miss=%llu nm=%llu avgDec=%.2fms avgDet=%.2fms",
              s->sessionId, s->framesOut, outW, outH, bufW, bufH, dout.fourcc,
              s->ptsHits, s->ptsMisses, s->ptsNonMono,
              (double)s->totalDecUs / (1000.0 * s->framesOut),
              (double)s->totalDetileUs / (1000.0 * s->framesOut));
    }

    invokeOutput(0, 0u, pb);
    CFRelease(pb);
}

static void pollRemainingFramesLocked(Tb375fcHwVtSession *s,
                                      VTDecompressionOutputHandlerBlock fallbackHandler,
                                      VTDecompressionMultiImageCapableOutputHandlerBlock fallbackMultiHandler) {
    for (int iter = 0; iter < 32; ++iter) {
        Tb375fcVdecPollIn pin = {};
        pin.session_id     = s->sessionId;
        pin.dst_y_user_va  = reinterpret_cast<uint64_t>(s->rawY.data());
        pin.dst_y_size     = static_cast<uint32_t>(s->rawY.size());
        pin.dst_uv_user_va = reinterpret_cast<uint64_t>(s->rawUV.data());
        pin.dst_uv_size    = static_cast<uint32_t>(s->rawUV.size());
        Tb375fcVdecDecodeOut dout = {};
        size_t outSz = sizeof(dout);
        if (IOConnectCallStructMethod(gVdecConn, MALI_SEL_VDEC_POLL, &pin, sizeof(pin), &dout, &outSz) != KERN_SUCCESS) {
            break;
        }
        if (dout.disp_ready == 0u && dout.disp_more > 0u &&
            (dout.y_bytes > s->rawY.size() || dout.uv_bytes > s->rawUV.size())) {
            if (dout.y_bytes > s->rawY.size() && dout.y_bytes <= 32u * 1024u * 1024u) s->rawY.resize(dout.y_bytes);
            if (dout.uv_bytes > s->rawUV.size() && dout.uv_bytes <= 16u * 1024u * 1024u) s->rawUV.resize(dout.uv_bytes);
            continue;
        }
        if (dout.disp_ready == 0u) break;
        emitDecodedFrame(s, dout, fallbackHandler, fallbackMultiHandler);
        if (dout.disp_more == 0u) break;
    }
}

static bool ensureHwSessionOpenLocked(Tb375fcHwVtSession *s) {
    if (s->invalidated) return false;
    if (s->sessionId != 0u) return true;
    if (s->openFailed) return false;
    Tb375fcVdecOpenIn oin = { s->codecId, static_cast<uint32_t>(s->width), static_cast<uint32_t>(s->height), 0u };
    Tb375fcVdecOpenOut oout = {};
    size_t outSz = sizeof(oout);
    io_connect_t c = getVdecConn();
    if (c != IO_OBJECT_NULL &&
        IOConnectCallStructMethod(c, MALI_SEL_VDEC_OPEN, &oin, sizeof(oin), &oout, &outSz) == KERN_SUCCESS &&
        oout.status == 0 && oout.session_id != 0u) {
        s->sessionId = oout.session_id;
        s->startUs   = nowUs();
        vtLog("[mali-vt-hw] open s=%u codec='%c%c%c%c'(%u) %dx%d nalLen=%d ps=%zuB",
              s->sessionId,
              (s->codecType >> 24) & 0xFF, (s->codecType >> 16) & 0xFF,
              (s->codecType >> 8) & 0xFF, s->codecType & 0xFF,
              s->codecId, s->width, s->height, s->nalLenSize, s->paramSets.size());
        if (s->ijkSyncPtsPatch) {
            vtLog("[mali-vt-hw] s=%u IJKVideoToolBoxSync PTS-sync armed (dts=+0x%x pts=+0x%x ser=+0x%x)",
                  s->sessionId, s->ijkDtsOff, s->ijkPtsOff, s->ijkSerialOff);
        }
        return true;
    }
    s->openFailed = true;
    vtLog("[mali-vt-hw] open kernel fail codec='%c%c%c%c'(%u) %dx%d st=%d -> SW",
          (s->codecType >> 24) & 0xFF, (s->codecType >> 16) & 0xFF,
          (s->codecType >> 8) & 0xFF, s->codecType & 0xFF,
          s->codecId, s->width, s->height, oout.status);
    return false;
}

static bool scanAnnexBForIdr(const uint8_t *p, size_t len, CMVideoCodecType ct) {
    for (size_t i = 0u; i + 3u < len; ++i) {
        if (p[i] == 0u && p[i + 1u] == 0u) {
            size_t nalPos = 0u;
            if (p[i + 2u] == 1u && i + 3u < len) {
                nalPos = i + 3u;
            } else if (p[i + 2u] == 0u && i + 4u < len && p[i + 3u] == 1u) {
                nalPos = i + 4u;
            }
            if (nalPos > 0u) {
                if (ct == kFourCC_avc1) {
                    if ((p[nalPos] & 0x1Fu) == 5u) return true;
                } else {
                    const uint8_t nt = (p[nalPos] >> 1) & 0x3Fu;
                    if (nt >= 16u && nt <= 21u) return true;
                }
                i = nalPos;
            }
        }
    }
    return false;
}

static OSStatus decodeCommon(Tb375fcHwVtSession *s, CMSampleBufferRef sbuf,
                             VTDecodeFrameFlags flags,
                             void *srcRefCon, VTDecompressionOutputHandlerBlock handler,
                             VTDecompressionMultiImageCapableOutputHandlerBlock multiHandler,
                             VTDecodeInfoFlags *infoFlagsOut) {
    if (infoFlagsOut) *infoFlagsOut = 0u;
    if (!sbuf) return -12902;
    CMBlockBufferRef bb = gSym.CMSampleBufferGetDataBuffer(sbuf);
    if (!bb) return -12902;
    const size_t rawLen = gSym.CMBlockBufferGetDataLength(bb);
    if (rawLen == 0u || rawLen > 7u * 1024u * 1024u) return -12902;

    std::lock_guard<std::recursive_mutex> lk(s->mtx);
    if (s->invalidated) return -12903;
    if (s->sessionId == 0u && !ensureHwSessionOpenLocked(s)) {
        return -12909; /* kVTVideoDecoderMalfunctionErr -> allows player SW fallback */
    }

    if (s->scratchIn.size() < rawLen) s->scratchIn.resize(rawLen);
    if (gSym.CMBlockBufferCopyDataBytes(bb, 0, rawLen, s->scratchIn.data()) != 0) return -12902;

    const uint8_t *sendPtr = s->scratchIn.data();
    size_t sendLen = rawLen;
    bool isIdr = false;
    bool validAvcc = false;
    bool alreadyAnnexB = false;

    if (s->codecType == kFourCC_avc1 || s->codecType == kFourCC_hvc1 || s->codecType == kFourCC_hev1) {
        const uint8_t *p = s->scratchIn.data();
        const uint8_t *end = p + rawLen;
        const int nl = s->nalLenSize;
        /* Strictly validate AVCC/HVCC length-prefixed framing across the ENTIRE buffer.
         * Previously, checking p[0]==0 && p[1]==0 && p[2]==1 misclassified every 256..511 B
         * 4-byte AVCC NALU (length bytes 00 00 01 XX) as Annex-B, feeding corrupt framing to VCP! */
        validAvcc = (nl == 1 || nl == 2 || nl == 4) && (rawLen > static_cast<size_t>(nl));
        if (validAvcc) {
            const uint8_t *q = p;
            size_t nals = 0;
            while (q < end) {
                if (q + nl > end) { validAvcc = false; break; }
                uint32_t sz = 0u;
                for (int i = 0; i < nl; ++i) sz = (sz << 8) | q[i];
                q += nl;
                if (sz == 0u || q + sz > end) { validAvcc = false; break; }
                if (s->codecType == kFourCC_avc1) {
                    if ((q[0] & 0x1Fu) == 5u) isIdr = true;
                } else {
                    uint8_t nt = (q[0] >> 1) & 0x3Fu;
                    if (nt >= 16u && nt <= 21u) isIdr = true;
                }
                q += sz;
                ++nals;
            }
            if (nals == 0u || q != end) validAvcc = false;
        }
        alreadyAnnexB = !validAvcc &&
            (rawLen >= 4u && p[0] == 0u && p[1] == 0u && (p[2] == 1u || (p[2] == 0u && p[3] == 1u)));
        if (alreadyAnnexB) {
            isIdr = scanAnnexBForIdr(p, rawLen, s->codecType);
        }
    } else {
        isIdr = (s->framesIn == 0u);
    }

    if (s->rawY.empty()) {
        const size_t estY = static_cast<size_t>((s->width + 63) & ~63) * ((s->height + 63) & ~63) + 16384u;
        s->rawY.resize(estY < 65536u ? 65536u : estY);
        s->rawUV.resize((estY / 2u) + 16384u);
    }

    if (s->codecType == kFourCC_avc1 || s->codecType == kFourCC_hvc1 || s->codecType == kFourCC_hev1) {
        static const uint8_t sc[4] = { 0, 0, 0, 1 };
        s->annexBBuf.clear();
        const uint8_t *p = s->scratchIn.data();
        const uint8_t *end = p + rawLen;
        const int nl = s->nalLenSize;
        if ((s->needParams || isIdr) && !s->paramSets.empty()) {
            s->annexBBuf.insert(s->annexBBuf.end(), s->paramSets.begin(), s->paramSets.end());
            s->needParams = false;
        }
        if (alreadyAnnexB) {
            s->annexBBuf.insert(s->annexBBuf.end(), p, end);
        } else if (validAvcc) {
            while (p + nl <= end) {
                uint32_t sz = 0u;
                for (int i = 0; i < nl; ++i) sz = (sz << 8) | p[i];
                p += nl;
                if (sz == 0u || p + sz > end) break;
                s->annexBBuf.insert(s->annexBBuf.end(), sc, sc + 4);
                s->annexBBuf.insert(s->annexBBuf.end(), p, p + sz);
                p += sz;
            }
        } else {
            /* Best-effort AVCC parse fallback for trailing padding bytes */
            while (p + nl <= end) {
                uint32_t sz = 0u;
                for (int i = 0; i < nl; ++i) sz = (sz << 8) | p[i];
                p += nl;
                if (sz == 0u || p + sz > end) break;
                s->annexBBuf.insert(s->annexBBuf.end(), sc, sc + 4);
                s->annexBBuf.insert(s->annexBBuf.end(), p, p + sz);
                p += sz;
            }
        }
        sendPtr = s->annexBBuf.data();
        sendLen = s->annexBBuf.size();
        if (sendLen == 0u) return -12902;
    }

    /* v20al: WebCoreDecompressionSession / VideoMediaSampleRenderer passes kVTDecodeFrame_EnableTemporalProcessing
     * (flags & 0x8) with a per-call completion block that serializes 1 sample at a time and MUST settle
     * exactly once per call (including with (0, 0, nullptr) during initial DPB fill). */
    const bool isTemporalBlock = ((handler != nil || multiHandler != nil) && ((flags & 0x8u) != 0u));
    if (isTemporalBlock) s->temporalBlockMode = true;

    const uint64_t key = ++s->nextKey;
    PendingMeta meta = {};
    CMTimeCompat pts = { 0, 0, 0u, 0 };
    if (gSym.CMSampleBufferGetOutputPresentationTimeStamp) {
        pts = gSym.CMSampleBufferGetOutputPresentationTimeStamp(sbuf);
    }
    if ((pts.flags & 1u) == 0u) {
        pts = gSym.CMSampleBufferGetPresentationTimeStamp(sbuf);
    }
    CMTimeCompat dur = { 0, 0, 0u, 0 };
    if (gSym.CMSampleBufferGetOutputDuration) {
        dur = gSym.CMSampleBufferGetOutputDuration(sbuf);
    }
    if ((dur.flags & 1u) == 0u) {
        dur = gSym.CMSampleBufferGetDuration(sbuf);
    }
    meta.pts          = pts;
    meta.dur          = dur;
    meta.srcRefCon    = srcRefCon;
    meta.handler      = isTemporalBlock ? nil : (handler ? [handler copy] : nil);
    meta.multiHandler = isTemporalBlock ? nil : (multiHandler ? [multiHandler copy] : nil);
    meta.doNotOutput  = ((flags & 2u) != 0u); /* kVTDecodeFrame_DoNotOutputFrame */
    if (s->ijkSyncPtsPatch && s->cbRec.decompressionOutputRefCon != nullptr && srcRefCon == nullptr) {
        const uint8_t *ctx = static_cast<const uint8_t *>(s->cbRec.decompressionOutputRefCon);
        memcpy(&meta.ijkDtsBits, ctx + s->ijkDtsOff, 8u);
        memcpy(&meta.ijkPtsBits, ctx + s->ijkPtsOff, 8u);
        memcpy(&meta.ijkSerial,  ctx + s->ijkSerialOff, 4u);
        meta.hasIjkPts = true;
    }
    if (s->pending.size() > 64u) {
        uint64_t oldest = UINT64_MAX;
        for (const auto &kv : s->pending) {
            if (kv.first < oldest) oldest = kv.first;
        }
        if (oldest != UINT64_MAX) s->pending.erase(oldest);
    }
    s->pending[key] = meta;

    Tb375fcVdecDecodeIn din = {};
    din.session_id     = s->sessionId;
    din.bs_size        = static_cast<uint32_t>(sendLen);
    din.bs_user_va     = reinterpret_cast<uint64_t>(sendPtr);
    din.pts_ns         = key;
    din.dst_y_user_va  = reinterpret_cast<uint64_t>(s->rawY.data());
    din.dst_y_size     = static_cast<uint32_t>(s->rawY.size());
    din.dst_uv_user_va = reinterpret_cast<uint64_t>(s->rawUV.data());
    din.dst_uv_size    = static_cast<uint32_t>(s->rawUV.size());

    Tb375fcVdecDecodeOut dout = {};
    size_t outSz = sizeof(dout);
    const uint64_t t0 = nowUs();
    kern_return_t kr = IOConnectCallStructMethod(gVdecConn, MALI_SEL_VDEC_DECODE, &din, sizeof(din), &dout, &outSz);
    s->totalDecUs += (nowUs() - t0);
    ++s->framesIn;
    if (s->framesIn <= 8u) {
        vtLog("[mali-vt-hw] s=%u in#%llu flags=0x%x idr=%d raw=%zu send=%zu kr=0x%x st=%d disp=%u more=%u",
              s->sessionId, s->framesIn, flags, isIdr ? 1 : 0, rawLen, sendLen, kr, dout.status,
              dout.disp_ready, dout.disp_more);
    }
    if (kr != KERN_SUCCESS || dout.status < 0) {
        s->pending.erase(key);
        ++s->consecutiveErrors;
        if (s->errLogs < 16u) {
            ++s->errLogs;
            vtLog("[mali-vt-hw] s=%u decode err#%u in=%llu consec=%u raw=%zu send=%zu kr=0x%x st=%d chg=0x%x err=0x%x",
                  s->sessionId, s->errLogs, s->framesIn, s->consecutiveErrors,
                  rawLen, sendLen, kr, dout.status, dout.src_chg, dout.error_map);
        }
        /* Absorb isolated transient decode errors as dropped frames instead of returning -12909
         * (bili-universal permanently drops to SW I420 on a SINGLE -12909 error!).
         * Escalate to -12909 only after 8 consecutive failures so genuinely broken streams fall back. */
        if (s->consecutiveErrors < 8u) {
            if (infoFlagsOut) *infoFlagsOut = 2u; /* kVTDecodeInfo_FrameDropped */
            if (isTemporalBlock) {
                if (multiHandler) {
                    multiHandler(0, 2u /* kVTDecodeInfo_FrameDropped */, nullptr, nullptr, pts, dur);
                } else if (handler) {
                    handler(0, 2u /* kVTDecodeInfo_FrameDropped */, nullptr, pts, dur);
                }
            }
            return 0;
        }
        return -12909; /* kVTVideoDecoderMalfunctionErr -> allows player SW fallback */
    }
    s->consecutiveErrors = 0u;
    if (dout.y_bytes > s->rawY.size() && dout.y_bytes <= 32u * 1024u * 1024u) s->rawY.resize(dout.y_bytes);
    if (dout.uv_bytes > s->rawUV.size() && dout.uv_bytes <= 16u * 1024u * 1024u) s->rawUV.resize(dout.uv_bytes);

    if (isTemporalBlock) {
        bool settled = false;
        if (dout.disp_ready) {
            emitDecodedFrame(s, dout, handler, multiHandler);
            settled = true;
        } else if (dout.disp_more > 0u) {
            /* Raw Y/UV buffer was resized above (or a frame is queued in list_disp):
             * pop AT MOST ONE frame so this temporal block settles exactly once. */
            Tb375fcVdecPollIn pin = {};
            pin.session_id     = s->sessionId;
            pin.dst_y_user_va  = reinterpret_cast<uint64_t>(s->rawY.data());
            pin.dst_y_size     = static_cast<uint32_t>(s->rawY.size());
            pin.dst_uv_user_va = reinterpret_cast<uint64_t>(s->rawUV.data());
            pin.dst_uv_size    = static_cast<uint32_t>(s->rawUV.size());
            Tb375fcVdecDecodeOut pout = {};
            size_t pOutSz = sizeof(pout);
            if (IOConnectCallStructMethod(gVdecConn, MALI_SEL_VDEC_POLL, &pin, sizeof(pin), &pout, &pOutSz) == KERN_SUCCESS &&
                pout.disp_ready != 0u) {
                emitDecodedFrame(s, pout, handler, multiHandler);
                settled = true;
            }
        }
        if (!settled) {
            /* DPB fill phase: settle current call's block once with (status=0, infoFlags=0, imageBuffer=nullptr)
             * so VideoMediaSampleRenderer resets m_isDecodingSample and immediately submits the next frame. */
            if (multiHandler) {
                multiHandler(0, 0u, nullptr, nullptr, pts, dur);
            } else if (handler) {
                handler(0, 0u, nullptr, pts, dur);
            }
        }
    } else {
        if (dout.disp_ready) {
            emitDecodedFrame(s, dout, handler, multiHandler);
        }
        if (dout.disp_more > 0u) {
            pollRemainingFramesLocked(s, handler, multiHandler);
        }
    }
    return 0;
}

/* Original VideoToolbox trampolines */
static Boolean (*gOrigIsHwSupported)(CMVideoCodecType) = nullptr;
static OSStatus (*gOrigCreate)(CFAllocatorRef, CMFormatDescriptionRef, CFDictionaryRef, CFDictionaryRef,
                               const VTDecompressionOutputCallbackRecordCompat *, VTDecompressionSessionRef *) = nullptr;
static OSStatus (*gOrigCreateWithOpts)(CFAllocatorRef, CMFormatDescriptionRef, CFDictionaryRef, CFDictionaryRef,
                                       const VTDecompressionOutputCallbackRecordCompat *, CFDictionaryRef,
                                       VTDecompressionSessionRef *) = nullptr;
static OSStatus (*gOrigDecode)(VTDecompressionSessionRef, CMSampleBufferRef, VTDecodeFrameFlags, void *, VTDecodeInfoFlags *) = nullptr;
static OSStatus (*gOrigDecodeWithOpts)(VTDecompressionSessionRef, CMSampleBufferRef, VTDecodeFrameFlags, CFDictionaryRef,
                                       void *, VTDecodeInfoFlags *) = nullptr;
static OSStatus (*gOrigDecodeHandler)(VTDecompressionSessionRef, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *, VTDecompressionOutputHandlerBlock) = nullptr;
static OSStatus (*gOrigDecodeWithOptsHandler)(VTDecompressionSessionRef, CMSampleBufferRef, VTDecodeFrameFlags, CFDictionaryRef,
                                              VTDecodeInfoFlags *, VTDecompressionOutputHandlerBlock) = nullptr;
static OSStatus (*gOrigDecodeMultiHandler)(VTDecompressionSessionRef, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *, VTDecompressionMultiImageCapableOutputHandlerBlock) = nullptr;
static OSStatus (*gOrigDecodeWithOptsMultiHandler)(VTDecompressionSessionRef, CMSampleBufferRef, VTDecodeFrameFlags, CFDictionaryRef,
                                                   VTDecodeInfoFlags *, VTDecompressionMultiImageCapableOutputHandlerBlock) = nullptr;
static OSStatus (*gOrigWaitAsync)(VTDecompressionSessionRef) = nullptr;
static OSStatus (*gOrigFinishDelayed)(VTDecompressionSessionRef) = nullptr;
static OSStatus (*gOrigFlushPool)(VTDecompressionSessionRef) = nullptr;
static Boolean  (*gOrigCanAccept)(VTDecompressionSessionRef, CMFormatDescriptionRef) = nullptr;
static void     (*gOrigInvalidate)(VTDecompressionSessionRef) = nullptr;
static OSStatus (*gOrigSetProp)(VTSessionRef, CFStringRef, CFTypeRef) = nullptr;
static OSStatus (*gOrigSetProps)(VTSessionRef, CFDictionaryRef) = nullptr;
static OSStatus (*gOrigCopyProp)(VTSessionRef, CFStringRef, CFAllocatorRef, void *) = nullptr;
static OSStatus (*gOrigCopySuppProps)(VTSessionRef, CFDictionaryRef *) = nullptr;
static OSStatus (*gOrigCopySerProps)(VTSessionRef, CFAllocatorRef, CFDictionaryRef *) = nullptr;
static Boolean  (*gOrigGetBoolProp)(VTSessionRef, CFStringRef, Boolean *) = nullptr;
static OSStatus (*gOrigVtSetProp)(VTDecompressionSessionRef, CFStringRef, CFTypeRef) = nullptr;
static OSStatus (*gOrigVtSetProps)(VTDecompressionSessionRef, CFDictionaryRef) = nullptr;
static OSStatus (*gOrigVtCopyProp)(VTDecompressionSessionRef, CFStringRef, CFAllocatorRef, void *) = nullptr;
static OSStatus (*gOrigVtCopySuppProps)(VTDecompressionSessionRef, CFDictionaryRef *) = nullptr;
static OSStatus (*gOrigVtCopySerProps)(VTDecompressionSessionRef, CFAllocatorRef, CFDictionaryRef *) = nullptr;
static OSStatus (*gOrigCopyBlackPB)(VTDecompressionSessionRef, CVPixelBufferRef *) = nullptr;
static CMTimeCompat (*gOrigGetMinPts)(VTDecompressionSessionRef) = nullptr;
static OSStatus (*gOrigGetMinMaxPts)(VTDecompressionSessionRef, CMTimeCompat *, CMTimeCompat *) = nullptr;
static OSStatus (*gOrigSetMultiImgCb)(VTDecompressionSessionRef, VTDecompressionOutputMultiImageCallbackFn, void *) = nullptr;

static Boolean myVTIsHardwareDecodeSupported(CMVideoCodecType ct) {
    const uint32_t cid = mapCodecType(ct);
    if (cid != 0u && (gQuery.codec_mask & (1u << cid)) != 0u) return true;
    return gOrigIsHwSupported ? gOrigIsHwSupported(ct) : false;
}

static bool tryCreateHwDecompressionSession(
    CMFormatDescriptionRef videoFormatDescription,
    const VTDecompressionOutputCallbackRecordCompat *outputCallback,
    VTDecompressionSessionRef *decompressionSessionOut) {
    if (!decompressionSessionOut || !videoFormatDescription || !resolveMediaSyms()) return false;
    const CMVideoCodecType ct = gSym.CMFormatDescriptionGetMediaSubType(videoFormatDescription);
    const uint32_t cid = mapCodecType(ct);
    const CMVideoDimensionsCompat dim = gSym.CMVideoFormatDescriptionGetDimensions(videoFormatDescription);
    if (cid == 0u || (gQuery.codec_mask & (1u << cid)) == 0u ||
        dim.width < 16 || dim.height < 16 ||
        static_cast<uint32_t>(dim.width) > gQuery.max_width ||
        static_cast<uint32_t>(dim.height) > gQuery.max_height) {
        return false;
    }
    std::vector<uint8_t> params;
    int nalLen = 4;
    bool isHighBit = false;
    if (!extractAnnexBParamSets(videoFormatDescription, ct, &params, &nalLen, &isHighBit) || isHighBit) {
        if (isHighBit) {
            vtLog("[mali-vt-hw] skip 10-bit/HDR codec='%c%c%c%c' %dx%d -> SW",
                  (ct >> 24) & 0xFF, (ct >> 16) & 0xFF, (ct >> 8) & 0xFF, ct & 0xFF,
                  dim.width, dim.height);
        }
        return false;
    }
    if (getVdecConn() == IO_OBJECT_NULL) return false;

    /* v20ak P2: Lazy kernel open — create lightweight session now (sessionId=0) and call
     * MALI_SEL_VDEC_OPEN on the first actual decodeCommon() frame so idle/probe VT sessions
     * never exhaust kernel VDEC slots! */
    Tb375fcHwVtSession *s = [[Tb375fcHwVtSession alloc] init];
    s->invalidated       = false;
    s->openFailed        = false;
    s->sessionId         = 0u;
    s->codecId           = cid;
    s->codecType         = ct;
    s->width             = dim.width;
    s->height            = dim.height;
    s->nalLenSize        = nalLen;
    s->needParams        = true;
    s->ijkSyncPtsPatch   = false;
    s->ijkDtsOff         = 0u;
    s->ijkPtsOff         = 0u;
    s->ijkSerialOff      = 0u;
    s->temporalBlockMode = false;
    s->outputBgra        = false;
    s->errLogs           = 0u;
    s->consecutiveErrors = 0u;
    s->startUs           = nowUs();
    s->multiCb           = nullptr;
    s->multiRefCon       = nullptr;
    s->paramSets         = std::move(params);
    if (outputCallback) {
        s->cbRec = *outputCallback;
        if (outputCallback->decompressionOutputCallback && outputCallback->decompressionOutputRefCon) {
            const uint32_t *insns = reinterpret_cast<const uint32_t *>(
                stripCodePtr(reinterpret_cast<const void *>(outputCallback->decompressionOutputCallback)));
            uint32_t buf[0x8c / 4] = {};
            vm_size_t got = 0;
            if (insns &&
                vm_read_overwrite(mach_task_self(), reinterpret_cast<vm_address_t>(insns),
                                  sizeof(buf), reinterpret_cast<vm_address_t>(buf), &got) == KERN_SUCCESS &&
                got == sizeof(buf)) {
                const uint32_t w5c = buf[0x5c / 4];
                const uint32_t w60 = buf[0x60 / 4];
                const uint32_t w64 = buf[0x64 / 4];
                const uint32_t w88 = buf[0x88 / 4];
                if ((w5c & 0xffc003ffu) == 0x91000288u &&
                    w60 == 0x3dc00100u &&
                    w64 == 0x4ee1b800u &&
                    (w88 & 0xffc003ffu) == 0xb9400288u) {
                    const uint32_t dtsOff    = (w5c >> 10) & 0xfffu;
                    const uint32_t ptsOff    = dtsOff + 8u;
                    const uint32_t serialOff = ((w88 >> 10) & 0xfffu) << 2;
                    s->ijkSyncPtsPatch = true;
                    s->ijkDtsOff       = dtsOff;
                    s->ijkPtsOff       = ptsOff;
                    s->ijkSerialOff    = serialOff;
                }
            }
        }
    }
    /* v20ar: NativeMaliMetalV2 natively supports combined '420v'/'420f' (fmt=500..548) via
     * 2-row 16-px NEON proxy, so WebKit.GPU no longer needs CPU NV12->32BGRA conversion
     * (saves ~2.5-8ms/frame on WebKit.GPU decode thread + 2.67x memory bandwidth!).
     * Keep boot-arg vdec-bgra=1 as an instant kill-switch if legacy BGRA output is ever needed. */
    int forceBgra = 0;
    s->outputBgra = (!s->ijkSyncPtsPatch && getBootArgInt("vdec-bgra=", &forceBgra) && forceBgra != 0);
    const void *rawRef = (__bridge_retained const void *)s;
    {
        std::lock_guard<std::mutex> lk(gSessSetMtx);
        gLiveSessions.insert(rawRef);
    }
    *decompressionSessionOut = const_cast<void *>(rawRef);
    vtLog("[mali-vt-hw] create (lazy) codec='%c%c%c%c'(%u) %dx%d nalLen=%d ps=%zuB ijk=%d bgra=%d",
          (ct >> 24) & 0xFF, (ct >> 16) & 0xFF, (ct >> 8) & 0xFF, ct & 0xFF,
          cid, dim.width, dim.height, nalLen, s->paramSets.size(),
          s->ijkSyncPtsPatch ? 1 : 0, s->outputBgra ? 1 : 0);
    return true;
}

static OSStatus myVTDecompressionSessionCreate(
    CFAllocatorRef allocator,
    CMFormatDescriptionRef videoFormatDescription,
    CFDictionaryRef videoDecoderSpecification,
    CFDictionaryRef destinationImageBufferAttributes,
    const VTDecompressionOutputCallbackRecordCompat *outputCallback,
    VTDecompressionSessionRef *decompressionSessionOut) {
    if (tryCreateHwDecompressionSession(videoFormatDescription, outputCallback, decompressionSessionOut)) {
        return 0;
    }
    return gOrigCreate ? gOrigCreate(allocator, videoFormatDescription, videoDecoderSpecification,
                                     destinationImageBufferAttributes, outputCallback, decompressionSessionOut)
                       : -12906;
}

static OSStatus myVTDecompressionSessionCreateWithOptions(
    CFAllocatorRef allocator,
    CMFormatDescriptionRef videoFormatDescription,
    CFDictionaryRef videoDecoderSpecification,
    CFDictionaryRef destinationImageBufferAttributes,
    const VTDecompressionOutputCallbackRecordCompat *outputCallback,
    CFDictionaryRef options,
    VTDecompressionSessionRef *decompressionSessionOut) {
    if (tryCreateHwDecompressionSession(videoFormatDescription, outputCallback, decompressionSessionOut)) {
        return 0;
    }
    return gOrigCreateWithOpts ? gOrigCreateWithOpts(allocator, videoFormatDescription, videoDecoderSpecification,
                                                     destinationImageBufferAttributes, outputCallback, options,
                                                     decompressionSessionOut)
                               : -12906;
}

static OSStatus myVTDecompressionSessionDecodeFrame(
    VTDecompressionSessionRef session, CMSampleBufferRef sbuf,
    VTDecodeFrameFlags flags, void *srcRefCon, VTDecodeInfoFlags *infoFlagsOut) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        return decodeCommon(s, sbuf, flags, srcRefCon, nil, nil, infoFlagsOut);
    }
    return gOrigDecode ? gOrigDecode(session, sbuf, flags, srcRefCon, infoFlagsOut) : -12903;
}

static OSStatus myVTDecompressionSessionDecodeFrameWithOptions(
    VTDecompressionSessionRef session, CMSampleBufferRef sbuf,
    VTDecodeFrameFlags flags, CFDictionaryRef options,
    void *srcRefCon, VTDecodeInfoFlags *infoFlagsOut) {
    (void)options;
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        return decodeCommon(s, sbuf, flags, srcRefCon, nil, nil, infoFlagsOut);
    }
    return gOrigDecodeWithOpts ? gOrigDecodeWithOpts(session, sbuf, flags, options, srcRefCon, infoFlagsOut) : -12903;
}

static OSStatus myVTDecompressionSessionDecodeFrameWithOutputHandler(
    VTDecompressionSessionRef session, CMSampleBufferRef sbuf,
    VTDecodeFrameFlags flags, VTDecodeInfoFlags *infoFlagsOut,
    VTDecompressionOutputHandlerBlock outputHandler) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        return decodeCommon(s, sbuf, flags, nullptr, outputHandler, nil, infoFlagsOut);
    }
    return gOrigDecodeHandler ? gOrigDecodeHandler(session, sbuf, flags, infoFlagsOut, outputHandler) : -12903;
}

static OSStatus myVTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler(
    VTDecompressionSessionRef session, CMSampleBufferRef sbuf,
    VTDecodeFrameFlags flags, CFDictionaryRef options,
    VTDecodeInfoFlags *infoFlagsOut,
    VTDecompressionOutputHandlerBlock outputHandler) {
    (void)options;
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        return decodeCommon(s, sbuf, flags, nullptr, outputHandler, nil, infoFlagsOut);
    }
    return gOrigDecodeWithOptsHandler
        ? gOrigDecodeWithOptsHandler(session, sbuf, flags, options, infoFlagsOut, outputHandler)
        : -12903;
}

static OSStatus myVTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler(
    VTDecompressionSessionRef session, CMSampleBufferRef sbuf,
    VTDecodeFrameFlags flags, VTDecodeInfoFlags *infoFlagsOut,
    VTDecompressionMultiImageCapableOutputHandlerBlock multiHandler) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        return decodeCommon(s, sbuf, flags, nullptr, nil, multiHandler, infoFlagsOut);
    }
    return gOrigDecodeMultiHandler
        ? gOrigDecodeMultiHandler(session, sbuf, flags, infoFlagsOut, multiHandler)
        : -12903;
}

static OSStatus myVTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler(
    VTDecompressionSessionRef session, CMSampleBufferRef sbuf,
    VTDecodeFrameFlags flags, CFDictionaryRef options,
    VTDecodeInfoFlags *infoFlagsOut,
    VTDecompressionMultiImageCapableOutputHandlerBlock multiHandler) {
    (void)options;
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        return decodeCommon(s, sbuf, flags, nullptr, nil, multiHandler, infoFlagsOut);
    }
    return gOrigDecodeWithOptsMultiHandler
        ? gOrigDecodeWithOptsMultiHandler(session, sbuf, flags, options, infoFlagsOut, multiHandler)
        : -12903;
}

static OSStatus drainSession(Tb375fcHwVtSession *s) {
    std::lock_guard<std::recursive_mutex> lk(s->mtx);
    if (s->invalidated || s->sessionId == 0u) return 0;
    Tb375fcVdecResetIn rin = { s->sessionId, TB375FC_VDEC_RESET_DRAIN };
    Tb375fcVdecResetOut rout = {};
    size_t outSz = sizeof(rout);
    if (IOConnectCallStructMethod(gVdecConn, MALI_SEL_VDEC_RESET, &rin, sizeof(rin), &rout, &outSz) == KERN_SUCCESS) {
        pollRemainingFramesLocked(s, nil, nil);
    }
    s->needParams = true;
    return 0;
}

static OSStatus myVTDecompressionSessionFinishDelayedFrames(VTDecompressionSessionRef session) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) return drainSession(s);
    return gOrigFinishDelayed ? gOrigFinishDelayed(session) : 0;
}

static OSStatus myVTDecompressionSessionFlushPixelBufferPool(VTDecompressionSessionRef session) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        (void)s;
        return 0;
    }
    return gOrigFlushPool ? gOrigFlushPool(session) : 0;
}

static OSStatus myVTDecompressionSessionWaitForAsynchronousFrames(VTDecompressionSessionRef session) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        /* decodeCommon() is synchronous; NEVER drain/reset DPB here (FFmpeg/IJKPlayer calls this
         * per-frame, and temporalBlockMode already settled every submitted block synchronously). */
        std::lock_guard<std::recursive_mutex> lk(s->mtx);
        if (!s->invalidated && s->sessionId != 0u && !s->temporalBlockMode) {
            pollRemainingFramesLocked(s, nil, nil);
        }
        return 0;
    }
    return gOrigWaitAsync ? gOrigWaitAsync(session) : 0;
}

static Boolean myVTDecompressionSessionCanAcceptFormatDescription(VTDecompressionSessionRef session,
                                                                   CMFormatDescriptionRef fmt) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        if (!fmt || !gSym.CMFormatDescriptionGetMediaSubType || !gSym.CMVideoFormatDescriptionGetDimensions) return false;
        if (gSym.CMFormatDescriptionGetMediaSubType(fmt) != s->codecType) return false;
        const CMVideoDimensionsCompat dim = gSym.CMVideoFormatDescriptionGetDimensions(fmt);
        return (dim.width == s->width && dim.height == s->height);
    }
    return gOrigCanAccept ? gOrigCanAccept(session, fmt) : false;
}

static void myVTDecompressionSessionInvalidate(VTDecompressionSessionRef session) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        [s closeHwSession];
        return;
    }
    if (gOrigInvalidate) gOrigInvalidate(session);
}

static OSStatus myVTSessionSetProperty(VTSessionRef session, CFStringRef key, CFTypeRef val) {
    if (lookupSession(session)) return 0;
    return gOrigSetProp ? gOrigSetProp(session, key, val) : 0;
}

static OSStatus myVTSessionSetProperties(VTSessionRef session, CFDictionaryRef props) {
    if (lookupSession(session)) return 0;
    return gOrigSetProps ? gOrigSetProps(session, props) : 0;
}

static OSStatus copyHwSessionProperty(Tb375fcHwVtSession *s, CFStringRef key,
                                      CFAllocatorRef allocator, void *valOut) {
    if (!key) return -12900;
    CFAllocatorRef alloc = allocator ? allocator : kCFAllocatorDefault;
    if (CFEqual(key, CFSTR("UsingHardwareAcceleratedVideoDecoder"))) {
        if (valOut) *static_cast<CFTypeRef *>(valOut) = CFRetain(kCFBooleanTrue);
        return 0;
    }
    if (CFEqual(key, CFSTR("PixelBufferPool"))) {
        std::lock_guard<std::recursive_mutex> lk(s->mtx);
        if (s->width > 0 && s->height > 0 &&
            ensurePixelBufferPoolLocked(s, static_cast<uint32_t>(s->width), static_cast<uint32_t>(s->height)) &&
            s->pool) {
            if (valOut) *static_cast<CFTypeRef *>(valOut) = CFRetain(s->pool);
            return 0;
        }
        if (valOut) *static_cast<CFTypeRef *>(valOut) = nullptr;
        return -12900;
    }
    if (CFEqual(key, CFSTR("PixelBufferPoolIsShared"))) {
        if (valOut) *static_cast<CFTypeRef *>(valOut) = CFRetain(kCFBooleanFalse);
        return 0;
    }
    if (CFEqual(key, CFSTR("NumberOfFramesBeingDecoded"))) {
        std::lock_guard<std::recursive_mutex> lk(s->mtx);
        int32_t cnt = static_cast<int32_t>(s->pending.size());
        if (valOut) *static_cast<CFTypeRef *>(valOut) = CFNumberCreate(alloc, kCFNumberSInt32Type, &cnt);
        return 0;
    }
    if (CFEqual(key, CFSTR("RealTime"))) {
        if (valOut) *static_cast<CFTypeRef *>(valOut) = CFRetain(kCFBooleanTrue);
        return 0;
    }
    if (CFEqual(key, CFSTR("OutputPoolRequestedMinimumBufferCount"))) {
        int32_t minCnt = 12;
        if (valOut) *static_cast<CFTypeRef *>(valOut) = CFNumberCreate(alloc, kCFNumberSInt32Type, &minCnt);
        return 0;
    }
    if (CFEqual(key, CFSTR("ContentHasInterframeDependencies"))) {
        if (valOut) *static_cast<CFTypeRef *>(valOut) = CFRetain(kCFBooleanTrue);
        return 0;
    }
    return -12900; /* kVTPropertyNotSupportedErr */
}

static OSStatus myVTSessionCopyProperty(VTSessionRef session, CFStringRef key,
                                        CFAllocatorRef allocator, void *valOut) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        return copyHwSessionProperty(s, key, allocator, valOut);
    }
    return gOrigCopyProp ? gOrigCopyProp(session, key, allocator, valOut) : -12900;
}

static OSStatus myVTSessionCopySupportedPropertyDictionary(VTSessionRef session, CFDictionaryRef *dictOut) {
    if (lookupSession(session)) {
        if (dictOut) *dictOut = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
                                                   &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        return 0;
    }
    return gOrigCopySuppProps ? gOrigCopySuppProps(session, dictOut) : -12900;
}

static OSStatus myVTSessionCopySerializableProperties(VTSessionRef session, CFAllocatorRef alloc, CFDictionaryRef *dictOut) {
    if (lookupSession(session)) {
        if (dictOut) *dictOut = CFDictionaryCreate(alloc ? alloc : kCFAllocatorDefault, nullptr, nullptr, 0,
                                                   &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        return 0;
    }
    return gOrigCopySerProps ? gOrigCopySerProps(session, alloc, dictOut) : -12900;
}

static Boolean myVTSessionGetBooleanIfPresent(VTSessionRef session, CFStringRef key, Boolean *outVal) {
    if (lookupSession(session)) {
        if (key && (CFEqual(key, CFSTR("UsingHardwareAcceleratedVideoDecoder")) ||
                    CFEqual(key, CFSTR("RealTime")) ||
                    CFEqual(key, CFSTR("ContentHasInterframeDependencies")))) {
            if (outVal) *outVal = true;
            return true;
        }
        if (key && CFEqual(key, CFSTR("PixelBufferPoolIsShared"))) {
            if (outVal) *outVal = false;
            return true;
        }
        return false;
    }
    return gOrigGetBoolProp ? gOrigGetBoolProp(session, key, outVal) : false;
}

static OSStatus myVTDecompressionSessionSetProperty(VTDecompressionSessionRef session, CFStringRef key, CFTypeRef val) {
    if (lookupSession(session)) return 0;
    return gOrigVtSetProp ? gOrigVtSetProp(session, key, val) : 0;
}

static OSStatus myVTDecompressionSessionSetProperties(VTDecompressionSessionRef session, CFDictionaryRef props) {
    if (lookupSession(session)) return 0;
    return gOrigVtSetProps ? gOrigVtSetProps(session, props) : 0;
}

static OSStatus myVTDecompressionSessionCopyProperty(VTDecompressionSessionRef session, CFStringRef key,
                                                     CFAllocatorRef allocator, void *valOut) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        return copyHwSessionProperty(s, key, allocator, valOut);
    }
    return gOrigVtCopyProp ? gOrigVtCopyProp(session, key, allocator, valOut) : -12900;
}

static OSStatus myVTDecompressionSessionCopySupportedPropertyDictionary(VTDecompressionSessionRef session, CFDictionaryRef *dictOut) {
    if (lookupSession(session)) {
        if (dictOut) *dictOut = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
                                                   &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        return 0;
    }
    return gOrigVtCopySuppProps ? gOrigVtCopySuppProps(session, dictOut) : -12900;
}

static OSStatus myVTDecompressionSessionCopySerializableProperties(VTDecompressionSessionRef session, CFAllocatorRef alloc, CFDictionaryRef *dictOut) {
    if (lookupSession(session)) {
        if (dictOut) *dictOut = CFDictionaryCreate(alloc ? alloc : kCFAllocatorDefault, nullptr, nullptr, 0,
                                                   &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        return 0;
    }
    return gOrigVtCopySerProps ? gOrigVtCopySerProps(session, alloc, dictOut) : -12900;
}

static OSStatus myVTDecompressionSessionCopyBlackPixelBuffer(VTDecompressionSessionRef session, CVPixelBufferRef *pbOut) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        if (!pbOut) return -12902;
        *pbOut = nullptr;
        std::lock_guard<std::recursive_mutex> lk(s->mtx);
        const uint32_t w = (s->width > 0) ? static_cast<uint32_t>(s->width) : 0u;
        const uint32_t h = (s->height > 0) ? static_cast<uint32_t>(s->height) : 0u;
        if (w == 0u || h == 0u) return -12902;
        CVPixelBufferRef pb = createPoolPixelBuffer(s, w, h);
        if (!pb) return -12906;
        if (gSym.CVPixelBufferLockBaseAddress(pb, 0) == 0) {
            if (s->outputBgra) {
                uint8_t *dstBgra = static_cast<uint8_t *>(gSym.CVPixelBufferGetBaseAddress(pb));
                size_t bgraStr   = gSym.CVPixelBufferGetBytesPerRow(pb);
                if (dstBgra && bgraStr >= static_cast<size_t>(w) * 4u) {
                    for (uint32_t y = 0u; y < h; ++y) {
                        uint32_t *row = reinterpret_cast<uint32_t *>(dstBgra + static_cast<size_t>(y) * bgraStr);
                        for (uint32_t x = 0u; x < w; ++x) row[x] = 0xFF000000u;
                    }
                }
            } else {
                uint8_t *dstY  = static_cast<uint8_t *>(gSym.CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                uint8_t *dstUV = static_cast<uint8_t *>(gSym.CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                size_t yStr    = gSym.CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                size_t uvStr   = gSym.CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                if (dstY && yStr > 0u) {
                    memset(dstY, 16, yStr * h);
                }
                if (dstUV && uvStr > 0u) {
                    memset(dstUV, 128, uvStr * ((h + 1u) >> 1));
                }
            }
            gSym.CVPixelBufferUnlockBaseAddress(pb, 0);
        }
        if (gSym.CVBufferSetAttachment) {
            if (s->outputBgra) {
                gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferColorPrimaries"), CFSTR("ITU_R_709_2"), 1u);
                gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferTransferFunction"), CFSTR("IEC_sRGB"), 1u);
            } else {
                const bool isHd = (w >= 1280u || h >= 720u);
                CFStringRef matrix = isHd ? CFSTR("ITU_R_709_2") : CFSTR("ITU_R_601_4");
                CFStringRef prim   = isHd ? CFSTR("ITU_R_709_2") : CFSTR("SMPTE_C");
                gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferYCbCrMatrix"), matrix, 1u);
                gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferColorPrimaries"), prim, 1u);
                gSym.CVBufferSetAttachment(pb, CFSTR("CVImageBufferTransferFunction"), CFSTR("ITU_R_709_2"), 1u);
            }
        }
        *pbOut = pb;
        return 0;
    }
    return gOrigCopyBlackPB ? gOrigCopyBlackPB(session, pbOut) : -12900;
}

static CMTimeCompat myVTDecompressionSessionGetMinPts(VTDecompressionSessionRef session) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        std::lock_guard<std::recursive_mutex> lk(s->mtx);
        CMTimeCompat minPts = { 0, 0, 0u, 0 };
        bool found = false;
        for (const auto &kv : s->pending) {
            const CMTimeCompat &t = kv.second.pts;
            if (!cmTimeIsValid(t)) continue;
            if (!found || cmTimeLess(t, minPts)) {
                minPts = t;
                found = true;
            }
        }
        return minPts;
    }
    CMTimeCompat inv = { 0, 0, 0u, 0 };
    return gOrigGetMinPts ? gOrigGetMinPts(session) : inv;
}

static OSStatus myVTDecompressionSessionGetMinMaxPts(VTDecompressionSessionRef session,
                                                     CMTimeCompat *minOut, CMTimeCompat *maxOut) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        std::lock_guard<std::recursive_mutex> lk(s->mtx);
        CMTimeCompat minPts = { 0, 0, 0u, 0 };
        CMTimeCompat maxPts = { 0, 0, 0u, 0 };
        bool found = false;
        for (const auto &kv : s->pending) {
            const CMTimeCompat &t = kv.second.pts;
            if (!cmTimeIsValid(t)) continue;
            if (!found) {
                minPts = t;
                maxPts = t;
                found = true;
            } else {
                if (cmTimeLess(t, minPts)) minPts = t;
                if (cmTimeLess(maxPts, t)) maxPts = t;
            }
        }
        if (minOut) *minOut = minPts;
        if (maxOut) *maxOut = maxPts;
        return 0;
    }
    return gOrigGetMinMaxPts ? gOrigGetMinMaxPts(session, minOut, maxOut) : -12900;
}

static OSStatus myVTDecompressionSessionSetMultiImageCallback(
    VTDecompressionSessionRef session,
    VTDecompressionOutputMultiImageCallbackFn cb,
    void *refCon) {
    if (Tb375fcHwVtSession *s = lookupSession(session)) {
        std::lock_guard<std::recursive_mutex> lk(s->mtx);
        s->multiCb = cb;
        s->multiRefCon = refCon;
        return 0;
    }
    return gOrigSetMultiImgCb ? gOrigSetMultiImgCb(session, cb, refCon) : -12900;
}

/* Safe ARM64 instruction relocation check: rejects PC-relative / branch / return ops in the 4-insn prologue. */
static bool isUnsafePrologueArm64(uint32_t insn) {
    const uint32_t op26 = insn >> 26;
    if (op26 == 0x05u || op26 == 0x25u) return true;              /* B / BL */
    if ((insn & 0x1F000000u) == 0x10000000u) return true;         /* ADR / ADRP */
    if ((insn & 0xFF000010u) == 0x54000000u) return true;         /* B.cond */
    if ((insn & 0x7E000000u) == 0x34000000u) return true;         /* CBZ / CBNZ */
    if ((insn & 0x7E000000u) == 0x36000000u) return true;         /* TBZ / TBNZ */
    if ((insn & 0x3B000000u) == 0x18000000u) return true;         /* LDR (literal) */
    if ((insn & 0xFE000000u) == 0xD6000000u) return true;         /* BR / BLR / RET / BRAA / RETAA */
    return false;
}

/* Zero-unnest Mach-O GOT / __auth_got rebinder for non-shared-cache app binaries (e.g. bili-universal).
 * Uses exact runtime PAC verification (raw, IA+0, IA+&slot) so arm64e pointer authentication never mismatches! */
struct GotRebindTarget {
    const char *sym;        /* leading underscore Mach-O symbol name */
    void *replacementRaw;
    void *replacementSigned;
    void **origOut;
    void *origSymSigned;
    void *origSymRaw;
    uint32_t boundCount;
};

static bool tryRebindSlotWithExactPac(void **slotPtr, const GotRebindTarget &t) {
    void *cur = *slotPtr;
    if (!cur || !t.origSymRaw) return false;
    void *newVal = nullptr;
    if (cur == t.origSymRaw) {
        newVal = t.replacementRaw;
    } else if (cur == t.origSymSigned) {
        newVal = t.replacementSigned;
    }
#if __has_feature(ptrauth_calls)
    else {
        void *addrSignedOrig = ptrauth_sign_unauthenticated(
            t.origSymRaw, ptrauth_key_function_pointer, reinterpret_cast<uintptr_t>(slotPtr));
        if (cur == addrSignedOrig) {
            newVal = ptrauth_sign_unauthenticated(
                t.replacementRaw, ptrauth_key_function_pointer, reinterpret_cast<uintptr_t>(slotPtr));
        }
    }
#endif
    if (!newVal) return false;
    if (cur == newVal) return true;
    const vm_address_t page = reinterpret_cast<uintptr_t>(slotPtr) & ~(static_cast<uintptr_t>(vm_page_size) - 1u);
    if (vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS &&
        vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE) != KERN_SUCCESS) {
        return false;
    }
    *slotPtr = newVal;
    return true;
}

static size_t rebindVtGotInNonSystemImages(GotRebindTarget *targets, size_t nTargets) {
    size_t totalRebound = 0;
    const uint32_t imgCount = _dyld_image_count();
    for (uint32_t idx = 0; idx < imgCount; ++idx) {
        const char *imgName = _dyld_get_image_name(idx);
        if (!imgName) continue;
        /* Only touch app/user images, never dyld shared cache system frameworks! */
        if (strncmp(imgName, "/System/", 8) == 0 || strncmp(imgName, "/usr/", 5) == 0 ||
            strstr(imgName, "NativeAdrenoMetal") != nullptr) {
            continue;
        }
        const struct mach_header_64 *mh = reinterpret_cast<const struct mach_header_64 *>(_dyld_get_image_header(idx));
        if (!mh || mh->magic != MH_MAGIC_64) continue;
        const intptr_t slide = _dyld_get_image_vmaddr_slide(idx);
        const struct segment_command_64 *linkedit = nullptr;
        const struct symtab_command *symtab = nullptr;
        const struct dysymtab_command *dysymtab = nullptr;
        const uint8_t *cmdPtr = reinterpret_cast<const uint8_t *>(mh + 1);
        for (uint32_t c = 0; c < mh->ncmds; ++c) {
            const struct load_command *lc = reinterpret_cast<const struct load_command *>(cmdPtr);
            if (lc->cmd == LC_SEGMENT_64) {
                const auto *seg = reinterpret_cast<const struct segment_command_64 *>(lc);
                if (strncmp(seg->segname, SEG_LINKEDIT, 16) == 0) linkedit = seg;
            } else if (lc->cmd == LC_SYMTAB) {
                symtab = reinterpret_cast<const struct symtab_command *>(lc);
            } else if (lc->cmd == LC_DYSYMTAB) {
                dysymtab = reinterpret_cast<const struct dysymtab_command *>(lc);
            }
            cmdPtr += lc->cmdsize;
        }
        if (!linkedit || !symtab || !dysymtab || dysymtab->nindirectsyms == 0u) continue;
        const uintptr_t leBase = static_cast<uintptr_t>(slide) + linkedit->vmaddr - linkedit->fileoff;
        const struct nlist_64 *syms = reinterpret_cast<const struct nlist_64 *>(leBase + symtab->symoff);
        const char *strs = reinterpret_cast<const char *>(leBase + symtab->stroff);
        const uint32_t *indirect = reinterpret_cast<const uint32_t *>(leBase + dysymtab->indirectsymoff);

        cmdPtr = reinterpret_cast<const uint8_t *>(mh + 1);
        for (uint32_t c = 0; c < mh->ncmds; ++c) {
            const struct load_command *lc = reinterpret_cast<const struct load_command *>(cmdPtr);
            if (lc->cmd == LC_SEGMENT_64) {
                const auto *seg = reinterpret_cast<const struct segment_command_64 *>(lc);
                const struct section_64 *sects = reinterpret_cast<const struct section_64 *>(seg + 1);
                for (uint32_t s = 0; s < seg->nsects; ++s) {
                    const uint32_t stype = sects[s].flags & SECTION_TYPE;
                    if (stype != S_NON_LAZY_SYMBOL_POINTERS && stype != S_LAZY_SYMBOL_POINTERS) continue;
                    void **slots = reinterpret_cast<void **>(static_cast<uintptr_t>(slide) + sects[s].addr);
                    const uint64_t nSlots = sects[s].size / sizeof(void *);
                    const uint32_t indBase = sects[s].reserved1;
                    for (uint64_t k = 0; k < nSlots; ++k) {
                        if (indBase + k >= dysymtab->nindirectsyms) break;
                        const uint32_t symIdx = indirect[indBase + k];
                        if ((symIdx & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL)) != 0u) continue;
                        if (symIdx >= symtab->nsyms) continue;
                        const uint32_t strx = syms[symIdx].n_un.n_strx;
                        if (strx >= symtab->strsize) continue;
                        const char *nm = strs + strx;
                        for (size_t t = 0; t < nTargets; ++t) {
                            if (strcmp(nm, targets[t].sym) == 0) {
                                if (tryRebindSlotWithExactPac(&slots[k], targets[t])) {
                                    if (targets[t].origOut && !*targets[t].origOut) {
                                        *targets[t].origOut = targets[t].origSymSigned;
                                    }
                                    ++targets[t].boundCount;
                                    ++totalRebound;
                                }
                            }
                        }
                    }
                }
            }
            cmdPtr += lc->cmdsize;
        }
    }
    return totalRebound;
}

static bool tryInstallVtGotHooksLocked(void) {
    GotRebindTarget targets[] = {
        { "_VTIsHardwareDecodeSupported", stripCodePtr(reinterpret_cast<const void *>(myVTIsHardwareDecodeSupported)), reinterpret_cast<void *>(myVTIsHardwareDecodeSupported), reinterpret_cast<void **>(&gOrigIsHwSupported), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionCreate", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionCreate)), reinterpret_cast<void *>(myVTDecompressionSessionCreate), reinterpret_cast<void **>(&gOrigCreate), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionCreateWithOptions", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionCreateWithOptions)), reinterpret_cast<void *>(myVTDecompressionSessionCreateWithOptions), reinterpret_cast<void **>(&gOrigCreateWithOpts), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionDecodeFrame", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionDecodeFrame)), reinterpret_cast<void *>(myVTDecompressionSessionDecodeFrame), reinterpret_cast<void **>(&gOrigDecode), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionDecodeFrameWithOptions", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionDecodeFrameWithOptions)), reinterpret_cast<void *>(myVTDecompressionSessionDecodeFrameWithOptions), reinterpret_cast<void **>(&gOrigDecodeWithOpts), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionDecodeFrameWithOutputHandler", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionDecodeFrameWithOutputHandler)), reinterpret_cast<void *>(myVTDecompressionSessionDecodeFrameWithOutputHandler), reinterpret_cast<void **>(&gOrigDecodeHandler), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler)), reinterpret_cast<void *>(myVTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler), reinterpret_cast<void **>(&gOrigDecodeWithOptsHandler), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler)), reinterpret_cast<void *>(myVTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler), reinterpret_cast<void **>(&gOrigDecodeMultiHandler), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler)), reinterpret_cast<void *>(myVTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler), reinterpret_cast<void **>(&gOrigDecodeWithOptsMultiHandler), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionWaitForAsynchronousFrames", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionWaitForAsynchronousFrames)), reinterpret_cast<void *>(myVTDecompressionSessionWaitForAsynchronousFrames), reinterpret_cast<void **>(&gOrigWaitAsync), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionFinishDelayedFrames", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionFinishDelayedFrames)), reinterpret_cast<void *>(myVTDecompressionSessionFinishDelayedFrames), reinterpret_cast<void **>(&gOrigFinishDelayed), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionCanAcceptFormatDescription", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionCanAcceptFormatDescription)), reinterpret_cast<void *>(myVTDecompressionSessionCanAcceptFormatDescription), reinterpret_cast<void **>(&gOrigCanAccept), nullptr, nullptr, 0 },
        { "_VTDecompressionSessionInvalidate", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionInvalidate)), reinterpret_cast<void *>(myVTDecompressionSessionInvalidate), reinterpret_cast<void **>(&gOrigInvalidate), nullptr, nullptr, 0 },
        { "_VTSessionSetProperty", stripCodePtr(reinterpret_cast<const void *>(myVTSessionSetProperty)), reinterpret_cast<void *>(myVTSessionSetProperty), reinterpret_cast<void **>(&gOrigSetProp), nullptr, nullptr, 0 },
        { "_VTSessionSetProperties", stripCodePtr(reinterpret_cast<const void *>(myVTSessionSetProperties)), reinterpret_cast<void *>(myVTSessionSetProperties), reinterpret_cast<void **>(&gOrigSetProps), nullptr, nullptr, 0 },
        { "_VTSessionCopyProperty", stripCodePtr(reinterpret_cast<const void *>(myVTSessionCopyProperty)), reinterpret_cast<void *>(myVTSessionCopyProperty), reinterpret_cast<void **>(&gOrigCopyProp), nullptr, nullptr, 0 },
    };
    for (auto &t : targets) {
        void *sym = dlsym(RTLD_DEFAULT, t.sym + 1);
        t.origSymSigned = sym;
        t.origSymRaw = stripCodePtr(sym);
        if (sym && t.origOut) *t.origOut = sym;
    }
    const size_t nBound = rebindVtGotInNonSystemImages(targets, sizeof(targets) / sizeof(targets[0]));
    const bool hasCreate = (targets[1].boundCount > 0u || targets[2].boundCount > 0u);
    const bool hasDecode = (targets[3].boundCount > 0u || targets[4].boundCount > 0u ||
                            targets[5].boundCount > 0u || targets[6].boundCount > 0u ||
                            targets[7].boundCount > 0u || targets[8].boundCount > 0u);
    if (hasCreate && hasDecode) {
        gHooksInstalled.store(true);
        vtLog("[mali-vt-hw] ACTIVE-GOT (%zu slots rebound, 0 unnest, codec_mask=0x%x fcc=0x%08x max=%ux%u m2=%u)",
              nBound, gQuery.codec_mask, gQuery.output_fourcc, gQuery.max_width, gQuery.max_height, gQuery.m2_passed);
        return true;
    }
    return false;
}

static vm_address_t gTrampPage = 0;
static size_t gTrampOff = 0;

struct HookEntry {
    const char *name;
    void *replacement;
    void **origOut;
    bool required;
    bool enabled;
    uintptr_t targetAddr;
    uint32_t saved[4];
};

static bool installVtHooksLocked(bool isSystemMediaDaemon) {
    if (gHooksInstalled.load()) return true;
    if (gHooksFailed.load()) return false;

    /* For user apps (bili-universal, Aweme, etc.), prefer zero-unnest Mach-O GOT rebinding! */
    if (!isSystemMediaDaemon && tryInstallVtGotHooksLocked()) {
        return true;
    }

    /* Full-function pacibsp-verified inline hooks (NEVER patch 12-byte tail-call thunks like
     * VTDecompressionSessionCreate — hook VTDecompressionSessionCreateWithOptions &
     * DecodeFrameWithOptions* instead, which intercept BOTH wrapper and direct callers safely!). */
    HookEntry hooks[] = {
        { "VTIsHardwareDecodeSupported", stripCodePtr(reinterpret_cast<const void *>(myVTIsHardwareDecodeSupported)), reinterpret_cast<void **>(&gOrigIsHwSupported), true, false, 0, {} },
        { "VTDecompressionSessionCreateWithOptions", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionCreateWithOptions)), reinterpret_cast<void **>(&gOrigCreateWithOpts), true, false, 0, {} },
        { "VTDecompressionSessionDecodeFrameWithOptions", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionDecodeFrameWithOptions)), reinterpret_cast<void **>(&gOrigDecodeWithOpts), true, false, 0, {} },
        { "VTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler)), reinterpret_cast<void **>(&gOrigDecodeWithOptsHandler), true, false, 0, {} },
        { "VTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler)), reinterpret_cast<void **>(&gOrigDecodeWithOptsMultiHandler), true, false, 0, {} },
        { "VTDecompressionSessionWaitForAsynchronousFrames", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionWaitForAsynchronousFrames)), reinterpret_cast<void **>(&gOrigWaitAsync), true, false, 0, {} },
        { "VTDecompressionSessionFinishDelayedFrames", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionFinishDelayedFrames)), reinterpret_cast<void **>(&gOrigFinishDelayed), true, false, 0, {} },
        { "VTDecompressionSessionCanAcceptFormatDescription", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionCanAcceptFormatDescription)), reinterpret_cast<void **>(&gOrigCanAccept), true, false, 0, {} },
        { "VTDecompressionSessionInvalidate", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionInvalidate)), reinterpret_cast<void **>(&gOrigInvalidate), true, false, 0, {} },
        { "VTSessionSetProperty", stripCodePtr(reinterpret_cast<const void *>(myVTSessionSetProperty)), reinterpret_cast<void **>(&gOrigSetProp), true, false, 0, {} },
        { "VTSessionCopyProperty", stripCodePtr(reinterpret_cast<const void *>(myVTSessionCopyProperty)), reinterpret_cast<void **>(&gOrigCopyProp), true, false, 0, {} },
        /* Optional MediaToolbox / WebKit.GPU session hooks (all verified pacibsp in 24A446 VideoToolbox) */
        { "VTSessionSetProperties", stripCodePtr(reinterpret_cast<const void *>(myVTSessionSetProperties)), reinterpret_cast<void **>(&gOrigSetProps), false, false, 0, {} },
        { "VTSessionCopySupportedPropertyDictionary", stripCodePtr(reinterpret_cast<const void *>(myVTSessionCopySupportedPropertyDictionary)), reinterpret_cast<void **>(&gOrigCopySuppProps), false, false, 0, {} },
        { "VTSessionCopySerializableProperties", stripCodePtr(reinterpret_cast<const void *>(myVTSessionCopySerializableProperties)), reinterpret_cast<void **>(&gOrigCopySerProps), false, false, 0, {} },
        { "VTSessionGetBooleanIfPresent", stripCodePtr(reinterpret_cast<const void *>(myVTSessionGetBooleanIfPresent)), reinterpret_cast<void **>(&gOrigGetBoolProp), false, false, 0, {} },
        { "VTDecompressionSessionFlushPixelBufferPool", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionFlushPixelBufferPool)), reinterpret_cast<void **>(&gOrigFlushPool), false, false, 0, {} },
        { "VTDecompressionSessionSetProperty", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionSetProperty)), reinterpret_cast<void **>(&gOrigVtSetProp), false, false, 0, {} },
        { "VTDecompressionSessionSetProperties", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionSetProperties)), reinterpret_cast<void **>(&gOrigVtSetProps), false, false, 0, {} },
        { "VTDecompressionSessionCopyProperty", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionCopyProperty)), reinterpret_cast<void **>(&gOrigVtCopyProp), false, false, 0, {} },
        { "VTDecompressionSessionCopySupportedPropertyDictionary", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionCopySupportedPropertyDictionary)), reinterpret_cast<void **>(&gOrigVtCopySuppProps), false, false, 0, {} },
        { "VTDecompressionSessionCopySerializableProperties", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionCopySerializableProperties)), reinterpret_cast<void **>(&gOrigVtCopySerProps), false, false, 0, {} },
        { "VTDecompressionSessionCopyBlackPixelBuffer", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionCopyBlackPixelBuffer)), reinterpret_cast<void **>(&gOrigCopyBlackPB), false, false, 0, {} },
        { "VTDecompressionSessionGetMinOutputPresentationTimeStampOfFramesBeingDecoded", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionGetMinPts)), reinterpret_cast<void **>(&gOrigGetMinPts), false, false, 0, {} },
        { "VTDecompressionSessionGetMinAndMaxOutputPresentationTimeStampOfFramesBeingDecoded", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionGetMinMaxPts)), reinterpret_cast<void **>(&gOrigGetMinMaxPts), false, false, 0, {} },
        { "VTDecompressionSessionSetMultiImageCallback", stripCodePtr(reinterpret_cast<const void *>(myVTDecompressionSessionSetMultiImageCallback)), reinterpret_cast<void **>(&gOrigSetMultiImgCb), false, false, 0, {} },
    };

    /* Hard safety invariant: EVERY inline-hooked symbol MUST start with pacibsp (0xD503237F)
     * and have 4 non-branch, non-PC-relative instructions in bytes [0..15] so we NEVER clobber
     * an adjacent function after a <16B tail-call thunk! */
    constexpr uint32_t kArm64Pacibsp = 0xD503237Fu;
    bool reqFailed = false;
    for (auto &h : hooks) {
        void *sym = dlsym(RTLD_DEFAULT, h.name);
        if (!sym) {
            if (h.required) return false; /* VideoToolbox not loaded yet */
            continue;
        }
        h.targetAddr = reinterpret_cast<uintptr_t>(stripCodePtr(sym));
        memcpy(h.saved, reinterpret_cast<const void *>(h.targetAddr), 16u);
        bool safe = (h.saved[0] == kArm64Pacibsp);
        for (int i = 0; i < 4 && safe; ++i) {
            if (isUnsafePrologueArm64(h.saved[i])) safe = false;
        }
        if (!safe) {
            vtLog("[mali-vt-hw] skip unsafe prologue %s (%08x %08x %08x %08x) req=%d",
                  h.name, h.saved[0], h.saved[1], h.saved[2], h.saved[3], h.required ? 1 : 0);
            if (h.required) reqFailed = true;
            continue;
        }
        h.enabled = true;
    }
    if (reqFailed) {
        gHooksFailed.store(true);
        return false;
    }

    if (gTrampPage == 0) {
        if (vm_allocate(mach_task_self(), &gTrampPage, vm_page_size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
            gHooksFailed.store(true);
            return false;
        }
    }
    if (vm_protect(mach_task_self(), gTrampPage, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE) != KERN_SUCCESS) {
        vtLog("[mali-vt-hw] vm_protect RW on tramp failed");
        gHooksFailed.store(true);
        return false;
    }

    for (auto &h : hooks) {
        if (!h.enabled) continue;
        uint8_t *slot = reinterpret_cast<uint8_t *>(gTrampPage + gTrampOff);
        size_t pos = 0;
        auto emit32 = [&](uint32_t w) { memcpy(slot + pos, &w, 4u); pos += 4u; };
        auto emit64 = [&](uint64_t q) { memcpy(slot + pos, &q, 8u); pos += 8u; };
        for (int i = 0; i < 4; ++i) emit32(h.saved[i]);
        const uint64_t contAddr = static_cast<uint64_t>(h.targetAddr + 16u);
        emit32(0x58000050u); /* ldr x16, .+8 */
        emit32(0xD61F0200u); /* br x16 */
        emit64(contAddr);
        gTrampOff += (pos + 15u) & ~15u;
        *h.origOut = reinterpret_cast<void *>(signCodePtr<void (*)(void)>(slot));
    }

    if (vm_protect(mach_task_self(), gTrampPage, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) != KERN_SUCCESS) {
        gHooksFailed.store(true);
        return false;
    }
    sys_icache_invalidate(reinterpret_cast<void *>(gTrampPage), gTrampOff);

    size_t enabledCount = 0;
    size_t patched = 0;
    for (auto &h : hooks) {
        if (!h.enabled) continue;
        ++enabledCount;
        const vm_address_t p0 = h.targetAddr & ~(static_cast<uintptr_t>(vm_page_size) - 1u);
        const vm_address_t p1 = (h.targetAddr + 15u) & ~(static_cast<uintptr_t>(vm_page_size) - 1u);
        const vm_size_t plen = (p1 == p0) ? vm_page_size : (vm_page_size * 2u);
        if (vm_protect(mach_task_self(), p0, plen, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
            vtLog("[mali-vt-hw] vm_protect RW failed for %s", h.name);
            break;
        }
        uint8_t stub[16];
        uint32_t ldrBr[2] = { 0x58000050u, 0xD61F0200u };
        uint64_t dst = reinterpret_cast<uint64_t>(h.replacement);
        memcpy(stub + 0, ldrBr, 8u);
        memcpy(stub + 8, &dst,  8u);
        const bool okW = (vm_write(mach_task_self(), h.targetAddr, reinterpret_cast<vm_offset_t>(stub), 16u) == KERN_SUCCESS);
        (void)vm_protect(mach_task_self(), p0, plen, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
        sys_icache_invalidate(reinterpret_cast<void *>(h.targetAddr), 16u);
        if (!okW) break;
        ++patched;
    }
    if (patched != enabledCount) {
        size_t rolled = 0;
        for (auto &h : hooks) {
            if (!h.enabled || rolled >= patched) continue;
            const vm_address_t p0 = h.targetAddr & ~(static_cast<uintptr_t>(vm_page_size) - 1u);
            const vm_size_t plen = (((h.targetAddr + 15u) & ~(static_cast<uintptr_t>(vm_page_size) - 1u)) == p0) ? vm_page_size : (vm_page_size * 2u);
            if (vm_protect(mach_task_self(), p0, plen, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
                (void)vm_write(mach_task_self(), h.targetAddr, reinterpret_cast<vm_offset_t>(h.saved), 16u);
                (void)vm_protect(mach_task_self(), p0, plen, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
                sys_icache_invalidate(reinterpret_cast<void *>(h.targetAddr), 16u);
            }
            ++rolled;
        }
        gHooksFailed.store(true);
        return false;
    }

    gHooksInstalled.store(true);
    vtLog("[mali-vt-hw] ACTIVE-SAFE (%zu pacibsp VT hooks installed, codec_mask=0x%x fcc=0x%08x max=%ux%u m2=%u)",
          patched, gQuery.codec_mask, gQuery.output_fourcc, gQuery.max_width, gQuery.max_height, gQuery.m2_passed);
    return true;
}

static bool isEligibleMediaProcess(const char *prog, bool *outIsSystemDaemon) {
    *outIsSystemDaemon = false;
    if (!prog || !prog[0]) return false;
    int forceAll = 0;
    if (getBootArgInt("vdec-vt=", &forceAll) && forceAll == 2) {
        if (strcmp(prog, "backboardd") == 0 || strcmp(prog, "WindowServer") == 0 ||
            strcmp(prog, "SpringBoard") == 0 || strcmp(prog, "MaliBench") == 0) {
            return false;
        }
        return true;
    }
    /* System web video daemon: WebKit.GPU (Safari MSE / HTML5) */
    if (strstr(prog, "WebKit.GPU") != nullptr) {
        *outIsSystemDaemon = true;
        return true;
    }
    /* mediaplaybackd uses private MediaToolbox/VideoToolbox SPIs; keep unhooked by default for
     * 100% crash-free AVPlayer playback unless explicitly opted-in via boot-arg vdec-vt-mp=1. */
    if (strcmp(prog, "mediaplaybackd") == 0) {
        int mpOpt = 0;
        if (getBootArgInt("vdec-vt-mp=", &mpOpt) && mpOpt == 1) {
            *outIsSystemDaemon = true;
            return true;
        }
        return false;
    }
    /* Dedicated media / video player apps (use zero-unnest GOT rebinding first!) */
    static const char *const kAllowSubstr[] = {
        "bili", "Bili", "Aweme", "Douyin", "TikTok", "YouTube",
        "VLC", "Infuse", "nPlayer", "IINA", "mpv", "PotPlayer",
        "iqiyi", "Youku", "TencentVideo", "WeTV", "Netflix",
    };
    for (const char *sub : kAllowSubstr) {
        if (strstr(prog, sub) != nullptr) return true;
    }
    return false;
}

static bool probeShouldEnableHwVt(void) {
    int st = gHwState.load();
    if (st != 0) return st == 1;
    std::lock_guard<std::mutex> lk(gInitMtx);
    st = gHwState.load();
    if (st != 0) return st == 1;

    int argVal = -1;
    const bool hasArg = getBootArgInt("vdec-vt=", &argVal);
    if (hasArg && argVal == 0) {
        gHwState.store(-1);
        return false;
    }
    /* Strictly restrict [mali-vt-hw] to real media/video processes (0 non-media DYLD unnests!). */
    const char *prog = getprogname();
    bool isSystemDaemon = false;
    if (!isEligibleMediaProcess(prog, &isSystemDaemon)) {
        gHwState.store(-1);
        return false;
    }
    if (!queryKernelVdec(&gQuery) || !gQuery.ready || gQuery.codec_mask == 0u) {
        gHwState.store(-1);
        return false;
    }
    const bool allowed = (gQuery.m2_passed != 0u) || (hasArg && argVal >= 1);
    if (!allowed) {
        vtLog("[mali-vt-hw] standby (%s): ready=%u m2=%u mask=0x%x",
              prog, gQuery.ready, gQuery.m2_passed, gQuery.codec_mask);
        gHwState.store(-1);
        return false;
    }
    /* Ensure VideoToolbox is already present or activate via add_image callback when VT loads later */
    if (!dlsym(RTLD_DEFAULT, "VTDecompressionSessionCreate")) {
        return false; /* Keep gHwState=0 so add_image callback activates when VT loads later */
    }
    if (!resolveMediaSyms() || !installVtHooksLocked(isSystemDaemon)) {
        gHwState.store(-1);
        return false;
    }
    gHwState.store(1);
    return true;
}

static void onDyldAddImage(const struct mach_header * /*mh*/, intptr_t /*slide*/) {
    if (gHwState.load() == 0 && dlsym(RTLD_DEFAULT, "VTDecompressionSessionCreate")) {
        (void)probeShouldEnableHwVt();
    }
}

__attribute__((constructor)) static void tb375fcVtBridgeInit(void) {
    if (!probeShouldEnableHwVt() && gHwState.load() == 0) {
        _dyld_register_func_for_add_image(onDyldAddImage);
    }
}

} // namespace

extern "C" bool tb375fcVdecIsHwActive(void) {
    return probeShouldEnableHwVt() && gHooksInstalled.load();
}

extern "C" uint32_t tb375fcVdecCodecMask(void) {
    return tb375fcVdecIsHwActive() ? gQuery.codec_mask : 0u;
}

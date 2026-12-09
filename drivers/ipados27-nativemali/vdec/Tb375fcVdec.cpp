/* SPDX-License-Identifier: MIT
 * TB375FC / MT6897 Hardware Video Decode (VDEC M1) Kernel Driver.
 *
 * Implements M1 bring-up:
 *   1. Strictly gated behind boot-arg `vdec=1` (0 or omitted -> single log line,
 *      zero MMIO/SMC/memory touches).
 *   2. Enables VCP DevAPC/PM via MTK_SIP_TINYSYS_VCP_PM (0xC200052E, x1=1).
 *   3. Maps VCP SRAM/CFG/CORE0/INTC/PWR_CTL/MBOX0/MBOX1 MMIO and allocates a
 *      contiguous cache-flushed shared memory arena matching `vcp-mem-tbl`.
 *   4. Programs R_CORE0_MEM_BASE (0x1EC30044) & R_CORE0_MEM_SIZE (0x1EC30048)
 *      and releases VCP RV55 reset via MTK_SIP_TINYSYS_VCP_CONTROL (0xC200052C, x1=3, x2=1).
 *   5. Polls TinySys MBOX 1 (`0x1ECFC10C` bit 13, payload `0x1ECFC068` == `0x40000`)
 *      for `IPI_IN_VCP_READY_0`, acknowledges it, and writes `0xFF` to
 *      `VCP_TO_SPM_REG` (`0x1EC24094`).
 *   6. Sends VDEC `AP_IPIMSG_DEC_QUERY_CAP` (`0xA005`, formats=8 & framesizes=9)
 *      over TinySys MBOX 0 TX (`0x1ECFB000`, bit 0) and parses `0xB005` ACKs
 *      from MBOX 0 RX (`0x1ECFB048`, bit 9), also answering `0xC005` (SHM=6)
 *      handshake requests if VCP issues one.
 */

#include "Tb375fcVdec.h"
#include "Tb375fcVdecAbi.h"
#include "TestH264Idr128.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

static_assert(sizeof(VdecVcpIpiMsg) == 72u, "VdecVcpIpiMsg must be 72 bytes (18 MBOX slots)");
static_assert(sizeof(VdecApIpiQueryCap) == 40u, "VdecApIpiQueryCap must be 40 bytes");
static_assert(sizeof(VdecVcpIpiQueryCapAck) == 48u, "VdecVcpIpiQueryCapAck must be 48 bytes");
static_assert(sizeof(VdecApIpiInit) == 24u, "VdecApIpiInit must be 24 bytes");
static_assert(sizeof(VdecApIpiDecStart) == 40u, "VdecApIpiDecStart must be 40 bytes");
static_assert(sizeof(VdecMtkVideoFmt) == 16u, "VdecMtkVideoFmt must be 16 bytes");
static_assert(sizeof(VdecMtkCodecFramesizes) == 40u, "VdecMtkCodecFramesizes must be 40 bytes");

namespace {

/* Shared memory arena layout matching stock MT6897 `vcp-mem-tbl` entries 0..9:
 *   [0] VDEC_MEM_ID:       0x000000 .. 0x078000 (480 KiB)
 *   [1] VENC_MEM_ID:       0x078000 .. 0x08A000 (72 KiB)
 *   [2] VCP_A_LOGGER_MEM:  0x08A000 .. 0x20A000 (1.5 MiB)
 *   [3] VDEC_DATA_MEM:     0x20A000 .. 0x20A400 (1 KiB)
 *   [4] VENC_DATA_MEM:     0x20A400 .. 0x20A800 (1 KiB)
 *   [5] VDEC_LOG_MEM:      0x20A800 .. 0x20AC00 (1 KiB)
 *   [6] VENC_LOG_MEM:      0x20AC00 .. 0x20B000 (1 KiB)
 *   [7] WORK_MEM:          0x20B000 .. 0x30B000 (1 MiB)
 *   [8] AUX0:              0x30B000 .. 0x30C000 (4 KiB)
 *   [9] AUX1:              0x30C000 .. 0x30D000 (4 KiB)
 */
constexpr uint32_t kVcpMem0Size         = 0x078000u;
constexpr uint32_t kVcpMem2Off          = 0x08A000u;
constexpr uint32_t kVcpMem3Off          = 0x20B000u; /* 4 KiB page-aligned like dma_buf */
constexpr uint32_t kVcpMem5Off          = 0x20D000u; /* 4 KiB page-aligned like dma_buf */
constexpr uint32_t kVcpSharedArenaSize  = 0x320000u; /* 3.125 MiB contiguous, page-aligned */
constexpr uint32_t kVcpSharedMapBytes   = 0x400000u; /* 4 MiB mapped via 1 MiB ARM_V7S sections */
constexpr uint64_t kVcpSharedIovaBase   = 0x140000000ULL; /* VDO_UP_1.5G dom5 NORMAL (live-fdt vcp/vcp-io-vdec 0x50560) */
constexpr uint64_t kVcpSharedIovaProt   = 0x110000000ULL; /* VDO_UP_768MB dom4 PROTECTED (fallback probe) */
constexpr uint64_t kVcpFwIovaBase       = 0x106C00000ULL; /* ap_loader_start from live sram[+0x4]=0x06c00001 */
constexpr uint64_t kVcpFwPhysBase       = 0x0BEB00000ULL; /* ap_loader_start_PA from live sram[+0x48] */
constexpr uint32_t kVcpFwMapMb          = 6u;             /* 6 MiB FW DRAM (0xBEB00000..0xBF0FFFFF) */
constexpr uint32_t kM4uV7sL1Entries     = 16384u;         /* ias=34 -> 16 GiB / 1 MiB = 16384 entries */
constexpr uint32_t kM4uV7sL1Bytes       = kM4uV7sL1Entries * 4u; /* 64 KiB */
constexpr uint64_t MTK_IOMMU_SECURE_CTRL_64 = 0xC2000514ULL;
constexpr uint64_t MTK_IOMMU_SECURE_CTRL_32 = 0x82000514ULL;
constexpr uint64_t MTK_HYP_PMM_SHARE_IOVA   = 0xBB00FFA2ULL;
constexpr uint64_t MTK_HYP_PMM_GET_TYPE2_EN = 0xBB00FFA4ULL;
constexpr uint64_t MTK_HYP_PMM_REG_SHARE    = 0xBB00FFA5ULL;
constexpr uint64_t MTK_HYP_PMM_IOVA_TO_PHYS = 0xBB00FFA6ULL;
constexpr uint64_t MTK_HYP_PMM_TYPE2_INV    = 0xBB00FFA7ULL;
constexpr uint64_t MT6897_MMINFRA_CFG_PHYS  = 0x1E800000ULL;

constexpr uint32_t MT6897_MBOX3_LOGGER_PIN  = 12u; /* ipi=25, bit 0x1000, slot 24 (+0x60) */
constexpr uint32_t MT6897_MBOX3_READY1_PIN  = 15u; /* ipi=26, bit 0x8000, slot 30 (+0x78) */
constexpr uint32_t MT6897_MBOX3_READY1_OFF  = 0x0078u;

/* M2 VDEC hardware MMIO addresses (live-fdt.dts vdec@16000000 & larb4/5) */
constexpr uint64_t MT6897_VDEC_BASE_PHYS      = 0x16000000ULL;
constexpr uint64_t MT6897_VDEC_LARB5_PHYS     = 0x1600D000ULL; /* LAT */
constexpr uint64_t MT6897_VDEC_SOC_GCON_PHYS  = 0x1600F000ULL; /* vdecsys_soc */
constexpr uint64_t MT6897_VDEC_LAT_MISC_PHYS  = 0x16010000ULL;
constexpr uint64_t MT6897_VDEC_MISC_PHYS      = 0x16025000ULL;
constexpr uint64_t MT6897_VDEC_LARB4_PHYS     = 0x1602E000ULL; /* CORE */
constexpr uint64_t MT6897_VDEC_SYS_PHYS       = 0x1602F000ULL; /* vdecsys */
constexpr uint32_t MTK_VDEC_IRQ_CFG_REG       = 0x00A4u;
constexpr uint32_t MTK_VDEC_IRQ_CFG_VAL       = 0x0011u;
constexpr uint32_t MTK_VDEC_IRQ_CLR_VAL       = 0x0010u;
constexpr uint32_t MTK_VDEC_IRQ_DEC_SUCCESS   = 0x10000u;

constexpr uint64_t kVcpDynIovaStart           = 0x141000000ULL; /* Inside VDO_UP_1.5G dom5 NORMAL first 256MB window */
constexpr uint64_t kVcpDynIovaLimit           = 0x18F000000ULL;
constexpr uint32_t kVdecMaxAllocs             = 128u;

/* Extra VDEC IPI msg IDs (vdec_ipi_msg.h) */
constexpr uint32_t AP_IPIMSG_DEC_FRAME_BUFFER      = 0xA006u;
constexpr uint32_t VCP_IPIMSG_DEC_DONE             = 0xB006u;
constexpr uint32_t VCP_IPIMSG_DEC_PUT_FB           = 0xC000u;
constexpr uint32_t VCP_IPIMSG_DEC_LOCK_CORE        = 0xC001u;
constexpr uint32_t VCP_IPIMSG_DEC_UNLOCK_CORE      = 0xC002u;
constexpr uint32_t VCP_IPIMSG_DEC_LOCK_LAT         = 0xC003u;
constexpr uint32_t VCP_IPIMSG_DEC_UNLOCK_LAT       = 0xC004u;
constexpr uint32_t VCP_IPIMSG_DEC_MEM_FREE         = 0xC006u;
constexpr uint32_t VCP_IPIMSG_DEC_WAITISR          = 0xC007u;
constexpr uint32_t VCP_IPIMSG_DEC_CHECK_CODEC_ID   = 0xC009u;
constexpr uint32_t AP_IPIMSG_DEC_PUT_FB_DONE       = 0xD000u;
constexpr uint32_t AP_IPIMSG_DEC_LOCK_CORE_DONE    = 0xD001u;
constexpr uint32_t AP_IPIMSG_DEC_UNLOCK_CORE_DONE  = 0xD002u;
constexpr uint32_t AP_IPIMSG_DEC_LOCK_LAT_DONE     = 0xD003u;
constexpr uint32_t AP_IPIMSG_DEC_UNLOCK_LAT_DONE   = 0xD004u;
constexpr uint32_t AP_IPIMSG_DEC_MEM_FREE_DONE     = 0xD006u;
constexpr uint32_t AP_IPIMSG_DEC_WAITISR_DONE      = 0xD007u;
constexpr uint32_t AP_IPIMSG_DEC_CHECK_CODEC_DONE  = 0xD008u;

/* Verified struct vdec_vsi byte offsets (vdec_ipi_msg.h & mtk-vcodec-dec-v2.ko) */
constexpr uint32_t kVsiListFreeBsOff     = 0x0000u; /* 64 x u64 + read_idx(+0x200), write_idx(+0x204), count(+0x208) */
constexpr uint32_t kVsiListFreeOff       = 0x0210u;
constexpr uint32_t kVsiListDispOff       = 0x0820u;
constexpr uint32_t kVsiListFbCountOff    = 64u * 24u + 8u; /* 0x608 within ring_fb_list */
constexpr uint32_t kVsiDecDpbSzOff       = 0x0E88u;
constexpr uint32_t kVsiDecChangedOff     = 0x0E8Cu;
constexpr uint32_t kVsiDecBsDmaOff       = 0x0E90u;
constexpr uint32_t kVsiDecFbDma0Off      = 0x0EA0u;
constexpr uint32_t kVsiDecFbDma1Off      = 0x0EA8u;
constexpr uint32_t kVsiDecBsVaOff        = 0x0F20u;
constexpr uint32_t kVsiDecFbVaOff        = 0x0F28u;
constexpr uint32_t kVsiDecFbPlanesOff    = 0x0F30u;
constexpr uint32_t kVsiDecIndexOff       = 0x0F34u;
constexpr uint32_t kVsiDecErrMapOff      = 0x0F38u;
constexpr uint32_t kVsiDecTimestampOff   = 0x0F40u;
constexpr uint32_t kVsiDecQueuedFbOff    = 0x0F48u;
constexpr uint32_t kVsiPicOff            = 0x0F50u;
constexpr uint32_t kVsiCropOff           = 0x0FD8u;
constexpr uint32_t kVsiInputDrivenOff    = 0x2C04u;
constexpr uint32_t kVsiOutputAsyncOff    = 0x2C05u;
constexpr uint32_t kVsiLowPwOff          = 0x2C06u;
constexpr uint32_t kVsiGenBufFdOff       = 0x2E18u;
constexpr uint32_t kVsiGenBufSzOff       = 0x2E1Cu;
constexpr uint32_t kVsiMetaBufFdOff      = 0x2E28u;
constexpr uint32_t kVsiSizeMin           = 0x2F00u;

constexpr uint32_t kVcpDynMaxMb          = 1248u; /* 0x141000000..0x18F000000 (1.21 GiB) */
constexpr uint64_t kVdecLowSgBase        = 0x20000000ULL; /* 0x20000000..0x3FFFFFFF (512 MiB NORMAL <4G) */
constexpr uint32_t kVdecLowSgMaxMb       = 512u;
constexpr uint32_t kVdecHighSgMaxMb      = 512u;  /* 0x141000000..0x160FFFFFF (512 MiB dom5) */
constexpr uint32_t kVdecMaxSessions      = 8u;
constexpr uint32_t kVdecMaxDpbFbs        = 16u;
constexpr uint32_t kVdecMaxBsBytes       = 8u * 1024u * 1024u;

struct VdecDmaBuf {
    bool                      used;
    uint32_t                  memType;
    uint32_t                  ownerCtxId;
    uint32_t                  size;
    uint32_t                  dynStartIdx; /* 1-MiB slot index in dynBitmap / lowSgBitmap, or 0xFFFFFFFF */
    uint32_t                  dynMbCnt;
    bool                      isHighDyn;   /* true=dom5 dynBitmap, false=lowSgBitmap */
    bool                      isL2Sg;      /* true=4 KiB L2 scatter-gather table */
    bool                      fromUbeCache;
    IOBufferMemoryDescriptor *desc;
    uint8_t                  *va;
    uint64_t                  pa;
    uint64_t                  iova;
};

struct VdecFbSlot {
    bool       allocated;
    bool       inVcp;
    bool       inDisp;
    uint32_t   index;
    uint64_t   cookie;
    uint64_t   ptsNs;
    VdecDmaBuf y;
    VdecDmaBuf c;
};

extern "C" void tb375fc_mali_note_vdec_activity(void) __attribute__((weak));

struct VdecSession {
    bool       active;
    uint32_t   sessionId;
    uint32_t   ctxId;
    uint32_t   codecId;
    void      *owner;
    uint64_t   apInstCookie;
    uint64_t          vcuInst;
    volatile uint8_t *vsi;
    bool              vsiIsNc;
    uint8_t           inputDriven;
    uint8_t    outputAsync;
    uint8_t    lowPw;
    uint32_t   picW;
    uint32_t   picH;
    uint32_t   bufW;
    uint32_t   bufH;
    uint32_t   cropL;
    uint32_t   cropT;
    uint32_t   cropW;
    uint32_t   cropH;
    uint32_t   fbSz0;
    uint32_t   fbSz1;
    uint32_t   dpbSz;
    uint32_t   bitdepth;
    uint32_t   layoutMode;
    uint32_t   fourcc;
    uint32_t   numPlanes;
    uint32_t   framesIn;
    uint32_t   framesOut;
    uint32_t   noGenSkips;
    uint32_t   errLogs;
    uint64_t   lastActivityUs;
    uint32_t   bsIdx;
    VdecDmaBuf bs[8];
    bool       bsInVcp[8];
    VdecDmaBuf mmlY;
    VdecDmaBuf mmlC;
    uint32_t   mmlStride;
    uint32_t   mmlH;
    uint32_t   copyoutActive;
    uint32_t   fbCount;
    VdecFbSlot fbs[kVdecMaxDpbFbs];
};

constexpr uint64_t kVdecQueryInstCookie = 0x5644454300001001ULL; /* "VDEC" non-zero AP cookie */
constexpr uint64_t kVdecQueryDataCookie = 0x5644454300002002ULL;

constexpr uint32_t kVcpReadyTimeoutMs   = 3000u;
constexpr uint32_t kVdecIpiTimeoutMs    = 2000u;
constexpr uint32_t kVcpExpectedSramSize = 0x00040000u;

struct MappedMmio {
    IOMemoryDescriptor *desc;
    IOMemoryMap        *map;
    uintptr_t           va;
};

struct VdecM1State {
    uint32_t started;
    uint32_t bootArgMode;
    MappedMmio sram;
    MappedMmio cfg;
    MappedMmio core0;
    MappedMmio intc0;
    MappedMmio pwrCtl;
    MappedMmio mbox0;
    MappedMmio mbox1;
    MappedMmio mbox3;
    MappedMmio mdpIommu;
    MappedMmio dispIommu;
    MappedMmio vdecBase;
    MappedMmio vdecSocGcon;
    MappedMmio vdecSys;
    MappedMmio vdecLatMisc;
    MappedMmio vdecMisc;
    MappedMmio larb4;
    MappedMmio larb5;
    MappedMmio mmlSys;
    MappedMmio mmlMutex;
    MappedMmio mmlRdma0;
    MappedMmio mmlWrot0;
    MappedMmio larb3;
    bool vde0On;
    bool vde1On;
    bool mmlOn;
    bool mmlReady;
    bool mmlForceLn16;
    bool hypType2;
    bool m2Passed;
    uint32_t codecMask;
    uint32_t nativeFourcc;
    uint32_t maxWidth;
    uint32_t maxHeight;
    uint32_t nextSessionId;
    uint32_t nextCtxId;
    uint64_t dynBaseIova;
    uint64_t nextDynIova;
    uint32_t dynBitmap[(kVcpDynMaxMb + 31u) / 32u];
    uint32_t lowSgBitmap[(kVdecLowSgMaxMb + 31u) / 32u];
    IOBufferMemoryDescriptor *l2LowDesc;
    uint32_t *l2LowVa;
    uint64_t  l2LowPa;
    IOBufferMemoryDescriptor *l2HighDesc;
    uint32_t *l2HighVa;
    uint64_t  l2HighPa;
    uint32_t  l1TableNsBit;
    bool      l2SgActive;
    VdecDmaBuf ubeCache;
    bool ubeCacheBusy;
    IOLock *apiLock;
    VdecDmaBuf *allocs;
    VdecSession *sessions;
    IOBufferMemoryDescriptor *arenaDesc;
    IOMemoryDescriptor *arenaNcDesc;
    IOMemoryMap *arenaNcMap;
    uint8_t *arenaVa;
    volatile uint8_t *arenaNcVa;
    bool vsiTrulyNc;
    uint64_t arenaPa;
    uint64_t arenaIova;
    uint32_t logDramAddr;
    uint32_t logBufAddr;
    uint32_t logStartAddr;
    uint32_t logEndAddr;
    uint32_t logBufMaxLen;
    IOBufferMemoryDescriptor *pgdDesc;
    uint32_t *pgdVa;
    uint64_t pgdPa;
    IOBufferMemoryDescriptor *protDesc;
    uint64_t protPa;
    bool iommuActive;
    Tb375fcVdecM1Status status;
};

static VdecM1State gVdec = {};

struct SmcResult {
    uint64_t a0;
    uint64_t a1;
    uint64_t a2;
    uint64_t a3;
};

static inline SmcResult mtkSmc(uint64_t fid, uint64_t arg1, uint64_t arg2,
                               uint64_t arg3, uint64_t arg4) {
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = arg1;
    register uint64_t x2 __asm__("x2") = arg2;
    register uint64_t x3 __asm__("x3") = arg3;
    register uint64_t x4 __asm__("x4") = arg4;
    register uint64_t x5 __asm__("x5") = 0ULL;
    register uint64_t x6 __asm__("x6") = 0ULL;
    register uint64_t x7 __asm__("x7") = 0ULL;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                       "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :
                     : "memory");
    SmcResult r = { x0, x1, x2, x3 };
    return r;
}

static bool mapMmio(uint64_t phys, uint64_t size, MappedMmio *out) {
    if (!out) return false;
    out->desc = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
    if (!out->desc) return false;
    out->map = out->desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!out->map) {
        out->desc->release();
        out->desc = nullptr;
        return false;
    }
    out->va = static_cast<uintptr_t>(out->map->getVirtualAddress());
    return out->va != 0;
}

static void unmapMmio(MappedMmio *p) {
    if (!p) return;
    if (p->map)  { p->map->release();  p->map  = nullptr; }
    if (p->desc) { p->desc->release(); p->desc = nullptr; }
    p->va = 0;
}

static inline uint32_t rd32(uintptr_t base, uint32_t off) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb st" ::: "memory");
}

static inline uint32_t encodeVcpPhys36(uint64_t phys) {
    return static_cast<uint32_t>(phys & 0xFFFFFFFFULL) |
           static_cast<uint32_t>((phys >> 32) & 0xFULL);
}

static void cacheFlushRange(const void *addr, size_t len) {
    if (!addr || len == 0u) return;
    uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~63ULL;
    uintptr_t end   = (reinterpret_cast<uintptr_t>(addr) + len + 63ULL) & ~63ULL;
    for (uintptr_t p = start; p < end; p += 64ULL) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t uptimeMs(void) {
    uint64_t abst = 0ULL;
    uint64_t ns   = 0ULL;
    clock_get_uptime(&abst);
    absolutetime_to_nanoseconds(abst, &ns);
    return ns / 1000000ULL;
}

static void formatFourcc(uint32_t fcc, char out[5]) {
    for (uint32_t i = 0u; i < 4u; ++i) {
        uint8_t c = static_cast<uint8_t>((fcc >> (i * 8u)) & 0xFFu);
        out[i] = (c >= 0x20u && c <= 0x7Eu) ? static_cast<char>(c) : '.';
    }
    out[4] = '\0';
}

static void dumpVcpSramSlice(const char *label, uint32_t startOff, uint32_t wordCount) {
    if (!gVdec.sram.va) return;
    for (uint32_t i = 0u; i < wordCount; i += 8u) {
        uint32_t off = startOff + i * 4u;
        uint32_t w[8] = {};
        uint32_t n = (wordCount - i >= 8u) ? 8u : (wordCount - i);
        for (uint32_t k = 0u; k < n; ++k) {
            w[k] = rd32(gVdec.sram.va, off + k * 4u);
        }
        IOLog("Tb375fcVdec: sram[%s +0x%04x]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
              label, off, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
}

static void dumpVcpTimeoutDetail(void) {
    if (gVdec.core0.va) {
        const uint32_t pcA = rd32(gVdec.core0.va, VCP_C0_MON_PC);
        IOSleep(10);
        const uint32_t pcB = rd32(gVdec.core0.va, VCP_C0_MON_PC);
        IOSleep(10);
        const uint32_t pcC = rd32(gVdec.core0.va, VCP_C0_MON_PC);
        const uint32_t sp0 = rd32(gVdec.core0.va, VCP_C0_MON_SP);
        const uint32_t lpc0 = rd32(gVdec.core0.va, 0x00D0u);
        const uint32_t llr0 = rd32(gVdec.core0.va, 0x00D4u);
        const uint32_t lsp0 = rd32(gVdec.core0.va, 0x00D8u);
        const uint32_t t1pc = rd32(gVdec.core0.va, VCP_C0_T1_MON_PC);
        const uint32_t t1lr = rd32(gVdec.core0.va, VCP_C0_T1_MON_LR);
        const uint32_t t1sp = rd32(gVdec.core0.va, VCP_C0_T1_MON_SP);
        const uint32_t rSet = rd32(gVdec.core0.va, VCP_C0_SW_RSTN_SET);
        const uint32_t c20  = rd32(gVdec.core0.va, 0x0020u);
        const uint32_t c24  = rd32(gVdec.core0.va, 0x0024u);
        const uint32_t c28  = rd32(gVdec.core0.va, 0x0028u);
        const uint32_t c2c  = rd32(gVdec.core0.va, 0x002Cu);
        const uint32_t gpr0 = rd32(gVdec.core0.va, 0x0040u);
        const uint32_t gpr3 = rd32(gVdec.core0.va, 0x004Cu);
        const uint32_t gpr4 = rd32(gVdec.core0.va, 0x0050u);
        IOLog("Tb375fcVdec: [c0-detail] pc=%08x/%08x/%08x sp=%08x latch=%08x/%08x/%08x t1=%08x/%08x/%08x rstSet=%08x\n",
              pcA, pcB, pcC, sp0, lpc0, llr0, lsp0, t1pc, t1lr, t1sp, rSet);
        IOLog("Tb375fcVdec: [c0-reqs] clk=%08x bus=%08x apsrc=%08x ddren=%08x gpr0/3/4=%08x/%08x/%08x\n",
              c20, c24, c28, c2c, gpr0, gpr3, gpr4);
    }
    if (gVdec.intc0.va && gVdec.cfg.va && gVdec.pwrCtl.va) {
        IOLog("Tb375fcVdec: [intc/cfg] sta=%08x/%08x/%08x en=%08x/%08x/%08x slp=%08x ddren_cfg=%08x/%08x/%08x\n",
              rd32(gVdec.intc0.va, 0x00u), rd32(gVdec.intc0.va, 0x04u), rd32(gVdec.intc0.va, 0x08u),
              rd32(gVdec.intc0.va, 0x18u), rd32(gVdec.intc0.va, 0x1Cu), rd32(gVdec.intc0.va, 0x20u),
              rd32(gVdec.pwrCtl.va, 0x00u),
              rd32(gVdec.cfg.va, 0x1B0u), rd32(gVdec.cfg.va, 0x1B8u), rd32(gVdec.cfg.va, 0x1BCu));
    }
    /* Scan all 5 mailboxes in case READY arrived on another channel/pin */
    for (uint32_t m = 2u; m <= 4u; ++m) {
        MappedMmio mb = {};
        if (mapMmio(MT6897_VCP_MBOX0_PHYS + (uint64_t)m * 0x1000ULL, 0x1000ULL, &mb)) {
            uint32_t st = rd32(mb.va, MT6897_MBOX_IRQ_SET_OFF);
            uint32_t cl = rd32(mb.va, MT6897_MBOX_IRQ_CLR_OFF);
            if (st != 0u || cl != 0u) {
                IOLog("Tb375fcVdec: [mbox%u] set=0x%x clr=0x%x\n", m, st, cl);
            }
            unmapMmio(&mb);
        }
    }
    /* Check if VCP wrote any non-zero byte into the shared arena */
    if (gVdec.arenaVa) {
        cacheFlushRange(gVdec.arenaVa, kVcpSharedArenaSize);
        uint32_t firstOff = 0xFFFFFFFFu;
        uint32_t firstVal = 0u;
        const uint32_t *aw = reinterpret_cast<const uint32_t *>(gVdec.arenaVa);
        for (uint32_t i = 0u; i < kVcpSharedArenaSize / 4u; ++i) {
            if (aw[i] != 0u) { firstOff = i * 4u; firstVal = aw[i]; break; }
        }
        IOLog("Tb375fcVdec: [arena] first_nz_off=0x%x val=0x%08x\n", firstOff, firstVal);
    }
    /* Dump MDP-IOMMU fault status (bank 0 + secure bank 4 via SMC) */
    if (gVdec.mdpIommu.va) {
        IOLog("Tb375fcVdec: [m4u-to] pt=0x%08x ctrl=0x%08x st0=0x%08x st1=0x%08x tbw=0x%08x va0=0x%08x pa0=0x%08x id0=0x%08x va1=0x%08x pa1=0x%08x id1=0x%08x\n",
              rd32(gVdec.mdpIommu.va, 0x000u), rd32(gVdec.mdpIommu.va, 0x110u),
              rd32(gVdec.mdpIommu.va, 0x130u), rd32(gVdec.mdpIommu.va, 0x134u),
              rd32(gVdec.mdpIommu.va, 0x138u),
              rd32(gVdec.mdpIommu.va, 0x13Cu), rd32(gVdec.mdpIommu.va, 0x140u), rd32(gVdec.mdpIommu.va, 0x150u),
              rd32(gVdec.mdpIommu.va, 0x144u), rd32(gVdec.mdpIommu.va, 0x148u), rd32(gVdec.mdpIommu.va, 0x154u));
    }
    {
        /* IOMMU_ATF_SET_CMD(MM_IOMMU=0, MDP_IOMMU=1, IOMMU_BK4=4, IOMMU_TF_DUMP=5) = 0x00010405 */
        SmcResult tf = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00010405ULL, 0ULL, 0ULL, 0ULL);
        if (tf.a0 == 0xFFFFFFFFFFFFFFFFULL) {
            tf = mtkSmc(MTK_IOMMU_SECURE_CTRL_32, 0x00010405ULL, 0ULL, 0ULL, 0ULL);
        }
        IOLog("Tb375fcVdec: [m4u-bk4-tf] a0=0x%llx iova=0x%llx pa=0x%llx fid=0x%llx\n",
              (unsigned long long)tf.a0, (unsigned long long)tf.a1,
              (unsigned long long)tf.a2, (unsigned long long)tf.a3);
    }
    /* Dump RV55 trap handler (0x37e0), boot caller (0x12d00), mscratch trap frame (0x23f00), sp stack (0x2c8e0) */
    dumpVcpSramSlice("trap", 0x037E0u, 32u);
    dumpVcpSramSlice("init", 0x12D00u, 32u);
    dumpVcpSramSlice("mscr", 0x23F00u, 48u);
    dumpVcpSramSlice("stk",  0x2C8E0u, 32u);
    dumpVcpSramSlice("img",  0x2000u, 8u);
}

static void dumpVcpDiagnostics(const char *tag) {
    const uint32_t pwrSt   = gVdec.pwrCtl.va ? rd32(gVdec.pwrCtl.va, VCP_PWR_STATUS) : 0u;
    const uint32_t sysCtrl = gVdec.cfg.va    ? rd32(gVdec.cfg.va, VCP_CFG_SYS_CTRL) : 0u;
    const uint32_t spmReg  = gVdec.cfg.va    ? rd32(gVdec.cfg.va, VCP_CFG_VCP_TO_SPM_REG) : 0u;
    const uint32_t rstClr  = gVdec.core0.va  ? rd32(gVdec.core0.va, VCP_C0_SW_RSTN_CLR) : 0u;
    const uint32_t memBase = gVdec.core0.va  ? rd32(gVdec.core0.va, VCP_C0_MEM_BASE) : 0u;
    const uint32_t memSz   = gVdec.core0.va  ? rd32(gVdec.core0.va, VCP_C0_MEM_SIZE) : 0u;
    const uint32_t h0St    = gVdec.core0.va  ? rd32(gVdec.core0.va, VCP_C0_HART0_STATUS) : 0u;
    const uint32_t h1St    = gVdec.core0.va  ? rd32(gVdec.core0.va, VCP_C0_HART1_STATUS) : 0u;
    const uint32_t c0St    = gVdec.core0.va  ? rd32(gVdec.core0.va, VCP_C0_CORE_STATUS) : 0u;
    const uint32_t h0Pc    = gVdec.core0.va  ? rd32(gVdec.core0.va, VCP_C0_MON_PC) : 0u;
    const uint32_t h0Lr    = gVdec.core0.va  ? rd32(gVdec.core0.va, VCP_C0_MON_LR) : 0u;
    const uint32_t h1Pc    = gVdec.core0.va  ? rd32(gVdec.core0.va, VCP_C0_T1_MON_PC) : 0u;
    const uint32_t irq0    = gVdec.intc0.va  ? rd32(gVdec.intc0.va, VCP_INTC_IRQ_STA0) : 0u;
    const uint32_t mb0Set  = gVdec.mbox0.va  ? rd32(gVdec.mbox0.va, MT6897_MBOX_IRQ_SET_OFF) : 0u;
    const uint32_t mb0Clr  = gVdec.mbox0.va  ? rd32(gVdec.mbox0.va, MT6897_MBOX_IRQ_CLR_OFF) : 0u;
    const uint32_t mb1Set  = gVdec.mbox1.va  ? rd32(gVdec.mbox1.va, MT6897_MBOX_IRQ_SET_OFF) : 0u;
    const uint32_t mb1Clr  = gVdec.mbox1.va  ? rd32(gVdec.mbox1.va, MT6897_MBOX_IRQ_CLR_OFF) : 0u;
    IOLog("Tb375fcVdec: [%s] pwr=0x%x sys=0x%x spm=0x%x rst=0x%x mem=0x%x/0x%x c0st=0x%x h0/h1=0x%x/0x%x pc0=0x%x lr0=0x%x pc1=0x%x irq0=0x%x mb0=0x%x/0x%x mb1=0x%x/0x%x\n",
          tag, pwrSt, sysCtrl, spmReg, rstClr, memBase, memSz, c0St, h0St, h1St,
          h0Pc, h0Lr, h1Pc, irq0, mb0Set, mb0Clr, mb1Set, mb1Clr);
}

static bool mbox0SendWords(const uint32_t *words, uint32_t wordCount, uint32_t timeoutMs) {
    if (!gVdec.mbox0.va || !words || wordCount == 0u || wordCount > MT6897_MBOX0_VDEC_TX_WORDS) {
        return false;
    }
    const uint32_t txBit = (1u << MT6897_MBOX0_VDEC_TX_PIN);
    const uint64_t deadline = uptimeMs() + timeoutMs;
    while ((rd32(gVdec.mbox0.va, MT6897_MBOX_IRQ_SET_OFF) & txBit) != 0u) {
        if (uptimeMs() >= deadline) {
            IOLog("Tb375fcVdec: MBOX0 TX busy timeout (set=0x%x)\n",
                  rd32(gVdec.mbox0.va, MT6897_MBOX_IRQ_SET_OFF));
            return false;
        }
        IOSleep(1);
    }

    for (uint32_t i = 0u; i < MT6897_MBOX0_VDEC_TX_WORDS; ++i) {
        uint32_t w = (i < wordCount) ? words[i] : 0u;
        wr32(gVdec.mbox0.va, MT6897_MBOX0_VDEC_TX_OFF + i * 4u, w);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gVdec.mbox0.va, MT6897_MBOX_IRQ_SET_OFF, txBit);
    return true;
}

static bool mbox0RecvMsg(VdecVcpIpiMsg *out, uint32_t timeoutMs) {
    if (!gVdec.mbox0.va || !out) return false;
    const uint32_t rxBit = (1u << MT6897_MBOX0_VDEC_RX_PIN);
    /* Fast adaptive poll: first ~4ms in 20us increments for low-latency 60fps decode, then 1ms sleep. */
    uint32_t spin = 0u;
    const uint64_t deadline = uptimeMs() + timeoutMs;
    while ((rd32(gVdec.mbox0.va, MT6897_MBOX_IRQ_CLR_OFF) & rxBit) == 0u) {
        if (timeoutMs == 0u) return false;
        if (spin < 200u) {
            IODelay(20);
            ++spin;
        } else {
            if (uptimeMs() >= deadline) return false;
            IOSleep(1);
        }
    }

    uint32_t *dst = reinterpret_cast<uint32_t *>(out);
    for (uint32_t i = 0u; i < MT6897_MBOX0_VDEC_RX_WORDS; ++i) {
        dst[i] = rd32(gVdec.mbox0.va, MT6897_MBOX0_VDEC_RX_OFF + i * 4u);
    }
    __asm__ volatile("dsb ld" ::: "memory");
    wr32(gVdec.mbox0.va, MT6897_MBOX_IRQ_CLR_OFF, rxBit);
    return true;
}

static bool handleVcpMemAllocShmIfNeeded(const VdecVcpIpiMsg &rx) {
    uint32_t msgId = 0u;
    uint32_t memType = 0u;
    memcpy(&msgId, rx.share_obj + 0u, sizeof(msgId));
    memcpy(&memType, rx.share_obj + 0x18u, sizeof(memType));
    if (msgId != VCP_IPIMSG_DEC_MEM_ALLOC || memType != VDEC_MEM_TYPE_SHM) {
        return false;
    }

    const uint32_t *rxw = reinterpret_cast<const uint32_t *>(&rx);
    IOLog("Tb375fcVdec: RX 0xC005 env=(%u,%u) w2..9=%08x %08x %08x %08x %08x %08x %08x %08x\n",
          rx.id, rx.len, rxw[2], rxw[3], rxw[4], rxw[5], rxw[6], rxw[7], rxw[8], rxw[9]);

    /* Matches vcp_dec_ipi_handler (vdec_vcp_if.c:411-416 & 648-658):
     * fill status=0, mem.{len,iova,pa,va}, vcp_addr[0..1] (encoded phys/iova of mem[3] & mem[5]),
     * flip msg_id to 0xD005, and reply 18 words on MBOX 0. */
    VdecVcpIpiMsg reply = rx;
    reply.id  = VDEC_VCP_IPI_ID_COMMON;
    reply.len = 64u;
    const uint32_t ackId   = AP_IPIMSG_DEC_MEM_ALLOC_ACK;
    const int32_t  status0 = 0;
    const uint32_t mem0Len = kVcpMem0Size;
    const uint64_t busBase = gVdec.arenaIova ? gVdec.arenaIova : gVdec.arenaPa;
    const uint32_t encMem3 = encodeVcpPhys36(busBase + kVcpMem3Off);
    const uint32_t encMem5 = encodeVcpPhys36(busBase + kVcpMem5Off);
    memcpy(reply.share_obj + 0x00u, &ackId,   sizeof(ackId));
    memcpy(reply.share_obj + 0x08u, &status0, sizeof(status0));
    memcpy(reply.share_obj + 0x1Cu, &mem0Len, sizeof(mem0Len));
    memcpy(reply.share_obj + 0x20u, &busBase, sizeof(busBase)); /* mem.iova */
    memcpy(reply.share_obj + 0x28u, &busBase, sizeof(busBase)); /* mem.pa   */
    memcpy(reply.share_obj + 0x30u, &busBase, sizeof(busBase)); /* mem.va   */
    memcpy(reply.share_obj + 0x38u, &encMem3, sizeof(encMem3));
    memcpy(reply.share_obj + 0x3Cu, &encMem5, sizeof(encMem5));

    const bool sent = mbox0SendWords(reinterpret_cast<const uint32_t *>(&reply),
                                     MT6897_MBOX0_VDEC_TX_WORDS, 200u);
    IOLog("Tb375fcVdec: answered VCP 0xC005 (SHM=6) with 0xD005 base=0x%llx mem3=0x%x mem5=0x%x sent=%d\n",
          (unsigned long long)busBase, encMem3, encMem5, sent ? 1 : 0);
    return true;
}

static void parseQueryCapPayload(uint32_t capId, uint64_t vcuDataAddr) {
    const uint64_t busBase = gVdec.arenaIova ? gVdec.arenaIova : gVdec.arenaPa;
    if (!gVdec.arenaVa || busBase == 0ULL || vcuDataAddr == 0ULL) return;
    const uint64_t baseLow = busBase & 0x0FFFFFFFULL;
    const uint64_t dataLow = vcuDataAddr & 0x0FFFFFFFULL;
    if (dataLow < baseLow) {
        IOLog("Tb375fcVdec: query_cap(id=%u) vcu_data_addr=0x%llx outside arena (base=0x%llx)\n",
              capId, (unsigned long long)vcuDataAddr, (unsigned long long)busBase);
        return;
    }
    const uint64_t off = dataLow - baseLow;
    const size_t expectedBytes = (capId == VDEC_GET_PARAM_CAP_FORMATS) ? 2048u : 5120u;
    if (off + expectedBytes > kVcpMem0Size) {
        IOLog("Tb375fcVdec: query_cap(id=%u) offset 0x%llx + %zu exceeds VDEC_MEM_ID[0] (0x%x)\n",
              capId, (unsigned long long)off, expectedBytes, kVcpMem0Size);
        return;
    }

    const uint8_t *src = gVdec.arenaNcVa ? const_cast<const uint8_t *>(reinterpret_cast<const volatile uint8_t *>(gVdec.arenaNcVa + off)) : (gVdec.arenaVa + off);
    cacheFlushRange(gVdec.arenaVa + off, expectedBytes);

    if (capId == VDEC_GET_PARAM_CAP_FORMATS) {
        uint32_t count = 0u;
        for (uint32_t i = 0u; i < 128u; ++i) {
            VdecMtkVideoFmt fmt = {};
            memcpy(&fmt, src + i * sizeof(VdecMtkVideoFmt), sizeof(fmt));
            if (fmt.fourcc == 0u) continue;
            ++count;
            if (count <= 32u) {
                char fcc[5];
                formatFourcc(fmt.fourcc, fcc);
                IOLog("Tb375fcVdec:   fmt[%u] fourcc='%s' (0x%08x) type=%u planes=%u flags=0x%x\n",
                      i, fcc, fmt.fourcc, fmt.type, fmt.num_planes, fmt.flags);
            }
        }
        gVdec.status.fmt_count = count;
        IOLog("Tb375fcVdec: query_cap(FORMATS) decoded %u format entries from arena+0x%llx\n",
              count, (unsigned long long)off);
        if (count == 0u) {
            uint32_t w[8] = {};
            memcpy(w, src, sizeof(w));
            IOLog("Tb375fcVdec:   fmt raw[0..7]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                  w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
    } else if (capId == VDEC_GET_PARAM_CAP_FRAMESIZES) {
        uint32_t count = 0u;
        for (uint32_t i = 0u; i < 128u; ++i) {
            VdecMtkCodecFramesizes fs = {};
            memcpy(&fs, src + i * sizeof(VdecMtkCodecFramesizes), sizeof(fs));
            if (fs.fourcc == 0u) continue;
            if (fs.fourcc == 0x34363248u) gVdec.codecMask |= TB375FC_VDEC_CAP_H264;
            else if (fs.fourcc == 0x35363248u) gVdec.codecMask |= TB375FC_VDEC_CAP_H265;
            else if (fs.fourcc == 0x30385056u) gVdec.codecMask |= TB375FC_VDEC_CAP_VP8;
            else if (fs.fourcc == 0x30395056u) gVdec.codecMask |= TB375FC_VDEC_CAP_VP9;
            else if (fs.fourcc == 0x30315641u) gVdec.codecMask |= TB375FC_VDEC_CAP_AV1;
            if (fs.fourcc == 0x34363248u || fs.fourcc == 0x35363248u) {
                if (fs.max_width > gVdec.maxWidth) gVdec.maxWidth = fs.max_width;
                if (fs.max_height > gVdec.maxHeight) gVdec.maxHeight = fs.max_height;
            }
            ++count;
            if (count <= 12u) {
                char fcc[5];
                formatFourcc(fs.fourcc, fcc);
                IOLog("Tb375fcVdec:   fs[%u] fourcc='%s' %ux%u..%ux%u (step %ux%u) P=%u L=%u\n",
                      i, fcc, fs.min_width, fs.min_height, fs.max_width, fs.max_height,
                      fs.step_width, fs.step_height, fs.profile, fs.level);
            }
        }
        gVdec.status.framesize_count = count;
        IOLog("Tb375fcVdec: query_cap(FRAMESIZES) decoded %u entries from arena+0x%llx\n",
              count, (unsigned long long)off);
    }
}

static bool sendQueryCapPing(uint32_t capId) {
    VdecVcpIpiMsg tx = {};
    tx.id  = VDEC_VCP_IPI_ID_COMMON;
    tx.len = static_cast<uint32_t>(sizeof(VdecApIpiQueryCap));

    VdecApIpiQueryCap req = {};
    req.msg_id        = AP_IPIMSG_DEC_QUERY_CAP;
    req.ctx_id        = 1u;
    req.vcu_inst_addr = 0ULL;
    req.ap_inst_addr  = kVdecQueryInstCookie;
    req.ap_data_addr  = kVdecQueryDataCookie;
    req.id            = capId;
    req.reserved      = 0u;
    memcpy(tx.share_obj, &req, sizeof(req));

    /* Exact word count formula from vdec_vcp_ipi_send (0x9f40): (len + 8 + 3) >> 2 */
    const uint32_t txWords = (tx.len + 11u) >> 2;
    IOLog("Tb375fcVdec: sending AP_IPIMSG_DEC_QUERY_CAP (0xA005, cap_id=%u, words=%u) over MBOX0\n",
          capId, txWords);

    if (!mbox0SendWords(reinterpret_cast<const uint32_t *>(&tx), txWords, 500u)) {
        return false;
    }

    const uint64_t deadline = uptimeMs() + kVdecIpiTimeoutMs;
    while (uptimeMs() < deadline) {
        const uint64_t now = uptimeMs();
        const uint32_t rem = (deadline > now) ? static_cast<uint32_t>(deadline - now) : 1u;
        VdecVcpIpiMsg rx = {};
        if (!mbox0RecvMsg(&rx, rem)) {
            break;
        }

        uint32_t rxMsgId = 0u;
        memcpy(&rxMsgId, rx.share_obj, sizeof(rxMsgId));
        if (handleVcpMemAllocShmIfNeeded(rx)) {
            continue;
        }

        if (rxMsgId == VCP_IPIMSG_DEC_QUERY_CAP_ACK) {
            VdecVcpIpiQueryCapAck ack = {};
            memcpy(&ack, rx.share_obj, sizeof(ack));
            gVdec.status.query_cap_status   = ack.status;
            gVdec.status.query_cap_vcu_addr = ack.vcu_data_addr;
            IOLog("Tb375fcVdec: RX VCP_IPIMSG_DEC_QUERY_CAP_ACK (0xB005): env_id=%u len=%u ctx=%u status=%d id=%u vcu_data=0x%llx cookie_ok=%d\n",
                  rx.id, rx.len, ack.ctx_id, ack.status, ack.id,
                  (unsigned long long)ack.vcu_data_addr,
                  (ack.ap_inst_addr == kVdecQueryInstCookie) ? 1 : 0);
            if (ack.status == 0) {
                parseQueryCapPayload(capId, ack.vcu_data_addr);
                return true;
            }
            return false;
        }

        const uint32_t *rw = reinterpret_cast<const uint32_t *>(&rx);
        IOLog("Tb375fcVdec: MBOX0 RX unexpected msg_id=0x%x (env id=%u len=%u w2=0x%x w3=0x%x w4=0x%x w5=0x%x)\n",
              rxMsgId, rx.id, rx.len, rw[2], rw[3], rw[4], rw[5]);
    }

    IOLog("Tb375fcVdec: timeout waiting for 0xB005 QUERY_CAP_ACK (cap_id=%u)\n", capId);
    dumpVcpDiagnostics("query_cap_timeout");
    return false;
}

/* =========================================================================
 * 0. MT6897 HWV / SPM / TOPCKGEN / Bus-Protect Power-On Guard (PD7 & PD8)
 *    Prevents AXI SError if LK2/UEFI left MM_PROC_DORMANT (PD8) gated!
 * ========================================================================= */
constexpr uint64_t MT6897_HWV_PHYS            = 0x10320000ULL;
constexpr uint64_t MT6897_SPM_PHYS            = 0x1C001000ULL;
constexpr uint64_t MT6897_VLPCFG_BUS_PHYS     = 0x1C00C000ULL;
constexpr uint64_t MT6897_IFRBUS_AO_PHYS      = 0x1002C000ULL;
constexpr uint64_t MT6897_TOPCKGEN_PHYS       = 0x10000000ULL;
constexpr uint64_t MT6897_MDP_IOMMU_PHYS      = 0x1E810000ULL;
constexpr uint64_t MT6897_DISP_IOMMU_PHYS     = 0x1E802000ULL;

constexpr uint32_t HWV_CG_SET_OFF             = 0x0198u;
constexpr uint32_t HWV_CG_EN_OFF              = 0x1410u;
constexpr uint32_t HWV_CG_DONE_OFF            = 0x141Cu;
constexpr uint32_t SPM_POWERON_CFG_EN_OFF     = 0x0000u;
constexpr uint32_t SPM_MM_PROC_DORMANT_OFF    = 0x0EB0u;
constexpr uint32_t TOPCK_MMUP_STA_OFF         = 0x0150u;
constexpr uint32_t TOPCK_MMUP_SET_OFF         = 0x0154u;
constexpr uint32_t TOPCK_MMUP_CLR_OFF         = 0x0158u;
constexpr uint32_t TOPCK_CLK_CFG_UPD2_OFF     = 0x000Cu;

/* Exact vcp_set_clk() parent toggle from MediaTek vcp_helper.c:1401-1431:
 *   mmup_sel (CLK_CFG_20[10:8]): switch to tck_26m_mx9 (0) to guarantee status sync,
 *   then switch to mainpll_d3 (5, 728 MHz), updating via CLK_CFG_UPDATE2 bit 19. */
static void vcpSetClkSync(void) {
    MappedMmio topck = {};
    if (!mapMmio(MT6897_TOPCKGEN_PHYS, 0x1000ULL, &topck)) {
        return;
    }
    const uint32_t pre = rd32(topck.va, TOPCK_MMUP_STA_OFF);
    /* Ensure ungated (clear bit 15) and switch parent [10:8] -> 0 (26M) */
    wr32(topck.va, TOPCK_MMUP_CLR_OFF, (1u << 15) | (0x7u << 8));
    wr32(topck.va, TOPCK_CLK_CFG_UPD2_OFF, (1u << 19));
    IODelay(20);
    const uint32_t mid = rd32(topck.va, TOPCK_MMUP_STA_OFF);
    /* Switch parent [10:8] -> 5 (mainpll_d3) */
    wr32(topck.va, TOPCK_MMUP_CLR_OFF, (0x7u << 8));
    wr32(topck.va, TOPCK_MMUP_SET_OFF, (5u << 8));
    wr32(topck.va, TOPCK_CLK_CFG_UPD2_OFF, (1u << 19));
    IODelay(20);
    const uint32_t post = rd32(topck.va, TOPCK_MMUP_STA_OFF);
    IOLog("Tb375fcVdec: vcp_set_clk mmup=0x%x->0x%x->0x%x\n", pre, mid, post);
    unmapMmio(&topck);
}

static inline void upd32(uintptr_t base, uint32_t off, uint32_t mask, uint32_t val) {
    uint32_t cur = rd32(base, off);
    wr32(base, off, (cur & ~mask) | (val & mask));
}

static bool powerOnVcpDomainSafe(void) {
    MappedMmio hwv = {}, spm = {}, vlpcfg = {}, ifrbus = {}, topck = {};
    if (!mapMmio(MT6897_HWV_PHYS, 0x2000ULL, &hwv) ||
        !mapMmio(MT6897_SPM_PHYS, 0x1000ULL, &spm) ||
        !mapMmio(MT6897_VLPCFG_BUS_PHYS, 0x1000ULL, &vlpcfg) ||
        !mapMmio(MT6897_IFRBUS_AO_PHYS, 0x1000ULL, &ifrbus) ||
        !mapMmio(MT6897_TOPCKGEN_PHYS, 0x1000ULL, &topck)) {
        IOLog("Tb375fcVdec: power-ctrl MMIO map failed\n");
        unmapMmio(&hwv); unmapMmio(&spm); unmapMmio(&vlpcfg); unmapMmio(&ifrbus); unmapMmio(&topck);
        return false;
    }

    /* 1. Ensure PD[7] mm_infra (HWV bit 0) is ON (usually already ON for display) */
    const uint32_t hwvEn0   = rd32(hwv.va, HWV_CG_EN_OFF);
    const uint32_t hwvDone0 = rd32(hwv.va, HWV_CG_DONE_OFF);
    if ((hwvDone0 & 1u) == 0u) {
        wr32(hwv.va, HWV_CG_SET_OFF, 1u);
        for (int i = 0; i < 200; ++i) {
            if ((rd32(hwv.va, HWV_CG_DONE_OFF) & 1u) != 0u) break;
            IODelay(100);
        }
    }
    const uint32_t hwvDone1 = rd32(hwv.va, HWV_CG_DONE_OFF);

    /* 2. Ungate mmup_sel clock (TOPCKGEN 0x150 bit 15 = PDN; write 1<<15 to CLR 0x158) */
    const uint32_t mmupPre = rd32(topck.va, TOPCK_MMUP_STA_OFF);
    if ((mmupPre & (1u << 15)) != 0u) {
        wr32(topck.va, TOPCK_MMUP_CLR_OFF, (1u << 15));
        wr32(topck.va, TOPCK_CLK_CFG_UPD2_OFF, (1u << 19));
        IODelay(50);
    }
    const uint32_t mmupPost = rd32(topck.va, TOPCK_MMUP_STA_OFF);

    /* 3. Power on PD[8] mm_proc_dormant (SPM 0x1C001EB0) if not already ON */
    upd32(spm.va, SPM_POWERON_CFG_EN_OFF, 0xFFFF0001u, 0x0B160001u);
    const uint32_t spmPre = rd32(spm.va, SPM_MM_PROC_DORMANT_OFF);
    constexpr uint32_t kPwrRstB      = (1u << 0);
    constexpr uint32_t kPwrIso       = (1u << 1);
    constexpr uint32_t kPwrOn        = (1u << 2);
    constexpr uint32_t kPwrOn2nd     = (1u << 3);
    constexpr uint32_t kPwrClkDis    = (1u << 4);
    constexpr uint32_t kSramCkIso    = (1u << 5);
    constexpr uint32_t kSramIsoIntB  = (1u << 6);
    constexpr uint32_t kSramSlpB     = (1u << 9);
    constexpr uint32_t kSramSlpBAck  = (1u << 13);
    constexpr uint32_t kPwrAck       = (1u << 30);
    constexpr uint32_t kPwrAck2nd    = (1u << 31);

    const bool alreadyOn =
        ((spmPre & (kPwrOn | kPwrOn2nd | kPwrAck | kPwrAck2nd | kPwrRstB)) ==
         (kPwrOn | kPwrOn2nd | kPwrAck | kPwrAck2nd | kPwrRstB)) &&
        ((spmPre & (kPwrIso | kPwrClkDis)) == 0u);

    bool spmOk = alreadyOn;
    if (!alreadyOn) {
        upd32(spm.va, SPM_MM_PROC_DORMANT_OFF, kPwrOn, kPwrOn);
        bool ack1 = false;
        for (int i = 0; i < 100; ++i) {
            if (rd32(spm.va, SPM_MM_PROC_DORMANT_OFF) & kPwrAck) { ack1 = true; break; }
            IODelay(100);
        }
        upd32(spm.va, SPM_MM_PROC_DORMANT_OFF, kPwrOn2nd, kPwrOn2nd);
        bool ack2 = false;
        for (int i = 0; i < 100; ++i) {
            if (rd32(spm.va, SPM_MM_PROC_DORMANT_OFF) & kPwrAck2nd) { ack2 = true; break; }
            IODelay(100);
        }
        if (ack1 && ack2) {
            upd32(spm.va, SPM_MM_PROC_DORMANT_OFF, kPwrClkDis, 0u);
            IODelay(5);
            upd32(spm.va, SPM_MM_PROC_DORMANT_OFF, kPwrIso, 0u);
            upd32(spm.va, SPM_MM_PROC_DORMANT_OFF, kPwrRstB, kPwrRstB);
            IODelay(50);
            /* Dormant SRAM wake: SRAM_SLP_B (bit 9) -> poll ACK (bit 13) -> ISOINT_B (bit 6) -> clr CKISO (bit 5) */
            upd32(spm.va, SPM_MM_PROC_DORMANT_OFF, kSramSlpB, kSramSlpB);
            for (int i = 0; i < 100; ++i) {
                if (rd32(spm.va, SPM_MM_PROC_DORMANT_OFF) & kSramSlpBAck) break;
                IODelay(50);
            }
            IODelay(1);
            upd32(spm.va, SPM_MM_PROC_DORMANT_OFF, kSramIsoIntB, kSramIsoIntB);
            IODelay(1);
            upd32(spm.va, SPM_MM_PROC_DORMANT_OFF, kSramCkIso, 0u);
            IODelay(50);
            spmOk = true;
        }
    }
    const uint32_t spmPost = rd32(spm.va, SPM_MM_PROC_DORMANT_OFF);

    /* 4. Release PD[8] bus-protect bits (ifrbus_ao 0x228 bits 15,12; vlpcfg 0x218 bits 12,11) */
    const uint32_t ifrPre = rd32(ifrbus.va, 0x220u);
    const uint32_t vlpPre = rd32(vlpcfg.va, 0x210u);
    if (spmOk) {
        wr32(ifrbus.va, 0x228u, 0x8000u);
        for (int i = 0; i < 100 && (rd32(ifrbus.va, 0x22Cu) & 0x8000u); ++i) IODelay(50);
        wr32(vlpcfg.va, 0x218u, 0x1000u);
        for (int i = 0; i < 100 && (rd32(vlpcfg.va, 0x220u) & 0x1000u); ++i) IODelay(50);
        wr32(ifrbus.va, 0x228u, 0x1000u);
        for (int i = 0; i < 100 && (rd32(ifrbus.va, 0x22Cu) & 0x1000u); ++i) IODelay(50);
        wr32(vlpcfg.va, 0x218u, 0x0800u);
        for (int i = 0; i < 100 && (rd32(vlpcfg.va, 0x220u) & 0x0800u); ++i) IODelay(50);
    }
    const uint32_t ifrRdy = rd32(ifrbus.va, 0x22Cu);
    const uint32_t vlpRdy = rd32(vlpcfg.va, 0x220u);

    IOLog("Tb375fcVdec: power-guard hwv(en=0x%x done=0x%x->0x%x) mmup=0x%x->0x%x spm8=0x%x->0x%x(on=%d ok=%d) prot ifr=0x%x/rdy=0x%x vlp=0x%x/rdy=0x%x\n",
          hwvEn0, hwvDone0, hwvDone1, mmupPre, mmupPost, spmPre, spmPost,
          alreadyOn ? 1 : 0, spmOk ? 1 : 0, ifrPre, ifrRdy, vlpPre, vlpRdy);

    unmapMmio(&hwv); unmapMmio(&spm); unmapMmio(&vlpcfg); unmapMmio(&ifrbus); unmapMmio(&topck);
    return spmOk && ((hwvDone1 & 1u) != 0u);
}

static inline uint32_t mtkIommuTlbAddr(uint64_t iova) {
    return static_cast<uint32_t>((iova & 0xFFFFF000ULL) | ((iova >> 32) & 0xFULL));
}

static uint64_t mdpIommuSyncRange(uint64_t iova, uint64_t sizeBytes) {
    if (!gVdec.mdpIommu.va || sizeBytes == 0ULL) return 0ULL;
    const uint32_t sa = mtkIommuTlbAddr(iova);
    const uint32_t ea = mtkIommuTlbAddr(iova + sizeBytes - 1ULL);
    uint64_t smcRc = 0ULL;
    if (gVdec.hypType2) {
        const SmcResult r = mtkSmc(MTK_HYP_PMM_TYPE2_INV, sa, ea, 0ULL /* MM_TABLE */, 0ULL);
        smcRc = r.a0;
    }
    auto flushOneM4u = [&](uintptr_t va) {
        if (!va) return;
        wr32(va, 0x02Cu, 0x3u); /* REG_MMU_INV_SEL_GEN2: EN0 | EN1 */
        wr32(va, 0x024u, sa);   /* REG_MMU_INVLD_START_A */
        wr32(va, 0x028u, ea);   /* REG_MMU_INVLD_END_A */
        wr32(va, 0x020u, 0x1u); /* REG_MMU_INVALIDATE: F_MMU_INV_RANGE */
        __asm__ volatile("dsb sy" ::: "memory");
        for (int i = 0; i < 200; ++i) {
            if (rd32(va, 0x12Cu) != 0u) break;
            IODelay(10);
        }
        wr32(va, 0x12Cu, 0u);
    };
    flushOneM4u(gVdec.mdpIommu.va);
    flushOneM4u(gVdec.dispIommu.va);
    return smcRc;
}

static void dumpMdpIommuFaults(const char *tag) {
    if (!gVdec.mdpIommu.va) return;
    const uint32_t st0  = rd32(gVdec.mdpIommu.va, 0x130u);
    const uint32_t st1  = rd32(gVdec.mdpIommu.va, 0x134u);
    const uint32_t tbw  = rd32(gVdec.mdpIommu.va, 0x138u);
    const uint32_t fva0 = rd32(gVdec.mdpIommu.va, 0x13Cu);
    const uint32_t fpa0 = rd32(gVdec.mdpIommu.va, 0x140u);
    const uint32_t fva1 = rd32(gVdec.mdpIommu.va, 0x144u);
    const uint32_t fpa1 = rd32(gVdec.mdpIommu.va, 0x148u);
    const SmcResult tf1 = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00010105ULL, 0ULL, 0ULL, 0ULL);
    const SmcResult tf2 = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00010205ULL, 0ULL, 0ULL, 0ULL);
    const SmcResult tf3 = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00010305ULL, 0ULL, 0ULL, 0ULL);
    const SmcResult tf4 = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00010405ULL, 0ULL, 0ULL, 0ULL);
    IOLog("Tb375fcVdec: [m4u-%s] st=0x%x/0x%x tbw=0x%x m0(va=0x%x pa=0x%x) m1(va=0x%x pa=0x%x)\n",
          tag, st0, st1, tbw, fva0, fpa0, fva1, fpa1);
    if (gVdec.dispIommu.va) {
        const uint32_t dst0 = rd32(gVdec.dispIommu.va, 0x130u);
        const uint32_t dst1 = rd32(gVdec.dispIommu.va, 0x134u);
        if (dst0 || dst1) {
            IOLog("Tb375fcVdec: [disp-m4u-%s] st=0x%x/0x%x m0(va=0x%x pa=0x%x) m1(va=0x%x pa=0x%x)\n",
                  tag, dst0, dst1,
                  rd32(gVdec.dispIommu.va, 0x13Cu), rd32(gVdec.dispIommu.va, 0x140u),
                  rd32(gVdec.dispIommu.va, 0x144u), rd32(gVdec.dispIommu.va, 0x148u));
        }
    }
    IOLog("Tb375fcVdec: [m4u-%s-sec] bk1=(%llx/%llx/%llx) bk2=(%llx/%llx/%llx) bk3=(%llx/%llx/%llx) bk4=(%llx/%llx/%llx)\n",
          tag,
          (unsigned long long)tf1.a0, (unsigned long long)tf1.a1, (unsigned long long)tf1.a3,
          (unsigned long long)tf2.a0, (unsigned long long)tf2.a1, (unsigned long long)tf2.a3,
          (unsigned long long)tf3.a0, (unsigned long long)tf3.a1, (unsigned long long)tf3.a3,
          (unsigned long long)tf4.a0, (unsigned long long)tf4.a1, (unsigned long long)tf4.a3);
    const SmcResult df1 = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00000105ULL, 0ULL, 0ULL, 0ULL);
    const SmcResult df2 = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00000205ULL, 0ULL, 0ULL, 0ULL);
    const SmcResult df3 = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00000305ULL, 0ULL, 0ULL, 0ULL);
    const SmcResult df4 = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00000405ULL, 0ULL, 0ULL, 0ULL);
    if (df1.a0 || df1.a1 || df2.a0 || df2.a1 || df3.a0 || df3.a1 || df4.a0 || df4.a1) {
        IOLog("Tb375fcVdec: [disp-m4u-%s-sec] bk1=(%llx/%llx/%llx) bk2=(%llx/%llx/%llx) bk3=(%llx/%llx/%llx) bk4=(%llx/%llx/%llx)\n",
              tag,
              (unsigned long long)df1.a0, (unsigned long long)df1.a1, (unsigned long long)df1.a3,
              (unsigned long long)df2.a0, (unsigned long long)df2.a1, (unsigned long long)df2.a3,
              (unsigned long long)df3.a0, (unsigned long long)df3.a1, (unsigned long long)df3.a3,
              (unsigned long long)df4.a0, (unsigned long long)df4.a1, (unsigned long long)df4.a3);
    }
}

static void dumpVcpSramLog(const char *tag) {
    if (!gVdec.sram.va || gVdec.logBufAddr == 0u || gVdec.logBufMaxLen == 0u) return;
    if (gVdec.logBufAddr >= MT6897_VCP_SRAM_SIZE ||
        gVdec.logBufAddr + gVdec.logBufMaxLen > MT6897_VCP_SRAM_SIZE) {
        IOLog("Tb375fcVdec: [vcplog-%s] out-of-range buf=0x%x len=0x%x\n",
              tag, gVdec.logBufAddr, gVdec.logBufMaxLen);
        return;
    }
    const uint32_t sPos = (gVdec.logStartAddr + 4u <= MT6897_VCP_SRAM_SIZE) ? rd32(gVdec.sram.va, gVdec.logStartAddr) : 0u;
    const uint32_t ePos = (gVdec.logEndAddr   + 4u <= MT6897_VCP_SRAM_SIZE) ? rd32(gVdec.sram.va, gVdec.logEndAddr)   : 0u;
    IOLog("Tb375fcVdec: [vcplog-%s] buf=0x%x max=0x%x start=0x%x end=0x%x\n",
          tag, gVdec.logBufAddr, gVdec.logBufMaxLen, sPos, ePos);
    uint32_t dumpLen = (ePos > 0u && ePos <= gVdec.logBufMaxLen) ? ePos : gVdec.logBufMaxLen;
    uint32_t begin = (dumpLen > 2048u) ? (dumpLen - 2048u) : 0u;
    char line[128];
    uint32_t lp = 0u;
    uint32_t printed = 0u;
    for (uint32_t i = begin; i < dumpLen && printed < 32u; ++i) {
        const uint32_t w = rd32(gVdec.sram.va, (gVdec.logBufAddr + i) & ~3u);
        const uint8_t ch = static_cast<uint8_t>((w >> (((gVdec.logBufAddr + i) & 3u) * 8u)) & 0xFFu);
        if (ch == '\n' || ch == '\0' || lp >= sizeof(line) - 1u) {
            if (lp > 0u) {
                line[lp] = '\0';
                IOLog("Tb375fcVdec: [VCP] %s\n", line);
                lp = 0u;
                ++printed;
            }
        } else if (ch >= 0x20u && ch <= 0x7Eu) {
            line[lp++] = static_cast<char>(ch);
        }
    }
    if (lp > 0u && printed < 32u) {
        line[lp] = '\0';
        IOLog("Tb375fcVdec: [VCP] %s\n", line);
    }
}

static void scanArenaNonZero(const char *tag) {
    const volatile uint32_t *p = gVdec.arenaNcVa
        ? reinterpret_cast<const volatile uint32_t *>(gVdec.arenaNcVa)
        : reinterpret_cast<const volatile uint32_t *>(gVdec.arenaVa);
    if (!p) return;
    if (!gVdec.arenaNcVa) cacheFlushRange(gVdec.arenaVa, kVcpSharedArenaSize);
    uint32_t nz = 0u;
    uint32_t firstOff = 0xFFFFFFFFu;
    uint32_t firstVal = 0u;
    const uint32_t nWords = kVcpSharedArenaSize / 4u;
    for (uint32_t i = 0u; i < nWords; ++i) {
        const uint32_t v = p[i];
        if (v != 0u) {
            if (firstOff == 0xFFFFFFFFu) { firstOff = i * 4u; firstVal = v; }
            ++nz;
        }
    }
    IOLog("Tb375fcVdec: [arena-%s] nz_words=%u first_off=0x%x first_val=0x%08x\n",
          tag, nz, firstOff, firstVal);
}

static uint32_t gMtkV7sExtraBits = (1u << 17) | (1u << 16); /* ARM_V7S_ATTR_NG | ARM_V7S_ATTR_S (exact Linux io-pgtable-arm-v7s.c) */

static inline uint32_t makeMtkV7sSectionPte(uint64_t pa) {
    /* ARM_V7S 1 MiB Section + IO_PGTABLE_QUIRK_ARM_NS (bit 19) + NG/S (bits 17/16) +
     * IO_PGTABLE_QUIRK_ARM_MTK_EXT (PA[32]->bit 9, PA[33]->bit 4, PA[34]->bit 5) + NO_PERMS (type = 0x2). */
    uint32_t pte = static_cast<uint32_t>(pa & 0xFFF00000ULL) | (1u << 19) | gMtkV7sExtraBits | 0x2u;
    if (pa & (1ULL << 32)) pte |= (1u << 9);
    if (pa & (1ULL << 33)) pte |= (1u << 4);
    if (pa & (1ULL << 34)) pte |= (1u << 5);
    return pte;
}

static inline uint32_t makeMtkV7sL1TablePte(uint64_t l2Pa) {
    /* ARM_V7S L1 Page Table descriptor (1024B-aligned L2 table <4 GiB) + ARM_V7S_ATTR_NS_TABLE (bit 3) + type=0x1. */
    return static_cast<uint32_t>(l2Pa & 0xFFFFFC00ULL) | gVdec.l1TableNsBit | 0x1u;
}

static inline uint32_t makeMtkV7sL2PagePte(uint64_t pa) {
    /* ARM_V7S 4 KiB Small Page + NG(11) + S(10) + MTK_EXT(PA[32]->9, PA[33]->4, PA[34]->5) + type=0x2 (XN=0). */
    uint32_t pte = static_cast<uint32_t>(pa & 0xFFFFF000ULL) | (1u << 11) | (1u << 10) | 0x2u;
    if (pa & (1ULL << 32)) pte |= (1u << 9);
    if (pa & (1ULL << 33)) pte |= (1u << 4);
    if (pa & (1ULL << 34)) pte |= (1u << 5);
    return pte;
}

static bool initMdpIommuForVcp(void) {
    /* Ensure CLK_MMINFRA_SMI (mminfra_config 0x1E800000 +0x100 bit 2, active-low CG) is enabled. */
    MappedMmio mmCfg = {};
    if (mapMmio(MT6897_MMINFRA_CFG_PHYS, 0x1000ULL, &mmCfg)) {
        const uint32_t cg0Pre = rd32(mmCfg.va, 0x100u);
        if ((cg0Pre & (1u << 2)) != 0u) {
            wr32(mmCfg.va, 0x108u, (1u << 2));
            IODelay(20);
        }
        const uint32_t cg0Post = rd32(mmCfg.va, 0x100u);
        IOLog("Tb375fcVdec: mminfra_cfg cg0=0x%08x->0x%08x\n", cg0Pre, cg0Post);
        unmapMmio(&mmCfg);
    }

    /* Exact mtk_iommu_domain_finalise() order (mtk_iommu.c:1597-1602):
     * check HYP_PMM_GET_HYPMMU_TYPE2_EN and register all 3 PROTECTED regions BEFORE PT_BASE! */
    const SmcResult ht2 = mtkSmc(MTK_HYP_PMM_GET_TYPE2_EN, 0ULL, 0ULL, 0ULL, 0ULL);
    gVdec.hypType2 = (ht2.a0 == 1ULL);
    if (gVdec.hypType2) {
        const SmcResult r0 = mtkSmc(MTK_HYP_PMM_REG_SHARE, 0x108000ULL, 0x04000ULL, 0ULL, 0ULL); /* CCU0 64M */
        const SmcResult r1 = mtkSmc(MTK_HYP_PMM_REG_SHARE, 0x10C000ULL, 0x04000ULL, 0ULL, 0ULL); /* CCU1 64M */
        const SmcResult r2 = mtkSmc(MTK_HYP_PMM_REG_SHARE, 0x110000ULL, 0x30000ULL, 0ULL, 0ULL); /* VDO_UP_768MB */
        IOLog("Tb375fcVdec: hyp-mmu type2=1 reg_share rc=0x%llx/0x%llx/0x%llx\n",
              (unsigned long long)r0.a0, (unsigned long long)r1.a0, (unsigned long long)r2.a0);
    }

    if (!mapMmio(MT6897_MDP_IOMMU_PHYS, 0x1000ULL, &gVdec.mdpIommu)) {
        IOLog("Tb375fcVdec: failed to map mdp-iommu@1e810000\n");
        return false;
    }
    const uint32_t ptPre   = rd32(gVdec.mdpIommu.va, 0x000u);
    const uint32_t miscPre = rd32(gVdec.mdpIommu.va, 0x048u);
    const uint32_t ctrlPre = rd32(gVdec.mdpIommu.va, 0x110u);
    const uint32_t ivrpPre = rd32(gVdec.mdpIommu.va, 0x114u);
    const uint32_t st0Pre  = rd32(gVdec.mdpIommu.va, 0x130u);
    const uint32_t st1Pre  = rd32(gVdec.mdpIommu.va, 0x134u);
    uint32_t dispPt = 0xDEADu;
    MappedMmio dispMm = {};
    if (mapMmio(0x1E802000ULL, 0x1000ULL, &dispMm)) {
        dispPt = rd32(dispMm.va, 0x000u);
        unmapMmio(&dispMm);
    }
    IOLog("Tb375fcVdec: mdp-iommu pre: pt=0x%08x disp_pt=0x%08x misc=0x%08x ctrl=0x%08x ivrp=0x%08x st=0x%x/0x%x\n",
          ptPre, dispPt, miscPre, ctrlPre, ivrpPre, st0Pre, st1Pre);

    if (gVdec.bootArgMode == 3u) {
        IOLog("Tb375fcVdec: vdec=3 -> skipping mdp-iommu PT_BASE write\n");
        return false;
    }

    /* Allocate 64 KiB-aligned 34-bit IOVA ARM_V7S L1 page table (<4 GiB) + 4 KiB TF protect page. */
    gVdec.pgdDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kM4uV7sL1Bytes,
        0x00000000FFFF0000ULL);
    gVdec.protDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        4096u,
        0x00000000FFFFF000ULL);
    if (!gVdec.pgdDesc || gVdec.pgdDesc->prepare() != kIOReturnSuccess ||
        !gVdec.protDesc || gVdec.protDesc->prepare() != kIOReturnSuccess) {
        IOLog("Tb375fcVdec: mdp-iommu pgd/prot alloc failed\n");
        return false;
    }
    IOByteCount pgdSeg = 0, protSeg = 0;
    gVdec.pgdVa  = reinterpret_cast<uint32_t *>(gVdec.pgdDesc->getBytesNoCopy());
    gVdec.pgdPa  = static_cast<uint64_t>(gVdec.pgdDesc->getPhysicalSegment(0, &pgdSeg));
    gVdec.protPa = static_cast<uint64_t>(gVdec.protDesc->getPhysicalSegment(0, &protSeg));
    memset(gVdec.pgdVa, 0, kM4uV7sL1Bytes);
    memset(gVdec.protDesc->getBytesNoCopy(), 0, 4096u);
    cacheFlushRange(gVdec.protDesc->getBytesNoCopy(), 4096u);

    /* 1:1 identity map normal DRAM below 4 GiB (0x40000000..0xFFFFF000) */
    for (uint32_t mb = 0x400u; mb < 0x1000u; ++mb) {
        gVdec.pgdVa[mb] = makeMtkV7sSectionPte(static_cast<uint64_t>(mb) << 20);
    }
    /* Map VCP LK2 firmware reserved DRAM: IOVA 0x1_06C0_0000..0x1_073F_FFFF -> PA 0xBEB0_0000 (6M FW + 2M dump). */
    const uint32_t fwIdx = static_cast<uint32_t>(kVcpFwIovaBase >> 20);
    for (uint32_t i = 0u; i < kVcpFwMapMb + 2u; ++i) {
        gVdec.pgdVa[fwIdx + i] = makeMtkV7sSectionPte(kVcpFwPhysBase + (static_cast<uint64_t>(i) << 20));
    }
    /* Map AP<->VCP shared arena at dom5 NORMAL (0x1_4000_0000) AND dom4 PROTECTED alias (0x1_1000_0000). */
    const uint64_t arenaBase1M = gVdec.arenaPa & ~0xFFFFFULL;
    const uint32_t shMb = ((gVdec.arenaPa & 0xFFFFFULL) != 0ULL) ? 5u : 4u;
    const uint32_t sh14Idx = static_cast<uint32_t>(kVcpSharedIovaBase >> 20);
    const uint32_t sh11Idx = static_cast<uint32_t>(kVcpSharedIovaProt >> 20);
    for (uint32_t i = 0u; i < shMb; ++i) {
        const uint32_t pte = makeMtkV7sSectionPte(arenaBase1M + (static_cast<uint64_t>(i) << 20));
        gVdec.pgdVa[sh14Idx + i] = pte;
        gVdec.pgdVa[sh11Idx + i] = pte;
    }
    cacheFlushRange(gVdec.pgdVa, kM4uV7sL1Bytes);

    /* Exact mtk_iommu_hw_init() order (mtk_iommu.c:2088-2142 & 1729):
     * hw regs -> MTK_IOMMU_SEC_INIT(mdp, bk4) -> PT_BASE write! */
    wr32(gVdec.mdpIommu.va, 0x110u, ctrlPre | (1u << 3) | (1u << 1)); /* F_MMU_SYNC_INVLDT_EN | F_MMU_MON_EN */
    wr32(gVdec.mdpIommu.va, 0x050u, 0u);                               /* REG_MMU_DCM_DIS */
    const uint32_t miscNew = miscPre & ~((1u << 1) | (1u << 17) | (1u << 3) | (1u << 19));
    wr32(gVdec.mdpIommu.va, 0x048u, miscNew);                          /* NOT_STD_AXI_MODE | OUT_ORDER_WR_EN */
    wr32(gVdec.mdpIommu.va, 0x114u, static_cast<uint32_t>(gVdec.protPa & 0xFFFFFFFFULL));

    const uint64_t secCmd = (0ULL << 24) | (1ULL << 16) | (4ULL << 8) | 0ULL; /* 0x00010400 */
    SmcResult secRes = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, secCmd, 0ULL, 0ULL, 0ULL);
    if (secRes.a0 == 0xFFFFFFFFFFFFFFFFULL) {
        secRes = mtkSmc(MTK_IOMMU_SECURE_CTRL_32, secCmd, 0ULL, 0ULL, 0ULL);
    }
    IOLog("Tb375fcVdec: SMC MTK_IOMMU_SEC_INIT(mdp,bk4,0x%llx) -> a0=0x%llx a1=0x%llx\n",
          (unsigned long long)secCmd, (unsigned long long)secRes.a0, (unsigned long long)secRes.a1);

    /* Write PT_BASE -> GenieZone EL2 intercepts and pairs our pgdPa as ns_table with shadow prot_table! */
    wr32(gVdec.mdpIommu.va, 0x000u, static_cast<uint32_t>(gVdec.pgdPa & 0xFFFFFFFFULL));
    __asm__ volatile("dsb sy" ::: "memory");

    /* Also init disp-iommu@1e802000 (shares MM_TABLE=0; serves VDEC LAT larb5@1600d000).
     * Never touches GOP display larb0/1 NONSEC_CON (keeps live display in physical bypass). */
    if (mapMmio(MT6897_DISP_IOMMU_PHYS, 0x1000ULL, &gVdec.dispIommu)) {
        const uint32_t dCtrl = rd32(gVdec.dispIommu.va, 0x110u);
        const uint32_t dMisc = rd32(gVdec.dispIommu.va, 0x048u);
        wr32(gVdec.dispIommu.va, 0x110u, dCtrl | (1u << 3) | (1u << 1));
        wr32(gVdec.dispIommu.va, 0x050u, 0u);
        wr32(gVdec.dispIommu.va, 0x048u, dMisc & ~((1u << 1) | (1u << 17) | (1u << 3) | (1u << 19)));
        wr32(gVdec.dispIommu.va, 0x114u, static_cast<uint32_t>(gVdec.protPa & 0xFFFFFFFFULL));
        const SmcResult dSec = mtkSmc(MTK_IOMMU_SECURE_CTRL_64, 0x00000400ULL /* disp,bk4,INIT */, 0ULL, 0ULL, 0ULL);
        wr32(gVdec.dispIommu.va, 0x000u, static_cast<uint32_t>(gVdec.pgdPa & 0xFFFFFFFFULL));
        wr32(gVdec.dispIommu.va, 0x120u, rd32(gVdec.dispIommu.va, 0x120u) | (1u << 12));
        wr32(gVdec.dispIommu.va, 0x02Cu, 0x3u);
        wr32(gVdec.dispIommu.va, 0x020u, 0x2u);
        __asm__ volatile("dsb sy" ::: "memory");
        for (int i = 0; i < 200 && rd32(gVdec.dispIommu.va, 0x12Cu) == 0u; ++i) IODelay(10);
        wr32(gVdec.dispIommu.va, 0x12Cu, 0u);
        IOLog("Tb375fcVdec: disp-iommu READY sec=0x%llx pt=0x%08x\n",
              (unsigned long long)dSec.a0, rd32(gVdec.dispIommu.va, 0x000u));
    }

    /* Clear latched faults and run HYP_PMM_HYPMMU_TYPE2_INV + range TLB sync on shared arena & 1:1 range! */
    wr32(gVdec.mdpIommu.va, 0x120u, rd32(gVdec.mdpIommu.va, 0x120u) | (1u << 12));
    const uint64_t shBytes = static_cast<uint64_t>(shMb) << 20;
    const uint64_t inv14 = mdpIommuSyncRange(kVcpSharedIovaBase, shBytes);
    const uint64_t inv11 = mdpIommuSyncRange(kVcpSharedIovaProt, shBytes);
    const uint64_t invLo = mdpIommuSyncRange(arenaBase1M, shBytes);

    auto iovaChk = [](uint64_t va) -> uint64_t {
        return mtkSmc(MTK_HYP_PMM_IOVA_TO_PHYS, va & 0xFFFFFFFFULL, va >> 32, 0ULL, 0ULL).a0;
    };
    const uint64_t fwChk   = iovaChk(kVcpFwIovaBase);
    uint64_t sh14Chk       = iovaChk(kVcpSharedIovaBase);
    uint64_t sh11Chk       = iovaChk(kVcpSharedIovaProt);
    const uint64_t lowChk  = iovaChk(arenaBase1M);
    IOLog("Tb375fcVdec: mdp-iommu sync pt=0x%08x pgdPa=0x%llx inv(14/11/lo)=0x%llx/0x%llx/0x%llx chk fw=0x%llx sh14=0x%llx sh11=0x%llx lo=0x%llx\n",
          rd32(gVdec.mdpIommu.va, 0x000u), (unsigned long long)gVdec.pgdPa,
          (unsigned long long)inv14, (unsigned long long)inv11, (unsigned long long)invLo,
          (unsigned long long)fwChk, (unsigned long long)sh14Chk,
          (unsigned long long)sh11Chk, (unsigned long long)lowChk);

    /* If EL2 shadow didn't pick up sh14/sh11 yet, probe minimal diagnostic variants in the same boot. */
    if (sh14Chk == 0ULL && sh11Chk == 0ULL) {
        const SmcResult shr = mtkSmc(MTK_HYP_PMM_SHARE_IOVA,
                                     kVcpSharedIovaProt & 0xFFFFFFFFULL,
                                     kVcpSharedIovaProt >> 32,
                                     shBytes, 0ULL);
        sh11Chk = iovaChk(kVcpSharedIovaProt);
        /* Also test minimal section PTE (NS|type=2 only) and AF=1<<10 on 0x142000000 / 0x143000000 */
        const uint32_t t2 = static_cast<uint32_t>(0x142000000ULL >> 20);
        const uint32_t t3 = static_cast<uint32_t>(0x143000000ULL >> 20);
        gVdec.pgdVa[t2] = static_cast<uint32_t>(arenaBase1M & 0xFFF00000ULL) | (1u << 19) | 0x2u;
        gVdec.pgdVa[t3] = static_cast<uint32_t>(arenaBase1M & 0xFFF00000ULL) | (1u << 19) | (1u << 17) | (1u << 16) | (1u << 10) | 0x2u;
        cacheFlushRange(&gVdec.pgdVa[t2], 8u);
        (void)mdpIommuSyncRange(0x142000000ULL, 0x200000ULL);
        const uint64_t chkT2 = iovaChk(0x142000000ULL);
        const uint64_t chkT3 = iovaChk(0x143000000ULL);
        const uint64_t chkTab1 = mtkSmc(MTK_HYP_PMM_IOVA_TO_PHYS, 0x40000000ULL, 1ULL, 1ULL, 0ULL).a0;
        IOLog("Tb375fcVdec: hyp-probe share11=0x%llx->chk=0x%llx t2(noSG)=0x%llx t3(AF)=0x%llx tab1=0x%llx\n",
              (unsigned long long)shr.a0, (unsigned long long)sh11Chk,
              (unsigned long long)chkT2, (unsigned long long)chkT3, (unsigned long long)chkTab1);
    }

    /* Full TLB flush as final hygiene */
    wr32(gVdec.mdpIommu.va, 0x02Cu, 0x3u);
    wr32(gVdec.mdpIommu.va, 0x020u, 0x2u);
    __asm__ volatile("dsb sy" ::: "memory");
    for (int i = 0; i < 200; ++i) {
        if (rd32(gVdec.mdpIommu.va, 0x12Cu) != 0u) break;
        IODelay(10);
    }
    wr32(gVdec.mdpIommu.va, 0x12Cu, 0u);

    /* Always prefer dom5 NORMAL (0x1_4000_0000) matching live-fdt.dts vcp/vcp-io-vdec (0x50560)
     * whenever NS_TAB translated it! Fallback to dom4 PROTECTED (0x1_1000_0000) only if NS_TAB failed. */
    uint64_t chosenBase = kVcpSharedIovaBase;
    gVdec.dynBaseIova = kVcpDynIovaStart;
    gVdec.nextDynIova = kVcpDynIovaStart;
    if ((sh14Chk & 0xFFFFFFFFULL) == 0ULL && sh11Chk != 0ULL) {
        chosenBase = kVcpSharedIovaProt;
        gVdec.dynBaseIova = 0x120000000ULL;
        gVdec.nextDynIova = 0x120000000ULL;
    }
    gVdec.arenaIova = chosenBase + (gVdec.arenaPa & 0xFFFFFULL);
    gVdec.iommuActive = true;

    /* Allocate 4 KiB L2 page-table pools (<4 GiB, 1024B-aligned per 1 MiB slot) so VDEC & MML can map
     * arbitrary non-contiguous multi-MB buffers (720p/1080p/4K) at any uptime with zero fragmentation! */
    const uint32_t l2LowBytes  = kVdecLowSgMaxMb  * 1024u; /* 512 KiB -> 512 MiB @ 0x2000_0000 */
    const uint32_t l2HighBytes = kVdecHighSgMaxMb * 1024u; /* 512 KiB -> 512 MiB @ dynBaseIova */
    gVdec.l2LowDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        l2LowBytes, 0x00000000FFFFF000ULL);
    gVdec.l2HighDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        l2HighBytes, 0x00000000FFFFF000ULL);
    if (gVdec.l2LowDesc && gVdec.l2LowDesc->prepare() == kIOReturnSuccess &&
        gVdec.l2HighDesc && gVdec.l2HighDesc->prepare() == kIOReturnSuccess) {
        IOByteCount sLo = 0, sHi = 0;
        gVdec.l2LowVa  = reinterpret_cast<uint32_t *>(gVdec.l2LowDesc->getBytesNoCopy());
        gVdec.l2LowPa  = static_cast<uint64_t>(gVdec.l2LowDesc->getPhysicalSegment(0, &sLo));
        gVdec.l2HighVa = reinterpret_cast<uint32_t *>(gVdec.l2HighDesc->getBytesNoCopy());
        gVdec.l2HighPa = static_cast<uint64_t>(gVdec.l2HighDesc->getPhysicalSegment(0, &sHi));
        if (gVdec.l2LowVa && gVdec.l2HighVa && sLo >= l2LowBytes && sHi >= l2HighBytes) {
            memset(gVdec.l2LowVa,  0, l2LowBytes);
            memset(gVdec.l2HighVa, 0, l2HighBytes);
            cacheFlushRange(gVdec.l2LowVa,  l2LowBytes);
            cacheFlushRange(gVdec.l2HighVa, l2HighBytes);

            /* Self-verify L2 4 KiB page translation via EL2 MTK_HYP_PMM_IOVA_TO_PHYS before enabling! */
            const uint32_t testL1 = static_cast<uint32_t>(kVdecLowSgBase >> 20);
            const uint64_t testPa = gVdec.protPa & ~0xFFFULL;
            gVdec.l2LowVa[0] = makeMtkV7sL2PagePte(testPa);
            gVdec.l2LowVa[1] = makeMtkV7sL2PagePte(0x140000000ULL);
            gVdec.l2LowVa[2] = makeMtkV7sL2PagePte(0x200000000ULL);
            cacheFlushRange(gVdec.l2LowVa, 1024u);

            uint64_t chkLo = 0ULL;
            for (int mode = 0; mode < 2; ++mode) {
                gVdec.l1TableNsBit = (mode == 0) ? (1u << 3) : 0u;
                gVdec.pgdVa[testL1] = makeMtkV7sL1TablePte(gVdec.l2LowPa);
                cacheFlushRange(&gVdec.pgdVa[testL1], 4u);
                (void)mdpIommuSyncRange(kVdecLowSgBase, 0x100000ULL);
                chkLo = iovaChk(kVdecLowSgBase);
                if ((chkLo & 0xFFFFF000ULL) == (testPa & 0xFFFFF000ULL)) {
                    gVdec.l2SgActive = true;
                    break;
                }
            }
            const uint64_t chk32 = iovaChk(kVdecLowSgBase + 0x1000ULL);
            const uint64_t chk33 = iovaChk(kVdecLowSgBase + 0x2000ULL);
            /* Unmap probe slot cleanly */
            gVdec.pgdVa[testL1] = 0u;
            cacheFlushRange(&gVdec.pgdVa[testL1], 4u);
            gVdec.l2LowVa[0] = gVdec.l2LowVa[1] = gVdec.l2LowVa[2] = 0u;
            cacheFlushRange(gVdec.l2LowVa, 64u);
            (void)mdpIommuSyncRange(kVdecLowSgBase, 0x100000ULL);
            IOLog("Tb375fcVdec: mdp-iommu L2-SG active=%d nsBit=0x%x l2Lo=0x%llx l2Hi=0x%llx chk=(0x%llx exp=0x%llx b32=0x%llx b33=0x%llx)\n",
                  gVdec.l2SgActive ? 1 : 0, gVdec.l1TableNsBit,
                  (unsigned long long)gVdec.l2LowPa, (unsigned long long)gVdec.l2HighPa,
                  (unsigned long long)chkLo, (unsigned long long)testPa,
                  (unsigned long long)chk32, (unsigned long long)chk33);
        }
    }

    IOLog("Tb375fcVdec: mdp-iommu READY arenaIova=0x%llx dynStart=0x%llx (sh14=0x%llx sh11=0x%llx)\n",
          (unsigned long long)gVdec.arenaIova, (unsigned long long)gVdec.nextDynIova,
          (unsigned long long)sh14Chk, (unsigned long long)sh11Chk);
    return true;
}

static void vdecSyncLowIova1M(uint64_t pa, uint32_t sizeBytes) {
    if (!gVdec.iommuActive || !gVdec.pgdVa || !gVdec.mdpIommu.va || pa >= 0x100000000ULL) return;
    const uint64_t base1M = pa & ~0xFFFFFULL;
    const uint64_t off1M  = pa & 0xFFFFFULL;
    const uint32_t mbCnt  = static_cast<uint32_t>((off1M + sizeBytes + 0xFFFFFULL) >> 20);
    const uint32_t idx    = static_cast<uint32_t>(base1M >> 20);
    for (uint32_t i = 0u; i < mbCnt; ++i) {
        gVdec.pgdVa[idx + i] = makeMtkV7sSectionPte(base1M + (static_cast<uint64_t>(i) << 20));
    }
    cacheFlushRange(&gVdec.pgdVa[idx], static_cast<size_t>(mbCnt) * sizeof(uint32_t));
    (void)mdpIommuSyncRange(base1M, static_cast<uint64_t>(mbCnt) << 20);
}

static inline bool dynBitGet(uint32_t idx) {
    return (gVdec.dynBitmap[idx >> 5] & (1u << (idx & 31u))) != 0u;
}
static inline void dynBitSet(uint32_t idx, bool v) {
    if (v) gVdec.dynBitmap[idx >> 5] |= (1u << (idx & 31u));
    else   gVdec.dynBitmap[idx >> 5] &= ~(1u << (idx & 31u));
}

static uint64_t vdecMapIova1M(uint64_t pa, uint32_t sizeBytes, uint32_t *outStartIdx, uint32_t *outMbCnt) {
    if (outStartIdx) *outStartIdx = 0xFFFFFFFFu;
    if (outMbCnt) *outMbCnt = 0u;
    if (!gVdec.iommuActive || !gVdec.pgdVa || !gVdec.mdpIommu.va) return pa;
    const uint64_t base1M = pa & ~0xFFFFFULL;
    const uint64_t off1M  = pa & 0xFFFFFULL;
    const uint32_t mbCnt  = static_cast<uint32_t>((off1M + sizeBytes + 0xFFFFFULL) >> 20);
    if (mbCnt == 0u || mbCnt > kVcpDynMaxMb) return 0ULL;

    /* First-fit contiguous run in 1-MiB bitmap so session open/close never leaks IOVA slots. */
    uint32_t runStart = 0u, runLen = 0u;
    bool found = false;
    for (uint32_t i = 0u; i < kVcpDynMaxMb; ++i) {
        if (!dynBitGet(i)) {
            if (runLen == 0u) runStart = i;
            if (++runLen == mbCnt) { found = true; break; }
        } else {
            runLen = 0u;
        }
    }
    if (!found) return 0ULL;
    for (uint32_t i = 0u; i < mbCnt; ++i) dynBitSet(runStart + i, true);

    const uint64_t iovaBase = gVdec.dynBaseIova + (static_cast<uint64_t>(runStart) << 20);
    const uint32_t idx = static_cast<uint32_t>(iovaBase >> 20);
    for (uint32_t i = 0u; i < mbCnt; ++i) {
        gVdec.pgdVa[idx + i] = makeMtkV7sSectionPte(base1M + (static_cast<uint64_t>(i) << 20));
    }
    cacheFlushRange(&gVdec.pgdVa[idx], static_cast<size_t>(mbCnt) * sizeof(uint32_t));
    (void)mdpIommuSyncRange(iovaBase, static_cast<uint64_t>(mbCnt) << 20);
    if (outStartIdx) *outStartIdx = runStart;
    if (outMbCnt) *outMbCnt = mbCnt;
    return iovaBase + off1M;
}

static void vdecUnmapIova1M(uint32_t startIdx, uint32_t mbCnt) {
    if (startIdx == 0xFFFFFFFFu || mbCnt == 0u || startIdx + mbCnt > kVcpDynMaxMb) return;
    if (gVdec.iommuActive && gVdec.pgdVa && gVdec.mdpIommu.va) {
        const uint64_t iovaBase = gVdec.dynBaseIova + (static_cast<uint64_t>(startIdx) << 20);
        const uint32_t idx = static_cast<uint32_t>(iovaBase >> 20);
        for (uint32_t i = 0u; i < mbCnt; ++i) gVdec.pgdVa[idx + i] = 0u;
        cacheFlushRange(&gVdec.pgdVa[idx], static_cast<size_t>(mbCnt) * sizeof(uint32_t));
        (void)mdpIommuSyncRange(iovaBase, static_cast<uint64_t>(mbCnt) << 20);
    }
    for (uint32_t i = 0u; i < mbCnt; ++i) dynBitSet(startIdx + i, false);
}

static uint64_t vdecMapSgL2(IOBufferMemoryDescriptor *d, uint32_t allocSz, bool isHighDom5,
                            uint32_t *outStartIdx, uint32_t *outMbCnt) {
    if (outStartIdx) *outStartIdx = 0xFFFFFFFFu;
    if (outMbCnt) *outMbCnt = 0u;
    if (!gVdec.l2SgActive || !d || allocSz == 0u) return 0ULL;
    const uint32_t mbCnt = (allocSz + 0xFFFFFu) >> 20;
    const uint32_t maxMb = isHighDom5 ? kVdecHighSgMaxMb : kVdecLowSgMaxMb;
    uint32_t *bm         = isHighDom5 ? gVdec.dynBitmap : gVdec.lowSgBitmap;
    uint32_t *l2PoolVa   = isHighDom5 ? gVdec.l2HighVa  : gVdec.l2LowVa;
    uint64_t  l2PoolPa   = isHighDom5 ? gVdec.l2HighPa  : gVdec.l2LowPa;
    const uint64_t base  = isHighDom5 ? gVdec.dynBaseIova : kVdecLowSgBase;
    if (mbCnt == 0u || mbCnt > maxMb || !l2PoolVa) return 0ULL;

    auto bmGet = [&](uint32_t i) -> bool { return (bm[i >> 5] & (1u << (i & 31u))) != 0u; };
    auto bmSet = [&](uint32_t i, bool v) {
        if (v) bm[i >> 5] |= (1u << (i & 31u));
        else   bm[i >> 5] &= ~(1u << (i & 31u));
    };

    uint32_t runStart = 0u, runLen = 0u;
    bool found = false;
    for (uint32_t i = 0u; i < maxMb; ++i) {
        if (!bmGet(i)) {
            if (runLen == 0u) runStart = i;
            if (++runLen == mbCnt) { found = true; break; }
        } else {
            runLen = 0u;
        }
    }
    if (!found) return 0ULL;

    uint32_t *l2Base = l2PoolVa + static_cast<size_t>(runStart) * 256u;
    const uint32_t totalSlots = mbCnt * 256u;
    memset(l2Base, 0, static_cast<size_t>(totalSlots) * sizeof(uint32_t));

    uint32_t pageIdx = 0u;
    IOByteCount off = 0;
    while (off < allocSz) {
        IOByteCount segLen = 0;
        const uint64_t segPa = static_cast<uint64_t>(d->getPhysicalSegment(off, &segLen));
        if (segPa == 0ULL || segLen == 0u || (segPa & 0xFFFULL) != 0ULL || segPa >= (1ULL << 35)) {
            memset(l2Base, 0, static_cast<size_t>(totalSlots) * sizeof(uint32_t));
            return 0ULL;
        }
        IOByteCount rem = allocSz - off;
        IOByteCount take = (segLen < rem) ? segLen : rem;
        take = (take + 4095u) & ~static_cast<IOByteCount>(4095u);
        for (IOByteCount k = 0; k < take && pageIdx < totalSlots; k += 4096u) {
            l2Base[pageIdx++] = makeMtkV7sL2PagePte(segPa + k);
        }
        off += (segLen < rem) ? segLen : rem;
    }
    cacheFlushRange(l2Base, static_cast<size_t>(totalSlots) * sizeof(uint32_t));

    for (uint32_t i = 0u; i < mbCnt; ++i) bmSet(runStart + i, true);
    const uint64_t iovaBase = base + (static_cast<uint64_t>(runStart) << 20);
    const uint32_t l1Idx = static_cast<uint32_t>(iovaBase >> 20);
    for (uint32_t i = 0u; i < mbCnt; ++i) {
        const uint64_t tblPa = l2PoolPa + (static_cast<uint64_t>(runStart + i) * 1024ULL);
        gVdec.pgdVa[l1Idx + i] = makeMtkV7sL1TablePte(tblPa);
    }
    cacheFlushRange(&gVdec.pgdVa[l1Idx], static_cast<size_t>(mbCnt) * sizeof(uint32_t));
    (void)mdpIommuSyncRange(iovaBase, static_cast<uint64_t>(mbCnt) << 20);
    if (outStartIdx) *outStartIdx = runStart;
    if (outMbCnt) *outMbCnt = mbCnt;
    return iovaBase;
}

static void vdecUnmapSgL2(uint32_t startIdx, uint32_t mbCnt, bool isHighDom5) {
    const uint32_t maxMb = isHighDom5 ? kVdecHighSgMaxMb : kVdecLowSgMaxMb;
    if (startIdx == 0xFFFFFFFFu || mbCnt == 0u || startIdx + mbCnt > maxMb) return;
    uint32_t *bm        = isHighDom5 ? gVdec.dynBitmap : gVdec.lowSgBitmap;
    uint32_t *l2PoolVa  = isHighDom5 ? gVdec.l2HighVa  : gVdec.l2LowVa;
    const uint64_t base = isHighDom5 ? gVdec.dynBaseIova : kVdecLowSgBase;
    if (gVdec.iommuActive && gVdec.pgdVa && gVdec.mdpIommu.va) {
        const uint64_t iovaBase = base + (static_cast<uint64_t>(startIdx) << 20);
        const uint32_t l1Idx = static_cast<uint32_t>(iovaBase >> 20);
        for (uint32_t i = 0u; i < mbCnt; ++i) gVdec.pgdVa[l1Idx + i] = 0u;
        cacheFlushRange(&gVdec.pgdVa[l1Idx], static_cast<size_t>(mbCnt) * sizeof(uint32_t));
        if (l2PoolVa) {
            uint32_t *l2Base = l2PoolVa + static_cast<size_t>(startIdx) * 256u;
            memset(l2Base, 0, static_cast<size_t>(mbCnt) * 1024u);
            cacheFlushRange(l2Base, static_cast<size_t>(mbCnt) * 1024u);
        }
        (void)mdpIommuSyncRange(iovaBase, static_cast<uint64_t>(mbCnt) << 20);
    }
    for (uint32_t i = 0u; i < mbCnt; ++i) bm[(startIdx + i) >> 5] &= ~(1u << ((startIdx + i) & 31u));
}

static bool vdecAllocDmaBuf(uint32_t sizeBytes, uint32_t memType, bool mapHighVcp, VdecDmaBuf *out, uint32_t ownerCtxId = 0u) {
    if (!out || sizeBytes == 0u) return false;
    memset(out, 0, sizeof(*out));
    out->dynStartIdx = 0xFFFFFFFFu;
    const uint32_t allocSz = (sizeBytes + 4095u) & ~4095u;

    /* Reuse cached large UBE buffer (type=2, ~14 MiB) across sessions to save zero/flush/map work. */
    if (memType == 2u && !mapHighVcp && gVdec.ubeCache.used && !gVdec.ubeCacheBusy && gVdec.ubeCache.size >= allocSz) {
        gVdec.ubeCacheBusy = true;
        *out = gVdec.ubeCache;
        out->ownerCtxId = ownerCtxId;
        out->fromUbeCache = true;
        return true;
    }

    IOBufferMemoryDescriptor *d = nullptr;
    bool useL2Sg = false;
    if (gVdec.l2SgActive) {
        /* Non-contiguous allocation: ZERO fragmentation at any uptime, even for 14 MiB / 4K DPB! */
        d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut),
            allocSz,
            0x00000000FFFFF000ULL);
        if (!d) {
            /* Fall back to full 8/12 GiB RAM (35-bit MTK EXT PA[34:32] in L2 PTEs). */
            d = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task,
                static_cast<IOOptionBits>(kIODirectionInOut),
                allocSz,
                4096u);
        }
        useL2Sg = (d != nullptr);
    }
    if (!d) {
        d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            allocSz,
            0x00000000FFFFF000ULL);
        useL2Sg = false;
    }
    if (!d || d->prepare() != kIOReturnSuccess) {
        if (d) d->release();
        return false;
    }
    IOByteCount seg = 0;
    uint8_t *va = static_cast<uint8_t *>(d->getBytesNoCopy());
    uint64_t pa = static_cast<uint64_t>(d->getPhysicalSegment(0, &seg));
    if (!va || pa == 0ULL || (!useL2Sg && seg < allocSz)) {
        d->complete();
        d->release();
        return false;
    }
    memset(va, 0, allocSz);
    cacheFlushRange(va, allocSz);
    uint64_t iova = 0ULL;
    uint32_t dStart = 0xFFFFFFFFu, dCnt = 0u;
    if (useL2Sg) {
        iova = vdecMapSgL2(d, allocSz, mapHighVcp, &dStart, &dCnt);
    } else if (mapHighVcp) {
        iova = vdecMapIova1M(pa, allocSz, &dStart, &dCnt);
    } else {
        iova = pa;
        vdecSyncLowIova1M(pa, allocSz);
    }
    if (iova == 0ULL) {
        d->complete();
        d->release();
        return false;
    }
    out->used         = true;
    out->memType      = memType;
    out->ownerCtxId   = ownerCtxId;
    out->size         = allocSz;
    out->dynStartIdx  = dStart;
    out->dynMbCnt     = dCnt;
    out->isHighDyn    = mapHighVcp;
    out->isL2Sg       = useL2Sg;
    out->fromUbeCache = false;
    out->desc         = d;
    out->va           = va;
    out->pa           = pa;
    out->iova         = iova;

    if (memType == 2u && !mapHighVcp && !gVdec.ubeCache.used && allocSz >= 4u * 1024u * 1024u) {
        gVdec.ubeCache = *out;
        gVdec.ubeCache.fromUbeCache = false;
        gVdec.ubeCacheBusy = true;
        out->fromUbeCache = true;
    }
    return true;
}

static void vdecFreeDmaBuf(VdecDmaBuf *b) {
    if (!b || !b->used) return;
    if (b->fromUbeCache) {
        gVdec.ubeCacheBusy = false;
        memset(b, 0, sizeof(*b));
        b->dynStartIdx = 0xFFFFFFFFu;
        return;
    }
    if (b->dynStartIdx != 0xFFFFFFFFu) {
        if (b->isL2Sg) {
            vdecUnmapSgL2(b->dynStartIdx, b->dynMbCnt, b->isHighDyn);
        } else {
            vdecUnmapIova1M(b->dynStartIdx, b->dynMbCnt);
        }
    }
    if (b->desc) {
        b->desc->complete();
        b->desc->release();
    }
    memset(b, 0, sizeof(*b));
    b->dynStartIdx = 0xFFFFFFFFu;
}

static bool vdecEnsureHwPower(bool needLat, bool needCore) {
    if ((!needLat || gVdec.vde0On) && (!needCore || gVdec.vde1On)) {
        return true;
    }
    MappedMmio hwv = {}, topck = {};
    if (!mapMmio(MT6897_HWV_PHYS, 0x2000ULL, &hwv) ||
        !mapMmio(MT6897_TOPCKGEN_PHYS, 0x1000ULL, &topck)) {
        unmapMmio(&hwv); unmapMmio(&topck);
        return false;
    }
    /* Ungate CLK_TOP_VDEC_SEL (CLK_CFG_13 @ 0xE0, bit 7 = PDN, upd = CLK_CFG_UPDATE1 0x08 bit 21). */
    const uint32_t vckPre = rd32(topck.va, 0x00E0u);
    if ((vckPre & (1u << 7)) != 0u) {
        wr32(topck.va, 0x00E8u, (1u << 7));
        wr32(topck.va, 0x0008u, (1u << 21));
        IODelay(50);
    }
    const uint32_t vckPost = rd32(topck.va, 0x00E0u);

    /* Vote HWV PD[12] vde0 (bit 1) FIRST, then child PD[13] vde1 (bit 2) per mtk-scpsys-mt6897.c:740. */
    const uint32_t enPre = rd32(hwv.va, HWV_CG_EN_OFF);
    auto voteBit = [&](uint32_t bitMask) {
        wr32(hwv.va, HWV_CG_SET_OFF, bitMask);
        for (int i = 0; i < 400; ++i) {
            const uint32_t dn = rd32(hwv.va, HWV_CG_DONE_OFF);
            const uint32_t en = rd32(hwv.va, HWV_CG_EN_OFF);
            const uint32_t ss = rd32(hwv.va, 0x146Cu);
            if (((dn & bitMask) == bitMask) && ((en & bitMask) == bitMask) && ((ss & bitMask) == 0u)) {
                break;
            }
            IODelay(100);
        }
    };
    uint32_t mask = 0u;
    if ((needLat || needCore) && !gVdec.vde0On) { mask |= (1u << 1); voteBit(1u << 1); }
    if (needCore && !gVdec.vde1On)              { mask |= (1u << 2); voteBit(1u << 2); }
    const uint32_t enPost = rd32(hwv.va, HWV_CG_EN_OFF);
    const uint32_t dnPost = rd32(hwv.va, HWV_CG_DONE_OFF);
    const uint32_t ssPost = rd32(hwv.va, 0x146Cu);
    IOLog("Tb375fcVdec: hw-pwr vdec_sel=0x%x->0x%x hwv_mask=0x%x en=0x%x->0x%x done=0x%x ssta=0x%x\n",
          vckPre, vckPost, mask, enPre, enPost, dnPost, ssPost);
    unmapMmio(&hwv); unmapMmio(&topck);

    if ((needLat || needCore) && !gVdec.vde0On) {
        if ((enPost & (1u << 1)) == 0u) {
            IOLog("Tb375fcVdec: WARN vde0 HWV enable bit not set (skipping vdecsys_soc MMIO)\n");
            return false;
        }
        if (!gVdec.vdecSocGcon.va) mapMmio(MT6897_VDEC_SOC_GCON_PHYS, 0x1000ULL, &gVdec.vdecSocGcon);
        if (!gVdec.vdecLatMisc.va) mapMmio(MT6897_VDEC_LAT_MISC_PHYS, 0x1000ULL, &gVdec.vdecLatMisc);
        if (!gVdec.vdecBase.va)    mapMmio(MT6897_VDEC_BASE_PHYS, 0x1000ULL, &gVdec.vdecBase);
        if (!gVdec.larb5.va)       mapMmio(MT6897_VDEC_LARB5_PHYS, 0x1000ULL, &gVdec.larb5);
        if (gVdec.vdecSocGcon.va) {
            wr32(gVdec.vdecSocGcon.va, 0x000u, 0x111u);
            wr32(gVdec.vdecSocGcon.va, 0x200u, 0x111u);
        }
        uint32_t l5PreMask = 0u, l5PostMask = 0u;
        uint32_t l5Pre[12] = {}, l5Post[9] = {};
        if (gVdec.larb5.va) {
            for (uint32_t p = 0u; p < 12u; ++p) {
                l5Pre[p] = rd32(gVdec.larb5.va, 0x380u + p * 4u);
            }
            for (uint32_t p = 0u; p < 9u; ++p) {
                if (l5Pre[p] & 1u) l5PreMask |= (1u << p);
                wr32(gVdec.larb5.va, 0x380u + p * 4u, l5Pre[p] | 1u);
            }
            __asm__ volatile("dsb sy" ::: "memory");
            for (uint32_t p = 0u; p < 9u; ++p) {
                l5Post[p] = rd32(gVdec.larb5.va, 0x380u + p * 4u);
                if (l5Post[p] & 1u) l5PostMask |= (1u << p);
            }
        }
        IOLog("Tb375fcVdec: vde0 ON soc_cg=0x%x/0x%x larb5_mmu=0x%x->0x%x pre=[%x %x %x %x %x %x %x %x %x | %x %x %x] post78=%x/%x\n",
              gVdec.vdecSocGcon.va ? rd32(gVdec.vdecSocGcon.va, 0x000u) : 0u,
              gVdec.vdecSocGcon.va ? rd32(gVdec.vdecSocGcon.va, 0x200u) : 0u,
              l5PreMask, l5PostMask,
              l5Pre[0], l5Pre[1], l5Pre[2], l5Pre[3], l5Pre[4], l5Pre[5], l5Pre[6], l5Pre[7], l5Pre[8],
              l5Pre[9], l5Pre[10], l5Pre[11], l5Post[7], l5Post[8]);
        gVdec.vde0On = true;
    }
    if (needCore && !gVdec.vde1On) {
        if ((enPost & (1u << 2)) == 0u) {
            IOLog("Tb375fcVdec: WARN vde1 HWV enable bit not set (skipping vdecsys MMIO)\n");
            return false;
        }
        if (!gVdec.vdecSys.va)  mapMmio(MT6897_VDEC_SYS_PHYS, 0x1000ULL, &gVdec.vdecSys);
        if (!gVdec.vdecMisc.va) mapMmio(MT6897_VDEC_MISC_PHYS, 0x4000ULL, &gVdec.vdecMisc);
        if (!gVdec.larb4.va)    mapMmio(MT6897_VDEC_LARB4_PHYS, 0x1000ULL, &gVdec.larb4);
        if (gVdec.vdecSys.va) {
            wr32(gVdec.vdecSys.va, 0x000u, 0x111u);
            wr32(gVdec.vdecSys.va, 0x200u, 0x111u);
        }
        uint32_t l4PreMask = 0u, l4PostMask = 0u;
        uint32_t l4Pre[14] = {}, l4Post[11] = {};
        if (gVdec.larb4.va) {
            for (uint32_t p = 0u; p < 14u; ++p) {
                l4Pre[p] = rd32(gVdec.larb4.va, 0x380u + p * 4u);
            }
            for (uint32_t p = 0u; p < 11u; ++p) {
                if (l4Pre[p] & 1u) l4PreMask |= (1u << p);
                wr32(gVdec.larb4.va, 0x380u + p * 4u, l4Pre[p] | 1u);
            }
            __asm__ volatile("dsb sy" ::: "memory");
            for (uint32_t p = 0u; p < 11u; ++p) {
                l4Post[p] = rd32(gVdec.larb4.va, 0x380u + p * 4u);
                if (l4Post[p] & 1u) l4PostMask |= (1u << p);
            }
        }
        IOLog("Tb375fcVdec: vde1 ON sys_cg=0x%x/0x%x larb4_mmu=0x%x->0x%x pre=[%x %x %x %x %x %x %x %x %x %x %x | %x %x %x]\n",
              gVdec.vdecSys.va ? rd32(gVdec.vdecSys.va, 0x000u) : 0u,
              gVdec.vdecSys.va ? rd32(gVdec.vdecSys.va, 0x200u) : 0u,
              l4PreMask, l4PostMask,
              l4Pre[0], l4Pre[1], l4Pre[2], l4Pre[3], l4Pre[4], l4Pre[5],
              l4Pre[6], l4Pre[7], l4Pre[8], l4Pre[9], l4Pre[10],
              l4Pre[11], l4Pre[12], l4Pre[13]);
        gVdec.vde1On = true;
    }
    return true;
}

static bool vdecPollIrq(int32_t coreId, uint32_t timeoutMs) {
    /* coreId: 0 = CORE (0x160250A4), 1 = LAT (0x160100A4) */
    const uintptr_t miscVa = (coreId == 1) ? gVdec.vdecLatMisc.va : gVdec.vdecMisc.va;
    if (!miscVa) return false;
    const uint64_t deadline = uptimeMs() + timeoutMs;
    while (uptimeMs() < deadline) {
        const uint32_t st = rd32(miscVa, MTK_VDEC_IRQ_CFG_REG);
        if ((st & MTK_VDEC_IRQ_DEC_SUCCESS) == MTK_VDEC_IRQ_DEC_SUCCESS) {
            wr32(miscVa, MTK_VDEC_IRQ_CFG_REG, st | MTK_VDEC_IRQ_CFG_VAL);
            wr32(miscVa, MTK_VDEC_IRQ_CFG_REG, (st | MTK_VDEC_IRQ_CFG_VAL) & ~MTK_VDEC_IRQ_CLR_VAL);
            return true;
        }
        IODelay(100);
    }
    IOLog("Tb375fcVdec: WAITISR timeout core=%d st=0x%08x\n", coreId, rd32(miscVa, MTK_VDEC_IRQ_CFG_REG));
    return false;
}

/* =========================================================================
 * M2/M3a Hardware HyFBC -> Linear NV12 Converter via MT6897 MML (MDP1)
 * Path: MML_RDMA0 (0x1F803000, larb3 p0) -> MML_WROT0 (0x1F80F000, larb3 p2)
 * Zero CPU detile overhead; uses mdp-iommu@1E810000 1:1 MM_TABLE=0 (<4 GiB).
 * ========================================================================= */
static constexpr uint64_t kMt6897MmlSysPhys   = 0x1F800000ULL;
static constexpr uint64_t kMt6897MmlMutexPhys = 0x1F801000ULL;
static constexpr uint64_t kMt6897Larb3Phys    = 0x1F802000ULL;
static constexpr uint64_t kMt6897MmlRdma0Phys = 0x1F803000ULL;
static constexpr uint64_t kMt6897MmlWrot0Phys = 0x1F80F000ULL;
static constexpr uint32_t kSpmMdp1Off         = 0x0E98u; /* MT6897_POWER_DOMAIN_MDP1_SHUTDOWN */
static constexpr uint32_t kFourccNv12         = 0x3231564Eu; /* 'NV12' */
static constexpr uint32_t kFourccN12h         = 0x4832314Eu; /* 'N12H' */
static constexpr uint32_t kFourccP01h         = 0x48313050u; /* 'P01H' */

static uint64_t uptimeUs(void) {
    uint64_t abst = 0ULL, ns = 0ULL;
    clock_get_uptime(&abst);
    absolutetime_to_nanoseconds(abst, &ns);
    return ns / 1000ULL;
}

static bool mmlEnsurePower(void) {
    if (gVdec.mmlOn) return true;

    MappedMmio spm = {}, ifrbus = {}, topck = {};
    if (!mapMmio(MT6897_SPM_PHYS, 0x1000ULL, &spm) ||
        !mapMmio(MT6897_IFRBUS_AO_PHYS, 0x1000ULL, &ifrbus) ||
        !mapMmio(MT6897_TOPCKGEN_PHYS, 0x1000ULL, &topck)) {
        IOLog("Tb375fcVdec: MML power MMIO map failed\n");
        unmapMmio(&spm); unmapMmio(&ifrbus); unmapMmio(&topck);
        return false;
    }

    /* 1. Ungate mdp0_sel (bit 7 PDN) & mdp1_sel (bit 15 PDN) in TOPCKGEN CLK_CFG_2 (0x0030) */
    const uint32_t clkPre = rd32(topck.va, 0x0030u);
    if ((clkPre & ((1u << 7) | (1u << 15))) != 0u) {
        wr32(topck.va, 0x0038u, (1u << 7) | (1u << 15));
        wr32(topck.va, 0x0004u, (1u << 8) | (1u << 9)); /* TOP_MUX_MDP0/1_SHIFT */
        IODelay(50);
    }
    const uint32_t clkPost = rd32(topck.va, 0x0030u);

    /* 2. Power on PD[25] mdp1_shutdown (SPM 0x1C001E98, MTK_SCPD_SRAM_ISO) */
    upd32(spm.va, SPM_POWERON_CFG_EN_OFF, 0xFFFF0001u, 0x0B160001u);
    const uint32_t spmPre = rd32(spm.va, kSpmMdp1Off);
    constexpr uint32_t kPwrRstB     = (1u << 0);
    constexpr uint32_t kPwrIso      = (1u << 1);
    constexpr uint32_t kPwrOn       = (1u << 2);
    constexpr uint32_t kPwrOn2nd    = (1u << 3);
    constexpr uint32_t kPwrClkDis   = (1u << 4);
    constexpr uint32_t kSramCkIso   = (1u << 5);
    constexpr uint32_t kSramIsoIntB = (1u << 6);
    constexpr uint32_t kSramPdn     = (1u << 8);
    constexpr uint32_t kSramPdnAck  = (1u << 12);
    constexpr uint32_t kPwrAck      = (1u << 30);
    constexpr uint32_t kPwrAck2nd   = (1u << 31);

    const bool alreadyOn =
        ((spmPre & (kPwrOn | kPwrOn2nd | kPwrAck | kPwrAck2nd | kPwrRstB)) ==
         (kPwrOn | kPwrOn2nd | kPwrAck | kPwrAck2nd | kPwrRstB)) &&
        ((spmPre & (kPwrIso | kPwrClkDis | kSramPdn | kSramPdnAck)) == 0u);

    bool spmOk = alreadyOn;
    if (!alreadyOn) {
        upd32(spm.va, kSpmMdp1Off, kPwrOn, kPwrOn);
        bool ack1 = false;
        for (int i = 0; i < 150; ++i) {
            if (rd32(spm.va, kSpmMdp1Off) & kPwrAck) { ack1 = true; break; }
            IODelay(100);
        }
        upd32(spm.va, kSpmMdp1Off, kPwrOn2nd, kPwrOn2nd);
        bool ack2 = false;
        for (int i = 0; i < 150; ++i) {
            if (rd32(spm.va, kSpmMdp1Off) & kPwrAck2nd) { ack2 = true; break; }
            IODelay(100);
        }
        if (ack1 && ack2) {
            upd32(spm.va, kSpmMdp1Off, kPwrClkDis, 0u);
            IODelay(5);
            upd32(spm.va, kSpmMdp1Off, kPwrIso, 0u);
            upd32(spm.va, kSpmMdp1Off, kPwrRstB, kPwrRstB);
            IODelay(50);
            upd32(spm.va, kSpmMdp1Off, kSramPdn, 0u);
            bool sramOk = false;
            for (int i = 0; i < 150; ++i) {
                if ((rd32(spm.va, kSpmMdp1Off) & kSramPdnAck) == 0u) { sramOk = true; break; }
                IODelay(50);
            }
            IODelay(1);
            upd32(spm.va, kSpmMdp1Off, kSramIsoIntB, kSramIsoIntB);
            IODelay(1);
            upd32(spm.va, kSpmMdp1Off, kSramCkIso, 0u);
            IODelay(50);
            spmOk = sramOk;
        }
    }
    const uint32_t spmPost = rd32(spm.va, kSpmMdp1Off);

    /* 3. Release MDP1 bus-protect in reverse order (mtk-scpsys-mt6897.c:656-663) */
    if (spmOk) {
        wr32(ifrbus.va, 0x208u, (1u << 23));
        for (int i = 0; i < 100 && (rd32(ifrbus.va, 0x20Cu) & (1u << 23)); ++i) IODelay(50);
        wr32(ifrbus.va, 0x1E8u, (1u << 29));
        for (int i = 0; i < 100 && (rd32(ifrbus.va, 0x1ECu) & (1u << 29)); ++i) IODelay(50);
        wr32(ifrbus.va, 0x208u, (1u << 22));
        for (int i = 0; i < 100 && (rd32(ifrbus.va, 0x20Cu) & (1u << 22)); ++i) IODelay(50);
        wr32(ifrbus.va, 0x1E8u, (1u << 28));
        for (int i = 0; i < 100 && (rd32(ifrbus.va, 0x1ECu) & (1u << 28)); ++i) IODelay(50);
    }
    const uint32_t rdy0 = rd32(ifrbus.va, 0x1ECu);
    const uint32_t rdy1 = rd32(ifrbus.va, 0x20Cu);
    unmapMmio(&spm); unmapMmio(&ifrbus); unmapMmio(&topck);

    if (!spmOk) {
        IOLog("Tb375fcVdec: MML mdp1_shutdown power ON failed clk=0x%x->0x%x spm=0x%x->0x%x\n",
              clkPre, clkPost, spmPre, spmPost);
        return false;
    }

    if (!mapMmio(kMt6897MmlSysPhys,   0x1000ULL, &gVdec.mmlSys) ||
        !mapMmio(kMt6897MmlMutexPhys, 0x1000ULL, &gVdec.mmlMutex) ||
        !mapMmio(kMt6897Larb3Phys,    0x1000ULL, &gVdec.larb3) ||
        !mapMmio(kMt6897MmlRdma0Phys, 0x1000ULL, &gVdec.mmlRdma0) ||
        !mapMmio(kMt6897MmlWrot0Phys, 0x1000ULL, &gVdec.mmlWrot0)) {
        IOLog("Tb375fcVdec: MML block MMIO map failed\n");
        return false;
    }

    /* 4. Ungate MMLSYS CG0: mutex0(0), apb_bus(1), smi0(2), rdma0(3), wrot0(10), mdpsys_config(14) */
    const uint32_t cgPre = rd32(gVdec.mmlSys.va, 0x100u);
    const uint32_t cgMask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 10) | (1u << 14);
    wr32(gVdec.mmlSys.va, 0x108u, cgMask);
    IODelay(20);
    const uint32_t cgPost = rd32(gVdec.mmlSys.va, 0x100u);

    /* 5. Configure smi-larb3@1f802000 port 0 (RDMA0) & port 2 (WROT0) for mdp-iommu DRAM (bank 0) */
    const uint32_t l3p0Pre = rd32(gVdec.larb3.va, 0x380u);
    const uint32_t l3p2Pre = rd32(gVdec.larb3.va, 0x388u);
    upd32(gVdec.larb3.va, 0x380u, 0x000F0009u, 0x00000009u); /* F_MMU_EN=1, bw_thrt=1, EMI(not SRAM) */
    upd32(gVdec.larb3.va, 0x388u, 0x000F0009u, 0x00000009u);
    __asm__ volatile("dsb sy" ::: "memory");

    IOLog("Tb375fcVdec: MML ON clk=0x%x->0x%x spm=0x%x->0x%x(wasOn=%d) rdy=0x%x/0x%x cg0=0x%x->0x%x l3=(0x%x->0x%x,0x%x->0x%x)\n",
          clkPre, clkPost, spmPre, spmPost, alreadyOn ? 1 : 0, rdy0, rdy1, cgPre, cgPost,
          l3p0Pre, rd32(gVdec.larb3.va, 0x380u), l3p2Pre, rd32(gVdec.larb3.va, 0x388u));
    gVdec.mmlOn = true;
    return true;
}

static uint32_t mmlCalcWrotLineNum(uint32_t tarXSize) {
    /* Exact wrot_calc_setting() for MML_FMT_NV12 (hw_fmt=12, tile_width=512, max_line_cnt=64) */
    constexpr uint32_t kTileW   = 512u;
    constexpr uint32_t kMaxLine = 64u;
    constexpr uint32_t kFifoMax = kTileW * kMaxLine;
    constexpr uint32_t kYBufSz  = kTileW * 64u;
    constexpr uint32_t kUvBufSz = (kTileW / 2u) * 32u;
    if (tarXSize == 0u) return 16u;
    auto ceilDiv = [](uint32_t a, uint32_t b) -> uint32_t { return b ? ((a + b - 1u) / b) : a; };
    uint32_t c1 = (kFifoMax / (tarXSize * 2u)) * 2u;
    if (c1 == 0u) c1 = 2u;
    uint32_t c2 = ceilDiv(tarXSize, c1);
    uint32_t tmp = ceilDiv(tarXSize, c2 * 4u) * 4u;
    uint32_t ln = (tmp > tarXSize) ? (ceilDiv(tarXSize, 4u) * 4u) : tmp;
    if (ln > kMaxLine) ln = kMaxLine;
    if (ln < 4u) ln = 4u;
    while (ln > 4u) {
        uint32_t yw = ceilDiv(tarXSize, ln) * ln;
        if (yw * ln > kYBufSz) { ln -= 4u; continue; }
        uint32_t uvw = tarXSize >> 1;
        uint32_t uvl = ln >> 1;
        if (uvl == 0u) break;
        uint32_t uvbw = ceilDiv(uvw, uvl) * uvl;
        if (uvbw * uvl > kUvBufSz) { ln -= 4u; continue; }
        break;
    }
    return ln;
}

static bool mmlConvertHyfbcToNv12(uint64_t srcYPa, uint64_t srcCPa,
                                  uint32_t bufW, uint32_t bufH,
                                  uint32_t picW, uint32_t picH,
                                  uint32_t bitdepth,
                                  uint64_t dstYPa, uint64_t dstCPa,
                                  uint32_t dstStride,
                                  bool verbose) {
    if (!mmlEnsurePower()) return false;
    if (srcYPa == 0ULL || dstYPa == 0ULL || dstCPa == 0ULL || picW < 2u || picH < 2u) return false;

    const bool is10 = (bitdepth == 10u);
    const uint32_t w64 = ((bufW >= picW ? bufW : picW) + 63u) & ~63u;
    const uint32_t h64 = ((bufH >= picH ? bufH : picH) + 63u) & ~63u;
    const uint32_t outW = (picW + 1u) & ~1u;
    const uint32_t outH = (picH + 1u) & ~1u;

    /* Exact calc_hyfbc() from mtk-mml-rdma.c:1195-1220, supporting 2-plane (MM21+lay=8) & 1-plane (N12H) */
    uint64_t yDataSz = static_cast<uint64_t>(w64) * h64;
    if (is10) yDataSz = (yDataSz * 6ULL) >> 2;
    const uint64_t yHdrSz = (static_cast<uint64_t>(w64) * h64 + 63ULL) >> 6;
    const uint64_t cHdrSz = ((static_cast<uint64_t>(w64) * h64 >> 1) + 63ULL) >> 6;
    const uint64_t yDataOff = (yHdrSz + 4095ULL) & ~4095ULL;
    const uint64_t yDataAddr = srcYPa + yDataOff;
    const uint64_t yHdrAddr  = yDataAddr - yHdrSz;
    uint64_t cDataAddr = 0ULL, cHdrAddr = 0ULL;
    if (srcCPa != 0ULL) {
        const uint64_t cDataOff = (cHdrSz + 4095ULL) & ~4095ULL;
        cDataAddr = srcCPa + cDataOff;
        cHdrAddr  = (cDataAddr - cHdrSz) & ~63ULL;
    } else {
        cDataAddr = (yDataAddr + yDataSz + cHdrSz + 4095ULL) & ~4095ULL;
        cHdrAddr  = (cDataAddr - cHdrSz) & ~63ULL;
    }

    const uintptr_t sys   = gVdec.mmlSys.va;
    const uintptr_t mutex = gVdec.mmlMutex.va;
    const uintptr_t rdma  = gVdec.mmlRdma0.va;
    const uintptr_t wrot  = gVdec.mmlWrot0.va;

    auto wrAddr64 = [](uintptr_t b, uint32_t loOff, uint32_t hiOff, uint64_t a) {
        wr32(b, loOff, static_cast<uint32_t>(a & 0xFFFFFFFFULL));
        wr32(b, hiOff, static_cast<uint32_t>(a >> 32));
    };

    /* Disable ultra in decouple mode per mtk-mml-sys.c:268-269 */
    wr32(gVdec.larb3.va, 0x070u, 0xFFFFFFFFu);

    /* Enable DDR flag during HW running per mtk-mml-sys.c:400-404 (SYS_MISC_REG 0x0F0) */
    upd32(sys, 0x0F0u, 0x000FF000u, (0x22u << 12));

    /* Disable inline-rot ready signal; normal DRAM decouple mode */
    wr32(sys, 0x7FCu, 0u);
    wr32(sys, 0x500u, 0u); /* RDMA0_AIDSEL = NS */
    wr32(sys, 0x508u, 0u); /* WROT0_AIDSEL = NS */

    /* ---- RDMA0 per-frame setup (MML_FMT_NV12_HYFBC / P010_HYFBC, hw_fmt=12) ---- */
    upd32(rdma, 0x000u, 1u, 1u);           /* RDMA_EN */
    wr32(rdma,  0x024u, 1u);               /* RDMA_SHADOW_CTRL */
    wr32(rdma,  0x380u, 1u);               /* RDMA_DEBUG_CON (mtk-mml-rdma.c:1432 for compress) */
    wr32(rdma,  0x2A0u, 0u);               /* RDMA_DITHER_CON */
    static const uint32_t kDmabuf[4]   = { 0x240u, 0x254u, 0x268u, 0x280u };
    static const uint32_t kUrgent[4]   = { 0x244u, 0x258u, 0x270u, 0x284u };
    static const uint32_t kUltra[4]    = { 0x248u, 0x260u, 0x274u, 0x288u };
    static const uint32_t kPreultra[4] = { 0x250u, 0x264u, 0x278u, 0x290u };
    for (int i = 0; i < 4; ++i) {
        wr32(rdma, kDmabuf[i],   0x03000000u);
        wr32(rdma, kUrgent[i],   0u);
        wr32(rdma, kUltra[i],    0u);
        wr32(rdma, kPreultra[i], 0u);
    }
    wr32(rdma, 0x028u, (1u << 0) | (0xFu << 4) | (0x3u << 8) | (1u << 16)); /* RDMA_GMCIF_CON */
    wr32(rdma, 0x200u, (15u << 23) | ((is10 ? 1u : 0u) << 16));             /* RDMA_TRANSFORM_0 */
    wr32(rdma, 0x030u,
         (12u << 0) |                  /* hw_fmt = NV12 */
         (3u  << 9) |                  /* filter_mode = 3 */
         (1u  << 17) |                 /* UNIFORM_CONFIG */
         ((is10 ? 1u : 0u) << 18));    /* bit_number */
    wr32(rdma, 0x068u, w64);           /* RDMA_MF_BKGD_SIZE_IN_PXL (mult of 32) */
    wr32(rdma, 0x098u, h64);           /* RDMA_MF_BKGD_H_SIZE_IN_PXL (mult of 16) */
    wr32(rdma, 0xF50u, 0u);            /* RDMA_AFBC_PAYLOAD_OST */
    wr32(rdma, 0x038u,                 /* RDMA_COMP_CON */
         (1u  << 26) |                 /* UFO_DATA_IN_NOT_REV */
         (1u  << 25) |                 /* UFO_DATA_OUT_NOT_REV */
         (1u  << 19) |                 /* SHORT_BURST */
         (12u << 14) |                 /* UFBDC_HG_DISABLE */
         (1u  << 13) |                 /* hyfbc = 1 */
         (1u  << 12) |                 /* ufbdc = 1 */
         (1u  << 11));                 /* payload_ost = 1 */
    wrAddr64(rdma, 0xF20u, 0xF3Cu, yHdrAddr);
    wrAddr64(rdma, 0xF28u, 0xF40u, cHdrAddr);
    wr32(rdma, 0x020u, (1u << 12) | (1u << 5) | (1u << 4)); /* RDMA_CON: lb_2b_mode=1, output_10bit=1, simple_mode=1 (mtk-mml-rdma.c:1384,1642) */
    wrAddr64(rdma, 0xF00u, 0xF30u, yDataAddr);
    wrAddr64(rdma, 0xF08u, 0xF34u, cDataAddr);
    wrAddr64(rdma, 0xF10u, 0xF38u, 0ULL);
    const uint32_t bppStride = is10 ? 18u : 12u; /* MML_FMT_BITS_PER_PIXEL */
    const uint32_t bppOff    = is10 ? 16u : 12u; /* rdma_color_fmt bits_per_pixel_y */
    const uint32_t srcYStride = (bppStride * w64 + 4u) >> 3;
    wr32(rdma, 0x060u, srcYStride);    /* RDMA_MF_BKGD_SIZE_IN_BYTE */
    wr32(rdma, 0x090u, 0u);            /* RDMA_SF_BKGD_SIZE_IN_BYTE */

    /* ---- WROT0 per-frame setup (linear MML_FMT_NV12, hw_fmt=12, rot=0, flip=0) ---- */
    upd32(wrot, 0x07Cu, 0x00000001u, 0x00000001u); /* VIDO_ROT_EN bit 0 first (mtk-mml-wrot.c:1231) */
    wr32(wrot,  0x08Cu, 1u);           /* VIDO_SHADOW_CTRL */
    wrAddr64(wrot, 0xF00u, 0xF34u, dstYPa);
    wrAddr64(wrot, 0xF04u, 0xF38u, dstCPa);
    wrAddr64(wrot, 0xF08u, 0xF3Cu, 0ULL);
    wr32(wrot, 0x050u, 0u);            /* VIDO_IN_LINE_ROT */
    upd32(wrot, 0x000u, 0xF131510Fu,
          (0u  << 30) |                /* uv_ysel = 0 */
          (0u  << 28) |                /* uv_xsel = 0 */
          (1u  << 14) |                /* preultra_en = 1 */
          (1u  << 12) |                /* crop_en = 1 */
          (0u  << 8)  |                /* out_swap = 0 (NV12 UV) */
          (12u << 0));                 /* hw_fmt = 12 (NV12) */
    wr32(wrot,  0x0DCu, 0u);           /* VIDO_SCAN_10BIT */
    wr32(wrot,  0x0E0u, 0u);           /* VIDO_PENDING_ZERO */
    upd32(wrot, 0x048u, 7u, 0u);       /* VIDO_CTRL_2 */
    wr32(wrot,  0x0D8u, 0u);           /* VIDO_PVRIC */
    wr32(wrot,  0x074u, (216u << 12) | 196u); /* VIDO_DMA_PREULTRA */
    wr32(wrot,  0x030u, dstStride);    /* VIDO_STRIDE */
    wr32(wrot,  0x03Cu, dstStride);    /* VIDO_STRIDE_C */
    wr32(wrot,  0x06Cu, dstStride);    /* VIDO_STRIDE_V */
    wr32(wrot,  0x084u, (15u << 4));   /* VIDO_MAT_CTRL: bypass */
    wr32(wrot,  0x054u, 0xFF000000u);  /* VIDO_DITHER */
    upd32(wrot, 0x070u, 0x80000000u, 0x80000000u); /* VIDO_EOL_SEL */
    wr32(wrot,  0x080u, 256u);         /* VIDO_FIFO_TEST */
    upd32(wrot, 0x07Cu, 0x00900000u, (1u << 23) | (1u << 20)); /* turn off WROT dma dcm (mtk-mml-wrot.c:1409) */
    wr32(wrot,  0x058u, 0u);           /* VIDO_DITHER_CON */

    /* ---- Tile loop: 512px horizontal strips (multiple of 32 & fits WROT FIFO) ---- */
    const uint32_t inH = (outH + 15u) & ~15u;
    const uint32_t effInH = (inH <= h64) ? inH : h64;
    const uint32_t tileStepH = gVdec.mmlForceLn16 ? 64u : outH;
    for (uint32_t ys = 0u; ys < outH; ys += tileStepH) {
      const uint32_t th = ((outH - ys) > tileStepH) ? tileStepH : (outH - ys);
      uint32_t inTh = (th + 15u) & ~15u;
      if (ys + inTh > effInH) inTh = effInH - ys;
      for (uint32_t xs = 0u; xs < outW; xs += 512u) {
        const uint32_t tw = ((outW - xs) > 512u) ? 512u : (outW - xs);
        uint32_t inW = (tw + 31u) & ~31u;
        if (xs + inW > w64) inW = w64 - xs;
        const uint64_t srcOff0 = ((static_cast<uint64_t>(xs) * bppOff) >> 3) +
                                 static_cast<uint64_t>(ys) * srcYStride;
        wrAddr64(rdma, 0x118u, 0xF44u, srcOff0);
        wrAddr64(rdma, 0x120u, 0xF48u, 0ULL);
        wrAddr64(rdma, 0x128u, 0xF4Cu, 0ULL);
        wr32(rdma, 0x148u, xs);        /* RDMA_SRC_OFFSET_WP */
        wr32(rdma, 0x150u, ys);        /* RDMA_SRC_OFFSET_HP */
        wr32(rdma, 0x070u, (inTh << 16) | inW);    /* RDMA_MF_SRC_SIZE */
        wr32(rdma, 0x078u, (th   << 16) | tw);     /* RDMA_MF_CLIP_SIZE */
        wr32(rdma, 0x080u, 0u);                    /* RDMA_MF_OFFSET_1 */

        const uint64_t dstOffY = static_cast<uint64_t>(ys) * dstStride + xs;
        const uint64_t dstOffC = static_cast<uint64_t>(ys >> 1) * dstStride + xs;
        wrAddr64(wrot, 0x02Cu, 0xF40u, dstOffY);   /* VIDO_OFST_ADDR */
        wrAddr64(wrot, 0x038u, 0xF44u, dstOffC);   /* VIDO_OFST_ADDR_C */
        wrAddr64(wrot, 0x068u, 0xF48u, 0ULL);      /* VIDO_OFST_ADDR_V */
        wr32(wrot, 0x078u, (th << 16) | tw);       /* VIDO_IN_SIZE */
        wr32(wrot, 0x024u, (th << 16) | tw);       /* VIDO_TAR_SIZE */
        wr32(wrot, 0x020u, 0u);                    /* VIDO_CROP_OFST */
        const uint32_t ln = mmlCalcWrotLineNum(tw);
        wr32(wrot, 0x008u, (tw << 16) | (ln << 8)); /* VIDO_MAIN_BUF_SIZE (filt_v=0) */

        /* MMLSYS direct bypass mux: RDMA0 (0x3) -> WROT0 (0x1f), sof_grp=0 */
        wr32(sys, 0xF90u, 1u);         /* BYP0_MOUT_EN */
        wr32(sys, 0xF98u, 0u);         /* BYP0_SEL_IN */

        /* Arm frame-done indicator (VIDO_INT bit 0 clears 1 -> 0 on completion; enable bit 0 IRQ status) */
        wr32(rdma, 0x018u, 0u);        /* RDMA_INTERRUPT_STATUS */
        wr32(rdma, 0x010u, 0x7u);      /* RDMA_INTERRUPT_ENABLE (frame_done/reg_upd/underrun) */
        wr32(wrot, 0x01Cu, 0x1u);      /* VIDO_INT */
        wr32(wrot, 0x018u, 0x1u);      /* VIDO_INT_EN (GIC SPI 0x336 masked) */

        /* Trigger MUTEX0 (single-shot SW SOF=0) for rdma0(bit0) + wrot0(bit12) + sof_grp0(mod1 bit24) */
        wr32(mutex, 0x030u, (1u << 0) | (1u << 12));
        wr32(mutex, 0x034u, (1u << 24));
        wr32(mutex, 0x02Cu, 0u);
        __asm__ volatile("dsb sy" ::: "memory");
        wr32(mutex, 0x020u, 1u);

        bool done = false;
        const uint64_t tStart = uptimeUs();
        for (int p = 0; p < 10000; ++p) {
            if ((rd32(wrot, 0x01Cu) & 1u) == 0u) {
                done = true;
                break;
            }
            if ((uptimeUs() - tStart) > 30000ULL) break;
            IODelay(5);
        }
        if (!done) {
            const uint32_t vInt = rd32(wrot, 0x01Cu);
            const uint32_t rInt = rd32(rdma, 0x018u);
            const uint32_t rMon26 = rd32(rdma, 0x4D0u); /* horz_cnt[15:0], vert_cnt[31:16] */
            wr32(rdma, 0x380u, 0x18u << 13); const uint32_t u18 = rd32(rdma, 0x4D8u);
            wr32(rdma, 0x380u, 0x27u << 13); const uint32_t u27 = rd32(rdma, 0x4D8u);
            wr32(rdma, 0x380u, 0x2Du << 13); const uint32_t u2d = rd32(rdma, 0x4D8u);
            wr32(rdma, 0x380u, 0x2Eu << 13); const uint32_t u2e = rd32(rdma, 0x4D8u);
            wr32(rdma, 0x380u, 0x2Fu << 13); const uint32_t u2f = rd32(rdma, 0x4D8u);
            wr32(wrot, 0x018u, 0x0300u); const uint32_t wd3  = rd32(wrot, 0x0D0u);
            wr32(wrot, 0x018u, 0x0A00u); const uint32_t wd10 = rd32(wrot, 0x0D0u); /* x_cnt[6:0], y_cnt[21:12] */
            wr32(wrot, 0x018u, 0x1900u); const uint32_t wd25 = rd32(wrot, 0x0D0u); /* smi_req bit 30 */
            wr32(wrot, 0x018u, 0x0u);
            IOLog("Tb375fcVdec: MML timeout xy=(%u,%u) %ux%u ln=%u vInt=0x%x rInt=0x%x mEn=0x%x dlV=0x%x dlR=0x%x "
                  "rHv=(%u,%u) wXy=(%u,%u) rMon=(0x%x,0x%x) wDbg=(0x%x,0x%x,0x%x) ufbdc=(0x%x,0x%x,0x%x,0x%x,0x%x)\n",
                  xs, ys, tw, th, ln, vInt, rInt, rd32(mutex, 0x020u),
                  rd32(sys, 0xFE0u), rd32(sys, 0xFF0u),
                  rMon26 & 0xFFFFu, (rMon26 >> 16) & 0xFFFFu,
                  wd10 & 0x7Fu, (wd10 >> 12) & 0x3FFu,
                  rd32(rdma, 0x400u), rd32(rdma, 0x408u), wd3, wd10, wd25,
                  u18, u27, u2d, u2e, u2f);
            dumpMdpIommuFaults("mml_to");
            wr32(mutex, 0x020u, 0u);
            wr32(rdma,  0x010u, 0u);
            wr32(rdma,  0x008u, 1u);
            for (int r = 0; r < 100 && (rd32(rdma, 0x008u) & 0x100u) == 0u; ++r) IODelay(10);
            wr32(rdma,  0x008u, 0u);
            wr32(wrot,  0x010u, 1u);
            for (int r = 0; r < 100 && (rd32(wrot, 0x014u) & 1u) == 0u; ++r) IODelay(10);
            wr32(wrot,  0x010u, 0u);
            /* Pulse MMLSYS SW0_RST_B (active-low) for rdma0(3)/wrot0(10) + MOUT_RST so next call starts clean */
            const uint32_t sw0 = rd32(sys, 0x700u);
            wr32(sys, 0x700u, sw0 & ~((1u << 3) | (1u << 10)));
            wr32(sys, 0xF04u, 0xFFFFFFFFu);
            IODelay(10);
            wr32(sys, 0xF04u, 0u);
            wr32(sys, 0x700u, sw0 | ((1u << 3) | (1u << 10)));
            IODelay(10);
            return false;
        }
        const uint32_t rIntDone = rd32(rdma, 0x018u);
        const uint32_t vIntDone = rd32(wrot, 0x01Cu);
        wr32(rdma, 0x018u, 0u);
        wr32(rdma, 0x010u, 0u);
        wr32(wrot, 0x01Cu, 0x1u);
        wr32(wrot, 0x018u, 0u);
        if (verbose && xs == 0u && ys == 0u) {
            IOLog("Tb375fcVdec: MML tile0 DONE in %lluus (rInt=0x%x vInt=0x%x mEn=0x%x ln=%u)\n",
                  (unsigned long long)(uptimeUs() - tStart),
                  rIntDone, vIntDone, rd32(mutex, 0x020u), ln);
        }
      }
    }
    wr32(mutex, 0x020u, 0u);
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}

static void scanVcpSramKeywords(void) {
    if (!gVdec.sram.va) return;
    const volatile uint8_t *p = reinterpret_cast<const volatile uint8_t *>(gVdec.sram.va);
    char str[96];
    uint32_t slen = 0u, hits = 0u;
    for (uint32_t i = 0u; i < MT6897_VCP_SRAM_SIZE && hits < 16u; ++i) {
        uint8_t c = p[i];
        if (c >= 0x20u && c <= 0x7Eu) {
            if (slen < sizeof(str) - 1u) str[slen++] = static_cast<char>(c);
        } else {
            if (slen >= 4u) {
                str[slen] = '\0';
                /* Lowercase check for hyfbc / ufo / vdec.prop */
                char lc[96];
                for (uint32_t j = 0u; j <= slen; ++j) {
                    char ch = str[j];
                    lc[j] = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + 32) : ch;
                }
                auto hasSub = [&](const char *needle) -> bool {
                    const size_t nl = strlen(needle);
                    if (nl == 0u || nl > slen) return false;
                    for (uint32_t k = 0u; k + nl <= slen; ++k) {
                        if (memcmp(lc + k, needle, nl) == 0) return true;
                    }
                    return false;
                };
                if (hasSub("hyfbc") || hasSub("ufo") || hasSub("vdec_prop") ||
                    hasSub("set_prop") || hasSub("vdec.force")) {
                    IOLog("Tb375fcVdec: [sram-str +0x%x] %s\n", i - slen, str);
                    ++hits;
                }
            }
            slen = 0u;
        }
    }
    if (hits == 0u) IOLog("Tb375fcVdec: [sram-str] 0 keyword hits in 256K SRAM\n");
}

struct VdecIpiCbCtx {
    uint32_t     codecId;
    uint32_t     ctxId;
    uint32_t     putFbCount;
    uint32_t     isrCount;
    uint32_t     allocCount;
    VdecSession *session;
    bool         flushing;
};

/* Uncached volatile VSI accessors (matches stock vcp.ko PROT_NORMAL_NC without 64B dc civac races). */
static inline uint8_t vsiRd8(const volatile uint8_t *base, uint32_t off) {
    uint8_t v = base[off];
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
static inline uint32_t vsiRd32(const volatile uint8_t *base, uint32_t off) {
    uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
static inline uint64_t vsiRd64(const volatile uint8_t *base, uint32_t off) {
    uint32_t lo = *reinterpret_cast<const volatile uint32_t *>(base + off);
    uint32_t hi = *reinterpret_cast<const volatile uint32_t *>(base + off + 4u);
    __asm__ volatile("dsb ld" ::: "memory");
    return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
}
static inline void vsiWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    __asm__ volatile("dsb st" ::: "memory");
}
static inline void vsiWr64(volatile uint8_t *base, uint32_t off, uint64_t v) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off)      = static_cast<uint32_t>(v & 0xFFFFFFFFULL);
    *reinterpret_cast<volatile uint32_t *>(base + off + 4u) = static_cast<uint32_t>(v >> 32);
    __asm__ volatile("dsb st" ::: "memory");
}

static void drainFreeBsListLocked(VdecSession *s);
static void drainDispListDiscardLocked(VdecSession *s);
static void reclaimFreeFbsLocked(VdecSession *s, VdecIpiCbCtx *cb, bool requeue);

static VdecSession *findSessionByCtxIdLocked(uint32_t ctxId) {
    if (ctxId == 0u || !gVdec.sessions) return nullptr;
    for (uint32_t i = 0u; i < kVdecMaxSessions; ++i) {
        if (gVdec.sessions[i].active && gVdec.sessions[i].ctxId == ctxId) {
            return &gVdec.sessions[i];
        }
    }
    return nullptr;
}

static bool vdecTransactIpi(VdecIpiCbCtx *cb, const void *payload, uint32_t payloadLen,
                            uint32_t expectAckId, VdecVcpIpiMsg *ackOut, uint32_t timeoutMs) {
    VdecVcpIpiMsg tx = {};
    uint32_t txMsgId = 0u;
    if (payloadLen >= 4u) memcpy(&txMsgId, payload, 4u);
    /* Stock mtk-vcodec-dec-v2.ko (vdec_vcp_ipi_send 0x9f14): 0xA006 uses VDEC_VCP_IPI_ID_RESOURCE (2)! */
    tx.id  = (txMsgId == AP_IPIMSG_DEC_FRAME_BUFFER) ? VDEC_VCP_IPI_ID_RESOURCE : VDEC_VCP_IPI_ID_COMMON;
    tx.len = payloadLen;
    if (payloadLen > sizeof(tx.share_obj)) return false;
    memcpy(tx.share_obj, payload, payloadLen);
    const uint32_t txWords = (tx.len + 11u) >> 2;
    if (!mbox0SendWords(reinterpret_cast<const uint32_t *>(&tx), txWords, 500u)) {
        return false;
    }
    const uint64_t deadline = uptimeMs() + timeoutMs;
    while (uptimeMs() < deadline) {
        const uint64_t now = uptimeMs();
        const uint32_t rem = (deadline > now) ? static_cast<uint32_t>(deadline - now) : 1u;
        VdecVcpIpiMsg rx = {};
        if (!mbox0RecvMsg(&rx, rem)) break;
        uint32_t msgId = 0u;
        memcpy(&msgId, rx.share_obj + 0x00u, 4u);
        if (handleVcpMemAllocShmIfNeeded(rx)) continue;

        if (msgId == expectAckId) {
            if (ackOut) *ackOut = rx;
            return true;
        }

        VdecVcpIpiMsg rep = rx;
        uint32_t repId = 0u;
        uint32_t repLen = rx.len;
        if (msgId == VCP_IPIMSG_DEC_CHECK_CODEC_ID) {
            int32_t svp = 0, cid = 0;
            memcpy(&svp, rx.share_obj + 0x08u, 4u);
            memcpy(&cid, rx.share_obj + 0x18u, 4u);
            int32_t st = (cb && static_cast<uint32_t>(cid) == cb->codecId && svp == 0) ? 0 : -1;
            repId = AP_IPIMSG_DEC_CHECK_CODEC_DONE;
            memcpy(rep.share_obj + 0x00u, &repId, 4u);
            if (cb) memcpy(rep.share_obj + 0x04u, &cb->ctxId, 4u);
            memcpy(rep.share_obj + 0x08u, &st, 4u);
            repLen = 40u;
            if (st == 0) IOLog("Tb375fcVdec: CHECK_CODEC_ID matched cid=%d svp=%d\n", cid, svp);
        } else if (msgId == VCP_IPIMSG_DEC_MEM_ALLOC) {
            uint32_t mType = 0u, mLen = 0u;
            memcpy(&mType, rx.share_obj + 0x18u, 4u);
            memcpy(&mLen,  rx.share_obj + 0x1Cu, 4u);
            int32_t st = -1;
            uint64_t iova = 0ULL, pa = 0ULL, vaU64 = 0ULL;
            for (uint32_t k = 0u; k < kVdecMaxAllocs; ++k) {
                if (!gVdec.allocs[k].used) {
                    const bool mapHigh = (mType == 0u);
                    const uint32_t reqLen = (mType == 0u) ? ((mLen + 255u) & ~127u) : mLen;
                    const uint32_t ownerId = cb ? cb->ctxId : 0u;
                    if (vdecAllocDmaBuf(reqLen, mType, mapHigh, &gVdec.allocs[k], ownerId)) {
                        st = 0;
                        iova  = gVdec.allocs[k].iova;
                        pa    = gVdec.allocs[k].iova; /* VCP eVideoMemMAP reads mem.pa as IOVA! */
                        vaU64 = reinterpret_cast<uint64_t>(gVdec.allocs[k].va);
                        if (cb) ++cb->allocCount;
                    }
                    break;
                }
            }
            IOLog("Tb375fcVdec: MEM_ALLOC type=%u len=%u -> st=%d iova=0x%llx\n",
                  mType, mLen, st, (unsigned long long)iova);
            repId = AP_IPIMSG_DEC_MEM_ALLOC_ACK;
            memcpy(rep.share_obj + 0x00u, &repId, 4u);
            if (cb) memcpy(rep.share_obj + 0x04u, &cb->ctxId, 4u);
            memcpy(rep.share_obj + 0x08u, &st, 4u);
            memcpy(rep.share_obj + 0x20u, &iova, 8u);
            memcpy(rep.share_obj + 0x28u, &pa, 8u);
            memcpy(rep.share_obj + 0x30u, &vaU64, 8u);
            repLen = 64u;
        } else if (msgId == VCP_IPIMSG_DEC_MEM_FREE) {
            uint64_t iova = 0ULL, pa = 0ULL;
            memcpy(&iova, rx.share_obj + 0x20u, 8u);
            memcpy(&pa,   rx.share_obj + 0x28u, 8u);
            for (uint32_t k = 0u; k < kVdecMaxAllocs; ++k) {
                if (gVdec.allocs[k].used && (gVdec.allocs[k].iova == iova || gVdec.allocs[k].pa == pa)) {
                    vdecFreeDmaBuf(&gVdec.allocs[k]);
                    break;
                }
            }
            int32_t st = 0;
            repId = AP_IPIMSG_DEC_MEM_FREE_DONE;
            memcpy(rep.share_obj + 0x00u, &repId, 4u);
            if (cb) memcpy(rep.share_obj + 0x04u, &cb->ctxId, 4u);
            memcpy(rep.share_obj + 0x08u, &st, 4u);
            repLen = 64u;
        } else if (msgId == VCP_IPIMSG_DEC_LOCK_LAT || msgId == VCP_IPIMSG_DEC_LOCK_CORE) {
            const bool isLat = (msgId == VCP_IPIMSG_DEC_LOCK_LAT);
            const bool ok = vdecEnsureHwPower(isLat, !isLat);
            int32_t st = ok ? 0 : -1;
            repId = isLat ? AP_IPIMSG_DEC_LOCK_LAT_DONE : AP_IPIMSG_DEC_LOCK_CORE_DONE;
            memcpy(rep.share_obj + 0x00u, &repId, 4u);
            if (cb) memcpy(rep.share_obj + 0x04u, &cb->ctxId, 4u);
            memcpy(rep.share_obj + 0x08u, &st, 4u);
            repLen = 40u;
        } else if (msgId == VCP_IPIMSG_DEC_UNLOCK_LAT || msgId == VCP_IPIMSG_DEC_UNLOCK_CORE) {
            int32_t st = 0;
            repId = (msgId == VCP_IPIMSG_DEC_UNLOCK_LAT) ? AP_IPIMSG_DEC_UNLOCK_LAT_DONE : AP_IPIMSG_DEC_UNLOCK_CORE_DONE;
            memcpy(rep.share_obj + 0x00u, &repId, 4u);
            if (cb) memcpy(rep.share_obj + 0x04u, &cb->ctxId, 4u);
            memcpy(rep.share_obj + 0x08u, &st, 4u);
            repLen = 40u;
        } else if (msgId == VCP_IPIMSG_DEC_WAITISR) {
            int32_t coreId = 0;
            memcpy(&coreId, rx.share_obj + 0x08u, 4u);
            const bool ok = vdecPollIrq(coreId, 1000u);
            if (ok && cb) ++cb->isrCount;
            int32_t st = ok ? 0 : -1;
            repId = AP_IPIMSG_DEC_WAITISR_DONE;
            memcpy(rep.share_obj + 0x00u, &repId, 4u);
            if (cb) memcpy(rep.share_obj + 0x04u, &cb->ctxId, 4u);
            memcpy(rep.share_obj + 0x08u, &st, 4u);
            repLen = 40u;
            IOLog("Tb375fcVdec: WAITISR core=%d -> ok=%d\n", coreId, ok ? 1 : 0);
        } else if (msgId == VCP_IPIMSG_DEC_PUT_FB) {
            uint32_t rxCtxId = 0u;
            memcpy(&rxCtxId, rx.share_obj + 0x04u, 4u);
            VdecSession *targetS = findSessionByCtxIdLocked(rxCtxId);
            if (!targetS && cb) targetS = cb->session;
            if (cb && (!targetS || targetS == cb->session)) ++cb->putFbCount;
            /* Stock vcp_dec_ipi_handler (0x8fe8): drain VSI rings BEFORE replying 0xD000! */
            if (targetS) {
                const bool isFlushing = (cb && cb->session == targetS && cb->flushing);
                drainFreeBsListLocked(targetS);
                if (isFlushing) drainDispListDiscardLocked(targetS);
                reclaimFreeFbsLocked(targetS, cb, false);
            }
            int32_t st = 0;
            repId = AP_IPIMSG_DEC_PUT_FB_DONE;
            memcpy(rep.share_obj + 0x00u, &repId, 4u);
            if (rxCtxId != 0u) memcpy(rep.share_obj + 0x04u, &rxCtxId, 4u);
            else if (cb) memcpy(rep.share_obj + 0x04u, &cb->ctxId, 4u);
            memcpy(rep.share_obj + 0x08u, &st, 4u);
            repLen = 40u;
        } else if (msgId == VCP_IPIMSG_DEC_DONE) {
            IOLog("Tb375fcVdec: RX VCP_IPIMSG_DEC_DONE (0xB006)\n");
            continue;
        } else {
            IOLog("Tb375fcVdec: M2 unhandled RX msg_id=0x%x len=%u (expect=0x%x)\n", msgId, rx.len, expectAckId);
            continue;
        }
        rep.id  = VDEC_VCP_IPI_ID_COMMON;
        rep.len = repLen;
        (void)mbox0SendWords(reinterpret_cast<const uint32_t *>(&rep), (repLen + 11u) >> 2, 200u);
    }
    IOLog("Tb375fcVdec: M2 timeout waiting for ack 0x%x\n", expectAckId);
    static uint32_t sIpiToLogs = 0u;
    if (sIpiToLogs < 4u) {
        ++sIpiToLogs;
        dumpMdpIommuFaults("ipi_to");
        dumpVcpSramLog("ipi_to");
    }
    return false;
}

static void runM2H264SelfTest(void) {
    IOLog("Tb375fcVdec: === M2 H.264 128x128 IDR self-test starting (%zu B Annex-B) ===\n",
          sizeof(kTestH264Idr128));
    VdecIpiCbCtx cb = { 1u /* VDEC_H264 */, 1u /* ctx_id */, 0u, 0u, 0u };
    const uint64_t apInstCookie = 0x564445430000A001ULL;

    /* 1. AP_IPIMSG_DEC_INIT (0xA000, 24 B) */
    VdecApIpiInit initReq = {};
    initReq.msg_id       = AP_IPIMSG_DEC_INIT;
    initReq.ctx_id       = cb.ctxId;
    initReq.ap_inst_addr = apInstCookie;
    VdecVcpIpiMsg ack = {};
    if (!vdecTransactIpi(&cb, &initReq, sizeof(initReq), VCP_IPIMSG_DEC_INIT_ACK, &ack, 3000u)) {
        IOLog("Tb375fcVdec: M2 INIT failed/timeout\n");
        return;
    }
    int32_t initSt = -1;
    uint64_t vcuInst = 0ULL;
    memcpy(&initSt,  ack.share_obj + 0x08u, 4u);
    memcpy(&vcuInst, ack.share_obj + 0x18u, 8u);
    const uint64_t busBase = gVdec.arenaIova ? gVdec.arenaIova : gVdec.arenaPa;
    const uint64_t vsiOff = (vcuInst & 0x0FFFFFFFULL) - (busBase & 0x0FFFFFFFULL);
    IOLog("Tb375fcVdec: M2 INIT_ACK st=%d vcu_inst=0x%llx vsi_off=0x%llx\n",
          initSt, (unsigned long long)vcuInst, (unsigned long long)vsiOff);
    if (initSt != 0 || vcuInst == 0ULL || vsiOff + kVsiSizeMin > kVcpMem0Size) {
        const uint32_t *aw = reinterpret_cast<const uint32_t *>(&ack);
        IOLog("Tb375fcVdec: M2 INIT_ACK raw env=(%u,%u) w2..9=%08x %08x %08x %08x %08x %08x %08x %08x\n",
              ack.id, ack.len, aw[2], aw[3], aw[4], aw[5], aw[6], aw[7], aw[8], aw[9]);
        dumpMdpIommuFaults("init_fail");
        dumpVcpSramLog("init_fail");
        return;
    }
    uint8_t *vsi = gVdec.arenaVa + vsiOff;
    cacheFlushRange(vsi, kVsiSizeMin);
    const uint8_t inDrv  = vsi[kVsiInputDrivenOff];
    const uint8_t outAsy = vsi[kVsiOutputAsyncOff];
    const uint8_t lowPw  = vsi[kVsiLowPwOff];
    IOLog("Tb375fcVdec: M2 VSI in_driven=%u out_async=%u low_pw=%u\n", inDrv, outAsy, lowPw);

    /* 2. Allocate bitstream buffer mapped in VCP dom5 (0x1_4100_0000+, matches src_vq->dev = VCP_IOMMU_VDEC_512MB1). */
    VdecDmaBuf bs = {};
    if (!vdecAllocDmaBuf(16384u, 1u, true, &bs)) {
        IOLog("Tb375fcVdec: M2 bs alloc failed\n");
        return;
    }
    memcpy(bs.va, kTestH264Idr128, sizeof(kTestH264Idr128));
    cacheFlushRange(bs.va, sizeof(kTestH264Idr128));
    IOLog("Tb375fcVdec: M2 bs pa=0x%llx iova=0x%llx len=%zu\n",
          (unsigned long long)bs.pa, (unsigned long long)bs.iova, sizeof(kTestH264Idr128));

    /* Pass 1: header parse (SPS/PPS -> pic_w/pic_h/buf_w/buf_h/fb_sz/fourcc).
     * Also live-verifies on hardware whether arenaNcVa is genuinely uncached (vsiTrulyNc)! */
    const uint64_t bsVaCookie = 0x56444543B5000001ULL;
    const uint64_t fbNull     = 0ULL;
    const uint32_t planes2    = 2u;
    const uint32_t idxNone    = 0xFFu;
    const uint64_t ts0        = 1000ULL;
    VdecApIpiDecStart stReq = {};
    stReq.msg_id        = AP_IPIMSG_DEC_START;
    stReq.ctx_id        = cb.ctxId;
    stReq.vcu_inst_addr = vcuInst;
    stReq.data[0]       = static_cast<uint32_t>(sizeof(kTestH264Idr128));
    stReq.data[1]       = bs.size;
    stReq.data[2]       = 0u;

    bool ok1 = false;
    int32_t ackSt1 = -99;
    uint32_t chg1 = 0u, dpb = 0u, pw = 0u, ph = 0u, bw = 0u, bh = 0u, fsz0 = 0u, fsz1 = 0u, bdep = 0u, lay = 0u, fcc = 0u;
    volatile uint8_t *vsiNc = gVdec.arenaNcVa ? (gVdec.arenaNcVa + vsiOff) : nullptr;
    gVdec.vsiTrulyNc = false;
    if (vsiNc != nullptr) {
        /* Write Pass 1 fields via arenaNcVa WITHOUT dc civac: if VCP reads bs.iova & parses SPS/PPS,
         * arenaNcVa is hardware-proven uncached (PROT_NORMAL_NC)! */
        vsiWr64(vsiNc, kVsiDecBsDmaOff,     bs.iova);
        vsiWr64(vsiNc, kVsiDecBsVaOff,      bsVaCookie);
        vsiWr64(vsiNc, kVsiDecFbDma0Off,    0ULL);
        vsiWr64(vsiNc, kVsiDecFbDma1Off,    0ULL);
        vsiWr64(vsiNc, kVsiDecFbVaOff,      fbNull);
        vsiWr32(vsiNc, kVsiDecFbPlanesOff,  planes2);
        vsiWr32(vsiNc, kVsiDecIndexOff,     idxNone);
        vsiWr64(vsiNc, kVsiDecTimestampOff, ts0);
        ok1 = vdecTransactIpi(&cb, &stReq, sizeof(stReq), VCP_IPIMSG_DEC_START_ACK, &ack, 3000u);
        if (ok1) memcpy(&ackSt1, ack.share_obj + 0x08u, 4u);
        pw = vsiRd32(vsiNc, kVsiPicOff + 0x00u);
        if (ok1 && ackSt1 == 0 && pw > 0u) {
            gVdec.vsiTrulyNc = true;
            dpb  = vsiRd32(vsiNc, kVsiDecDpbSzOff);
            chg1 = vsiRd32(vsiNc, kVsiDecChangedOff);
            ph   = vsiRd32(vsiNc, kVsiPicOff + 0x04u);
            bw   = vsiRd32(vsiNc, kVsiPicOff + 0x08u);
            bh   = vsiRd32(vsiNc, kVsiPicOff + 0x0Cu);
            fsz0 = vsiRd32(vsiNc, kVsiPicOff + 0x10u);
            fsz1 = vsiRd32(vsiNc, kVsiPicOff + 0x14u);
            bdep = vsiRd32(vsiNc, kVsiPicOff + 0x30u);
            lay  = vsiRd32(vsiNc, kVsiPicOff + 0x34u);
            fcc  = vsiRd32(vsiNc, kVsiPicOff + 0x38u);
        }
    }
    if (!gVdec.vsiTrulyNc) {
        /* Fallback: arenaNcVa was cached or unavailable -> use cached arenaVa + explicit dc civac! */
        memcpy(vsi + kVsiDecBsDmaOff,     &bs.iova,    8u);
        memcpy(vsi + kVsiDecBsVaOff,      &bsVaCookie, 8u);
        memcpy(vsi + kVsiDecFbVaOff,      &fbNull,     8u);
        memcpy(vsi + kVsiDecFbPlanesOff,  &planes2,    4u);
        memcpy(vsi + kVsiDecIndexOff,     &idxNone,    4u);
        memcpy(vsi + kVsiDecTimestampOff, &ts0,        8u);
        cacheFlushRange(vsi, kVsiSizeMin);
        ok1 = vdecTransactIpi(&cb, &stReq, sizeof(stReq), VCP_IPIMSG_DEC_START_ACK, &ack, 3000u);
        cacheFlushRange(vsi, kVsiSizeMin);
        memcpy(&dpb,  vsi + kVsiDecDpbSzOff,   4u);
        memcpy(&chg1, vsi + kVsiDecChangedOff, 4u);
        memcpy(&pw,   vsi + kVsiPicOff + 0x00u, 4u);
        memcpy(&ph,   vsi + kVsiPicOff + 0x04u, 4u);
        memcpy(&bw,   vsi + kVsiPicOff + 0x08u, 4u);
        memcpy(&bh,   vsi + kVsiPicOff + 0x0Cu, 4u);
        memcpy(&fsz0, vsi + kVsiPicOff + 0x10u, 4u);
        memcpy(&fsz1, vsi + kVsiPicOff + 0x14u, 4u);
        memcpy(&bdep, vsi + kVsiPicOff + 0x30u, 4u);
        memcpy(&lay,  vsi + kVsiPicOff + 0x34u, 4u);
        memcpy(&fcc,  vsi + kVsiPicOff + 0x38u, 4u);
        ackSt1 = -99;
        if (ok1) memcpy(&ackSt1, ack.share_obj + 0x08u, 4u);
    }
    char fccStr[5];
    formatFourcc(fcc, fccStr);
    const uint8_t m2InDrv  = gVdec.vsiTrulyNc ? vsiRd8(vsiNc, kVsiInputDrivenOff) : vsi[kVsiInputDrivenOff];
    const uint8_t m2OutAsy = gVdec.vsiTrulyNc ? vsiRd8(vsiNc, kVsiOutputAsyncOff) : vsi[kVsiOutputAsyncOff];
    IOLog("Tb375fcVdec: M2 PASS1 ok=%d st=%d chg=0x%x pic=%ux%u buf=%ux%u fbsz=%u/%u dpb=%u bit=%u lay=%u fcc='%s'(0x%08x) mode=%u/%u ncVerified=%d\n",
          ok1 ? 1 : 0, ackSt1, chg1, pw, ph, bw, bh, fsz0, fsz1, dpb, bdep, lay, fccStr, fcc,
          m2InDrv, m2OutAsy, gVdec.vsiTrulyNc ? 1 : 0);
    if (!ok1 || ackSt1 != 0 || pw == 0u) {
        dumpMdpIommuFaults("pass1");
        dumpVcpSramLog("pass1");
    }

    /* Pass 2: allocate single packed Y+UV buffer (HyFBC HW requires cIova == yIova + ySz!) with 0xA5 sentinel. */
    const uint32_t ySz = (fsz0 >= 16384u && fsz0 <= 8u * 1024u * 1024u) ? fsz0 : 65536u;
    const uint32_t cSz = (fsz1 >= 8192u  && fsz1 <= 8u * 1024u * 1024u) ? fsz1 : 32768u;
    VdecDmaBuf fbY = {}, fbC = {};
    if (ok1 && vdecAllocDmaBuf(ySz + cSz, 1u, false, &fbY)) {
        fbC.used        = true;
        fbC.size        = cSz;
        fbC.va          = fbY.va + ySz;
        fbC.pa          = fbY.pa + ySz;
        fbC.iova        = fbY.iova + ySz;
        fbC.desc        = nullptr;
        fbC.dynStartIdx = 0xFFFFFFFFu;
        memset(fbY.va, 0xA5, ySz + cSz);
        cacheFlushRange(fbY.va, ySz + cSz);

        const uint64_t fbVaCookie = 0x56444543FB000001ULL;
        const uint32_t idx0 = 0u, qCnt = 1u;
        memcpy(vsi + kVsiDecBsDmaOff,     &bs.iova,    8u);
        memcpy(vsi + kVsiDecBsVaOff,      &bsVaCookie, 8u);
        memcpy(vsi + kVsiDecFbDma0Off,    &fbY.iova,   8u);
        memcpy(vsi + kVsiDecFbDma1Off,    &fbC.iova,   8u);
        memcpy(vsi + kVsiDecFbVaOff,      &fbVaCookie, 8u);
        memcpy(vsi + kVsiDecFbPlanesOff,  &planes2,    4u);
        memcpy(vsi + kVsiDecIndexOff,     &idx0,       4u);
        memcpy(vsi + kVsiDecQueuedFbOff,  &qCnt,       4u);
        const int32_t neg1 = -1;
        const uint32_t zero32 = 0u;
        memcpy(vsi + kVsiGenBufFdOff,  &neg1,   4u);
        memcpy(vsi + kVsiGenBufSzOff,  &zero32, 4u);
        memcpy(vsi + kVsiMetaBufFdOff, &neg1,   4u);
        cacheFlushRange(vsi, kVsiSizeMin);

        if (vsi[kVsiInputDrivenOff] != 0u) {
            /* Queue FB via AP_IPIMSG_DEC_FRAME_BUFFER (0xA006) */
            uint8_t fbMsg[64] = {};
            const uint32_t mid = AP_IPIMSG_DEC_FRAME_BUFFER;
            const uint64_t genNeg1 = 0xFFFFFFFFFFFFFFFFULL;
            memcpy(fbMsg + 0x00u, &mid,        4u);
            memcpy(fbMsg + 0x04u, &cb.ctxId,   4u);
            memcpy(fbMsg + 0x08u, &vcuInst,    8u);
            memcpy(fbMsg + 0x18u, &fbVaCookie, 8u); /* vdec_ipi_fb.vdec_fb_va */
            memcpy(fbMsg + 0x20u, &fbY.iova,   8u); /* y_fb_dma */
            memcpy(fbMsg + 0x28u, &fbC.iova,   8u); /* c_fb_dma */
            memcpy(fbMsg + 0x30u, &genNeg1,    8u); /* dma_general_addr = -1 */
            (void)vdecTransactIpi(&cb, fbMsg, sizeof(fbMsg), VCP_IPIMSG_DEC_RESOURCE_ACK, &ack, 1500u);
        }

        const bool ok2 = vdecTransactIpi(&cb, &stReq, sizeof(stReq), VCP_IPIMSG_DEC_START_ACK, &ack, 3000u);
        cacheFlushRange(vsi, kVsiSizeMin);
        uint32_t dispCnt = 0u, chg2 = 0u, errMap = 0u;
        memcpy(&dispCnt, vsi + kVsiListDispOff + kVsiListFbCountOff, 4u);
        memcpy(&chg2,    vsi + kVsiDecChangedOff, 4u);
        memcpy(&errMap,  vsi + kVsiDecErrMapOff,  4u);
        int32_t ackSt2 = -99;
        memcpy(&ackSt2, ack.share_obj + 0x08u, 4u);

        /* Drain single-frame IDR (IPMv2 / output_async flushes CORE decode + list_disp on VDEC_DRAIN=1). */
        if (ok2 && dispCnt == 0u) {
            uint8_t drMsg[24] = {};
            const uint32_t drId = AP_IPIMSG_DEC_RESET;
            const uint32_t drType = 1u; /* VDEC_DRAIN */
            memcpy(drMsg + 0x00u, &drId,     4u);
            memcpy(drMsg + 0x04u, &cb.ctxId, 4u);
            memcpy(drMsg + 0x08u, &vcuInst,  8u);
            memcpy(drMsg + 0x10u, &drType,   4u);
            VdecVcpIpiMsg drAck = {};
            const bool drOk = vdecTransactIpi(&cb, drMsg, sizeof(drMsg), VCP_IPIMSG_DEC_RESET_ACK, &drAck, 3000u);
            cacheFlushRange(vsi, kVsiSizeMin);
            memcpy(&dispCnt, vsi + kVsiListDispOff + kVsiListFbCountOff, 4u);
            int32_t drSt = -99;
            memcpy(&drSt, drAck.share_obj + 0x08u, 4u);
            IOLog("Tb375fcVdec: M2 DRAIN ok=%d st=%d disp=%u putFb=%u isr=%u\n",
                  drOk ? 1 : 0, drSt, dispCnt, cb.putFbCount, cb.isrCount);
        }

        /* Read via uncached mapping (single packed fbY covering ySz+cSz) to eliminate any AP D-cache ambiguity. */
        IOMemoryMap *yNcMap = fbY.desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        const volatile uint8_t *yPtr = yNcMap ? reinterpret_cast<const volatile uint8_t *>(static_cast<uintptr_t>(yNcMap->getVirtualAddress())) : fbY.va;
        const volatile uint8_t *cPtr = yPtr + ySz;
        cacheFlushRange(fbY.va, ySz + cSz);

        uint32_t yWr16 = 0u, yWrAll = 0u, cWr8 = 0u, cWrAll = 0u, yHash = 2166136261u;
        uint32_t yFirst = 0xFFFFFFFFu, yLast = 0u, cFirst = 0xFFFFFFFFu, cLast = 0u;
        uint32_t yBlk[10] = {};
        uint8_t yMin = 255u, yMax = 0u, cMin = 255u, cMax = 0u;
        for (uint32_t i = 0u; i < ySz; ++i) {
            uint8_t v = yPtr[i];
            if (v != 0xA5u) {
                ++yWrAll;
                if (i < 16384u) ++yWr16;
                if (yFirst == 0xFFFFFFFFu) yFirst = i;
                yLast = i;
                if ((i >> 11) < 10u) ++yBlk[i >> 11];
                if (v < yMin) yMin = v;
                if (v > yMax) yMax = v;
            }
            if (i < 16384u) yHash = (yHash ^ v) * 16777619u;
        }
        for (uint32_t i = 0u; i < cSz; ++i) {
            uint8_t v = cPtr[i];
            if (v != 0xA5u) {
                ++cWrAll;
                if (i < 8192u) ++cWr8;
                if (cFirst == 0xFFFFFFFFu) cFirst = i;
                cLast = i;
                if (v < cMin) cMin = v;
                if (v > cMax) cMax = v;
            }
        }
        uint64_t dispVa = 0ULL, dispTs = 0ULL;
        uint32_t dispF = 0u;
        memcpy(&dispVa, vsi + kVsiListDispOff + 0x00u, 8u);
        memcpy(&dispTs, vsi + kVsiListDispOff + 0x08u, 8u);
        memcpy(&dispF,  vsi + kVsiListDispOff + 0x10u, 4u);
        const uint64_t yChk = mtkSmc(MTK_HYP_PMM_IOVA_TO_PHYS, fbY.iova & 0xFFFFFFFFULL, fbY.iova >> 32, 0ULL, 0ULL).a0;
        const uint64_t cChk = mtkSmc(MTK_HYP_PMM_IOVA_TO_PHYS, fbC.iova & 0xFFFFFFFFULL, fbC.iova >> 32, 0ULL, 0ULL).a0;
        IOLog("Tb375fcVdec: M2 PASS2 ok=%d st=%d chg=0x%x err=0x%x disp=%u(va=0x%llx ts=%llu f=0x%x) putFb=%u isr=%u allocs=%u y(iova=0x%llx pa=0x%llx chk=0x%llx) c(iova=0x%llx pa=0x%llx chk=0x%llx)\n",
              ok2 ? 1 : 0, ackSt2, chg2, errMap, dispCnt,
              (unsigned long long)dispVa, (unsigned long long)dispTs, dispF,
              cb.putFbCount, cb.isrCount, cb.allocCount,
              (unsigned long long)fbY.iova, (unsigned long long)fbY.pa, (unsigned long long)yChk,
              (unsigned long long)fbC.iova, (unsigned long long)fbC.pa, (unsigned long long)cChk);
        IOLog("Tb375fcVdec: M2 Y wr=%u/16384 all=%u/%u rng=[0x%x..0x%x] mm=(%u..%u) fnv=0x%08x 2K=[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u]\n",
              yWr16, yWrAll, ySz, yFirst, yLast, yMin, yMax, yHash,
              yBlk[0], yBlk[1], yBlk[2], yBlk[3], yBlk[4], yBlk[5], yBlk[6], yBlk[7], yBlk[8], yBlk[9]);
        IOLog("Tb375fcVdec: M2 C wr=%u/8192 all=%u/%u rng=[0x%x..0x%x] mm=(%u..%u)\n",
              cWr8, cWrAll, cSz, cFirst, cLast, cMin, cMax);
        const uint32_t yo = (yFirst != 0xFFFFFFFFu && yFirst + 16u <= ySz) ? yFirst : 0u;
        const uint32_t co = (cFirst != 0xFFFFFFFFu && cFirst + 16u <= cSz) ? cFirst : 0u;
        IOLog("Tb375fcVdec: M2 Y[+0x%x]=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
              yo, yPtr[yo+0], yPtr[yo+1], yPtr[yo+2], yPtr[yo+3], yPtr[yo+4], yPtr[yo+5], yPtr[yo+6], yPtr[yo+7],
              yPtr[yo+8], yPtr[yo+9], yPtr[yo+10], yPtr[yo+11], yPtr[yo+12], yPtr[yo+13], yPtr[yo+14], yPtr[yo+15]);
        IOLog("Tb375fcVdec: M2 C[+0x%x]=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
              co, cPtr[co+0], cPtr[co+1], cPtr[co+2], cPtr[co+3], cPtr[co+4], cPtr[co+5], cPtr[co+6], cPtr[co+7],
              cPtr[co+8], cPtr[co+9], cPtr[co+10], cPtr[co+11], cPtr[co+12], cPtr[co+13], cPtr[co+14], cPtr[co+15]);
        if (yNcMap) yNcMap->release();
        gVdec.nativeFourcc = fcc ? fcc : 0x31324D4Du; /* 'MM21' */
        const bool isHyfbc = (lay == 8u || fcc == kFourccN12h || fcc == kFourccP01h || (ySz > bw * bh && yFirst >= 0x800u));
        if (ok2 && ackSt2 == 0 && dispCnt >= 1u && isHyfbc && pw >= 16u && ph >= 16u) {
            const uint32_t linYsz = pw * ph;
            const uint32_t linCsz = pw * (ph >> 1);
            VdecDmaBuf linY = {}, linC = {};
            if (vdecAllocDmaBuf(linYsz, 1u, false, &linY) && vdecAllocDmaBuf(linCsz, 1u, false, &linC)) {
                IOMemoryMap *lyNc = linY.desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
                IOMemoryMap *lcNc = linC.desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
                const volatile uint8_t *ly = lyNc ? reinterpret_cast<const volatile uint8_t *>(static_cast<uintptr_t>(lyNc->getVirtualAddress())) : linY.va;
                const volatile uint8_t *lc = lcNc ? reinterpret_cast<const volatile uint8_t *>(static_cast<uintptr_t>(lcNc->getVirtualAddress())) : linC.va;
                for (int trial = 0; trial < 2 && !gVdec.m2Passed; ++trial) {
                    gVdec.mmlForceLn16 = (trial == 1);
                    memset(linY.va, 0x01, linYsz);
                    memset(linC.va, 0x01, linCsz);
                    cacheFlushRange(linY.va, linYsz);
                    cacheFlushRange(linC.va, linCsz);
                    const uint64_t tMml0 = uptimeUs();
                    const bool mmlOk = mmlConvertHyfbcToNv12(fbY.iova, fbC.iova, bw, bh, pw, ph, bdep,
                                                             linY.iova, linC.iova, pw, true);
                    const uint64_t mmlUs = uptimeUs() - tMml0;
                    cacheFlushRange(linY.va, linYsz);
                    cacheFlushRange(linC.va, linCsz);
                    uint32_t lyWr = 0u, lcWr = 0u, lyBlk[8] = {}, lcBlk[4] = {};
                    uint8_t lyMin = 255u, lyMax = 0u, lcMin = 255u, lcMax = 0u;
                    for (uint32_t i = 0u; i < linYsz; ++i) {
                        uint8_t v = ly[i];
                        if (v != 0x01u) {
                            ++lyWr;
                            if ((i >> 11) < 8u) ++lyBlk[i >> 11];
                            if (v < lyMin) lyMin = v;
                            if (v > lyMax) lyMax = v;
                        }
                    }
                    for (uint32_t i = 0u; i < linCsz; ++i) {
                        uint8_t v = lc[i];
                        if (v != 0x01u) {
                            ++lcWr;
                            if ((i >> 11) < 4u) ++lcBlk[i >> 11];
                            if (v < lcMin) lcMin = v;
                            if (v > lcMax) lcMax = v;
                        }
                    }
                    IOLog("Tb375fcVdec: M2 MML[t%d ln16=%d] ok=%d us=%llu yWr=%u/%u mm=(%u..%u) cWr=%u/%u mm=(%u..%u) "
                          "y2K=[%u,%u,%u,%u,%u,%u,%u,%u] c2K=[%u,%u,%u,%u]\n",
                          trial, gVdec.mmlForceLn16 ? 1 : 0, mmlOk ? 1 : 0, (unsigned long long)mmlUs,
                          lyWr, linYsz, lyMin, lyMax, lcWr, linCsz, lcMin, lcMax,
                          lyBlk[0], lyBlk[1], lyBlk[2], lyBlk[3], lyBlk[4], lyBlk[5], lyBlk[6], lyBlk[7],
                          lcBlk[0], lcBlk[1], lcBlk[2], lcBlk[3]);
                    if (linYsz >= 128u * 128u) {
                        IOLog("Tb375fcVdec: M2 MML Y(0)=%02x %02x %02x %02x Y(1)=%02x %02x %02x %02x "
                              "Y(63)=%02x %02x %02x %02x Y(64)=%02x %02x %02x %02x Y(127)=%02x %02x %02x %02x\n",
                              ly[0], ly[1], ly[2], ly[3],
                              ly[pw+0], ly[pw+1], ly[pw+2], ly[pw+3],
                              ly[63*pw+0], ly[63*pw+1], ly[63*pw+2], ly[63*pw+3],
                              ly[64*pw+0], ly[64*pw+1], ly[64*pw+2], ly[64*pw+3],
                              ly[127*pw+0], ly[127*pw+1], ly[127*pw+2], ly[127*pw+3]);
                    }
                    if (linCsz >= 40u) {
                        IOLog("Tb375fcVdec: M2 MML UV(0)=%02x %02x %02x %02x UV(31)=%02x %02x %02x %02x UV(63)=%02x %02x %02x %02x\n",
                              lc[0], lc[1], lc[2], lc[3],
                              lc[31*pw+0], lc[31*pw+1], lc[31*pw+2], lc[31*pw+3],
                              lc[63*pw+0], lc[63*pw+1], lc[63*pw+2], lc[63*pw+3]);
                    }
                    if (mmlOk && cWr8 >= 1000u &&
                        lyWr >= (linYsz * 7u) / 8u && lcWr >= (linCsz * 7u) / 8u &&
                        lyMin >= 10u && lyMax <= 245u && (lyMax - lyMin) >= 80u &&
                        lcMin >= 40u && lcMax <= 220u && (lcMax - lcMin) >= 80u) {
                        /* Verify back-to-back frame reuse works cleanly */
                        const uint64_t t2 = uptimeUs();
                        const bool ok2nd = mmlConvertHyfbcToNv12(fbY.iova, fbC.iova, bw, bh, pw, ph, bdep,
                                                                 linY.iova, linC.iova, pw, false);
                        IOLog("Tb375fcVdec: M2 MML back-to-back #2 ok=%d us=%llu strip64=%d\n",
                              ok2nd ? 1 : 0, (unsigned long long)(uptimeUs() - t2), gVdec.mmlForceLn16 ? 1 : 0);
                        if (ok2nd) {
                            gVdec.mmlReady = true;
                            gVdec.nativeFourcc = kFourccNv12;
                            gVdec.m2Passed = true;
                        }
                    }
                }
                if (!gVdec.m2Passed && ySz >= 0x1000u && cSz >= 0x1000u) {
                    const uint8_t *yh = fbY.va + 0xF80u;
                    const uint8_t *ch = fbC.va + 0xFC0u;
                    IOLog("Tb375fcVdec: M2 Y[+0xf80]=%02x %02x %02x %02x %02x %02x %02x %02x "
                          "C[+0xfc0]=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                          yh[0], yh[1], yh[2], yh[3], yh[4], yh[5], yh[6], yh[7],
                          ch[0], ch[1], ch[2], ch[3], ch[4], ch[5], ch[6], ch[7]);
                }
                if (lyNc) lyNc->release();
                if (lcNc) lcNc->release();
            }
            vdecFreeDmaBuf(&linC);
            vdecFreeDmaBuf(&linY);
        } else {
            gVdec.m2Passed = (ok2 && ackSt2 == 0 && dispCnt >= 1u && yWr16 >= 12000u && cWr8 >= 6000u && yMin >= 10u && yMax <= 245u);
        }
        dumpMdpIommuFaults("pass2");
        if (cWr8 == 0u) {
            if (gVdec.larb5.va) {
                IOLog("Tb375fcVdec: M2 post larb5=[%x %x %x %x %x %x %x %x %x | %x %x %x]\n",
                      rd32(gVdec.larb5.va, 0x380u), rd32(gVdec.larb5.va, 0x384u), rd32(gVdec.larb5.va, 0x388u),
                      rd32(gVdec.larb5.va, 0x38Cu), rd32(gVdec.larb5.va, 0x390u), rd32(gVdec.larb5.va, 0x394u),
                      rd32(gVdec.larb5.va, 0x398u), rd32(gVdec.larb5.va, 0x39Cu), rd32(gVdec.larb5.va, 0x3A0u),
                      rd32(gVdec.larb5.va, 0x3A4u), rd32(gVdec.larb5.va, 0x3A8u), rd32(gVdec.larb5.va, 0x3ACu));
            }
            if (gVdec.larb4.va) {
                IOLog("Tb375fcVdec: M2 post larb4=[%x %x %x %x %x %x %x %x %x %x %x | %x %x %x]\n",
                      rd32(gVdec.larb4.va, 0x380u), rd32(gVdec.larb4.va, 0x384u), rd32(gVdec.larb4.va, 0x388u),
                      rd32(gVdec.larb4.va, 0x38Cu), rd32(gVdec.larb4.va, 0x390u), rd32(gVdec.larb4.va, 0x394u),
                      rd32(gVdec.larb4.va, 0x398u), rd32(gVdec.larb4.va, 0x39Cu), rd32(gVdec.larb4.va, 0x3A0u),
                      rd32(gVdec.larb4.va, 0x3A4u), rd32(gVdec.larb4.va, 0x3A8u), rd32(gVdec.larb4.va, 0x3ACu),
                      rd32(gVdec.larb4.va, 0x3B0u), rd32(gVdec.larb4.va, 0x3B4u));
            }
            /* Diagnostic sub-test A: single packed L2-SG buffer (cIova = yIova + ySz) */
            auto runSubTest = [&](const char *lbl, uint8_t *yVa, uint8_t *cVa, uint64_t yIo, uint64_t cIo, uint64_t ck) {
                memset(yVa, 0xA5, ySz);
                memset(cVa, 0xA5, cSz);
                cacheFlushRange(yVa, ySz);
                cacheFlushRange(cVa, cSz);
                uint8_t flMsg[24] = {};
                const uint32_t flId = AP_IPIMSG_DEC_RESET, flType = 0u;
                memcpy(flMsg + 0x00u, &flId, 4u);
                memcpy(flMsg + 0x04u, &cb.ctxId, 4u);
                memcpy(flMsg + 0x08u, &vcuInst, 8u);
                memcpy(flMsg + 0x10u, &flType, 4u);
                (void)vdecTransactIpi(&cb, flMsg, sizeof(flMsg), VCP_IPIMSG_DEC_RESET_ACK, &ack, 1500u);
                uint8_t fbMsg2[64] = {};
                const uint32_t mid = AP_IPIMSG_DEC_FRAME_BUFFER;
                const uint64_t genNeg1 = 0xFFFFFFFFFFFFFFFFULL;
                memcpy(fbMsg2 + 0x00u, &mid, 4u);
                memcpy(fbMsg2 + 0x04u, &cb.ctxId, 4u);
                memcpy(fbMsg2 + 0x08u, &vcuInst, 8u);
                memcpy(fbMsg2 + 0x18u, &ck, 8u);
                memcpy(fbMsg2 + 0x20u, &yIo, 8u);
                memcpy(fbMsg2 + 0x28u, &cIo, 8u);
                memcpy(fbMsg2 + 0x30u, &genNeg1, 8u);
                (void)vdecTransactIpi(&cb, fbMsg2, sizeof(fbMsg2), VCP_IPIMSG_DEC_RESOURCE_ACK, &ack, 1500u);
                memcpy(vsi + kVsiDecFbDma0Off, &yIo, 8u);
                memcpy(vsi + kVsiDecFbDma1Off, &cIo, 8u);
                memcpy(vsi + kVsiDecFbVaOff,   &ck,  8u);
                cacheFlushRange(vsi, kVsiSizeMin);
                (void)vdecTransactIpi(&cb, &stReq, sizeof(stReq), VCP_IPIMSG_DEC_START_ACK, &ack, 1500u);
                const uint32_t drType2 = 1u;
                memcpy(flMsg + 0x10u, &drType2, 4u);
                (void)vdecTransactIpi(&cb, flMsg, sizeof(flMsg), VCP_IPIMSG_DEC_RESET_ACK, &ack, 1500u);
                cacheFlushRange(yVa, ySz);
                cacheFlushRange(cVa, cSz);
                uint32_t sy = 0u, sc = 0u;
                for (uint32_t i = 0u; i < ySz; ++i) if (yVa[i] != 0xA5u) ++sy;
                for (uint32_t i = 0u; i < cSz; ++i) if (cVa[i] != 0xA5u) ++sc;
                IOLog("Tb375fcVdec: M2 sub[%s] yIo=0x%llx cIo=0x%llx yWr=%u/%u cWr=%u/%u\n",
                      lbl, (unsigned long long)yIo, (unsigned long long)cIo, sy, ySz, sc, cSz);
            };
            VdecDmaBuf fbYC = {};
            if (vdecAllocDmaBuf(ySz + cSz, 1u, false, &fbYC)) {
                runSubTest("packed-sg", fbYC.va, fbYC.va + ySz, fbYC.iova, fbYC.iova + ySz, 0x56444543FB000002ULL);
                vdecFreeDmaBuf(&fbYC);
            }
            /* Diagnostic sub-test B: 1:1 PA==IOVA contiguous buffer */
            const bool savedSg = gVdec.l2SgActive;
            gVdec.l2SgActive = false;
            VdecDmaBuf fY1 = {}, fC1 = {};
            if (vdecAllocDmaBuf(ySz, 1u, false, &fY1) && vdecAllocDmaBuf(cSz, 1u, false, &fC1)) {
                runSubTest("1to1-pa", fY1.va, fC1.va, fY1.iova, fC1.iova, 0x56444543FB000003ULL);
            }
            vdecFreeDmaBuf(&fC1);
            vdecFreeDmaBuf(&fY1);
            gVdec.l2SgActive = savedSg;
            dumpMdpIommuFaults("pass2-sub");
        }
        if (!gVdec.m2Passed) {
            dumpVcpSramLog("m2_check");
        }
    }

    /* 3. Cleanly flush input_driven FB queue (0xA006 NULL + VDEC_FLUSH) then DEINIT (0xA002, 24 B) */
    if (m2InDrv == 2u) {
        uint8_t fbFlMsg[64] = {};
        const uint32_t fbFlId = AP_IPIMSG_DEC_FRAME_BUFFER;
        memcpy(fbFlMsg + 0x00u, &fbFlId,   4u);
        memcpy(fbFlMsg + 0x04u, &cb.ctxId, 4u);
        memcpy(fbFlMsg + 0x08u, &vcuInst,  8u);
        (void)vdecTransactIpi(&cb, fbFlMsg, sizeof(fbFlMsg), VCP_IPIMSG_DEC_RESOURCE_ACK, &ack, 1500u);
        uint8_t flMsg[24] = {};
        const uint32_t flId = AP_IPIMSG_DEC_RESET;
        const uint32_t flType = 0u;
        memcpy(flMsg + 0x00u, &flId,     4u);
        memcpy(flMsg + 0x04u, &cb.ctxId, 4u);
        memcpy(flMsg + 0x08u, &vcuInst,  8u);
        memcpy(flMsg + 0x10u, &flType,   4u);
        (void)vdecTransactIpi(&cb, flMsg, sizeof(flMsg), VCP_IPIMSG_DEC_RESET_ACK, &ack, 1500u);
    }
    uint8_t deinitMsg[24] = {};
    const uint32_t deId = AP_IPIMSG_DEC_DEINIT;
    memcpy(deinitMsg + 0x00u, &deId,     4u);
    memcpy(deinitMsg + 0x04u, &cb.ctxId, 4u);
    memcpy(deinitMsg + 0x08u, &vcuInst,  8u);
    const bool m2DeinitOk = vdecTransactIpi(&cb, deinitMsg, sizeof(deinitMsg), VCP_IPIMSG_DEC_DEINIT_ACK, &ack, 1500u);
    /* Cleanly zero M2 VSI slot so subsequent sessions reusing vsi_off=0x0 start completely clean! */
    if (gVdec.vsiTrulyNc && vsiNc) {
        cacheFlushRange(vsi, kVsiSizeMin);
        for (uint32_t off = 0u; off < kVsiSizeMin; off += 4u) vsiWr32(vsiNc, off, 0u);
    } else {
        memset(vsi, 0, kVsiSizeMin);
        cacheFlushRange(vsi, kVsiSizeMin);
    }
    vdecFreeDmaBuf(&fbC);
    vdecFreeDmaBuf(&fbY);
    vdecFreeDmaBuf(&bs);
    for (uint32_t k = 0u; k < kVdecMaxAllocs; ++k) vdecFreeDmaBuf(&gVdec.allocs[k]);
    IOLog("Tb375fcVdec: === M2 H.264 self-test done (m2_passed=%d deinitOk=%d codec_mask=0x%x fcc=0x%08x) ===\n",
          gVdec.m2Passed ? 1 : 0, m2DeinitOk ? 1 : 0, gVdec.codecMask, gVdec.nativeFourcc);
}

/* =========================================================================
 * M3a Thread-Safe Multi-Session VDEC Engine (H264 / H265 / VP8 / VP9 / AV1)
 * ========================================================================= */

static bool copyFromUserTask(task_t task, uint64_t userVa, void *dst, uint32_t len) {
    if (!task || !userVa || !dst || len == 0u) return false;
    IOMemoryDescriptor *d = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(userVa), len, kIODirectionOut, task);
    if (!d) return false;
    bool ok = false;
    if (d->prepare(kIODirectionOut) == kIOReturnSuccess) {
        ok = (d->readBytes(0, dst, len) == len);
        d->complete(kIODirectionOut);
    }
    d->release();
    return ok;
}

static bool copyToUserTask(task_t task, uint64_t userVa, const void *src, uint32_t len) {
    if (!task || !userVa || !src || len == 0u) return false;
    IOMemoryDescriptor *d = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(userVa), len, kIODirectionIn, task);
    if (!d) return false;
    bool ok = false;
    if (d->prepare(kIODirectionIn) == kIOReturnSuccess) {
        ok = (d->writeBytes(0, src, len) == len);
        d->complete(kIODirectionIn);
    }
    d->release();
    return ok;
}

static VdecSession *findSessionLocked(void *owner, uint32_t sessionId) {
    if (sessionId == 0u || !gVdec.sessions) return nullptr;
    for (uint32_t i = 0u; i < kVdecMaxSessions; ++i) {
        if (gVdec.sessions[i].active &&
            gVdec.sessions[i].sessionId == sessionId &&
            (owner == nullptr || gVdec.sessions[i].owner == owner)) {
            return &gVdec.sessions[i];
        }
    }
    return nullptr;
}

static void freeSessionFbsLocked(VdecSession *s) {
    for (uint32_t i = 0u; i < kVdecMaxDpbFbs; ++i) {
        if (s->fbs[i].allocated) {
            vdecFreeDmaBuf(&s->fbs[i].y);
            vdecFreeDmaBuf(&s->fbs[i].c);
            memset(&s->fbs[i], 0, sizeof(s->fbs[i]));
        }
    }
    s->fbCount = 0u;
}

static void readSessionPicInfoLocked(VdecSession *s) {
    if (!s || !s->vsi) return;
    if (!s->vsiIsNc) {
        cacheFlushRange(const_cast<uint8_t *>(s->vsi + 0x0E80u), 0x180u);
        cacheFlushRange(const_cast<uint8_t *>(s->vsi + 0x2C00u), 0x40u);
    }
    s->dpbSz      = vsiRd32(s->vsi, kVsiDecDpbSzOff);
    s->picW       = vsiRd32(s->vsi, kVsiPicOff + 0x00u);
    s->picH       = vsiRd32(s->vsi, kVsiPicOff + 0x04u);
    s->bufW       = vsiRd32(s->vsi, kVsiPicOff + 0x08u);
    s->bufH       = vsiRd32(s->vsi, kVsiPicOff + 0x0Cu);
    s->fbSz0      = vsiRd32(s->vsi, kVsiPicOff + 0x10u);
    s->fbSz1      = vsiRd32(s->vsi, kVsiPicOff + 0x14u);
    s->bitdepth   = vsiRd32(s->vsi, kVsiPicOff + 0x30u);
    s->layoutMode = vsiRd32(s->vsi, kVsiPicOff + 0x34u);
    s->fourcc     = vsiRd32(s->vsi, kVsiPicOff + 0x38u);
    s->cropL      = vsiRd32(s->vsi, kVsiCropOff + 0x00u);
    s->cropT      = vsiRd32(s->vsi, kVsiCropOff + 0x04u);
    s->cropW      = vsiRd32(s->vsi, kVsiCropOff + 0x08u);
    s->cropH      = vsiRd32(s->vsi, kVsiCropOff + 0x0Cu);
    if (s->cropW == 0u || s->cropH == 0u) {
        s->cropL = 0u; s->cropT = 0u; s->cropW = s->picW; s->cropH = s->picH;
    }
    s->inputDriven = vsiRd8(s->vsi, kVsiInputDrivenOff);
    s->outputAsync = vsiRd8(s->vsi, kVsiOutputAsyncOff);
    s->lowPw       = vsiRd8(s->vsi, kVsiLowPwOff);
    s->numPlanes   = (s->fbSz1 > 0u) ? 2u : 1u;
}

static bool sendFbFlushToVcpLocked(VdecSession *s, VdecIpiCbCtx *cb) {
    if (!s || s->inputDriven != 2u || s->vcuInst == 0ULL) return true;
    /* Stock mtk_vdec_reset_decoder (0x18170): send AP_IPIMSG_DEC_FRAME_BUFFER (0xA006) with all-zero
     * FB payload on IPI_ID_RESOURCE (2) BEFORE VDEC_FLUSH so VCP drains its INPUT_DRIVEN_PUT_FRM queue! */
    uint8_t fbMsg[64] = {};
    const uint32_t mid = AP_IPIMSG_DEC_FRAME_BUFFER;
    memcpy(fbMsg + 0x00u, &mid,        4u);
    memcpy(fbMsg + 0x04u, &s->ctxId,   4u);
    memcpy(fbMsg + 0x08u, &s->vcuInst, 8u);
    VdecVcpIpiMsg ack = {};
    return vdecTransactIpi(cb, fbMsg, sizeof(fbMsg), VCP_IPIMSG_DEC_RESOURCE_ACK, &ack, 2000u);
}

static void drainFreeBsListLocked(VdecSession *s) {
    if (!s || !s->vsi) return;
    if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListFreeBsOff), 0x210u);
    for (uint32_t guard = 0u; guard < 64u; ++guard) {
        uint32_t rIdx = vsiRd32(s->vsi, kVsiListFreeBsOff + 0x200u) & 63u;
        uint32_t wIdx = vsiRd32(s->vsi, kVsiListFreeBsOff + 0x204u) & 63u;
        uint32_t occ  = (wIdx - rIdx) & 63u;
        uint32_t cnt  = vsiRd32(s->vsi, kVsiListFreeBsOff + 0x208u);
        if (occ == 0u && cnt == 0u) break;
        if (occ == 0u) {
            vsiWr32(s->vsi, kVsiListFreeBsOff + 0x208u, 0u);
            break;
        }
        uint64_t bsCookie = vsiRd64(s->vsi, kVsiListFreeBsOff + rIdx * 8u);
        if ((bsCookie >> 24) == 0x56444543B5ULL && ((bsCookie >> 8) & 0xFFFFu) == s->sessionId) {
            uint32_t slot = static_cast<uint32_t>(bsCookie & 7u);
            s->bsInVcp[slot] = false;
        }
        vsiWr32(s->vsi, kVsiListFreeBsOff + 0x200u, (rIdx + 1u) & 63u);
        uint32_t nextW = vsiRd32(s->vsi, kVsiListFreeBsOff + 0x204u) & 63u;
        vsiWr32(s->vsi, kVsiListFreeBsOff + 0x208u, (nextW - ((rIdx + 1u) & 63u)) & 63u);
        if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListFreeBsOff + 0x200u), 16u);
    }
}

static void drainDispListDiscardLocked(VdecSession *s) {
    if (!s || !s->vsi) return;
    if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListDispOff), 0x610u);
    for (uint32_t guard = 0u; guard < 64u; ++guard) {
        uint32_t rIdx = vsiRd32(s->vsi, kVsiListDispOff + 0x600u) & 63u;
        uint32_t wIdx = vsiRd32(s->vsi, kVsiListDispOff + 0x604u) & 63u;
        uint32_t occ  = (wIdx - rIdx) & 63u;
        uint32_t cnt  = vsiRd32(s->vsi, kVsiListDispOff + 0x608u);
        if (occ == 0u && cnt == 0u) break;
        if (occ == 0u) {
            vsiWr32(s->vsi, kVsiListDispOff + 0x608u, 0u);
            break;
        }
        uint64_t fbCookie = vsiRd64(s->vsi, kVsiListDispOff + rIdx * 24u);
        for (uint32_t i = 0u; i < s->fbCount; ++i) {
            if (s->fbs[i].allocated && s->fbs[i].cookie == fbCookie) s->fbs[i].inDisp = false;
        }
        vsiWr32(s->vsi, kVsiListDispOff + 0x600u, (rIdx + 1u) & 63u);
        uint32_t nextW = vsiRd32(s->vsi, kVsiListDispOff + 0x604u) & 63u;
        vsiWr32(s->vsi, kVsiListDispOff + 0x608u, (nextW - ((rIdx + 1u) & 63u)) & 63u);
        if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListDispOff + 0x600u), 16u);
    }
}

static bool queueFbToVcpLocked(VdecSession *s, VdecIpiCbCtx *cb, VdecFbSlot *slot) {
    if (!s || !slot || !slot->allocated || slot->inVcp || slot->inDisp) return false;
    if (s->inputDriven == 0u) return true;
    uint8_t fbMsg[64] = {};
    const uint32_t mid = AP_IPIMSG_DEC_FRAME_BUFFER;
    const uint64_t genNeg1 = 0xFFFFFFFFFFFFFFFFULL;
    memcpy(fbMsg + 0x00u, &mid,          4u);
    memcpy(fbMsg + 0x04u, &s->ctxId,     4u);
    memcpy(fbMsg + 0x08u, &s->vcuInst,   8u);
    memcpy(fbMsg + 0x18u, &slot->cookie, 8u);
    memcpy(fbMsg + 0x20u, &slot->y.iova, 8u);
    if (s->numPlanes > 1u && slot->c.used) {
        memcpy(fbMsg + 0x28u, &slot->c.iova, 8u);
    }
    memcpy(fbMsg + 0x30u, &genNeg1,      8u);
    memcpy(fbMsg + 0x3Cu, &slot->index,  4u);
    VdecVcpIpiMsg ack = {};
    if (!vdecTransactIpi(cb, fbMsg, sizeof(fbMsg), VCP_IPIMSG_DEC_RESOURCE_ACK, &ack, 1500u)) {
        return false;
    }
    slot->inVcp = true;
    return true;
}

static void reclaimFreeFbsLocked(VdecSession *s, VdecIpiCbCtx *cb, bool requeue) {
    if (!s || !s->vsi) return;
    if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListFreeOff), 0x610u);
    /* v20ah: Derive occupancy from (wIdx - rIdx) & 63 so concurrent VCP CORE pushes never race count RMW! */
    for (uint32_t guard = 0u; guard < 64u; ++guard) {
        uint32_t rIdx = vsiRd32(s->vsi, kVsiListFreeOff + 0x600u) & 63u;
        uint32_t wIdx = vsiRd32(s->vsi, kVsiListFreeOff + 0x604u) & 63u;
        uint32_t occ  = (wIdx - rIdx) & 63u;
        uint32_t cnt  = vsiRd32(s->vsi, kVsiListFreeOff + 0x608u);
        if (occ == 0u && cnt == 0u) break;
        if (occ == 0u) {
            vsiWr32(s->vsi, kVsiListFreeOff + 0x608u, 0u);
            break;
        }
        uint64_t fbCookie = vsiRd64(s->vsi, kVsiListFreeOff + rIdx * 24u);
        vsiWr32(s->vsi, kVsiListFreeOff + 0x600u, (rIdx + 1u) & 63u);
        uint32_t nextW = vsiRd32(s->vsi, kVsiListFreeOff + 0x604u) & 63u;
        vsiWr32(s->vsi, kVsiListFreeOff + 0x608u, (nextW - ((rIdx + 1u) & 63u)) & 63u);
        if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListFreeOff + 0x600u), 16u);
        for (uint32_t i = 0u; i < s->fbCount; ++i) {
            if (s->fbs[i].allocated && s->fbs[i].cookie == fbCookie) {
                s->fbs[i].inVcp = false;
                break;
            }
        }
    }
    if (requeue && s->inputDriven != 0u) {
        /* Never re-queue an FB that is still waiting unread inside list_disp! */
        for (uint32_t i = 0u; i < s->fbCount; ++i) s->fbs[i].inDisp = false;
        if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListDispOff), 0x610u);
        uint32_t dr = vsiRd32(s->vsi, kVsiListDispOff + 0x600u) & 63u;
        uint32_t dw = vsiRd32(s->vsi, kVsiListDispOff + 0x604u) & 63u;
        uint32_t dc = (dw - dr) & 63u;
        for (uint32_t n = 0u; n < dc && n < 64u; ++n) {
            uint64_t dcCookie = vsiRd64(s->vsi, kVsiListDispOff + ((dr + n) & 63u) * 24u);
            for (uint32_t i = 0u; i < s->fbCount; ++i) {
                if (s->fbs[i].allocated && s->fbs[i].cookie == dcCookie) s->fbs[i].inDisp = true;
            }
        }
        for (uint32_t i = 0u; i < s->fbCount; ++i) {
            if (s->fbs[i].allocated && !s->fbs[i].inVcp && !s->fbs[i].inDisp) {
                (void)queueFbToVcpLocked(s, cb, &s->fbs[i]);
            }
        }
    }
}

static void serviceAsyncMboxLocked(VdecIpiCbCtx *cb, uint32_t maxWaitMs) {
    if (!gVdec.mbox0.va) return;
    const uint64_t deadline = uptimeMs() + maxWaitMs;
    while (true) {
        const uint64_t now = uptimeMs();
        const uint32_t rem = (maxWaitMs > 0u && deadline > now) ? static_cast<uint32_t>(deadline - now) : 0u;
        VdecVcpIpiMsg rx = {};
        if (!mbox0RecvMsg(&rx, rem)) break;
        uint32_t msgId = 0u;
        memcpy(&msgId, rx.share_obj + 0x00u, 4u);
        if (handleVcpMemAllocShmIfNeeded(rx)) continue;
        if (msgId == VCP_IPIMSG_DEC_DONE) continue;
        VdecVcpIpiMsg rep = rx;
        uint32_t repId = 0u, repLen = 40u;
        int32_t st = 0;
        if (msgId == VCP_IPIMSG_DEC_LOCK_LAT || msgId == VCP_IPIMSG_DEC_LOCK_CORE) {
            const bool isLat = (msgId == VCP_IPIMSG_DEC_LOCK_LAT);
            st = vdecEnsureHwPower(isLat, !isLat) ? 0 : -1;
            repId = isLat ? AP_IPIMSG_DEC_LOCK_LAT_DONE : AP_IPIMSG_DEC_LOCK_CORE_DONE;
        } else if (msgId == VCP_IPIMSG_DEC_UNLOCK_LAT || msgId == VCP_IPIMSG_DEC_UNLOCK_CORE) {
            repId = (msgId == VCP_IPIMSG_DEC_UNLOCK_LAT) ? AP_IPIMSG_DEC_UNLOCK_LAT_DONE : AP_IPIMSG_DEC_UNLOCK_CORE_DONE;
        } else if (msgId == VCP_IPIMSG_DEC_WAITISR) {
            int32_t coreId = 0;
            memcpy(&coreId, rx.share_obj + 0x08u, 4u);
            st = vdecPollIrq(coreId, 500u) ? 0 : -1;
            repId = AP_IPIMSG_DEC_WAITISR_DONE;
        } else if (msgId == VCP_IPIMSG_DEC_MEM_ALLOC) {
            uint32_t mType = 0u, mLen = 0u;
            memcpy(&mType, rx.share_obj + 0x18u, 4u);
            memcpy(&mLen,  rx.share_obj + 0x1Cu, 4u);
            st = -1;
            uint64_t iova = 0ULL, pa = 0ULL, vaU64 = 0ULL;
            for (uint32_t k = 0u; k < kVdecMaxAllocs; ++k) {
                if (!gVdec.allocs[k].used) {
                    const bool mapHigh = (mType == 0u);
                    const uint32_t reqLen = (mType == 0u) ? ((mLen + 255u) & ~127u) : mLen;
                    const uint32_t ownerId = cb ? cb->ctxId : 0u;
                    if (vdecAllocDmaBuf(reqLen, mType, mapHigh, &gVdec.allocs[k], ownerId)) {
                        st = 0;
                        iova  = gVdec.allocs[k].iova;
                        pa    = gVdec.allocs[k].iova;
                        vaU64 = reinterpret_cast<uint64_t>(gVdec.allocs[k].va);
                        if (cb) ++cb->allocCount;
                    }
                    break;
                }
            }
            repId = AP_IPIMSG_DEC_MEM_ALLOC_ACK;
            memcpy(rep.share_obj + 0x20u, &iova, 8u);
            memcpy(rep.share_obj + 0x28u, &pa, 8u);
            memcpy(rep.share_obj + 0x30u, &vaU64, 8u);
            repLen = 64u;
        } else if (msgId == VCP_IPIMSG_DEC_MEM_FREE) {
            uint64_t iova = 0ULL, pa = 0ULL;
            memcpy(&iova, rx.share_obj + 0x20u, 8u);
            memcpy(&pa,   rx.share_obj + 0x28u, 8u);
            for (uint32_t k = 0u; k < kVdecMaxAllocs; ++k) {
                if (gVdec.allocs[k].used && (gVdec.allocs[k].iova == iova || gVdec.allocs[k].pa == pa)) {
                    vdecFreeDmaBuf(&gVdec.allocs[k]);
                    break;
                }
            }
            repId = AP_IPIMSG_DEC_MEM_FREE_DONE;
            repLen = 64u;
        } else if (msgId == VCP_IPIMSG_DEC_PUT_FB) {
            uint32_t rxCtxId = 0u;
            memcpy(&rxCtxId, rx.share_obj + 0x04u, 4u);
            VdecSession *targetS = findSessionByCtxIdLocked(rxCtxId);
            if (!targetS && cb) targetS = cb->session;
            if (cb && (!targetS || targetS == cb->session)) ++cb->putFbCount;
            if (targetS) {
                const bool isFlushing = (cb && cb->session == targetS && cb->flushing);
                drainFreeBsListLocked(targetS);
                if (isFlushing) drainDispListDiscardLocked(targetS);
                reclaimFreeFbsLocked(targetS, cb, false);
            }
            repId = AP_IPIMSG_DEC_PUT_FB_DONE;
        } else {
            continue;
        }
        uint32_t replyCtxId = 0u;
        memcpy(&replyCtxId, rx.share_obj + 0x04u, 4u);
        if (replyCtxId == 0u && cb) replyCtxId = cb->ctxId;
        memcpy(rep.share_obj + 0x00u, &repId, 4u);
        memcpy(rep.share_obj + 0x04u, &replyCtxId, 4u);
        memcpy(rep.share_obj + 0x08u, &st, 4u);
        rep.id = VDEC_VCP_IPI_ID_COMMON;
        rep.len = repLen;
        (void)mbox0SendWords(reinterpret_cast<const uint32_t *>(&rep), (repLen + 11u) >> 2, 200u);
        if (msgId == VCP_IPIMSG_DEC_PUT_FB && !(cb && cb->flushing)) {
            if (!cb || !cb->session || replyCtxId == 0u || replyCtxId == cb->session->ctxId) break;
        }
    }
}

static bool popDispFrameLocked(VdecSession *s, VdecIpiCbCtx *cb, task_t task,
                               uint64_t dstYVa, uint32_t dstYSize,
                               uint64_t dstUVVa, uint32_t dstUVSize,
                               Tb375fcVdecDecodeOut *out) {
    if (!s || !s->vsi || !out) return false;
    uint32_t rIdx = 0u, wIdx = 0u, cnt = 0u;
    uint64_t fbCookie = 0ULL, fbTs = 0ULL;
    VdecFbSlot *slot = nullptr;
    /* v20ai: Skip any FB_ST_NO_GENERATED (reserved != 0, stock vdec_vcp_if.c:1665) entries so VCP
     * unrendered/flush slots NEVER emit stale frames out of order (ghost/flash fix). */
    for (uint32_t skipGuard = 0u; skipGuard < 64u; ++skipGuard) {
        if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListDispOff), 0x610u);
        rIdx = vsiRd32(s->vsi, kVsiListDispOff + 0x600u) & 63u;
        wIdx = vsiRd32(s->vsi, kVsiListDispOff + 0x604u) & 63u;
        cnt  = (wIdx - rIdx) & 63u;
        if (cnt == 0u) {
            if (vsiRd32(s->vsi, kVsiListDispOff + 0x608u) != 0u) {
                vsiWr32(s->vsi, kVsiListDispOff + 0x608u, 0u);
            }
            out->disp_ready = 0u;
            out->disp_more  = 0u;
            return false;
        }
        fbCookie = vsiRd64(s->vsi, kVsiListDispOff + rIdx * 24u + 0x00u);
        fbTs     = vsiRd64(s->vsi, kVsiListDispOff + rIdx * 24u + 0x08u);
        const uint32_t fbReserved = vsiRd32(s->vsi, kVsiListDispOff + rIdx * 24u + 0x14u);
        slot = nullptr;
        for (uint32_t i = 0u; i < s->fbCount; ++i) {
            if (s->fbs[i].allocated && s->fbs[i].cookie == fbCookie) {
                slot = &s->fbs[i];
                break;
            }
        }
        if (fbReserved != 0u) {
            const uint32_t nextR = (rIdx + 1u) & 63u;
            vsiWr32(s->vsi, kVsiListDispOff + 0x600u, nextR);
            const uint32_t liveW = vsiRd32(s->vsi, kVsiListDispOff + 0x604u) & 63u;
            vsiWr32(s->vsi, kVsiListDispOff + 0x608u, (liveW - nextR) & 63u);
            if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListDispOff + 0x600u), 16u);
            ++s->noGenSkips;
            if (slot) {
                slot->inDisp = false;
                if (!slot->inVcp && s->inputDriven != 0u) {
                    (void)queueFbToVcpLocked(s, cb, slot);
                }
            }
            continue;
        }
        break;
    }
    const bool useMml = gVdec.mmlReady && s->picW >= 2u && s->picH >= 2u &&
        (s->layoutMode == 8u || s->fourcc == kFourccN12h || s->fourcc == kFourccP01h ||
         (s->bitdepth <= 8u && s->bufW >= 64u && s->bufH >= 64u && s->fbSz0 > s->bufW * s->bufH));
    const uint32_t outW = (s->picW + 1u) & ~1u;
    const uint32_t outH = (s->picH + 1u) & ~1u;
    const uint32_t linStr = (outW + 15u) & ~15u;
    const uint32_t yNeed = useMml ? (linStr * outH) : s->fbSz0;
    const uint32_t cNeed = useMml ? (linStr * (outH >> 1)) : ((s->numPlanes > 1u) ? s->fbSz1 : 0u);
    out->y_bytes  = yNeed;
    out->uv_bytes = cNeed;

    /* If caller passed no output buffer (or too small), peek without popping so caller can resize and POLL! */
    if (!slot || dstYVa == 0ULL || dstYSize < yNeed || (cNeed > 0u && (dstUVVa == 0ULL || dstUVSize < cNeed))) {
        out->disp_ready = 0u;
        out->disp_more  = cnt;
        return false;
    }

    /* v20ah: Advance read_idx and recompute live occupancy from (wIdx - nextR) & 63! */
    const uint32_t nextR = (rIdx + 1u) & 63u;
    vsiWr32(s->vsi, kVsiListDispOff + 0x600u, nextR);
    const uint32_t liveW = vsiRd32(s->vsi, kVsiListDispOff + 0x604u) & 63u;
    cnt = (liveW - nextR) & 63u;
    vsiWr32(s->vsi, kVsiListDispOff + 0x608u, cnt);
    if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListDispOff + 0x600u), 16u);

    bool ok = false;
    if (useMml) {
        if (!s->mmlY.used || s->mmlY.size < yNeed || !s->mmlC.used || s->mmlC.size < cNeed) {
            vdecFreeDmaBuf(&s->mmlY);
            vdecFreeDmaBuf(&s->mmlC);
            if (vdecAllocDmaBuf(yNeed, 1u, false, &s->mmlY, s->ctxId) &&
                vdecAllocDmaBuf(cNeed, 1u, false, &s->mmlC, s->ctxId)) {
                cacheFlushRange(s->mmlY.va, yNeed);
                cacheFlushRange(s->mmlC.va, cNeed);
                s->mmlStride = linStr;
                s->mmlH = outH;
            } else {
                vdecFreeDmaBuf(&s->mmlY);
                vdecFreeDmaBuf(&s->mmlC);
            }
        }
        if (s->mmlY.used && s->mmlC.used) {
            const uint64_t cIova = (s->numPlanes > 1u && slot->c.used) ? slot->c.iova : 0ULL;
            if (mmlConvertHyfbcToNv12(slot->y.iova, cIova, s->bufW, s->bufH, s->picW, s->picH,
                                      s->bitdepth ? s->bitdepth : 8u,
                                      s->mmlY.iova, s->mmlC.iova, linStr, s->framesOut == 0u)) {
                cacheFlushRange(s->mmlY.va, yNeed);
                cacheFlushRange(s->mmlC.va, cNeed);
                if (s->framesOut == 0u) {
                    uint32_t yNz = 0u, cNz = 0u;
                    uint64_t ySum = 0ULL, cSum = 0ULL;
                    uint8_t yMn = 255u, yMx = 0u, cMn = 255u, cMx = 0u;
                    for (uint32_t i = 0u; i < yNeed; i += 4u) {
                        uint8_t v = s->mmlY.va[i];
                        if (v) ++yNz;
                        ySum += v;
                        if (v < yMn) yMn = v;
                        if (v > yMx) yMx = v;
                    }
                    for (uint32_t i = 0u; i < cNeed; i += 4u) {
                        uint8_t v = s->mmlC.va[i];
                        if (v) ++cNz;
                        cSum += v;
                        if (v < cMn) cMn = v;
                        if (v > cMx) cMx = v;
                    }
                    uint32_t rawCNz = 0u;
                    if (slot->c.used && slot->c.va) {
                        cacheFlushRange(slot->c.va, slot->c.size < 16384u ? slot->c.size : 16384u);
                        const uint32_t n = slot->c.size < 16384u ? slot->c.size : 16384u;
                        for (uint32_t i = 0u; i < n; ++i) if (slot->c.va[i]) ++rawCNz;
                    }
                    IOLog("Tb375fcVdec: [s=%u] f0 Y(%u..%u avg=%llu nz=%u/%u) UV(%u..%u avg=%llu nz=%u/%u) rawC16kNz=%u\n",
                          s->sessionId, yMn, yMx, (unsigned long long)(ySum / ((yNeed >> 2) ? (yNeed >> 2) : 1u)), yNz, yNeed >> 2,
                          cMn, cMx, (unsigned long long)(cSum / ((cNeed >> 2) ? (cNeed >> 2) : 1u)), cNz, cNeed >> 2, rawCNz);
                    dumpMdpIommuFaults("s_f0");
                }
                /* v20ar (T9): Release global gVdec.apiLock during multi-MB userspace copyout so
                 * concurrent VDEC sessions (e.g. Safari multi-video feed) overlap VCP HW decode. */
                uint8_t *copyY = s->mmlY.va;
                uint8_t *copyC = s->mmlC.va;
                ++s->copyoutActive;
                IOLockUnlock(gVdec.apiLock);
                ok = copyToUserTask(task, dstYVa, copyY, yNeed) &&
                     copyToUserTask(task, dstUVVa, copyC, cNeed);
                IOLockLock(gVdec.apiLock);
                --s->copyoutActive;
                out->fourcc = kFourccNv12;
                out->buf_w  = linStr;
                out->buf_h  = outH;
            }
        }
    } else {
        cacheFlushRange(slot->y.va, yNeed);
        uint8_t *copyY = slot->y.va;
        uint8_t *copyC = (cNeed > 0u && slot->c.used) ? slot->c.va : nullptr;
        if (copyC) cacheFlushRange(copyC, cNeed);
        ++s->copyoutActive;
        IOLockUnlock(gVdec.apiLock);
        ok = copyToUserTask(task, dstYVa, copyY, yNeed);
        if (ok && copyC) {
            ok = copyToUserTask(task, dstUVVa, copyC, cNeed);
        }
        IOLockLock(gVdec.apiLock);
        --s->copyoutActive;
    }
    slot->inDisp = false;
    if (!slot->inVcp && s->inputDriven != 0u) {
        (void)queueFbToVcpLocked(s, cb, slot);
    }
    out->disp_ready  = ok ? 1u : 0u;
    out->disp_more   = cnt;
    out->disp_pts_ns = fbTs;
    if (ok) ++s->framesOut;
    return ok;
}

static bool ensureSessionFbsLocked(VdecSession *s, VdecIpiCbCtx *cb) {
    if (!s || s->fbSz0 == 0u || s->fbSz0 > 32u * 1024u * 1024u || s->fbSz1 > 16u * 1024u * 1024u) {
        return false;
    }
    uint32_t want = s->dpbSz + 3u;
    if (want < 4u) want = 4u;
    if (want > kVdecMaxDpbFbs) want = kVdecMaxDpbFbs;
    /* Cap total per-session DPB memory to ~144 MiB on 7 GiB iPadOS */
    const uint64_t perFb = static_cast<uint64_t>(s->fbSz0) + s->fbSz1;
    while (want > 4u && perFb * want > 144ULL * 1024ULL * 1024ULL) --want;

    const uint32_t totalFbSz = s->fbSz0 + ((s->numPlanes > 1u && s->fbSz1 > 0u) ? s->fbSz1 : 0u);
    if (s->fbCount >= want && s->fbs[0].y.size >= totalFbSz &&
        (s->numPlanes < 2u || s->fbSz1 == 0u ||
         (s->fbs[0].c.used && s->fbs[0].c.iova == s->fbs[0].y.iova + s->fbSz0 && s->fbs[0].c.size >= s->fbSz1))) {
        return true;
    }
    freeSessionFbsLocked(s);
    for (uint32_t i = 0u; i < want; ++i) {
        VdecFbSlot &slot = s->fbs[i];
        /* v20ad: MT6897 VDEC HyFBC HW requires Y and UV packed contiguously in IOVA (cIova == yIova + fbSz0)! */
        if (!vdecAllocDmaBuf(totalFbSz, 1u, false, &slot.y, s->ctxId)) break;
        if (s->numPlanes > 1u && s->fbSz1 > 0u) {
            slot.c.used        = true;
            slot.c.size        = s->fbSz1;
            slot.c.va          = slot.y.va + s->fbSz0;
            slot.c.pa          = slot.y.pa + s->fbSz0;
            slot.c.iova        = slot.y.iova + s->fbSz0;
            slot.c.desc        = nullptr;
            slot.c.dynStartIdx = 0xFFFFFFFFu;
        }
        slot.allocated = true;
        slot.index     = i;
        slot.cookie    = 0x5644454300000000ULL | (static_cast<uint64_t>(s->sessionId) << 16) | (i + 1u);
        ++s->fbCount;
    }
    if (s->fbCount < 2u) {
        freeSessionFbsLocked(s);
        return false;
    }
    if (s->inputDriven != 0u) {
        for (uint32_t i = 0u; i < s->fbCount; ++i) {
            (void)queueFbToVcpLocked(s, cb, &s->fbs[i]);
        }
    }
    IOLog("Tb375fcVdec: [s=%u] DPB allocated %u FBs (%ux%u buf=%ux%u sz=%u/%u fcc=0x%08x mode=%u/%u)\n",
          s->sessionId, s->fbCount, s->picW, s->picH, s->bufW, s->bufH,
          s->fbSz0, s->fbSz1, s->fourcc, s->inputDriven, s->outputAsync);
    return true;
}

static void fillDecodeOutMeta(const VdecSession *s, Tb375fcVdecDecodeOut *out) {
    const bool useMml = gVdec.mmlReady && s->picW >= 2u && s->picH >= 2u &&
        (s->layoutMode == 8u || s->fourcc == kFourccN12h || s->fourcc == kFourccP01h ||
         (s->bitdepth <= 8u && s->bufW >= 64u && s->bufH >= 64u && s->fbSz0 > s->bufW * s->bufH));
    const uint32_t outW = (s->picW + 1u) & ~1u;
    const uint32_t outH = (s->picH + 1u) & ~1u;
    const uint32_t linStr = (outW + 15u) & ~15u;
    out->pic_w    = s->picW;
    out->pic_h    = s->picH;
    out->buf_w    = useMml ? linStr : s->bufW;
    out->buf_h    = useMml ? outH : s->bufH;
    out->crop_l   = s->cropL;
    out->crop_t   = s->cropT;
    out->crop_w   = s->cropW;
    out->crop_h   = s->cropH;
    out->fourcc   = useMml ? kFourccNv12 : s->fourcc;
    out->bitdepth = s->bitdepth ? s->bitdepth : 8u;
    out->y_bytes  = useMml ? (linStr * outH) : s->fbSz0;
    out->uv_bytes = useMml ? (linStr * (outH >> 1)) : ((s->numPlanes > 1u) ? s->fbSz1 : 0u);
    out->dpb_size = s->dpbSz;
}

static void closeSessionLocked(VdecSession *s) {
    if (!s || !s->active) return;
    for (uint32_t w = 0u; w < 50u && s->copyoutActive > 0u; ++w) {
        IOLockUnlock(gVdec.apiLock);
        IOSleep(1);
        IOLockLock(gVdec.apiLock);
        if (!s->active) return;
    }
    VdecIpiCbCtx cb = { s->codecId, s->ctxId, 0u, 0u, 0u, s, true };
    bool deinitOk = true;
    if (s->vcuInst != 0ULL) {
        /* Stock mtk-vcodec-dec-v2.ko teardown sequence (mtk_vdec_reset_decoder -> vdec_vcp_deinit):
         * 1. Drain pending async callbacks
         * 2. AP_IPIMSG_DEC_FRAME_BUFFER(NULL) on IPI_ID_RESOURCE (2) when input_driven==2
         * 3. AP_IPIMSG_DEC_RESET(VDEC_FLUSH=0)
         * 4. Drain async callbacks + all 3 VSI rings (list_free_bs, list_disp, list_free)
         * 5. AP_IPIMSG_DEC_DEINIT (0xA002) */
        serviceAsyncMboxLocked(&cb, 0u);
        const bool fbFlOk = sendFbFlushToVcpLocked(s, &cb);
        uint8_t flMsg[24] = {};
        const uint32_t flId = AP_IPIMSG_DEC_RESET;
        const uint32_t flType = 0u; /* VDEC_FLUSH */
        memcpy(flMsg + 0x00u, &flId,       4u);
        memcpy(flMsg + 0x04u, &s->ctxId,   4u);
        memcpy(flMsg + 0x08u, &s->vcuInst, 8u);
        memcpy(flMsg + 0x10u, &flType,     4u);
        VdecVcpIpiMsg ack = {};
        const bool flOk = vdecTransactIpi(&cb, flMsg, sizeof(flMsg), VCP_IPIMSG_DEC_RESET_ACK, &ack, 2000u);
        serviceAsyncMboxLocked(&cb, 0u);
        drainFreeBsListLocked(s);
        drainDispListDiscardLocked(s);
        reclaimFreeFbsLocked(s, &cb, false);
        uint8_t deinitMsg[24] = {};
        const uint32_t deId = AP_IPIMSG_DEC_DEINIT;
        memcpy(deinitMsg + 0x00u, &deId,       4u);
        memcpy(deinitMsg + 0x04u, &s->ctxId,   4u);
        memcpy(deinitMsg + 0x08u, &s->vcuInst, 8u);
        deinitOk = vdecTransactIpi(&cb, deinitMsg, sizeof(deinitMsg), VCP_IPIMSG_DEC_DEINIT_ACK, &ack, 2000u);
        if (!fbFlOk || !flOk || !deinitOk) {
            IOLog("Tb375fcVdec: [s=%u] WARN close fbFlOk=%d flOk=%d deinitOk=%d (quarantining DMA buffers to protect VCP MMU)\n",
                  s->sessionId, fbFlOk ? 1 : 0, flOk ? 1 : 0, deinitOk ? 1 : 0);
        }
    }
    if (deinitOk) {
        freeSessionFbsLocked(s);
        vdecFreeDmaBuf(&s->mmlY);
        vdecFreeDmaBuf(&s->mmlC);
        for (uint32_t bi = 0u; bi < 8u; ++bi) {
            vdecFreeDmaBuf(&s->bs[bi]);
            s->bsInVcp[bi] = false;
        }
        for (uint32_t k = 0u; k < kVdecMaxAllocs; ++k) {
            if (gVdec.allocs[k].used && gVdec.allocs[k].ownerCtxId == s->ctxId) {
                vdecFreeDmaBuf(&gVdec.allocs[k]);
            }
        }
    } else {
        /* Never unmap live IOMMU pages while VCP may still touch them! Keep mapped & clear ownership. */
        vdecFreeDmaBuf(&s->mmlY);
        vdecFreeDmaBuf(&s->mmlC);
    }
    IOLog("Tb375fcVdec: [s=%u] closed codec=%u in=%u out=%u noGen=%u deinitOk=%d\n",
          s->sessionId, s->codecId, s->framesIn, s->framesOut, s->noGenSkips, deinitOk ? 1 : 0);
    memset(s, 0, sizeof(*s));
}

static void vdecM1Worker(void * /*param*/, wait_result_t /*wr*/) {
    IOSleep(250);
    IOLog("Tb375fcVdec: M1 VCP RV55 bring-up worker starting (vdec=%u)\n", gVdec.bootArgMode);

    /* 0. Ensure PD[7] MMINFRA + PD[8] MM_PROC_DORMANT + mmup clock + bus-protect are cleanly enabled
     *    BEFORE touching any 0x1EA0xxxx / 0x1ECxxxxx VCP MMIO (prevents AXI SError!). */
    if (!powerOnVcpDomainSafe()) {
        IOLog("Tb375fcVdec: ABORTING before VCP MMIO because PD7/PD8 power-guard did not confirm ON\n");
        gVdec.status.probe_completed = true;
        return;
    }

    /* 1. Map VCP MMIO windows before enabling DevAPC/PM (no reads yet!). */
    if (!mapMmio(MT6897_VCP_SRAM_PHYS, MT6897_VCP_SRAM_SIZE, &gVdec.sram) ||
        !mapMmio(MT6897_VCP_CFGREG_PHYS, MT6897_VCP_CFGREG_SIZE, &gVdec.cfg) ||
        !mapMmio(MT6897_VCP_CFGREG_CORE0_PHYS, MT6897_VCP_CFGREG_CORE0_SIZE, &gVdec.core0) ||
        !mapMmio(MT6897_VCP_INTC_CORE0_PHYS, MT6897_VCP_INTC_CORE0_SIZE, &gVdec.intc0) ||
        !mapMmio(MT6897_VCP_PWR_CTL_PHYS, MT6897_VCP_PWR_CTL_SIZE, &gVdec.pwrCtl) ||
        !mapMmio(MT6897_VCP_MBOX0_PHYS, MT6897_VCP_MBOX_MAP_SIZE, &gVdec.mbox0) ||
        !mapMmio(MT6897_VCP_MBOX1_PHYS, MT6897_VCP_MBOX_MAP_SIZE, &gVdec.mbox1) ||
        !mapMmio(MT6897_VCP_MBOX3_PHYS, MT6897_VCP_MBOX_MAP_SIZE, &gVdec.mbox3)) {
        IOLog("Tb375fcVdec: MMIO map failed\n");
        unmapMmio(&gVdec.sram);
        unmapMmio(&gVdec.cfg);
        unmapMmio(&gVdec.core0);
        unmapMmio(&gVdec.intc0);
        unmapMmio(&gVdec.pwrCtl);
        unmapMmio(&gVdec.mbox0);
        unmapMmio(&gVdec.mbox1);
        gVdec.status.probe_completed = true;
        return;
    }

    /* 2. Allocate contiguous 1 MiB-aligned shared memory arena (<4 GiB, 4 MiB mapped via ARM_V7S).
     * Request kIOMapWriteCombineCache at allocation time so XNU pmap sets VM_WIMG_WCOMB (PROT_NORMAL_NC),
     * matching stock vcp.ko and preventing cached-alias staleness or 64B dc civac ring clobber! */
    gVdec.arenaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
        static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
        static_cast<IOOptionBits>(kIOMapWriteCombineCache),
        kVcpSharedMapBytes,
        0x00000000FFF00000ULL);
    if (!gVdec.arenaDesc) {
        gVdec.arenaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            kVcpSharedMapBytes,
            0x00000000FFF00000ULL);
    }
    if (!gVdec.arenaDesc) {
        gVdec.arenaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            kVcpSharedMapBytes,
            0x00000000FFFFF000ULL);
    }
    if (!gVdec.arenaDesc || gVdec.arenaDesc->prepare() != kIOReturnSuccess) {
        IOLog("Tb375fcVdec: failed to allocate %u B contiguous shared arena\n", kVcpSharedMapBytes);
        if (gVdec.arenaDesc) { gVdec.arenaDesc->release(); gVdec.arenaDesc = nullptr; }
        gVdec.status.probe_completed = true;
        return;
    }
    gVdec.arenaVa = static_cast<uint8_t *>(gVdec.arenaDesc->getBytesNoCopy());
    IOByteCount segLen = 0;
    gVdec.arenaPa = static_cast<uint64_t>(gVdec.arenaDesc->getPhysicalSegment(0, &segLen));
    gVdec.arenaIova = gVdec.arenaPa;
    memset(gVdec.arenaVa, 0, kVcpSharedMapBytes);
    cacheFlushRange(gVdec.arenaVa, kVcpSharedMapBytes);
    /* Create a UNIQUE uncached/write-combine kernel mapping (without kIOMapUnique, XNU's doMap
     * returns the existing cached kernel_task _buffer pointer!). */
    gVdec.arenaNcMap = gVdec.arenaDesc->createMappingInTask(
        kernel_task, 0, kIOMapAnywhere | kIOMapUnique | kIOMapWriteCombineCache);
    if (!gVdec.arenaNcMap ||
        static_cast<uintptr_t>(gVdec.arenaNcMap->getVirtualAddress()) == reinterpret_cast<uintptr_t>(gVdec.arenaVa)) {
        if (gVdec.arenaNcMap) { gVdec.arenaNcMap->release(); gVdec.arenaNcMap = nullptr; }
        gVdec.arenaNcDesc = IOMemoryDescriptor::withPhysicalAddress(
            gVdec.arenaPa, kVcpSharedMapBytes, kIODirectionInOut);
        if (gVdec.arenaNcDesc) {
            gVdec.arenaNcMap = gVdec.arenaNcDesc->createMappingInTask(
                kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            if (!gVdec.arenaNcMap) {
                gVdec.arenaNcMap = gVdec.arenaNcDesc->createMappingInTask(
                    kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
            }
        }
    }
    gVdec.arenaNcVa = gVdec.arenaNcMap
        ? reinterpret_cast<volatile uint8_t *>(static_cast<uintptr_t>(gVdec.arenaNcMap->getVirtualAddress()))
        : nullptr;
    IOLog("Tb375fcVdec: shared arena pa=0x%llx seg=%llu B (req=%u B va=0x%llx ncVa=0x%llx unique=%d)\n",
          (unsigned long long)gVdec.arenaPa, (unsigned long long)segLen, kVcpSharedMapBytes,
          (unsigned long long)reinterpret_cast<uintptr_t>(gVdec.arenaVa),
          (unsigned long long)reinterpret_cast<uintptr_t>(gVdec.arenaNcVa),
          (gVdec.arenaNcVa && reinterpret_cast<uintptr_t>(gVdec.arenaNcVa) != reinterpret_cast<uintptr_t>(gVdec.arenaVa)) ? 1 : 0);

    /* 2b. Initialize MDP-IOMMU (0x1E810000) ARM_V7S 34-bit IOVA table + secure bank 4 BEFORE VCP release! */
    initMdpIommuForVcp();

    /* 3. Enable VCP DevAPC / secure PM BEFORE touching VCP MMIO (vcp_enable_pm_clk order). */
    const SmcResult pmRes = mtkSmc(MTK_SIP_TINYSYS_VCP_PM, VCP_SMC_PM_ENABLE, 0ULL, 0ULL, 0ULL);
    gVdec.status.smc_pm_rc = pmRes.a0;
    IOLog("Tb375fcVdec: SMC MTK_SIP_TINYSYS_VCP_PM(1) -> a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx\n",
          (unsigned long long)pmRes.a0, (unsigned long long)pmRes.a1,
          (unsigned long long)pmRes.a2, (unsigned long long)pmRes.a3);
    if (pmRes.a0 == 0xFFFFFFFFFFFFFFFFULL) {
        IOLog("Tb375fcVdec: ABORTING because MTK_SIP_TINYSYS_VCP_PM returned NOT_SUPPORTED (-1)\n");
        gVdec.status.probe_completed = true;
        return;
    }

    /* 4. Probe initial VCP state and verify LK2+ATF SRAM image header. */
    const uint32_t sramW0 = rd32(gVdec.sram.va, 0x0000u);
    const uint32_t sramW1 = rd32(gVdec.sram.va, 0x0300u);
    const uint32_t sramW2 = rd32(gVdec.sram.va, 0x2000u);
    IOLog("Tb375fcVdec: SRAM probe [+0x0]=0x%08x [+0x300]=0x%08x [+0x2000]=0x%08x\n",
          sramW0, sramW1, sramW2);
    dumpVcpDiagnostics("pre_release");

    /* Optional read-only probe of VCP MMU remap (0x1E820000) & DISP/MDP IOMMU CTRL/PT_BASE.
     * NOTE (v20o-m1 live capture): 0x1E820000 is DevAPC-protected from NS-EL1 and triggers
     * SError (esr=0xbe000011 far=0x0). Strictly skip unless boot-arg vdec>=2! */
    if (gVdec.bootArgMode >= 2u) {
        MappedMmio mdpIommu = {}, dispIommu = {};
        if (mapMmio(MT6897_MDP_IOMMU_PHYS, 0x1000ULL, &mdpIommu) &&
            mapMmio(MT6897_DISP_IOMMU_PHYS, 0x1000ULL, &dispIommu)) {
            IOLog("Tb375fcVdec: IOMMU probe mdp(pt=0x%08x ctrl=0x%08x mis=0x%08x) disp(pt=0x%08x ctrl=0x%08x mis=0x%08x)\n",
                  rd32(mdpIommu.va, 0x000u), rd32(mdpIommu.va, 0x110u), rd32(mdpIommu.va, 0x048u),
                  rd32(dispIommu.va, 0x000u), rd32(dispIommu.va, 0x110u), rd32(dispIommu.va, 0x048u));
        }
        unmapMmio(&mdpIommu);
        unmapMmio(&dispIommu);
    }

    /* 5. Program R_CORE0_MEM_BASE/SIZE and release VCP RV55 reset via SMC 0xC200052C(3, 1). */
    const uint32_t ready0Bit = (1u << MT6897_MBOX1_READY0_PIN);
    const uint32_t ready1Bit = (1u << MT6897_MBOX3_READY1_PIN);
    const uint32_t logBit    = (1u << MT6897_MBOX3_LOGGER_PIN);
    const uint32_t vdecRxBit = (1u << MT6897_MBOX0_VDEC_RX_PIN);

    const uint32_t preMb1Clr = rd32(gVdec.mbox1.va, MT6897_MBOX_IRQ_CLR_OFF);
    if (preMb1Clr & ready0Bit) wr32(gVdec.mbox1.va, MT6897_MBOX_IRQ_CLR_OFF, ready0Bit);
    const uint32_t preMb3Clr = rd32(gVdec.mbox3.va, MT6897_MBOX_IRQ_CLR_OFF);
    if (preMb3Clr & (ready1Bit | logBit)) wr32(gVdec.mbox3.va, MT6897_MBOX_IRQ_CLR_OFF, preMb3Clr & (ready1Bit | logBit));
    const uint32_t preMb0Clr = rd32(gVdec.mbox0.va, MT6897_MBOX_IRQ_CLR_OFF);
    if (preMb0Clr & vdecRxBit) wr32(gVdec.mbox0.va, MT6897_MBOX_IRQ_CLR_OFF, vdecRxBit);

    const uint64_t busBase = gVdec.arenaIova ? gVdec.arenaIova : gVdec.arenaPa;
    const uint32_t encodedBase = encodeVcpPhys36(busBase);
    wr32(gVdec.core0.va, VCP_C0_MEM_BASE, encodedBase);
    wr32(gVdec.core0.va, VCP_C0_MEM_SIZE, kVcpSharedArenaSize);
    __asm__ volatile("dsb sy" ::: "memory");
    vcpSetClkSync();

    const uint64_t tReleaseMs = uptimeMs();
    const SmcResult rstRes = mtkSmc(MTK_SIP_TINYSYS_VCP_CONTROL,
                                    VCP_SMC_CTRL_RESET_RELEASE, 1ULL, 0ULL, 0ULL);
    gVdec.status.smc_reset_rc = rstRes.a0;
    IOLog("Tb375fcVdec: SMC MTK_SIP_TINYSYS_VCP_CONTROL(RESET_RELEASE=3, 1) -> a0=0x%llx a1=0x%llx\n",
          (unsigned long long)rstRes.a0, (unsigned long long)rstRes.a1);

    /* 6. Poll BOTH MBOX 1 IPI_IN_VCP_READY_0 (ipi=5, bit 0x2000) AND MBOX 3 IPI_IN_VCP_READY_1
     *    (ipi=26, bit 0x8000) — both register vcp_A_ready_ipi_handler in vcp_helper.c:3640-3644! */
    bool vcpReady = false;
    uint32_t readyPayload = 0u;
    uint32_t readyMbox = 0u;
    const uint64_t readyDeadline = tReleaseMs + kVcpReadyTimeoutMs;
    while (uptimeMs() < readyDeadline) {
        const uint32_t mb1St = rd32(gVdec.mbox1.va, MT6897_MBOX_IRQ_CLR_OFF);
        const uint32_t mb3St = rd32(gVdec.mbox3.va, MT6897_MBOX_IRQ_CLR_OFF);
        if ((mb3St & logBit) != 0u) {
            const uint32_t lw0 = rd32(gVdec.mbox3.va, 0x0060u);
            const uint32_t lw1 = rd32(gVdec.mbox3.va, 0x0064u);
            const uint32_t lw2 = rd32(gVdec.mbox3.va, 0x0068u);
            const uint32_t lw3 = rd32(gVdec.mbox3.va, 0x006Cu);
            const uint32_t lw4 = rd32(gVdec.mbox3.va, 0x0070u);
            const uint32_t lw5 = rd32(gVdec.mbox3.va, 0x0074u);
            wr32(gVdec.mbox3.va, MT6897_MBOX_IRQ_CLR_OFF, logBit);
            if (lw0 == 0x4C4F4701u) {
                gVdec.logDramAddr  = lw1;
                gVdec.logBufAddr   = lw2;
                gVdec.logStartAddr = lw3;
                gVdec.logEndAddr   = lw4;
                gVdec.logBufMaxLen = lw5;
                (void)mtkSmc(MTK_SIP_TINYSYS_VCP_CONTROL, VCP_SMC_CTRL_SET_LOG_INFO, lw2, lw4, lw5);
                if (lw1 + 4u <= MT6897_VCP_SRAM_SIZE) {
                    wr32(gVdec.sram.va, lw1, encodeVcpPhys36(busBase + kVcpMem2Off));
                }
            }
            IOLog("Tb375fcVdec: RX MBOX3 LOGGER_CTRL w0=0x%x dram=0x%x buf=0x%x s=0x%x e=0x%x max=0x%x\n",
                  lw0, lw1, lw2, lw3, lw4, lw5);
        }
        if ((mb1St & ready0Bit) != 0u) {
            readyPayload = rd32(gVdec.mbox1.va, MT6897_MBOX1_READY0_OFF);
            __asm__ volatile("dsb ld" ::: "memory");
            wr32(gVdec.mbox1.va, MT6897_MBOX_IRQ_CLR_OFF, ready0Bit);
            readyMbox = 1u;
            vcpReady = true;
            break;
        }
        if ((mb3St & ready1Bit) != 0u) {
            readyPayload = rd32(gVdec.mbox3.va, MT6897_MBOX3_READY1_OFF);
            __asm__ volatile("dsb ld" ::: "memory");
            wr32(gVdec.mbox3.va, MT6897_MBOX_IRQ_CLR_OFF, ready1Bit);
            readyMbox = 3u;
            vcpReady = true;
            break;
        }
        IOSleep(5);
    }
    if (vcpReady) {
        /* Exact handshake from vcp_A_notify_ws (vcp_helper.c:680): write 0xFF to VCP_TO_SPM_REG. */
        wr32(gVdec.cfg.va, VCP_CFG_VCP_TO_SPM_REG, 0x000000FFu);
        IOSleep(10);
        const uint32_t lateMb1 = rd32(gVdec.mbox1.va, MT6897_MBOX_IRQ_CLR_OFF);
        if (lateMb1 & ready0Bit) wr32(gVdec.mbox1.va, MT6897_MBOX_IRQ_CLR_OFF, ready0Bit);
        const uint32_t lateMb3 = rd32(gVdec.mbox3.va, MT6897_MBOX_IRQ_CLR_OFF);
        if (lateMb3 & logBit) wr32(gVdec.mbox3.va, MT6897_MBOX_IRQ_CLR_OFF, logBit);
    }

    const uint32_t elapsedMs = static_cast<uint32_t>(uptimeMs() - tReleaseMs);
    gVdec.status.vcp_ready        = vcpReady;
    gVdec.status.ready_sram_size  = readyPayload;
    gVdec.status.ready_elapsed_ms = elapsedMs;

    if (!vcpReady) {
        IOLog("Tb375fcVdec: VCP READY timeout after %u ms (no MBOX1 0x2000 or MBOX3 0x8000)\n", elapsedMs);
        dumpVcpDiagnostics("ready_timeout");
        dumpVcpTimeoutDetail();
        gVdec.status.probe_completed = true;
        return;
    }

    IOLog("Tb375fcVdec: VCP READY! mbox=%u elapsed=%ums payload=0x%x (expected=0x%x) VCP_TO_SPM=0xFF\n",
          readyMbox, elapsedMs, readyPayload, kVcpExpectedSramSize);
    dumpVcpDiagnostics("post_ready");

    /* 7. VDEC M1 capability ping: QUERY_CAP formats (id=8) and frame sizes (id=9) over MBOX 0. */
    const bool fmtOk = sendQueryCapPing(VDEC_GET_PARAM_CAP_FORMATS);
    const bool fsOk  = fmtOk ? sendQueryCapPing(VDEC_GET_PARAM_CAP_FRAMESIZES) : false;
    gVdec.status.query_cap_ok = fmtOk;

    IOLog("Tb375fcVdec: M1 complete: vcp_ready=%d query_fmt=%d(%u) query_fs=%d(%u)\n",
          vcpReady ? 1 : 0, fmtOk ? 1 : 0, gVdec.status.fmt_count,
          fsOk ? 1 : 0, gVdec.status.framesize_count);
    if (gVdec.status.fmt_count == 0u) {
        dumpMdpIommuFaults("qcap");
        scanArenaNonZero("qcap");
        dumpVcpSramLog("qcap");
    }

    /* 8. VDEC M2 live single-frame 128x128 H.264 IDR hardware decode self-test! */
    if (fmtOk || gVdec.bootArgMode >= 2u) {
        runM2H264SelfTest();
    }
    gVdec.status.probe_completed = true;
}

} /* anonymous namespace */

extern "C" void tb375fc_vdec_init_async(void) {
    if (__atomic_exchange_n(&gVdec.started, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }
    gVdec.allocs = static_cast<VdecDmaBuf *>(IOMallocZeroData(sizeof(VdecDmaBuf) * kVdecMaxAllocs));
    gVdec.sessions = static_cast<VdecSession *>(IOMallocZeroData(sizeof(VdecSession) * kVdecMaxSessions));
    gVdec.apiLock = IOLockAlloc();
    if (!gVdec.allocs || !gVdec.sessions || !gVdec.apiLock) {
        IOLog("Tb375fcVdec: failed to allocate VDEC tables/lock\n");
        return;
    }
    gVdec.nextSessionId = 1u;
    gVdec.nextCtxId = 2u; /* ctxId=1 used by M2 boot self-test */

    uint32_t vdecEn = 1u; /* M1 default-on (protected by PD7/PD8 power-guard); pass vdec=0 to disable */
    const bool hasArg = PE_parse_boot_argn("vdec", &vdecEn, sizeof(vdecEn));
    gVdec.bootArgMode = hasArg ? vdecEn : 1u;
    gVdec.status.boot_arg_mode = gVdec.bootArgMode;

    if (gVdec.bootArgMode == 0u) {
        IOLog("Tb375fcVdec: disabled via boot-arg vdec=0\n");
        return;
    }

    thread_t th = THREAD_NULL;
    if (kernel_thread_start(vdecM1Worker, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
        thread_deallocate(th);
    } else {
        IOLog("Tb375fcVdec: failed to spawn M1 worker thread\n");
    }
}

extern "C" bool tb375fc_vdec_get_m1_status(struct Tb375fcVdecM1Status *out) {
    if (!out) return false;
    memcpy(out, &gVdec.status, sizeof(*out));
    return gVdec.status.probe_completed;
}

extern "C" int32_t tb375fc_vdec_query(struct Tb375fcVdecQueryOut *out) {
    if (!out) return -22;
    memset(out, 0, sizeof(*out));
    out->abi_version     = TB375FC_VDEC_ABI_VERSION;
    out->ready           = (gVdec.status.probe_completed && gVdec.status.vcp_ready && gVdec.status.query_cap_ok) ? 1u : 0u;
    out->m2_passed       = gVdec.m2Passed ? 1u : 0u;
    out->codec_mask      = gVdec.codecMask;
    out->output_fourcc   = gVdec.nativeFourcc ? gVdec.nativeFourcc : 0x31324D4Du;
    out->max_width       = gVdec.maxWidth ? gVdec.maxWidth : 4096u;
    out->max_height      = gVdec.maxHeight ? gVdec.maxHeight : 2176u;
    out->fmt_count       = gVdec.status.fmt_count;
    out->framesize_count = gVdec.status.framesize_count;
    out->max_sessions    = kVdecMaxSessions;
    uint32_t active = 0u;
    if (gVdec.apiLock && gVdec.sessions) {
        IOLockLock(gVdec.apiLock);
        for (uint32_t i = 0u; i < kVdecMaxSessions; ++i) {
            if (gVdec.sessions[i].active) ++active;
        }
        IOLockUnlock(gVdec.apiLock);
    }
    out->active_sessions = active;
    return 0;
}

extern "C" int32_t tb375fc_vdec_open(void *owner, const struct Tb375fcVdecOpenIn *in, struct Tb375fcVdecOpenOut *out) {
    if (!in || !out) return -22;
    memset(out, 0, sizeof(*out));
    if (!gVdec.apiLock || !gVdec.sessions || !gVdec.allocs || !gVdec.status.probe_completed || !gVdec.status.vcp_ready || !gVdec.status.query_cap_ok) {
        out->status = -19;
        return -19;
    }
    if (in->codec_id == 0u || in->codec_id > 12u || (gVdec.codecMask && ((gVdec.codecMask & (1u << in->codec_id)) == 0u))) {
        out->status = -95;
        return -95;
    }

    IOLockLock(gVdec.apiLock);
    VdecSession *s = nullptr;
    for (uint32_t i = 0u; i < kVdecMaxSessions; ++i) {
        if (!gVdec.sessions[i].active) { s = &gVdec.sessions[i]; break; }
    }
    if (!s) {
        /* v20ak: Evict oldest idle session (>=20s without activity) before returning EBUSY (-16). */
        const uint64_t now = uptimeUs();
        VdecSession *victim = nullptr;
        for (uint32_t i = 0u; i < kVdecMaxSessions; ++i) {
            VdecSession *cand = &gVdec.sessions[i];
            if (!cand->active) continue;
            if (now >= cand->lastActivityUs && (now - cand->lastActivityUs) >= 20000000ULL) {
                if (!victim || cand->lastActivityUs < victim->lastActivityUs) {
                    victim = cand;
                }
            }
        }
        if (victim) {
            IOLog("Tb375fcVdec: evicting idle session s=%u (idle=%llums) for new open\n",
                  victim->sessionId, (unsigned long long)((now - victim->lastActivityUs) / 1000ULL));
            closeSessionLocked(victim);
            s = victim;
        }
    }
    if (!s) {
        IOLockUnlock(gVdec.apiLock);
        out->status = -16; /* EBUSY */
        return -16;
    }
    memset(s, 0, sizeof(*s));
    s->sessionId    = gVdec.nextSessionId++;
    if (s->sessionId == 0u) s->sessionId = gVdec.nextSessionId++;
    s->ctxId        = gVdec.nextCtxId++;
    s->codecId      = in->codec_id;
    s->owner        = owner;
    s->apInstCookie = 0x5644454310000000ULL | s->sessionId;

    VdecIpiCbCtx cb = { s->codecId, s->ctxId, 0u, 0u, 0u };
    /* Drain any stray unread async VCP messages from prior session before INIT */
    serviceAsyncMboxLocked(&cb, 0u);
    VdecApIpiInit initReq = {};
    initReq.msg_id       = AP_IPIMSG_DEC_INIT;
    initReq.ctx_id       = s->ctxId;
    initReq.ap_inst_addr = s->apInstCookie;
    VdecVcpIpiMsg ack = {};
    const bool ok = vdecTransactIpi(&cb, &initReq, sizeof(initReq), VCP_IPIMSG_DEC_INIT_ACK, &ack, 2500u);
    int32_t initSt = -5;
    uint64_t vcuInst = 0ULL;
    if (ok) {
        memcpy(&initSt,  ack.share_obj + 0x08u, 4u);
        memcpy(&vcuInst, ack.share_obj + 0x18u, 8u);
    }
    const uint64_t busBase = gVdec.arenaIova ? gVdec.arenaIova : gVdec.arenaPa;
    const uint64_t vsiOff = (vcuInst & 0x0FFFFFFFULL) - (busBase & 0x0FFFFFFFULL);
    if (!ok || initSt != 0 || vcuInst == 0ULL || vsiOff + kVsiSizeMin > kVcpMem0Size) {
        for (uint32_t k = 0u; k < kVdecMaxAllocs; ++k) {
            if (gVdec.allocs[k].used && gVdec.allocs[k].ownerCtxId == s->ctxId) {
                vdecFreeDmaBuf(&gVdec.allocs[k]);
            }
        }
        memset(s, 0, sizeof(*s));
        IOLockUnlock(gVdec.apiLock);
        out->status = initSt ? initSt : -5;
        return out->status;
    }

    s->active         = true;
    s->lastActivityUs = uptimeUs();
    s->vcuInst        = vcuInst;
    /* Bind VSI via boot-proven uncached arenaNcVa (matches stock vcp.ko PROT_NORMAL_NC),
     * or automatically fall back to cached arenaVa + targeted dc civac if M2 proved otherwise! */
    s->vsiIsNc = (gVdec.vsiTrulyNc && gVdec.arenaNcVa != nullptr);
    s->vsi     = s->vsiIsNc ? (gVdec.arenaNcVa + vsiOff)
                            : reinterpret_cast<volatile uint8_t *>(gVdec.arenaVa + vsiOff);
    if (!s->vsiIsNc) cacheFlushRange(gVdec.arenaVa + vsiOff, kVsiSizeMin);
    /* Clear any stale per-frame FB descriptors left in reused VSI slot before Pass 1 header parse. */
    vsiWr64(s->vsi, kVsiDecFbDma0Off, 0ULL);
    vsiWr64(s->vsi, kVsiDecFbDma1Off, 0ULL);
    vsiWr64(s->vsi, kVsiDecFbVaOff,   0ULL);
    vsiWr32(s->vsi, kVsiDecIndexOff,  0xFFu);
    if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + 0x0E80u), 0x180u);
    s->inputDriven = vsiRd8(s->vsi, kVsiInputDrivenOff);
    s->outputAsync = vsiRd8(s->vsi, kVsiOutputAsyncOff);
    s->lowPw       = vsiRd8(s->vsi, kVsiLowPwOff);
    out->status       = 0;
    out->session_id   = s->sessionId;
    out->input_driven = s->inputDriven;
    out->output_async = s->outputAsync;
    IOLog("Tb375fcVdec: [s=%u] opened codec=%u hint=%ux%u vsi_off=0x%llx nc=%d\n",
          s->sessionId, s->codecId, in->width_hint, in->height_hint, (unsigned long long)vsiOff, s->vsiIsNc ? 1 : 0);
    IOLockUnlock(gVdec.apiLock);
    return 0;
}

extern "C" int32_t tb375fc_vdec_decode(void *owner, void *userTask, const struct Tb375fcVdecDecodeIn *in, struct Tb375fcVdecDecodeOut *out) {
    if (!in || !out || !userTask) return -22;
    memset(out, 0, sizeof(*out));
    if (!gVdec.apiLock || in->bs_size == 0u || in->bs_size > kVdecMaxBsBytes || in->bs_user_va == 0ULL) {
        out->status = -22;
        return -22;
    }
    task_t task = reinterpret_cast<task_t>(userTask);
    IOLockLock(gVdec.apiLock);
    VdecSession *s = findSessionLocked(owner, in->session_id);
    if (!s) {
        IOLockUnlock(gVdec.apiLock);
        out->status = -2;
        return -2;
    }
    for (uint32_t w = 0u; w < 50u && s->copyoutActive > 0u; ++w) {
        IOLockUnlock(gVdec.apiLock);
        IOSleep(1);
        IOLockLock(gVdec.apiLock);
        s = findSessionLocked(owner, in->session_id);
        if (!s) {
            IOLockUnlock(gVdec.apiLock);
            out->status = -2;
            return -2;
        }
    }
    s->lastActivityUs = uptimeUs();
    if (&tb375fc_mali_note_vdec_activity) {
        tb375fc_mali_note_vdec_activity();
    }

    VdecIpiCbCtx cb = { s->codecId, s->ctxId, 0u, 0u, 0u, s, false };
    serviceAsyncMboxLocked(&cb, 0u);
    drainFreeBsListLocked(s);
    reclaimFreeFbsLocked(s, &cb, true);

    /* v20ai: 8-slot bitstream ring checked against list_free_bs (with mbox wait if all 8 busy)
     * so we NEVER overwrite an in-flight bitstream DMA buffer! */
    uint32_t pickSlot = s->bsIdx & 7u;
    bool foundFreeBs = false;
    for (uint32_t tries = 0u; tries < 8u; ++tries) {
        uint32_t cand = (s->bsIdx + tries) & 7u;
        if (!s->bsInVcp[cand]) {
            pickSlot = cand;
            foundFreeBs = true;
            break;
        }
    }
    if (!foundFreeBs) {
        serviceAsyncMboxLocked(&cb, 4u);
        drainFreeBsListLocked(s);
        for (uint32_t tries = 0u; tries < 8u; ++tries) {
            uint32_t cand = (s->bsIdx + tries) & 7u;
            if (!s->bsInVcp[cand]) {
                pickSlot = cand;
                break;
            }
        }
    }
    s->bsIdx = (pickSlot + 1u) & 7u;
    VdecDmaBuf &bs = s->bs[pickSlot];
    const uint32_t needBs = (in->bs_size + 4095u) & ~4095u;
    if (!bs.used || bs.size < needBs) {
        vdecFreeDmaBuf(&bs);
        uint32_t allocBs = needBs < 262144u ? 262144u : needBs;
        if (!vdecAllocDmaBuf(allocBs, 1u, true, &bs, s->ctxId)) {
            IOLockUnlock(gVdec.apiLock);
            out->status = -12;
            return -12;
        }
    }
    if (!copyFromUserTask(task, in->bs_user_va, bs.va, in->bs_size)) {
        IOLockUnlock(gVdec.apiLock);
        out->status = -14;
        return -14;
    }
    cacheFlushRange(bs.va, in->bs_size);

    auto submitOnce = [&](bool withFb, int32_t *stOut, uint32_t *chgOut, uint32_t *errOut) -> bool {
        const uint64_t bsCookie = 0x56444543B5000000ULL | (static_cast<uint64_t>(s->sessionId) << 8) | pickSlot;
        s->bsInVcp[pickSlot] = true;
        uint32_t qCnt = 0u;
        VdecFbSlot *pairFb = nullptr;
        for (uint32_t i = 0u; i < s->fbCount; ++i) {
            if (s->fbs[i].inVcp) ++qCnt;
            if (!pairFb && s->fbs[i].allocated && !s->fbs[i].inVcp && !s->fbs[i].inDisp) {
                pairFb = &s->fbs[i];
            }
        }
        vsiWr64(s->vsi, kVsiDecBsDmaOff, bs.iova);
        vsiWr64(s->vsi, kVsiDecBsVaOff,  bsCookie);
        /* Stock mtk_vdec_worker (0x12f3c) + vdec_vcp_decode (0xc364): on Pass 1 (!withFb) ALWAYS zero
         * vsi->dec fb fields so VCP never sees stale fb_va/fb_dma; once input_driven!=0 with FBs, leave them 0! */
        if (s->inputDriven == 0u || !withFb) {
            uint64_t fbCookie = 0ULL, yDma = 0ULL, cDma = 0ULL;
            uint32_t fbIdx = 0xFFu;
            if (withFb && pairFb) {
                fbCookie = pairFb->cookie;
                yDma     = pairFb->y.iova;
                cDma     = pairFb->c.used ? pairFb->c.iova : 0ULL;
                fbIdx    = pairFb->index;
                pairFb->inVcp = true;
            }
            vsiWr64(s->vsi, kVsiDecFbDma0Off, yDma);
            vsiWr64(s->vsi, kVsiDecFbDma1Off, cDma);
            vsiWr64(s->vsi, kVsiDecFbVaOff,   fbCookie);
            vsiWr32(s->vsi, kVsiDecIndexOff,  fbIdx);
        }
        vsiWr32(s->vsi, kVsiDecFbPlanesOff,  s->numPlanes ? s->numPlanes : 2u);
        vsiWr64(s->vsi, kVsiDecTimestampOff, in->pts_ns);
        vsiWr32(s->vsi, kVsiDecQueuedFbOff,  qCnt);
        vsiWr32(s->vsi, kVsiGenBufFdOff,     0xFFFFFFFFu);
        vsiWr32(s->vsi, kVsiGenBufSzOff,     0u);
        vsiWr32(s->vsi, kVsiMetaBufFdOff,    0xFFFFFFFFu);
        if (!s->vsiIsNc) {
            /* Flush ONLY dec/pic/gen_buf slices — NEVER flush VCP's 3 rings (0x0000..0x0E40)! */
            cacheFlushRange(const_cast<uint8_t *>(s->vsi + 0x0E80u), 0x180u);
            cacheFlushRange(const_cast<uint8_t *>(s->vsi + 0x2E00u), 0x080u);
        }

        VdecApIpiDecStart req = {};
        req.msg_id        = AP_IPIMSG_DEC_START;
        req.ctx_id        = s->ctxId;
        req.vcu_inst_addr = s->vcuInst;
        req.data[0]       = in->bs_size;
        req.data[1]       = bs.size;
        req.data[2]       = 0u;
        VdecVcpIpiMsg ack = {};
        if (!vdecTransactIpi(&cb, &req, sizeof(req), VCP_IPIMSG_DEC_START_ACK, &ack, 2500u)) {
            *stOut = -110;
            return false;
        }
        memcpy(stOut, ack.share_obj + 0x08u, 4u);
        readSessionPicInfoLocked(s);
        *chgOut = vsiRd32(s->vsi, kVsiDecChangedOff);
        *errOut = vsiRd32(s->vsi, kVsiDecErrMapOff);
        if (*stOut != 0 && ++s->errLogs <= 16u) {
            IOLog("Tb375fcVdec: [s=%u] START err #%u (in=%u) st=%d inDrv=%u withFb=%d bsIo=0x%llx bsSz=%u fbVa=0x%llx chg=0x%x err=0x%x\n",
                  s->sessionId, s->errLogs, s->framesIn, *stOut, s->inputDriven, withFb ? 1 : 0,
                  (unsigned long long)bs.iova, in->bs_size,
                  (unsigned long long)vsiRd64(s->vsi, kVsiDecFbVaOff), *chgOut, *errOut);
        }
        return true;
    };

    int32_t ackSt = 0;
    uint32_t chg = 0u, errMap = 0u;
    const bool hadFbs = (s->fbCount > 0u);
    if (!submitOnce(hadFbs && (in->flags & TB375FC_VDEC_DEC_FLAG_HEADER_ONLY) == 0u, &ackSt, &chg, &errMap)) {
        out->status = ackSt;
        IOLockUnlock(gVdec.apiLock);
        return ackSt;
    }

    /* Handle initial SPS/PPS resolution discovery or mid-stream VDEC_RES_CHANGE (bit 0). */
    if (ackSt == 0 && s->picW > 0u && s->picH > 0u && (!hadFbs || (chg & 1u) != 0u)) {
        if (ensureSessionFbsLocked(s, &cb) && (in->flags & TB375FC_VDEC_DEC_FLAG_HEADER_ONLY) == 0u) {
            uint32_t chg2 = 0u;
            (void)submitOnce(true, &ackSt, &chg2, &errMap);
            chg |= chg2;
        }
    }
    ++s->framesIn;

    /* For output_async=1, briefly service VCP callbacks so immediate frames land in list_disp. */
    if (!s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListDispOff + 0x600u), 16u);
    const uint32_t dispR = vsiRd32(s->vsi, kVsiListDispOff + 0x600u) & 63u;
    const uint32_t dispW = vsiRd32(s->vsi, kVsiListDispOff + 0x604u) & 63u;
    uint32_t dispCnt = (dispW - dispR) & 63u;
    if (ackSt == 0 && s->fbCount > 0u && dispCnt == 0u && s->outputAsync != 0u) {
        serviceAsyncMboxLocked(&cb, 3u);
    }
    drainFreeBsListLocked(s);
    reclaimFreeFbsLocked(s, &cb, true);

    out->status    = ackSt;
    out->src_chg   = chg;
    out->error_map = errMap;
    fillDecodeOutMeta(s, out);
    (void)popDispFrameLocked(s, &cb, task, in->dst_y_user_va, in->dst_y_size,
                             in->dst_uv_user_va, in->dst_uv_size, out);

    IOLockUnlock(gVdec.apiLock);
    return 0;
}

extern "C" int32_t tb375fc_vdec_poll(void *owner, void *userTask, const struct Tb375fcVdecPollIn *in, struct Tb375fcVdecDecodeOut *out) {
    if (!in || !out || !userTask || !gVdec.apiLock) return -22;
    memset(out, 0, sizeof(*out));
    task_t task = reinterpret_cast<task_t>(userTask);
    IOLockLock(gVdec.apiLock);
    VdecSession *s = findSessionLocked(owner, in->session_id);
    if (!s) {
        IOLockUnlock(gVdec.apiLock);
        out->status = -2;
        return -2;
    }
    s->lastActivityUs = uptimeUs();
    VdecIpiCbCtx cb = { s->codecId, s->ctxId, 0u, 0u, 0u, s, false };
    serviceAsyncMboxLocked(&cb, 2u);
    drainFreeBsListLocked(s);
    reclaimFreeFbsLocked(s, &cb, true);
    fillDecodeOutMeta(s, out);
    (void)popDispFrameLocked(s, &cb, task, in->dst_y_user_va, in->dst_y_size,
                             in->dst_uv_user_va, in->dst_uv_size, out);
    IOLockUnlock(gVdec.apiLock);
    return 0;
}

extern "C" int32_t tb375fc_vdec_reset(void *owner, const struct Tb375fcVdecResetIn *in, struct Tb375fcVdecResetOut *out) {
    if (!in || !out || !gVdec.apiLock) return -22;
    memset(out, 0, sizeof(*out));
    IOLockLock(gVdec.apiLock);
    VdecSession *s = findSessionLocked(owner, in->session_id);
    if (!s) {
        IOLockUnlock(gVdec.apiLock);
        out->status = -2;
        return -2;
    }
    s->lastActivityUs = uptimeUs();
    const uint32_t drType = (in->drain_type <= 2u) ? in->drain_type : 0u;
    const bool isFlush = (drType == TB375FC_VDEC_RESET_FLUSH);
    VdecIpiCbCtx cb = { s->codecId, s->ctxId, 0u, 0u, 0u, s, isFlush };
    serviceAsyncMboxLocked(&cb, 0u);
    if (isFlush) {
        (void)sendFbFlushToVcpLocked(s, &cb);
    }
    uint8_t drMsg[24] = {};
    const uint32_t drId = AP_IPIMSG_DEC_RESET;
    memcpy(drMsg + 0x00u, &drId,       4u);
    memcpy(drMsg + 0x04u, &s->ctxId,   4u);
    memcpy(drMsg + 0x08u, &s->vcuInst, 8u);
    memcpy(drMsg + 0x10u, &drType,     4u);
    VdecVcpIpiMsg ack = {};
    const bool ok = vdecTransactIpi(&cb, drMsg, sizeof(drMsg), VCP_IPIMSG_DEC_RESET_ACK, &ack, 2500u);
    int32_t st = ok ? 0 : -110;
    if (ok) memcpy(&st, ack.share_obj + 0x08u, 4u);
    serviceAsyncMboxLocked(&cb, 0u);
    drainFreeBsListLocked(s);
    if (isFlush) {
        drainDispListDiscardLocked(s);
    }
    reclaimFreeFbsLocked(s, &cb, isFlush);
    if (s->vsi && !s->vsiIsNc) cacheFlushRange(const_cast<uint8_t *>(s->vsi + kVsiListDispOff + 0x600u), 16u);
    uint32_t dispCnt = 0u;
    if (s->vsi) {
        const uint32_t dispR = vsiRd32(s->vsi, kVsiListDispOff + 0x600u) & 63u;
        const uint32_t dispW = vsiRd32(s->vsi, kVsiListDispOff + 0x604u) & 63u;
        dispCnt = (dispW - dispR) & 63u;
    }
    out->status       = st;
    out->disp_pending = dispCnt;
    IOLockUnlock(gVdec.apiLock);
    return 0;
}

extern "C" int32_t tb375fc_vdec_close(void *owner, const struct Tb375fcVdecCloseIn *in) {
    if (!in || !gVdec.apiLock) return -22;
    IOLockLock(gVdec.apiLock);
    VdecSession *s = findSessionLocked(owner, in->session_id);
    if (s) closeSessionLocked(s);
    IOLockUnlock(gVdec.apiLock);
    return 0;
}

extern "C" void tb375fc_vdec_close_owner(void *owner) {
    if (!owner || !gVdec.apiLock || !gVdec.sessions) return;
    IOLockLock(gVdec.apiLock);
    for (uint32_t i = 0u; i < kVdecMaxSessions; ++i) {
        if (gVdec.sessions[i].active && gVdec.sessions[i].owner == owner) {
            closeSessionLocked(&gVdec.sessions[i]);
        }
    }
    IOLockUnlock(gVdec.apiLock);
}

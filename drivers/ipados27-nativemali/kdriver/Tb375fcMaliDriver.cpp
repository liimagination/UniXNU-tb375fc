/* SPDX-License-Identifier: MIT
 * TB375FC / MT6897 Mali-G615 (Arch 11.8 Valhall CSF v10) Kernel Driver + IOUserClient.
 *
 * Boot-arg gated:
 *   mali=4 : Bring up GPUEB + Mali-G615 + L2 + AS0 + mali_csffw.bin v2.5 MCU + GLB_PING,
 *            and publish IOService "Tb375fcMali" with panthor-compatible IOUserClient
 *            for multi-process in-process Mesa panvk (libvulkan_panfrost.dylib) + m2v!
 *
 * Multi-process scaling features:
 *   - Sets "NativeSandboxGrantAll"=true so all sandboxed macOS Metal clients can open Tb375fcMali.
 *   - On-demand 32-page (128 KiB) page-table chunks per MaliVm (instead of 16 MiB upfront).
 *   - Reserves kmem_io WriteCombine budget (24 MiB) for WindowServer; other clients + tiler heaps
 *     use zero-kmem_io pageable fTask descriptors.
 *   - Decouples software VMs/Groups from the 7 user hardware AS/CSG slots (AS1..AS7, CSG0..CSG6):
 *     WindowServer pins Slot 0 (AS1+CSG0) permanently; other processes share Slots 1..6 via clean
 *     drain+terminate LRU multiplexing, with monotonic software fence sequences.
 *   - Supports MALI_SEL_DEBUG_LOG (selector 14) for sandbox-safe userspace telemetry over CDC.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Tb375fcMaliABI.h"
#include "mali_csffw_embedded.h"
#include "../vdec/Tb375fcVdec.h"
#include "../vdec/Tb375fcVdecAbi.h"
extern "C" void tb375fc_mali_publish_agx_accelerator(void);

extern "C" {
struct vnode;
typedef struct vnode *vnode_t;
struct vfs_context;
typedef struct vfs_context *vfs_context_t;
struct ucred;
typedef struct ucred *kauth_cred_t;
struct proc;
typedef struct proc *proc_t;

vfs_context_t vfs_context_kernel(void);
kauth_cred_t  vfs_context_ucred(vfs_context_t ctx);
proc_t        vfs_context_proc(vfs_context_t ctx);
int  vnode_lookup(const char *path, int flags, vnode_t *vpp, vfs_context_t ctx);
int  vnode_put(vnode_t vp);
int  vnode_size(vnode_t vp, off_t *sizep, vfs_context_t ctx);
int  vn_rdwr(int rw, vnode_t vp, char *base, int len, off_t offset, int segflg,
             int ioflg, kauth_cred_t cred, int *aresid, proc_t p);
void proc_selfname(char *buf, int size);
}

#ifndef UIO_READ
#define UIO_READ 0
#endif
#ifndef UIO_SYSSPACE
#define UIO_SYSSPACE 2
#endif

class Tb375fcMaliUserClient;

namespace {

static int sMaliShortSleepEvent = 0;

/* Non-coalesced microsecond wait: avoids XNU IOSleep(1) 1.5-4 ms timer coalescing slack
 * while yielding the CPU core cleanly instead of spinning 1.5 ms in IODelay(). */
static inline void maliShortSleepUs(uint32_t us) {
    assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&sMaliShortSleepEvent),
                                    THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,
                                    us, 0, kMicrosecondScale);
    thread_block(THREAD_CONTINUE_NULL);
}

constexpr uint64_t MT6897_MALI_PHYS        = 0x13000000ULL;
constexpr uint64_t MT6897_MALI_MAP_SIZE    = 0x00200000ULL; /* 2 MiB: Control + MMU + MCU + Doorbells 0..23 */
constexpr uint64_t MT6897_GPUEB_GPR_PHYS   = 0x13C2F000ULL;
constexpr uint64_t MT6897_GPUEB_MBOX_PHYS  = 0x13C62000ULL;
constexpr uint64_t MT6897_MFG_RPC_PHYS     = 0x13F90000ULL;
constexpr uint64_t MT6897_GPUEB_DRAM_PHYS  = 0x7FE70000ULL;
constexpr uint32_t MT6897_GPUEB_DRAM_SIZE  = 0x4000u;

/* GPUEB GPR & MBOX0 */
constexpr uint32_t GPR_BASE_OFF   = 0x0D1Cu;
constexpr uint32_t GPR_LP_STATE   = 0x0028u;
constexpr uint32_t GPR_IPI_MAGIC  = 0x0034u;
constexpr uint32_t MBOX0_BASE_OFF = 0x0D80u;
constexpr uint32_t MBOX_CH_GPUFREQ = 1u;
constexpr uint32_t MBOX_GF_TX_OFF = 0x0010u;
constexpr uint32_t MBOX_GF_RX_OFF = 0x00E8u;
constexpr uint32_t MBOX_CTL_TX_STS = 0x00u;
constexpr uint32_t MBOX_CTL_IRQ_SET = 0x04u;
constexpr uint32_t MBOX_CTL_IRQ_CLR = 0x74u;
constexpr uint32_t MBOX_CTL_RX_STS  = 0x78u;

/* MFG_RPC */
constexpr uint32_t RPC_GHPM_CFG0_CON = 0x0800u;
constexpr uint32_t RPC_GHPM_ENABLE_M = (1u << 0);
constexpr uint32_t RPC_GHPM_ON_SEQ_M = (1u << 2);

/* GPUEB shared DRAM */
constexpr uint32_t GPUEB_MEM_MAGIC     = 0xBABADADAu;
constexpr uint32_t GF_REG_MAGIC        = 0x0000u;
constexpr uint32_t GF_REG_GPU_OPP_NUM  = 0x000Cu;
constexpr uint32_t GF_REG_POWER_COUNT  = 0x001Cu;
constexpr uint32_t GF_REG_FREQ_CUR_GPU   = 0x0044u;
constexpr uint32_t GF_REG_FREQ_CUR_STACK = 0x0048u;
constexpr uint32_t GF_REG_VOLT_CUR_GPU   = 0x005Cu;
constexpr uint32_t GF_REG_PWR_STATUS     = 0x0120u;
constexpr uint32_t CMD_INIT_SHARED_MEM      = 0u;
constexpr uint32_t CMD_GET_FREQ_BY_IDX      = 1u;
constexpr uint32_t CMD_POWER_CONTROL        = 6u;
constexpr uint32_t CMD_ACTIVE_SLEEP_CONTROL = 7u;
constexpr uint32_t CMD_COMMIT               = 8u;

/* Mali-G615 GPU control registers */
constexpr uint32_t GPU_ID_REG             = 0x0000u;
constexpr uint32_t GPU_L2_FEATURES        = 0x0004u;
constexpr uint32_t GPU_TILER_FEATURES     = 0x000Cu;
constexpr uint32_t GPU_MEM_FEATURES       = 0x0010u;
constexpr uint32_t GPU_MMU_FEATURES       = 0x0014u;
constexpr uint32_t GPU_AS_PRESENT         = 0x0018u;
constexpr uint32_t GPU_CSF_ID             = 0x001Cu;
constexpr uint32_t GPU_INT_RAWSTAT        = 0x0020u;
constexpr uint32_t GPU_INT_CLEAR          = 0x0024u;
constexpr uint32_t GPU_IRQ_RESET_DONE     = (1u << 8);
constexpr uint32_t GPU_CMD                   = 0x0030u;
constexpr uint32_t GPU_CMD_SOFT_RESET        = 0x0101u;
constexpr uint32_t GPU_CMD_CYCLE_COUNT_START = 0x0005u;
constexpr uint32_t GPU_STATUS                = 0x0034u;
constexpr uint32_t GPU_CYCLE_COUNT_LO        = 0x0090u;
constexpr uint32_t GPU_CYCLE_COUNT_HI        = 0x0094u;
constexpr uint32_t GPU_TIMESTAMP_LO          = 0x0098u;
constexpr uint32_t GPU_TIMESTAMP_HI          = 0x009Cu;
constexpr uint32_t GPU_THREAD_MAX_THREADS = 0x00A0u;
constexpr uint32_t GPU_THREAD_MAX_WG_SIZE = 0x00A4u;
constexpr uint32_t GPU_THREAD_MAX_BARRIER = 0x00A8u;
constexpr uint32_t GPU_THREAD_FEATURES    = 0x00ACu;
constexpr uint32_t GPU_TEX_FEATURES_0     = 0x00B0u;
constexpr uint32_t GPU_SHADER_PRESENT_LO  = 0x0100u;
constexpr uint32_t GPU_SHADER_PRESENT_HI  = 0x0104u;
constexpr uint32_t GPU_TILER_PRESENT_LO   = 0x0110u;
constexpr uint32_t GPU_TILER_PRESENT_HI   = 0x0114u;
constexpr uint32_t GPU_L2_PRESENT_LO      = 0x0120u;
constexpr uint32_t GPU_L2_PRESENT_HI      = 0x0124u;
constexpr uint32_t L2_READY_LO            = 0x0160u;
constexpr uint32_t L2_PWRON_LO            = 0x01A0u;
constexpr uint32_t GPU_COHERENCY_FEATURES = 0x0300u;
constexpr uint32_t GPU_COHERENCY_PROT     = 0x0304u;

constexpr uint32_t MCU_CONTROL         = 0x0700u;
constexpr uint32_t MCU_CONTROL_AUTO    = 2u;
constexpr uint32_t MCU_STATUS          = 0x0704u;

constexpr uint32_t JOB_INT_RAWSTAT     = 0x1000u;
constexpr uint32_t JOB_INT_CLEAR       = 0x1004u;
constexpr uint32_t JOB_INT_MASK        = 0x1008u;
constexpr uint32_t JOB_INT_GLOBAL_IF   = (1u << 31);

constexpr uint32_t MMU_INT_RAWSTAT     = 0x2000u;
constexpr uint32_t MMU_INT_CLEAR       = 0x2004u;
constexpr uint32_t MMU_INT_MASK        = 0x2008u;

/* MMU Address Space registers: AS(n) = 0x2400 + n * 0x40 */
static inline uint32_t AS_REG(uint32_t as, uint32_t off) { return 0x2400u + as * 0x40u + off; }
constexpr uint32_t AS_TRANSTAB_LO   = 0x00u;
constexpr uint32_t AS_MEMATTR_LO    = 0x08u;
constexpr uint32_t AS_LOCKADDR_LO   = 0x10u;
constexpr uint32_t AS_COMMAND       = 0x18u;
constexpr uint32_t AS_FAULTSTATUS   = 0x1Cu;
constexpr uint32_t AS_FAULTADDR_LO  = 0x20u;
constexpr uint32_t AS_FAULTADDR_HI  = 0x24u;
constexpr uint32_t AS_STATUS        = 0x28u;
constexpr uint32_t AS_TRANSCFG_LO   = 0x30u;

constexpr uint32_t AS_CMD_UPDATE    = 1u;
constexpr uint32_t AS_CMD_LOCK      = 2u;
constexpr uint32_t AS_CMD_UNLOCK    = 3u;
constexpr uint32_t AS_CMD_FLUSH_PT  = 4u;
constexpr uint32_t AS_CMD_FLUSH_MEM = 5u;

/* CSF Doorbells: DB 0 = Global (0x80000), DB n = 0x80000 + n * 0x10000 */
static inline uint32_t CSF_DOORBELL(uint32_t db) { return 0x80000u + db * 0x10000u; }
/* Valhall CSF User MMIO page: monotonic hardware flush ID register */
constexpr uint32_t CSF_GPU_LATEST_FLUSH_ID = 0x10000u;

struct __attribute__((packed)) GfIpiMsg {
    uint32_t magic, cmd, target, reserved;
    union {
        int32_t  return_value;
        uint32_t power_state;
        struct __attribute__((packed)) { uint64_t base; uint32_t size; uint32_t pad; } shared_mem;
        uint32_t raw[4];
    } u;
};

struct MappedPage {
    IOMemoryDescriptor *desc;
    IOMemoryMap        *map;
    uintptr_t           va;
};

static bool mapMmio(uint64_t phys, uint64_t size, MappedPage *out) {
    out->desc = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
    if (!out->desc) return false;
    out->map = out->desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!out->map) { out->desc->release(); out->desc = nullptr; return false; }
    out->va = static_cast<uintptr_t>(out->map->getVirtualAddress());
    return out->va != 0;
}
static void unmapMmio(MappedPage *p) {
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
static inline void wr64(uintptr_t base, uint32_t off, uint64_t val) {
    wr32(base, off, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
    wr32(base, off + 4u, static_cast<uint32_t>(val >> 32));
}
static inline void upd32(uintptr_t base, uint32_t off, uint32_t mask, uint32_t val) {
    wr32(base, off, (rd32(base, off) & ~mask) | (val & mask));
}

static inline bool procNameContains(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    for (const char *h = hay; *h; ++h) {
        const char *a = h;
        const char *b = needle;
        while (*a && *b && *a == *b) { ++a; ++b; }
        if (*b == '\0') return true;
    }
    return false;
}

static inline void zeroNoDcZva(void *ptr, size_t len) {
    if (!ptr || len == 0) return;
    volatile uint64_t *p64 = reinterpret_cast<volatile uint64_t *>(ptr);
    size_t nq = len >> 3;
    size_t i = 0;
    for (; i + 8u <= nq; i += 8u) {
        p64[i + 0u] = 0; p64[i + 1u] = 0; p64[i + 2u] = 0; p64[i + 3u] = 0;
        p64[i + 4u] = 0; p64[i + 5u] = 0; p64[i + 6u] = 0; p64[i + 7u] = 0;
    }
    for (; i < nq; ++i) p64[i] = 0;
    volatile uint8_t *p8 = reinterpret_cast<volatile uint8_t *>(ptr) + (nq << 3);
    for (size_t r = 0; r < (len & 7u); ++r) p8[r] = 0;
}

static void cacheFlushRange(const void *addr, size_t len) {
    if (!addr || !len) return;
    uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~63ULL;
    uintptr_t end   = (reinterpret_cast<uintptr_t>(addr) + len + 63ULL) & ~63ULL;
    for (uintptr_t p = start; p < end; p += 64ULL) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint8_t *loadMaliFwFromVfs(size_t *len_out) {
    /* Load embedded TB375FC Valhall CSF v2.5 firmware directly from kernel .rodata (zero VFS race). */
    const size_t sz = static_cast<size_t>(kTb375fcMaliCsfFwSize);
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(sz));
    if (!buf) return nullptr;
    memcpy(buf, kTb375fcMaliCsfFwData, sz);
    *len_out = sz;
    IOLog("Tb375fcMali: loaded embedded mali_csffw.bin (%zu B, magic=0x%x)\n",
          sz, *reinterpret_cast<const uint32_t *>(buf));
    return buf;
}

static int gpuebSendGfIpi(uintptr_t mboxDataVa, uintptr_t mboxCtlVa, const GfIpiMsg &tx, GfIpiMsg *rx) {
    const uint32_t chBit = (1u << MBOX_CH_GPUFREQ);
    if (rd32(mboxCtlVa, MBOX_CTL_RX_STS) & chBit) wr32(mboxCtlVa, MBOX_CTL_IRQ_CLR, chBit);
    const uint32_t *words = reinterpret_cast<const uint32_t *>(&tx);
    for (uint32_t i = 0; i < 8u; ++i) wr32(mboxDataVa, MBOX_GF_TX_OFF + i * 4u, words[i]);
    wr32(mboxCtlVa, MBOX_CTL_IRQ_SET, chBit);
    for (int i = 0; i < 2000; ++i) {
        if ((rd32(mboxCtlVa, MBOX_CTL_TX_STS) & chBit) == 0u) break;
        IODelay(10);
    }
    for (int i = 0; i < 5000; ++i) {
        if ((rd32(mboxCtlVa, MBOX_CTL_RX_STS) & chBit) != 0u) {
            uint32_t *out = reinterpret_cast<uint32_t *>(rx);
            for (uint32_t j = 0; j < 8u; ++j) out[j] = rd32(mboxDataVa, MBOX_GF_RX_OFF + j * 4u);
            wr32(mboxCtlVa, MBOX_CTL_IRQ_CLR, chBit);
            return 0;
        }
        IODelay(10);
    }
    return -1;
}

/* ---- Mali CSF v2.5 Firmware Shared-Memory Interfaces (aligned with panthor_fw.h) ---- */
constexpr uint32_t CSF_SHARED_BASE_VA         = 0x04000000u;
constexpr uint32_t CSF_GROUP_CONTROL_OFFSET   = 0x1000u;
constexpr uint32_t CSF_STREAM_CONTROL_OFFSET  = 0x40u;

constexpr uint32_t GLB_CFG_PROGRESS_TIMER     = (1u << 1);
constexpr uint32_t GLB_CFG_ALLOC_EN           = (1u << 2);
constexpr uint32_t GLB_CFG_POWEROFF_TIMER     = (1u << 3);
constexpr uint32_t GLB_COUNTER_EN             = (1u << 7);
constexpr uint32_t GLB_IDLE_EN                = (1u << 10);

constexpr uint32_t CSG_STATE_MASK             = 0x7u;
constexpr uint32_t CSG_STATE_TERMINATE        = 0u;
constexpr uint32_t CSG_STATE_START            = 1u;
constexpr uint32_t CSG_STATE_SUSPEND          = 2u;
constexpr uint32_t CSG_STATE_RESUME           = 3u;
constexpr uint32_t CSG_ENDPOINT_CONFIG        = (1u << 4);
constexpr uint32_t CSG_REQ_MASK               = CSG_STATE_MASK | CSG_ENDPOINT_CONFIG | (1u << 5);

constexpr uint32_t CS_STATE_MASK              = 0x7u;
constexpr uint32_t CS_STATE_START             = 1u;
constexpr uint32_t CS_IDLE_SYNC_WAIT          = (1u << 8);
constexpr uint32_t CS_IDLE_EMPTY              = (1u << 10);
constexpr uint32_t CS_REQ_MASK                = CS_STATE_MASK | (1u << 4) | CS_IDLE_SYNC_WAIT | (1u << 9) | CS_IDLE_EMPTY | (1u << 11);

struct FwRingIoInput {
    uint64_t insert;
    uint64_t extract;
};

struct FwRingIoOutput {
    uint64_t extract;
    uint32_t active;
};

struct FwGlobalControl {
    uint32_t version;
    uint32_t features;
    uint32_t input_va;
    uint32_t output_va;
    uint32_t group_num;
    uint32_t group_stride;
    uint32_t perfcnt_size;
    uint32_t instr_features;
};

struct FwGlobalInput {
    uint32_t req;
    uint32_t ack_irq_mask;
    uint32_t doorbell_req;
    uint32_t reserved1;
    uint32_t progress_timer;
    uint32_t poweroff_timer;
    uint64_t core_en_mask;
    uint32_t reserved2;
    uint32_t perfcnt_as;
    uint64_t perfcnt_base;
    uint32_t perfcnt_extract;
    uint32_t reserved3[3];
    uint32_t perfcnt_config;
    uint32_t perfcnt_csg_select;
    uint32_t perfcnt_fw_enable;
    uint32_t perfcnt_csg_enable;
    uint32_t perfcnt_csf_enable;
    uint32_t perfcnt_shader_enable;
    uint32_t perfcnt_tiler_enable;
    uint32_t perfcnt_mmu_l2_enable;
    uint32_t reserved4[8];
    uint32_t idle_timer;
};

struct FwGlobalOutput {
    uint32_t ack;
    uint32_t reserved1;
    uint32_t doorbell_ack;
    uint32_t reserved2;
    uint32_t halt_status;
    uint32_t perfcnt_status;
    uint32_t perfcnt_insert;
};

struct FwCsgControl {
    uint32_t features;
    uint32_t input_va;
    uint32_t output_va;
    uint32_t suspend_size;
    uint32_t protm_suspend_size;
    uint32_t stream_num;
    uint32_t stream_stride;
};

struct FwCsgInput {
    uint32_t req;
    uint32_t ack_irq_mask;
    uint32_t doorbell_req;
    uint32_t cs_irq_ack;
    uint32_t reserved1[4];
    uint64_t allow_compute;
    uint64_t allow_fragment;
    uint32_t allow_other;
    uint32_t endpoint_req;
    uint64_t endpoint_req2;
    uint64_t suspend_buf;
    uint64_t protm_suspend_buf;
    uint32_t config;
    uint32_t iter_trace_config;
};

struct FwCsgOutput {
    uint32_t ack;
    uint32_t reserved1;
    uint32_t doorbell_ack;
    uint32_t cs_irq_req;
    uint32_t status_endpoint_current;
    uint32_t status_endpoint_req;
    uint32_t status_state;
    uint32_t resource_dep;
};

struct FwCsControl {
    uint32_t features;
    uint32_t input_va;
    uint32_t output_va;
};

struct FwCsInput {
    uint32_t req;
    uint32_t config;
    uint32_t reserved1;
    uint32_t ack_irq_mask;
    uint64_t ringbuf_base;
    uint32_t ringbuf_size;
    uint32_t reserved2;
    uint64_t heap_start;
    uint64_t heap_end;
    uint64_t ringbuf_input;
    uint64_t ringbuf_output;
    uint32_t instr_config;
    uint32_t instrbuf_size;
    uint64_t instrbuf_base;
    uint64_t instrbuf_offset_ptr;
};

struct FwCsOutput {
    uint32_t ack;
    uint32_t reserved1[15];
    uint64_t status_cmd_ptr;
    uint32_t status_wait;
    uint32_t status_req_resource;
    uint64_t status_wait_sync_ptr;
    uint32_t status_wait_sync_value;
    uint32_t status_scoreboards;
    uint32_t status_blocked_reason;
    uint32_t status_wait_sync_value_hi;
    uint32_t reserved2[6];
    uint32_t fault;
    uint32_t fatal;
    uint64_t fault_info;
    uint64_t fatal_info;
    uint32_t reserved3[10];
    uint32_t heap_vt_start;
    uint32_t heap_vt_end;
    uint32_t reserved4;
    uint32_t heap_frag_end;
    uint64_t heap_address;
};
constexpr uint32_t CS_TILER_OOM = (1u << 26);
constexpr uint32_t kMaxExtraHeapChunks = 64u;

/* ---- 7 User Hardware Slots: Slot k -> AS(k+1) + CSG(k) + DB(k+1) ---- */
constexpr uint32_t kMaxHwSlots      = 7u; /* Slot 0 pinned to WindowServer; Slots 1..6 shared LRU */
constexpr uint32_t kAs0TotalPages   = 1024u; /* 4 MiB CSF arena */
constexpr uint32_t kAs0MaxDynPages  = 896u;  /* 0x04080000..0x04400000 = 3.5 MiB */

struct MaliHwSlot {
    Tb375fcMaliUserClient *ownerClient;
    uint32_t ownerGroupIdx;
    uint32_t ownerVmIdx;
    bool     pinnedWs;
    uint64_t lastUseTick;
    uint32_t fallbackSuspFwVa;
};

/* ---- Global Mali-G615 hardware state (owned by Tb375fcMali service) ---- */
struct MaliHwState {
    IOLock *lock;      /* Protects AS0 arena & global doorbell 0 */
    IOLock *schedLock; /* Protects hw slots[1..6], AS2..7, CSG1..6 (ALWAYS acquired BEFORE client->fLock) */
    IOLock *wsLock;    /* Dedicated lightweight lock for pinned Slot 0 (WindowServer) so non-WS evictions NEVER stall WS/display */
    IOLock *gpuebLock; /* Leaf lock serializing GPUEB mailbox IPIs & ACTIVE_SLEEP 1<->0 */
    volatile uint32_t gpuebSleeping;
    volatile uint32_t maliMmioUsers;
    uint32_t gpuebSleepEn;
    bool    ready;
    bool    aceLiteActive;
    MappedPage gpuebGpr, gpuebMbox, mfgRpc, gpuebDram, maliReg;
    IOBufferMemoryDescriptor *csfArenaDesc;
    uint8_t *csfArenaVa;
    uint8_t *sharedIfaceVa;
    uint32_t sharedIfaceSize;
    uint32_t glbInOff;
    uint32_t glbOutOff;
    uint32_t csgCount;
    uint32_t csgStride;
    uint32_t csCount;
    uint32_t csStride;
    uint32_t csgSuspendSize;
    uint32_t as0DynBasePage;
    uint32_t as0DynBaseVa;
    uint32_t as0DynCount;
    uint8_t  as0DynUsed[kAs0MaxDynPages];
    uint64_t useClock;
    uint32_t evictCount;
    uint32_t resumeCount;
    uint64_t sharedKmemBytes; /* Global kmem_io WC budget across all clients (capped at 512 MiB of 1985 MiB DATA_SHARED) */
    IOBufferMemoryDescriptor *faultScratchDesc;
    uint64_t faultScratchPa;
    uint32_t mmuFaultCount;
    Tb375fcMaliUserClient *wsClient;
    uint32_t wsGroupIdx;
    MaliHwSlot slots[kMaxHwSlots];
    Tb375fcMaliDevInfo devInfo;
    uint32_t gpuebIpiMagic;
    uint32_t targetGpuKhz;
    uint32_t turboGpuIdx;
    uint32_t bestGpuIdx;
    uint32_t medGpuIdx;
    uint32_t idleGpuIdx;
    uint32_t turboStackIdx;
    uint32_t bestStackIdx;
    uint32_t medStackIdx;
    uint32_t idleStackIdx;
    bool     hasStackDomain;
    MappedPage csramMap;
    MappedPage pllMap;
    MappedPage dvfsrcMap;
    bool     dvfsrcReady;
    uint32_t cpuFreqScaleFlag;
    uint32_t cpuTurboVal[3];
    uint32_t cpuActVal[3];
    uint32_t cpuMedVal[3];
    uint32_t cpuIdleVal[3];
    uint32_t cpuSleepVal[3];
    uint32_t cpuTurboMhz[3];
    uint32_t cpuActMhz[3];
    volatile uint32_t cpuThermalCool;
    volatile uint64_t vdecActiveUntilNs;
    uint32_t cpuMedMhz[3];
    uint32_t cpuIdleMhz[3];
    uint32_t cpuSleepMhz[3];
    bool     cpuDvfsReady;
    volatile uint32_t cpuTier;
    volatile uint32_t gpuTier;
    volatile uint32_t dramTier;
    uint32_t dvfsUpCnt;
    uint32_t dvfsDnCnt;
    volatile uint64_t lastSubmitCyc;
    volatile uint64_t lastSubmitNs;
    volatile uint64_t prevSubmitNs;
    volatile uint32_t fastSubStreak;
    volatile uint64_t wsLastSubNs;
    volatile uint64_t wsPrevSubNs;
    volatile uint64_t wsMedUntilNs;
    volatile uint64_t wsHeavyUntilNs;
    volatile uint64_t gpuBoostUntilNs;
    volatile uint64_t gpuGpmUntilNs;
    volatile uint64_t nonWsLastSubNs;
    volatile uint32_t nonWsFenceWaiters;
    volatile uint64_t cpuBusyUntilNs;
    volatile uint64_t lastTouchNs;
    uint32_t dvfsWakeEv;
    struct MaliGpuCleanEntry {
        uint64_t pa0;
        uint64_t size;
        uint32_t seed;
        uint32_t pad;
    };
    MaliGpuCleanEntry gpuCleanRing[256];
    uint32_t gpuCleanHead;
    uint32_t gpuCleanHits;
};

extern "C" volatile uint32_t gTb375fcDisplayOff __attribute__((weak));
static MaliHwState gMali = {};
static void gpuebEnsureAwake(const char *why) {
    if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_SEQ_CST) == 0u) return;
    if (!gMali.gpuebLock || !gMali.gpuebGpr.va || !gMali.gpuebMbox.va || !gMali.gpuebIpiMagic) return;
    IOLockLock(gMali.gpuebLock);
    if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u) {
        uintptr_t mboxVa = gMali.gpuebGpr.va + MBOX0_BASE_OFF;
        GfIpiMsg tx = {}, rx = {};
        tx.magic = gMali.gpuebIpiMagic;
        tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;
        tx.u.power_state = 1u;
        int rc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);
        __atomic_store_n(&gMali.gpuebSleeping, 0u, __ATOMIC_RELEASE);
        IOLog("Tb375fcMali: [mali-gpueb] ACTIVE_SLEEP 0->1 (rc=%d ret=%d why=%s)\n",
              rc, rx.u.return_value, why ? why : "?");
    }
    IOLockUnlock(gMali.gpuebLock);
}
struct MaliMmioGuard {
    explicit MaliMmioGuard(const char *why) {
        __atomic_add_fetch(&gMali.maliMmioUsers, 1u, __ATOMIC_SEQ_CST);
        gpuebEnsureAwake(why);
    }
    ~MaliMmioGuard() {
        __atomic_sub_fetch(&gMali.maliMmioUsers, 1u, __ATOMIC_RELEASE);
    }
};
static void gpuebTryEnterSleep(void) {
    if (!gMali.gpuebSleepEn || !gMali.gpuebLock || !gMali.gpuebGpr.va ||
        !gMali.gpuebMbox.va || !gMali.gpuebIpiMagic || !gMali.maliReg.va) return;
    if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u) return;
    IOLockLock(gMali.gpuebLock);
    if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) == 0u) {
        __atomic_store_n(&gMali.gpuebSleeping, 1u, __ATOMIC_SEQ_CST);
        const bool stillOff = (&gTb375fcDisplayOff != nullptr &&
                               __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
        const uint32_t users = __atomic_load_n(&gMali.maliMmioUsers, __ATOMIC_SEQ_CST);
        const uint32_t nwsW  = __atomic_load_n(&gMali.nonWsFenceWaiters, __ATOMIC_ACQUIRE);
        const uint32_t gpuSt = rd32(gMali.maliReg.va, GPU_STATUS);
        const uint32_t shRdy = rd32(gMali.maliReg.va, 0x0140u);
        uint64_t slpT = 0, slpNs = 0;
        clock_get_uptime(&slpT);
        absolutetime_to_nanoseconds(slpT, &slpNs);
        const uint64_t lastSub = __atomic_load_n(&gMali.lastSubmitNs, __ATOMIC_ACQUIRE);
        if (!stillOff || users != 0u || nwsW != 0u || shRdy != 0u ||
            (lastSub != 0ULL && slpNs < lastSub + 1000000000ULL)) {
            __atomic_store_n(&gMali.gpuebSleeping, 0u, __ATOMIC_RELEASE);
        } else {
            uintptr_t mboxVa = gMali.gpuebGpr.va + MBOX0_BASE_OFF;
            GfIpiMsg tx = {}, rx = {};
            tx.magic = gMali.gpuebIpiMagic;
            tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;
            tx.u.power_state = 0u;
            int rc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);
            if (rc != 0 || rx.u.return_value < 0) {
                __atomic_store_n(&gMali.gpuebSleeping, 0u, __ATOMIC_RELEASE);
            }
            IOLog("Tb375fcMali: [mali-gpueb] ACTIVE_SLEEP 1->0 (rc=%d ret=%d gpu_st=0x%x sh=0x%x)\n",
                  rc, rx.u.return_value, gpuSt, shRdy);
        }
    }
    IOLockUnlock(gMali.gpuebLock);
}
static inline void applyDramDvfs(uint32_t tier) {
    if (!gMali.dvfsrcReady || !gMali.dvfsrcMap.va) return;
    if (tier > 3u) tier = 3u;
    /* Run 33d: dual-DSI 144Hz OVL continuously scans out 2944x1840x4 even when PWM=0;
     * zeroing DVFSRC SW_REQ/0x1E8/0x1F4 on screen-off hard-froze MT6897 on Run 33c!
     * Keep BOTH IDLE (0) and SLEEP (3) at the silicon-proven safe 3094 Mbps floor. */
    const uint32_t floorTier = (tier >= 1u && tier <= 2u) ? 2u : 0u;
    if (__atomic_exchange_n(&gMali.dramTier, floorTier, __ATOMIC_ACQ_REL) == floorTier) return;
    uint32_t swCur = rd32(gMali.dvfsrcMap.va, 0x018u) & ~0x0000F070u;
    if (floorTier >= 1u) {
        /* BURST / MED (screen ON): full 8528 Mbps LPDDR5X + VCORE OPP5 */
        wr32(gMali.dvfsrcMap.va, 0x018u, swCur | (9u << 12) | (5u << 4));
        wr32(gMali.dvfsrcMap.va, 0x1E8u, 0x3FFu);
        wr32(gMali.dvfsrcMap.va, 0x1F4u, 0x3FFu);
    } else {
        /* IDLE / SLEEP safe floor: 3094 Mbps LPDDR5X + reduced VCORE for 144Hz OVL */
        wr32(gMali.dvfsrcMap.va, 0x018u, swCur | (4u << 12) | (2u << 4));
        wr32(gMali.dvfsrcMap.va, 0x1E8u, 0x80u);
        wr32(gMali.dvfsrcMap.va, 0x1F4u, 0x80u);
    }
}
static inline void applyCpuDvfs(uint32_t tier) {
    if (!gMali.cpuDvfsReady || !gMali.csramMap.va) return;
    if (tier > 3u) tier = 3u;
    if (__atomic_exchange_n(&gMali.cpuTier, tier, __ATOMIC_ACQ_REL) == tier) return;
    static const uint32_t domOff[3] = {0xc10u, 0xd30u, 0xe50u};
    wr32(gMali.csramMap.va, 0xc00u + 0xf9cu, 1u);
    for (int d = 0; d < 3; ++d) {
        const bool turboOk = (gMali.cpuTurboVal[d] != 0u) && (__atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_ACQUIRE) == 0u);
        uint32_t v = (tier == 2u) ? (turboOk ? gMali.cpuTurboVal[d] : gMali.cpuActVal[d])
                   : ((tier == 1u) ? gMali.cpuMedVal[d]
                   : ((tier == 3u) ? gMali.cpuSleepVal[d] : gMali.cpuIdleVal[d]));
        wr32(gMali.csramMap.va + domOff[d], 0x88u, v);
    }
}
static inline uint64_t readGpuReg64(uintptr_t mv, uint32_t loOff, uint32_t hiOff) {
    uint32_t hi, lo;
    do {
        hi = rd32(mv, hiOff);
        lo = rd32(mv, loOff);
    } while (hi != rd32(mv, hiOff));
    return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
}
static inline uint64_t readGpuCycles(void) {
    return gMali.maliReg.va ? readGpuReg64(gMali.maliReg.va, GPU_CYCLE_COUNT_LO, GPU_CYCLE_COUNT_HI) : 0ULL;
}
static uint32_t readMt6897DramcMbps(void) {
    uint32_t vco = 0;
    MappedPage phyAo = {}, phyNao = {};
    if (mapMmio(0x10238000ULL, 0x2000u, &phyAo) && mapMmio(0x10236000ULL, 0x2000u, &phyNao)) {
        uint32_t rE98   = rd32(phyAo.va, 0xE98u);
        uint32_t shuLv  = (rE98 & 0xC000u) >> 14;
        uint32_t pllId  = (rE98 & 0x02000000u) ? 1u : 0u;
        uint32_t shuOff = 0x700u * (shuLv & 1u);
        uint32_t sdmOff = (pllId ? 0x928u : 0x908u) + shuOff;
        uint32_t divOff = (pllId ? 0x92Cu : 0x90Cu) + shuOff;
        uint32_t ck4Off = 0x153Cu + shuOff;
        uint32_t fbkOff = 0x910u + shuOff;
        uint32_t dqsOff = 0xD94u + shuOff;
        uint32_t caOff  = 0x148Cu + shuOff;
        if (ck4Off < 0x2000u && caOff < 0x2000u && sdmOff < 0x2000u) {
            uint32_t sdmpcw = (rd32(phyNao.va, sdmOff) & 0x7FFF8u) >> 3;
            uint32_t posdiv = (rd32(phyNao.va, divOff) & 0x3800u) >> 11;
            uint32_t ckdiv4 = (rd32(phyAo.va,  ck4Off) & 0x4u) >> 2;
            uint32_t fbksel = (rd32(phyNao.va, fbkOff) & 0x40u) >> 6;
            uint32_t dqsop  = (rd32(phyNao.va, dqsOff) & 0x4000000u) >> 26;
            uint32_t caDiv4 = (rd32(phyAo.va,  caOff)  & 0x4u) >> 2;
            vco = ((26u * (sdmpcw >> 7)) >> posdiv >> 1 >> ckdiv4) << fbksel;
            if (dqsop == 1u) vco >>= (caDiv4 ? 2u : 1u);
        }
    }
    if (phyAo.va)  unmapMmio(&phyAo);
    if (phyNao.va) unmapMmio(&phyNao);
    return vco;
}

static uint8_t *fwVaToCpu(uint32_t fwVa) {
    if (!gMali.sharedIfaceVa || fwVa < CSF_SHARED_BASE_VA) return nullptr;
    uint32_t off = fwVa - CSF_SHARED_BASE_VA;
    if (off >= gMali.sharedIfaceSize) return nullptr;
    return gMali.sharedIfaceVa + off;
}

static FwCsgControl *getCsgCtrl(uint32_t csg) {
    uint32_t off = CSF_GROUP_CONTROL_OFFSET + csg * gMali.csgStride;
    if (!gMali.sharedIfaceVa || off + sizeof(FwCsgControl) > gMali.sharedIfaceSize) return nullptr;
    return reinterpret_cast<FwCsgControl *>(gMali.sharedIfaceVa + off);
}

static FwCsControl *getCsCtrl(uint32_t csg, uint32_t cs) {
    FwCsgControl *c = getCsgCtrl(csg);
    if (!c) return nullptr;
    uint32_t off = CSF_GROUP_CONTROL_OFFSET + csg * gMali.csgStride +
                   CSF_STREAM_CONTROL_OFFSET + cs * c->stream_stride;
    if (off + sizeof(FwCsControl) > gMali.sharedIfaceSize) return nullptr;
    return reinterpret_cast<FwCsControl *>(gMali.sharedIfaceVa + off);
}

static uint64_t arenaPagePa(uint32_t idx) {
    IOByteCount segLen = 0;
    return static_cast<uint64_t>(gMali.csfArenaDesc->getPhysicalSegment(static_cast<IOByteCount>(idx) * 4096ULL, &segLen));
}
static uint8_t *arenaPageVa(uint32_t idx) {
    return gMali.csfArenaVa + static_cast<size_t>(idx) * 4096ULL;
}

static void mapAs0Page(uint32_t va, uint64_t pa, bool nc) {
    uint32_t l2Idx = (va >> 21) & 0x1FFu;
    uint32_t l3Idx = (va >> 12) & 0x1FFu;
    uint64_t *l3   = reinterpret_cast<uint64_t *>(arenaPageVa(3u + l2Idx));
    uint64_t pte   = (pa & 0x0000FFFFFFFFF000ULL) | 0x3ULL | (1ULL << 10) | (1ULL << 6) | (1ULL << 54);
    if (nc) pte |= (0ULL << 2) | (2ULL << 8);
    else    pte |= (1ULL << 2);
    l3[l3Idx] = pte;
    cacheFlushRange(&l3[l3Idx], sizeof(uint64_t));
}

static void flushAs0Mmu(void) {
    wr64(gMali.maliReg.va, AS_REG(0, AS_LOCKADDR_LO), 47ULL);
    wr32(gMali.maliReg.va, AS_REG(0, AS_COMMAND), AS_CMD_LOCK);
    for (int i = 0; i < 1000; ++i) {
        if ((rd32(gMali.maliReg.va, AS_REG(0, AS_STATUS)) & 1u) == 0u) break;
        IODelay(5);
    }
    wr32(gMali.maliReg.va, AS_REG(0, AS_COMMAND), AS_CMD_FLUSH_PT);
    for (int i = 0; i < 1000; ++i) {
        if ((rd32(gMali.maliReg.va, AS_REG(0, AS_STATUS)) & 1u) == 0u) break;
        IODelay(5);
    }
}

static void unmapAs0Page(uint32_t va) {
    uint32_t l2Idx = (va >> 21) & 0x1FFu;
    uint32_t l3Idx = (va >> 12) & 0x1FFu;
    if (l2Idx > 33u) return;
    uint64_t *l3   = reinterpret_cast<uint64_t *>(arenaPageVa(3u + l2Idx));
    l3[l3Idx] = 0ULL;
    cacheFlushRange(&l3[l3Idx], sizeof(uint64_t));
}

static bool allocAs0Pages(uint32_t numPages, bool nc, uint32_t *fwVaOut, uint8_t **cpuVaOut,
                          uint32_t *dynIdxOut = nullptr) {
    if (numPages == 0 || numPages > gMali.as0DynCount) return false;
    IOLockLock(gMali.lock);
    uint32_t found = UINT32_MAX;
    uint32_t run = 0;
    for (uint32_t i = 0; i < gMali.as0DynCount; ++i) {
        if (!gMali.as0DynUsed[i]) {
            if (++run == numPages) {
                found = i + 1u - numPages;
                break;
            }
        } else {
            run = 0;
        }
    }
    if (found == UINT32_MAX) {
        IOLockUnlock(gMali.lock);
        return false;
    }
    uint32_t startPg = gMali.as0DynBasePage + found;
    uint32_t startVa = gMali.as0DynBaseVa + found * 4096u;
    for (uint32_t i = 0; i < numPages; ++i) {
        gMali.as0DynUsed[found + i] = 1u;
        uint8_t *dst = arenaPageVa(startPg + i);
        memset(dst, 0, 4096);
        cacheFlushRange(dst, 4096);
        mapAs0Page(startVa + i * 4096u, arenaPagePa(startPg + i), nc);
    }
    flushAs0Mmu();
    IOLockUnlock(gMali.lock);
    if (fwVaOut)   *fwVaOut   = startVa;
    if (cpuVaOut)  *cpuVaOut  = arenaPageVa(startPg);
    if (dynIdxOut) *dynIdxOut = found;
    return true;
}

static void freeAs0Pages(uint32_t dynIdx, uint32_t numPages) {
    if (numPages == 0 || dynIdx >= gMali.as0DynCount || dynIdx + numPages > gMali.as0DynCount) return;
    IOLockLock(gMali.lock);
    for (uint32_t i = 0; i < numPages; ++i) {
        unmapAs0Page(gMali.as0DynBaseVa + (dynIdx + i) * 4096u);
        gMali.as0DynUsed[dynIdx + i] = 0u;
    }
    flushAs0Mmu();
    IOLockUnlock(gMali.lock);
}

static bool ensureSlotAs0Buffers(uint32_t slotIdx, uint32_t /*queueCount*/) {
    MaliHwSlot &slot = gMali.slots[slotIdx];
    if (gMali.csgSuspendSize > 0 && slot.fallbackSuspFwVa == 0) {
        uint32_t suspPages = (gMali.csgSuspendSize + 4095u) / 4096u;
        uint8_t *suspCpu = nullptr;
        if (!allocAs0Pages(suspPages, false, &slot.fallbackSuspFwVa, &suspCpu)) return false;
    }
    return true;
}

/* ---- 4-Level ARM_64_LPAE_S1 Page Table for User VMs (On-Demand 128 KiB Chunks) ---- */
constexpr uint32_t kPtPagesPerChunk = 32u;  /* 128 KiB per chunk */
constexpr uint32_t kMaxPtChunks     = 192u; /* up to 6144 PT pages = 24 MiB max per VM */
constexpr uint32_t kMaxPtPagesPerVm = kPtPagesPerChunk * kMaxPtChunks;

struct MaliVm {
    bool     in_use;
    uint32_t id;
    uint32_t as_slot_mask; /* bit (as) set while programmed into hardware AS(as) */
    IOBufferMemoryDescriptor *ptChunks[kMaxPtChunks];
    uint8_t *ptChunkVas[kMaxPtChunks];
    uint32_t ptChunksAlloc;
    uint64_t *ptPagePas;
    uint32_t ptPagesUsed;
    uint32_t faultRecoveries;
    uint64_t l0Pa;
    uint64_t *l0Va;
    uint64_t nextInternalVa;
    uint64_t faultQuarantineUntilNs;
    uint32_t heapChunkSize;
    uint32_t heapExtraCount;
    IOBufferMemoryDescriptor *heapExtraDescs[kMaxExtraHeapChunks];
};

static inline uint8_t *vmPageCpuVa(MaliVm *vm, uint32_t pageIdx) {
    uint32_t c = pageIdx / kPtPagesPerChunk;
    uint32_t p = pageIdx % kPtPagesPerChunk;
    if (c >= kMaxPtChunks || !vm->ptChunkVas[c]) return nullptr;
    return vm->ptChunkVas[c] + static_cast<size_t>(p) * 4096ULL;
}

static uint32_t vmAllocPtPage(MaliVm *vm, uint64_t *paOut, uint64_t **vaOut) {
    if (vm->ptPagesUsed >= kMaxPtPagesPerVm) return UINT32_MAX;
    uint32_t idx = vm->ptPagesUsed;
    uint32_t c = idx / kPtPagesPerChunk;
    uint32_t p = idx % kPtPagesPerChunk;
    if (!vm->ptChunks[c]) {
        /* Page tables are kernel+GPU only (never userspace-mapped): omit kIOMemoryKernelUserShared
         * so PT chunks do not consume XNU's small 128 MiB KMEM_RANGE_ID_DATA_SHARED pool! */
        IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::withOptions(
            kIODirectionInOut,
            static_cast<size_t>(kPtPagesPerChunk) * 4096ULL, 4096);
        if (!desc || desc->prepare() != kIOReturnSuccess) {
            if (desc) desc->release();
            return UINT32_MAX;
        }
        vm->ptChunks[c] = desc;
        vm->ptChunkVas[c] = static_cast<uint8_t *>(desc->getBytesNoCopy());
        if (c + 1u > vm->ptChunksAlloc) vm->ptChunksAlloc = c + 1u;
    }
    vm->ptPagesUsed++;
    uint8_t *va = vm->ptChunkVas[c] + static_cast<size_t>(p) * 4096ULL;
    memset(va, 0, 4096);
    IOByteCount segLen = 0;
    uint64_t pa = static_cast<uint64_t>(
        vm->ptChunks[c]->getPhysicalSegment(static_cast<IOByteCount>(p) * 4096ULL, &segLen));
    if (vm->ptPagePas) vm->ptPagePas[idx] = pa & 0x0000FFFFFFFFF000ULL;
    cacheFlushRange(va, 4096);
    *paOut = pa;
    *vaOut = reinterpret_cast<uint64_t *>(va);
    return idx;
}

static void vmFreeStorage(MaliVm *vm) {
    if (vm->ptPagePas) {
        IOFreeData(vm->ptPagePas, sizeof(uint64_t) * kMaxPtPagesPerVm);
        vm->ptPagePas = nullptr;
    }
    for (uint32_t c = 0; c < kMaxPtChunks; ++c) {
        if (vm->ptChunks[c]) {
            vm->ptChunks[c]->complete();
            vm->ptChunks[c]->release();
            vm->ptChunks[c] = nullptr;
            vm->ptChunkVas[c] = nullptr;
        }
    }
    for (uint32_t hc = 0; hc < kMaxExtraHeapChunks; ++hc) {
        if (vm->heapExtraDescs[hc]) {
            vm->heapExtraDescs[hc]->complete();
            vm->heapExtraDescs[hc]->release();
            vm->heapExtraDescs[hc] = nullptr;
        }
    }
    vm->heapExtraCount = 0;
    vm->heapChunkSize = 0;
    vm->faultQuarantineUntilNs = 0;
    vm->ptChunksAlloc = 0;
    vm->ptPagesUsed = 0;
    vm->l0Pa = 0;
    vm->l0Va = nullptr;
}

static uint64_t *vmPaToVa(MaliVm *vm, uint64_t pa) {
    pa &= 0x0000FFFFFFFFF000ULL;
    if (vm->ptPagePas) {
        for (uint32_t i = 0; i < vm->ptPagesUsed; ++i) {
            if (vm->ptPagePas[i] == pa) {
                return reinterpret_cast<uint64_t *>(vmPageCpuVa(vm, i));
            }
        }
        return nullptr;
    }
    for (uint32_t i = 0; i < vm->ptPagesUsed; ++i) {
        uint32_t c = i / kPtPagesPerChunk;
        uint32_t p = i % kPtPagesPerChunk;
        IOByteCount segLen = 0;
        uint64_t pgPa = static_cast<uint64_t>(
            vm->ptChunks[c]->getPhysicalSegment(static_cast<IOByteCount>(p) * 4096ULL, &segLen));
        if ((pgPa & 0x0000FFFFFFFFF000ULL) == pa) {
            return reinterpret_cast<uint64_t *>(vmPageCpuVa(vm, i));
        }
    }
    return nullptr;
}

static uint64_t *vmEnsureL3Table(MaliVm *vm, uint64_t va, bool create) {
    uint32_t idxs[3] = {
        static_cast<uint32_t>((va >> 39) & 0x1FFu),
        static_cast<uint32_t>((va >> 30) & 0x1FFu),
        static_cast<uint32_t>((va >> 21) & 0x1FFu),
    };
    uint64_t *tbl = vm->l0Va;
    for (int lvl = 0; lvl < 3; ++lvl) {
        uint64_t e = tbl[idxs[lvl]];
        if ((e & 0x3ULL) != 0x3ULL) {
            if (!create) return nullptr;
            uint64_t childPa = 0;
            uint64_t *childVa = nullptr;
            if (vmAllocPtPage(vm, &childPa, &childVa) == UINT32_MAX) return nullptr;
            tbl[idxs[lvl]] = (childPa & 0x0000FFFFFFFFF000ULL) | 0x3ULL;
            cacheFlushRange(&tbl[idxs[lvl]], sizeof(uint64_t));
            tbl = childVa;
        } else {
            tbl = vmPaToVa(vm, e);
            if (!tbl) return nullptr;
        }
    }
    return tbl;
}

static inline uint64_t vmMakeLeafPte(uint64_t pa, uint32_t flags) {
    uint64_t pte = (pa & 0x0000FFFFFFFFF000ULL) | 0x3ULL | (1ULL << 10) | (1ULL << 6);
    if (flags & MALI_VM_MAP_READONLY) pte |= (1ULL << 7);
    if (flags & MALI_VM_MAP_NOEXEC)   pte |= (1ULL << 54);
    if (flags & MALI_VM_MAP_UNCACHED) pte |= (0ULL << 2) | (2ULL << 8);
    else if (gMali.aceLiteActive)     pte |= (1ULL << 2) | (2ULL << 8); /* SH=2 Outer Shareable (ACE-Lite) */
    else                              pte |= (1ULL << 2) | (3ULL << 8);
    return pte;
}

static bool vmMapPage(MaliVm *vm, uint64_t va, uint64_t pa, uint32_t flags) {
    uint64_t *l3 = vmEnsureL3Table(vm, va, true);
    if (!l3) return false;
    uint32_t i3 = static_cast<uint32_t>((va >> 12) & 0x1FFu);
    l3[i3] = vmMakeLeafPte(pa, flags);
    cacheFlushRange(&l3[i3], sizeof(uint64_t));
    return true;
}

/* Fast batched range mapper: walks L0->L1->L2->L3 once per 2 MiB L3 chunk, consumes full
 * contiguous getPhysicalSegment runs, and issues ONE cacheFlushRange per L3 span (100x+ faster). */
static bool vmMapRange(MaliVm *vm, uint64_t va, IOMemoryDescriptor *desc,
                       uint64_t boOff, uint64_t totalPages, uint32_t flags,
                       uint64_t *failPageOut = nullptr, uint64_t *failPaOut = nullptr) {
    uint64_t p = 0;
    uint64_t segPa = 0;
    uint64_t segRemPages = 0;
    while (p < totalPages) {
        uint64_t curVa = va + p * 4096ULL;
        uint64_t *l3 = vmEnsureL3Table(vm, curVa, true);
        if (!l3) {
            if (failPageOut) *failPageOut = p;
            if (failPaOut)   *failPaOut   = 0;
            return false;
        }
        uint32_t i3Start = static_cast<uint32_t>((curVa >> 12) & 0x1FFu);
        uint64_t chunkPages = 512ULL - i3Start;
        if (chunkPages > totalPages - p) chunkPages = totalPages - p;
        for (uint64_t k = 0; k < chunkPages; ++k) {
            if (segRemPages == 0) {
                IOByteCount segLen = 0;
                segPa = static_cast<uint64_t>(
                    desc->getPhysicalSegment(static_cast<IOByteCount>(boOff + (p + k) * 4096ULL), &segLen));
                if (!segPa) {
                    if (k > 0) cacheFlushRange(&l3[i3Start], static_cast<size_t>(k) * sizeof(uint64_t));
                    if (failPageOut) *failPageOut = p + k;
                    if (failPaOut)   *failPaOut   = 0;
                    return false;
                }
                segRemPages = (segLen >= 4096ULL) ? (segLen / 4096ULL) : 1ULL;
            }
            l3[i3Start + k] = vmMakeLeafPte(segPa, flags);
            segPa += 4096ULL;
            segRemPages--;
        }
        cacheFlushRange(&l3[i3Start], static_cast<size_t>(chunkPages) * sizeof(uint64_t));
        p += chunkPages;
    }
    return true;
}

static void vmUnmapRange(MaliVm *vm, uint64_t va, uint64_t totalPages) {
    uint64_t p = 0;
    while (p < totalPages) {
        uint64_t curVa = va + p * 4096ULL;
        uint32_t i3Start = static_cast<uint32_t>((curVa >> 12) & 0x1FFu);
        uint64_t chunkPages = 512ULL - i3Start;
        if (chunkPages > totalPages - p) chunkPages = totalPages - p;
        uint64_t *l3 = vmEnsureL3Table(vm, curVa, false);
        if (l3) {
            memset(&l3[i3Start], 0, static_cast<size_t>(chunkPages) * sizeof(uint64_t));
            cacheFlushRange(&l3[i3Start], static_cast<size_t>(chunkPages) * sizeof(uint64_t));
        }
        p += chunkPages;
    }
}

static void hwFlushAs(uint32_t as, bool flushMem = false) {
    if (as == 0 || as >= 8u) return;
    wr64(gMali.maliReg.va, AS_REG(as, AS_LOCKADDR_LO), 47ULL);
    wr32(gMali.maliReg.va, AS_REG(as, AS_COMMAND), AS_CMD_LOCK);
    for (int i = 0; i < 1000; ++i) {
        if ((rd32(gMali.maliReg.va, AS_REG(as, AS_STATUS)) & 1u) == 0u) break;
        IODelay(5);
    }
    wr32(gMali.maliReg.va, AS_REG(as, AS_COMMAND), flushMem ? AS_CMD_FLUSH_MEM : AS_CMD_FLUSH_PT);
    for (int i = 0; i < 1000; ++i) {
        if ((rd32(gMali.maliReg.va, AS_REG(as, AS_STATUS)) & 1u) == 0u) break;
        IODelay(5);
    }
}

static void hwProgramAs(uint32_t as, uint64_t l0Pa) {
    if (as == 0 || as >= 8u) return;
    uint64_t memattr  = 0x4C4C4C4C4C4C8F4CULL;
    uint64_t transcfg = gMali.aceLiteActive ? 0x62000006ULL : (6ULL | (7ULL << 6) | (1ULL << 24));
    wr64(gMali.maliReg.va, AS_REG(as, AS_TRANSTAB_LO), l0Pa & 0x0000FFFFFFFFF000ULL);
    wr64(gMali.maliReg.va, AS_REG(as, AS_MEMATTR_LO), memattr);
    wr64(gMali.maliReg.va, AS_REG(as, AS_TRANSCFG_LO), transcfg);
    wr32(gMali.maliReg.va, AS_REG(as, AS_COMMAND), AS_CMD_UPDATE);
    for (int i = 0; i < 1000; ++i) {
        if ((rd32(gMali.maliReg.va, AS_REG(as, AS_STATUS)) & 1u) == 0u) break;
        IODelay(5);
    }
    hwFlushAs(as);
}

static void hwDisableAs(uint32_t as) {
    if (as == 0 || as >= 8u) return;
    wr64(gMali.maliReg.va, AS_REG(as, AS_TRANSTAB_LO), 0ULL);
    wr64(gMali.maliReg.va, AS_REG(as, AS_TRANSCFG_LO), 0ULL);
    wr32(gMali.maliReg.va, AS_REG(as, AS_COMMAND), AS_CMD_UPDATE);
    for (int i = 0; i < 1000; ++i) {
        if ((rd32(gMali.maliReg.va, AS_REG(as, AS_STATUS)) & 1u) == 0u) break;
        IODelay(5);
    }
}

/* ---- Hardware bring-up (proven Boot 62 sequence) ---- */
static bool initMaliHardware(void) {
    if (!mapMmio(MT6897_GPUEB_GPR_PHYS, 0x1000, &gMali.gpuebGpr) ||
        !mapMmio(MT6897_GPUEB_MBOX_PHYS, 0x1000, &gMali.gpuebMbox) ||
        !mapMmio(MT6897_MFG_RPC_PHYS, 0x1000, &gMali.mfgRpc) ||
        !mapMmio(MT6897_GPUEB_DRAM_PHYS, MT6897_GPUEB_DRAM_SIZE, &gMali.gpuebDram)) {
        IOLog("Tb375fcMali: FATAL GPUEB MMIO map failed\n");
        return false;
    }

    uintptr_t gprVa  = gMali.gpuebGpr.va + GPR_BASE_OFF;
    uintptr_t mboxVa = gMali.gpuebGpr.va + MBOX0_BASE_OFF;
    uint32_t lpState  = rd32(gprVa, GPR_LP_STATE);
    uint32_t ipiMagic = rd32(gprVa, GPR_IPI_MAGIC);
    if (lpState != 1u || ipiMagic == 0u) {
        upd32(gMali.mfgRpc.va, RPC_GHPM_CFG0_CON, RPC_GHPM_ENABLE_M, RPC_GHPM_ENABLE_M);
        upd32(gMali.mfgRpc.va, RPC_GHPM_CFG0_CON, RPC_GHPM_ON_SEQ_M, 0u);
        upd32(gMali.mfgRpc.va, RPC_GHPM_CFG0_CON, RPC_GHPM_ON_SEQ_M, RPC_GHPM_ON_SEQ_M);
        upd32(gMali.mfgRpc.va, RPC_GHPM_CFG0_CON, RPC_GHPM_ENABLE_M, 0u);
        for (int i = 0; i < 200; ++i) {
            if (rd32(gprVa, GPR_LP_STATE) == 1u && rd32(gprVa, GPR_IPI_MAGIC) != 0u) break;
            IODelay(50);
        }
        ipiMagic = rd32(gprVa, GPR_IPI_MAGIC);
        if (ipiMagic == 0u) return false;
    }

    for (uint32_t off = 0; off < MT6897_GPUEB_DRAM_SIZE; off += 4u) wr32(gMali.gpuebDram.va, off, 0u);
    GfIpiMsg tx = {}, rx = {};
    tx.magic = ipiMagic;
    tx.cmd   = CMD_INIT_SHARED_MEM;
    tx.u.shared_mem.base = MT6897_GPUEB_DRAM_PHYS;
    tx.u.shared_mem.size = MT6897_GPUEB_DRAM_SIZE;
    if (gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx) != 0 ||
        rd32(gMali.gpuebDram.va, GF_REG_MAGIC) != GPUEB_MEM_MAGIC) {
        IOLog("Tb375fcMali: GPUEB INIT_SHARED_MEM failed\n");
        return false;
    }

    memset(&tx, 0, sizeof(tx));
    memset(&rx, 0, sizeof(rx));
    tx.magic = ipiMagic;
    tx.cmd   = CMD_POWER_CONTROL;
    tx.u.power_state = 1u;
    if (gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx) != 0 ||
        rd32(gMali.gpuebDram.va, GF_REG_POWER_COUNT) == 0u) {
        IOLog("Tb375fcMali: GPUEB POWER_CONTROL(ON) failed\n");
        return false;
    }

    /* GPU & CPU clock OPP boost (MT6897) */
    {
        uint32_t gpuFreq = rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU);
        uint32_t gpuOppN = rd32(gMali.gpuebDram.va, GF_REG_GPU_OPP_NUM);
        IOLog("Tb375fcMali: GPUEB initial cur_gpu_freq=%u kHz opp_num=%u\n", gpuFreq, gpuOppN);

        uint32_t boostEn = 1u;
        PE_parse_boot_argn("boost", &boostEn, sizeof(boostEn));
        uint32_t gpuMhzArg = 1320u; /* Sustained burst GPU OPP (1319 MHz); short touch/WS-heavy bursts use signed OPP[0] (1400 MHz) unless gpumhz= overrides */
        const bool hasGpuMhzArg = PE_parse_boot_argn("gpumhz", &gpuMhzArg, sizeof(gpuMhzArg));
        if (gpuMhzArg < 300u) gpuMhzArg = 300u;
        if (gpuMhzArg > 1400u) gpuMhzArg = 1400u;
        const uint32_t targetGpuKhz = gpuMhzArg * 1000u;
        const uint32_t turboGpuKhz  = hasGpuMhzArg ? targetGpuKhz : 1400000u;

        if (boostEn && gpuOppN > 0 && gpuOppN <= 128) {
            uint32_t bestIdx = gpuOppN / 2u;
            uint32_t bestDiff = 0xFFFFFFFFu;
            uint32_t bestFreq = 0u;
            uint32_t turboIdx = 0u;
            uint32_t turboDiff = 0xFFFFFFFFu;
            uint32_t turboFreq = 0u;
            uint32_t f0 = 0u, fMid = 0u, fEnd = 0u;
            for (uint32_t idx = 0; idx < gpuOppN; ++idx) {
                memset(&tx, 0, sizeof(tx));
                memset(&rx, 0, sizeof(rx));
                tx.magic = ipiMagic;
                tx.cmd   = CMD_GET_FREQ_BY_IDX;
                tx.target = 0u;
                tx.u.raw[0] = idx;
                if (gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx) == 0) {
                    uint32_t fk = static_cast<uint32_t>(rx.u.return_value);
                    if (idx == 0) f0 = fk;
                    if (idx == gpuOppN / 2u) fMid = fk;
                    if (idx == gpuOppN - 1u) fEnd = fk;
                    if (fk >= 200000u && fk <= 1500000u) {
                        uint32_t diff = (fk > targetGpuKhz) ? (fk - targetGpuKhz) : (targetGpuKhz - fk);
                        if (diff < bestDiff) { bestDiff = diff; bestIdx = idx; bestFreq = fk; }
                        uint32_t tdiff = (fk > turboGpuKhz) ? (fk - turboGpuKhz) : (turboGpuKhz - fk);
                        if (tdiff < turboDiff) { turboDiff = tdiff; turboIdx = idx; turboFreq = fk; }
                    }
                }
            }
            IOLog("Tb375fcMali: GPUEB OPP table[0]=%u mid=%u end=%u -> turbo=%u(%u kHz) burst=%u(%u kHz)\n",
                  f0, fMid, fEnd, turboIdx, turboFreq, bestIdx, bestFreq);
            if (bestFreq > 0u) {
                memset(&tx, 0, sizeof(tx));
                memset(&rx, 0, sizeof(rx));
                tx.magic = ipiMagic;
                tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;
                tx.u.power_state = 1u;
                int arc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);
                IOLog("Tb375fcMali: GPUEB ACTIVE_SLEEP(1) rc=%d ret=%d\n", arc, rx.u.return_value);

                gMali.gpuebIpiMagic = ipiMagic;
                gMali.targetGpuKhz  = bestFreq;
                gMali.turboGpuIdx   = (turboFreq > 0u) ? turboIdx : bestIdx;
                gMali.bestGpuIdx    = bestIdx;
                gMali.idleGpuIdx    = (gpuOppN > 0u) ? (gpuOppN - 1u) : bestIdx;
                /* Run 33g: mid-tier GPU OPP (~884 MHz) for smooth 120Hz touchless animation/video */
                {
                    uint32_t medIdx = bestIdx, medDiff = 0xFFFFFFFFu, medFreq = bestFreq;
                    for (uint32_t idx = 0; idx < gpuOppN; ++idx) {
                        memset(&tx, 0, sizeof(tx)); memset(&rx, 0, sizeof(rx));
                        tx.magic = ipiMagic; tx.cmd = CMD_GET_FREQ_BY_IDX; tx.target = 0u; tx.u.raw[0] = idx;
                        if (gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx) != 0) break;
                        uint32_t fk = static_cast<uint32_t>(rx.u.return_value);
                        if (fk >= 200000u && fk <= 1500000u) {
                            uint32_t d = (fk > 948000u) ? (fk - 948000u) : (948000u - fk);
                            if (d < medDiff) { medDiff = d; medIdx = idx; medFreq = fk; }
                        }
                    }
                    gMali.medGpuIdx = medIdx;
                    IOLog("Tb375fcMali: GPUEB 3-tier GPU OPPs: burst=%u(%ukHz) med=%u(%ukHz) idle=%u\n",
                          gMali.bestGpuIdx, bestFreq, gMali.medGpuIdx, medFreq, gMali.idleGpuIdx);
                }
                gMali.gpuTier       = 2u;
                {
                    memset(&tx, 0, sizeof(tx));
                    memset(&rx, 0, sizeof(rx));
                    tx.magic = ipiMagic;
                    tx.cmd   = CMD_COMMIT;
                    tx.target = 0u;
                    tx.u.raw[0] = bestIdx;
                    int crc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);
                    IOSleep(2);
                    uint32_t newGpuFreq = rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU);
                    IOLog("Tb375fcMali: GPUEB CMD_COMMIT(tgt=0 idx=%u idle=%u) rc=%d ret=%d -> cur_gpu_freq=%u kHz cur_stack=%u kHz opp=%u volt=%u\n",
                          bestIdx, gMali.idleGpuIdx, crc, rx.u.return_value, newGpuFreq,
                          rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK),
                          rd32(gMali.gpuebDram.va, 0x04u),
                          rd32(gMali.gpuebDram.va, GF_REG_VOLT_CUR_GPU));
                }
                /* Probe TARGET_STACK (tgt=1) OPP table & commit if MT6897 exposes dual-domain STACK clocks */
                {
                    uint32_t bestStIdx = 0u, bestStDiff = 0xFFFFFFFFu, bestStFreq = 0u, lastValidStIdx = 0u;
                    uint32_t turboStIdx = 0u, turboStDiff = 0xFFFFFFFFu, turboStFreq = 0u;
                    uint32_t medStIdx = 0u, medStDiff = 0xFFFFFFFFu;
                    for (uint32_t idx = 0; idx < gpuOppN; ++idx) {
                        memset(&tx, 0, sizeof(tx));
                        memset(&rx, 0, sizeof(rx));
                        tx.magic = ipiMagic;
                        tx.cmd   = CMD_GET_FREQ_BY_IDX;
                        tx.target = 1u;
                        tx.u.raw[0] = idx;
                        if (gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx) != 0) break;
                        uint32_t fk = static_cast<uint32_t>(rx.u.return_value);
                        if (idx == 0 && (fk < 200000u || fk > 1500000u)) break;
                        if (fk >= 200000u && fk <= 1500000u) {
                            lastValidStIdx = idx;
                            uint32_t diff = (fk > targetGpuKhz) ? (fk - targetGpuKhz) : (targetGpuKhz - fk);
                            if (diff < bestStDiff) { bestStDiff = diff; bestStIdx = idx; bestStFreq = fk; }
                            uint32_t tdiff = (fk > turboGpuKhz) ? (fk - turboGpuKhz) : (turboGpuKhz - fk);
                            if (tdiff < turboStDiff) { turboStDiff = tdiff; turboStIdx = idx; turboStFreq = fk; }
                            uint32_t mdiff = (fk > 948000u) ? (fk - 948000u) : (948000u - fk);
                            if (mdiff < medStDiff) { medStDiff = mdiff; medStIdx = idx; }
                        }
                    }
                    if (bestStFreq >= 200000u) {
                        gMali.hasStackDomain = true;
                        gMali.turboStackIdx  = (turboStFreq >= 200000u) ? turboStIdx : bestStIdx;
                        gMali.bestStackIdx   = bestStIdx;
                        gMali.medStackIdx    = medStIdx;
                        gMali.idleStackIdx   = lastValidStIdx;
                        memset(&tx, 0, sizeof(tx));
                        memset(&rx, 0, sizeof(rx));
                        tx.magic = ipiMagic;
                        tx.cmd   = CMD_COMMIT;
                        tx.target = 1u;
                        tx.u.raw[0] = bestStIdx;
                        int scrc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);
                        IOSleep(2);
                        IOLog("Tb375fcMali: GPUEB CMD_COMMIT(tgt=1 idx=%u med=%u idle=%u %u kHz) rc=%d ret=%d -> gpu=%u stack=%u\n",
                              bestStIdx, medStIdx, lastValidStIdx, bestStFreq, scrc, rx.u.return_value,
                              rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU),
                              rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK));
                    }
                    IOLog("Tb375fcMali: GPUEB_DRAM[00..68]: 04=%u 08=%u 0c=%u 10=%u 1c=%u 40=%u 44=%u 48=%u 4c=%u 50=%u 5c=%u 60=%u 120=0x%x\n",
                          rd32(gMali.gpuebDram.va, 0x04u), rd32(gMali.gpuebDram.va, 0x08u),
                          rd32(gMali.gpuebDram.va, 0x0Cu), rd32(gMali.gpuebDram.va, 0x10u),
                          rd32(gMali.gpuebDram.va, 0x1Cu), rd32(gMali.gpuebDram.va, 0x40u),
                          rd32(gMali.gpuebDram.va, 0x44u), rd32(gMali.gpuebDram.va, 0x48u),
                          rd32(gMali.gpuebDram.va, 0x4Cu), rd32(gMali.gpuebDram.va, 0x50u),
                          rd32(gMali.gpuebDram.va, 0x5Cu), rd32(gMali.gpuebDram.va, 0x60u),
                          rd32(gMali.gpuebDram.va, GF_REG_PWR_STATUS));
                }
            }
        }

        MappedPage pllMap = {}, csramMap = {}, mcuCfgMap = {};
        auto logPll = [&](const char *tag) {
            if (!pllMap.va) return;
            static const uint32_t offs[4] = {0x00cu, 0x40cu, 0x80cu, 0xc0cu};
            uint32_t raw[4] = {}, mhz[4] = {};
            for (int i = 0; i < 4; ++i) {
                raw[i] = rd32(pllMap.va, offs[i]);
                uint32_t pcw = raw[i] & 0x3fffffu;
                uint32_t posdiv = (raw[i] >> 24) & 0x7u;
                mhz[i] = (uint32_t)((52ULL * pcw) >> (14u + posdiv)); /* MT6897 ARMPLL 52 MHz effective fin */
            }
            uint32_t div[4] = {};
            if (mcuCfgMap.va) {
                div[0] = rd32(mcuCfgMap.va, 0x100u);
                div[1] = rd32(mcuCfgMap.va, 0x10cu);
                div[2] = rd32(mcuCfgMap.va, 0x118u);
                div[3] = rd32(mcuCfgMap.va, 0x124u);
            }
            IOLog("Tb375fcMali: CPU PLL (%s) MHz: cci=%u cl0=%u cl1=%u cl2=%u | raw=0x%x/0x%x/0x%x/0x%x div=0x%x/0x%x/0x%x/0x%x\n",
                  tag, mhz[0], mhz[1], mhz[2], mhz[3],
                  raw[0], raw[1], raw[2], raw[3],
                  div[0], div[1], div[2], div[3]);
        };
        mapMmio(0x0c030000ULL, 0x1000u, &pllMap);
        mapMmio(0x0c000000ULL, 0x1000u, &mcuCfgMap);
        logPll("before");

        if (mapMmio(0x0011b000ULL, 0x2000u, &csramMap)) {
            uint32_t freqScaleFlag = rd32(csramMap.va, 0xc00u + 0x4ccu); /* REG_FREQ_SCALING @ csram+0x4cc */
            uint32_t cciModeBefore = rd32(csramMap.va, 0xc00u + 0xf9cu); /* OFFS_CCI_TBL_MODE @ csram+0xf9c */
            uint32_t cpuBoostArg = 1u;
            PE_parse_boot_argn("cpuboost", &cpuBoostArg, sizeof(cpuBoostArg));
            static const uint32_t domOff[3] = {0xc10u, 0xd30u, 0xe50u};
            /* Run 32b 3-tier thermal-safe MT6897 CPUHW OPPs (tuned from Run 32 live telemetry):
             *   Run 32 proved MED (1400/1800/2000) never trips MCUPM die-temp, while 2400/2700 tripped
             *   MCUPM down to 374/465 MHz after ~25s without PSCI CPU_SUSPEND.
             *   Tier 2 (Touch/UI burst, 600ms):  L=1600, M=2000, B=2200 MHz (sustained >2GHz, zero 374MHz cliff!)
             *   Tier 1 (GPU-only/video, 250ms):  L=1400, M=1800, B=2000 MHz (cool sustained decode/render!)
             *   Tier 0 (Idle):                   L=900,  M=900,  B=900  MHz (rapid passive cooling!) */
            const uint32_t targetTurboMhz[3] = {
                2000u,
                (cpuBoostArg >= 1u) ? 3200u : 2400u,
                (cpuBoostArg >= 1u) ? 3350u : 2600u,
            };
            const uint32_t targetActMhz[3] = {
                1700u,
                (cpuBoostArg >= 1u) ? 2200u : 2000u,
                (cpuBoostArg >= 1u) ? 2400u : 2200u,
            };
            const uint32_t targetMedMhz[3] = { 1600u, 2100u, 2300u };
            const uint32_t targetIdleMhz[3] = { 1000u, 1200u, 1400u };
            /* Run 33f lock-screen crash fix: Run 33e live-proved SLEEP at 480/500/500 MHz (actual M=399/B=465 MHz,
             * MT6363 minimum VPROC OPP) triggers MT6363_REG_TOPSTATUS drop 0x1e->0x00 and silent silicon reset ~80s
             * into screen-off, whereas IDLE at 900/900/900 MHz ran 69+ min with 0 drops/resets. Keep SLEEP at safe 900MHz! */
            const uint32_t targetSleepMhz[3] = { 1000u, 1200u, 1400u };
            if (boostEn && cpuBoostArg) {
                wr32(csramMap.va, 0xc00u + 0xf9cu, 1u);
            }
            IOLog("Tb375fcMali: CPUHW freqScale=0x%x cciMode=%u->%u\n",
                  freqScaleFlag, cciModeBefore, rd32(csramMap.va, 0xc00u + 0xf9cu));
            gMali.cpuFreqScaleFlag = freqScaleFlag;
            uint32_t validDom = 0u;
            for (int d = 0; d < 3; ++d) {
                uintptr_t base = csramMap.va + domOff[d];
                uint32_t en = rd32(base, 0x84u);
                uint32_t hwSt = rd32(base, 0x8cu);
                uint32_t l0 = rd32(base, 0x00u), l1 = rd32(base, 0x04u), l2 = rd32(base, 0x08u);
                if (boostEn) {
                    uint32_t trbIdx  = 0xFFFFFFFFu, trbDiff  = 0xFFFFFFFFu, trbVal  = 0u;
                    uint32_t bestIdx = 0xFFFFFFFFu, bestDiff = 0xFFFFFFFFu, bestVal = 0u;
                    uint32_t medIdx  = 0xFFFFFFFFu, medDiff  = 0xFFFFFFFFu, medVal  = 0u;
                    uint32_t idleIdx = 0xFFFFFFFFu, idleDiff = 0xFFFFFFFFu, idleVal = 0u;
                    uint32_t slpIdx  = 0xFFFFFFFFu, slpDiff  = 0xFFFFFFFFu, slpVal  = 0u;
                    uint32_t prev = 0xFFFFFFFFu;
                    for (uint32_t i = 0; i < 32u; ++i) {
                        uint32_t v = rd32(base, i * 4u);
                        if (v == 0u || v == prev) continue;
                        prev = v;
                        uint32_t vmhz = (v & 0xFFFu);
                        if (v >= 400000u && v <= 4000000u && (v % 1000u) == 0u) vmhz = v / 1000u;
                        if (vmhz >= 400u && vmhz <= 3600u) {
                            uint32_t dTrb = (vmhz > targetTurboMhz[d]) ? (vmhz - targetTurboMhz[d]) : (targetTurboMhz[d] - vmhz);
                            if (dTrb < trbDiff) { trbDiff = dTrb; trbIdx = i; trbVal = vmhz; }
                            uint32_t dAct = (vmhz > targetActMhz[d]) ? (vmhz - targetActMhz[d]) : (targetActMhz[d] - vmhz);
                            if (dAct < bestDiff) { bestDiff = dAct; bestIdx = i; bestVal = vmhz; }
                            uint32_t dMed = (vmhz > targetMedMhz[d]) ? (vmhz - targetMedMhz[d]) : (targetMedMhz[d] - vmhz);
                            if (dMed < medDiff) { medDiff = dMed; medIdx = i; medVal = vmhz; }
                            uint32_t dIdl = (vmhz > targetIdleMhz[d]) ? (vmhz - targetIdleMhz[d]) : (targetIdleMhz[d] - vmhz);
                            if (dIdl < idleDiff) { idleDiff = dIdl; idleIdx = i; idleVal = vmhz; }
                            uint32_t dSlp = (vmhz > targetSleepMhz[d]) ? (vmhz - targetSleepMhz[d]) : (targetSleepMhz[d] - vmhz);
                            if (dSlp < slpDiff) { slpDiff = dSlp; slpIdx = i; slpVal = vmhz; }
                        }
                    }
                    if (bestIdx != 0xFFFFFFFFu) {
                        if (!en) wr32(base, 0x84u, 1u);
                        uint32_t actW  = freqScaleFlag ? (bestVal * 1000u) : bestIdx;
                        uint32_t trbW  = (trbIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (trbVal  * 1000u) : trbIdx)  : actW;
                        uint32_t medW  = (medIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (medVal  * 1000u) : medIdx)  : actW;
                        uint32_t idleW = (idleIdx != 0xFFFFFFFFu) ? (freqScaleFlag ? (idleVal * 1000u) : idleIdx) : actW;
                        uint32_t slpW  = (slpIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (slpVal  * 1000u) : slpIdx)  : idleW;
                        gMali.cpuTurboVal[d] = trbW;
                        gMali.cpuActVal[d]   = actW;
                        gMali.cpuMedVal[d]   = medW;
                        gMali.cpuIdleVal[d]  = idleW;
                        gMali.cpuSleepVal[d] = slpW;
                        gMali.cpuTurboMhz[d] = (trbIdx  != 0xFFFFFFFFu) ? trbVal  : bestVal;
                        gMali.cpuActMhz[d]   = bestVal;
                        gMali.cpuMedMhz[d]   = (medIdx  != 0xFFFFFFFFu) ? medVal  : bestVal;
                        gMali.cpuIdleMhz[d]  = (idleIdx != 0xFFFFFFFFu) ? idleVal : bestVal;
                        gMali.cpuSleepMhz[d] = (slpIdx  != 0xFFFFFFFFu) ? slpVal  : gMali.cpuIdleMhz[d];
                        validDom++;
                        wr32(base, 0x88u, actW);
                        IOLog("Tb375fcMali: CPUHW dom%d -> turbo=%u(%uMHz) safe=%u(%uMHz) med=%u(%uMHz) idle=%u(%uMHz) lut0..2=%u/%u/%u hwSt=0x%x\n",
                              d, trbW, gMali.cpuTurboMhz[d], actW, gMali.cpuActMhz[d], medW, gMali.cpuMedMhz[d],
                              idleW, gMali.cpuIdleMhz[d], l0 & 0xFFFu, l1 & 0xFFFu, l2 & 0xFFFu, hwSt);
                    }
                }
            }
            IOSleep(10);
            /* Keep csramMap & pllMap permanently mapped for <2us demand-driven DVFS transitions */
            gMali.csramMap = csramMap;
            gMali.cpuTier = 2u;
            gMali.cpuDvfsReady = (boostEn && validDom == 3u);
        }
        logPll("after");
        if (mcuCfgMap.va) unmapMmio(&mcuCfgMap);
        gMali.pllMap = pllMap;

        /* MT6897 DVFSRC (0x1C00F000): Preloader/LK boots LPDDR5X at 3094 Mbps with DVFSRC disabled (bctl=0x8).
         * Call official MT6897 ATF SMC MTK_SIP_VCOREFS_CONTROL(0xC2000506) / MTK_SIP_DVFSRC_INIT(0)
         * to initialize DVFSRC and unlock full LPDDR5X bandwidth (up to 8533 Mbps / 40.8 GB/s)! */
        if (boostEn) {
            auto readDramcMbps = [&]() -> uint32_t {
                uint32_t vco = 0;
                MappedPage phyAo = {}, phyNao = {};
                if (mapMmio(0x10238000ULL, 0x2000u, &phyAo) && mapMmio(0x10236000ULL, 0x2000u, &phyNao)) {
                    uint32_t rE98   = rd32(phyAo.va, 0xE98u);
                    uint32_t shuLv  = (rE98 & 0xC000u) >> 14;
                    uint32_t pllId  = (rE98 & 0x02000000u) ? 1u : 0u;
                    uint32_t shuOff = 0x700u * (shuLv & 1u);
                    uint32_t sdmOff = (pllId ? 0x928u : 0x908u) + shuOff;
                    uint32_t divOff = (pllId ? 0x92Cu : 0x90Cu) + shuOff;
                    uint32_t ck4Off = 0x153Cu + shuOff;
                    uint32_t fbkOff = 0x910u + shuOff;
                    uint32_t dqsOff = 0xD94u + shuOff;
                    uint32_t caOff  = 0x148Cu + shuOff;
                    if (ck4Off < 0x2000u && caOff < 0x2000u && sdmOff < 0x2000u) {
                        uint32_t sdmpcw = (rd32(phyNao.va, sdmOff) & 0x7FFF8u) >> 3;
                        uint32_t posdiv = (rd32(phyNao.va, divOff) & 0x3800u) >> 11;
                        uint32_t ckdiv4 = (rd32(phyAo.va,  ck4Off) & 0x4u) >> 2;
                        uint32_t fbksel = (rd32(phyNao.va, fbkOff) & 0x40u) >> 6;
                        uint32_t dqsop  = (rd32(phyNao.va, dqsOff) & 0x4000000u) >> 26;
                        uint32_t caDiv4 = (rd32(phyAo.va,  caOff)  & 0x4u) >> 2;
                        vco = ((26u * (sdmpcw >> 7)) >> posdiv >> 1 >> ckdiv4) << fbksel;
                        if (dqsop == 1u) vco >>= (caDiv4 ? 2u : 1u);
                    }
                }
                if (phyAo.va)  unmapMmio(&phyAo);
                if (phyNao.va) unmapMmio(&phyNao);
                return vco;
            };
            auto mtkSmc4 = [](uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t *o0, uint64_t *o1) {
                register uint64_t x0 __asm__("x0") = a0;
                register uint64_t x1 __asm__("x1") = a1;
                register uint64_t x2 __asm__("x2") = a2;
                register uint64_t x3 __asm__("x3") = a3;
                register uint64_t x4 __asm__("x4") = 0;
                register uint64_t x5 __asm__("x5") = 0;
                register uint64_t x6 __asm__("x6") = 0;
                register uint64_t x7 __asm__("x7") = 0;
                __asm__ volatile("smc #0"
                    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                    : : "memory");
                if (o0) *o0 = x0;
                if (o1) *o1 = x1;
            };

            uint32_t dramBefore = readDramcMbps();
            uint32_t noDramBoost = 0;
            PE_parse_boot_argn("nodram", &noDramBoost, sizeof(noDramBoost));
            MappedPage dvfsrcMap = {};
            if (mapMmio(0x1C00F000ULL, 0x1000u, &dvfsrcMap)) {
                uint32_t bctl0 = rd32(dvfsrcMap.va, 0x000u);
                uint32_t sw0   = rd32(dvfsrcMap.va, 0x018u);
                uint32_t lvl0  = rd32(dvfsrcMap.va, 0x5F0u);
                uint64_t smcRc = 0xFFFFULL, dramType = 0;
                if (!noDramBoost && !(bctl0 & 1u)) {
                    /* Official MT6897 mtk_dvfsrc_probe() ATF init: locks high OPP! */
                    mtkSmc4(0xC2000506ULL, 0ULL /* MTK_SIP_DVFSRC_INIT */, 0ULL, 0ULL, &smcRc, &dramType);
                    IOSleep(3);
                }
                uint32_t bctl1 = rd32(dvfsrcMap.va, 0x000u);
                if (!noDramBoost && (bctl1 & 1u)) {
                    /* Vote max DRAM OPP9 (8533 Mbps) + max VCORE OPP5 + peak BW */
                    uint32_t swCur = rd32(dvfsrcMap.va, 0x018u);
                    uint32_t swNew = (swCur & ~0x0000F070u) | (9u << 12) | (5u << 4);
                    wr32(dvfsrcMap.va, 0x018u, swNew);
                    wr32(dvfsrcMap.va, 0x1E8u, 0x3FFu); /* DVFSRC_SW_BW */
                    wr32(dvfsrcMap.va, 0x1F4u, 0x3FFu); /* DVFSRC_SW_PEAK_BW */
                    IOSleep(3);
                }
                uint32_t dramAfterInit = readDramcMbps();
                /* If INIT kept a lower boot lock, release lock via MTK_SIP_DVFSRC_START(1) with SW_REQ=OPP9 already voted! */
                uint64_t startRc = 0xFFFFULL;
                if (!noDramBoost && (bctl1 & 1u)) {
                    /* Release boot lock into live DVFSRC dynamic mode (SW_REQ=OPP9 keeps 8528 Mbps active,
                     * while IDLE/SLEEP can dynamically lower LPDDR5X & VCORE for battery life!) */
                    mtkSmc4(0xC2000506ULL, 1ULL /* MTK_SIP_DVFSRC_START */, 0ULL, 0ULL, &startRc, nullptr);
                    IOSleep(3);
                }
                uint32_t dramFinal = readDramcMbps();
                uint32_t lvl1 = rd32(dvfsrcMap.va, 0x5F0u);
                IOLog("Tb375fcMali: DVFSRC initRc=0x%llx type=%llu startRc=0x%llx bctl=0x%x->0x%x swReq=0x%x->0x%x lvl=0x%x->0x%x | DRAMC %u -> %u -> %u Mbps\n",
                      (unsigned long long)smcRc, (unsigned long long)dramType, (unsigned long long)startRc,
                      bctl0, bctl1, sw0, rd32(dvfsrcMap.va, 0x018u), lvl0, lvl1,
                      dramBefore, dramAfterInit, dramFinal);
                gMali.dvfsrcMap = dvfsrcMap;
                gMali.dramTier = 2u;
                gMali.dvfsrcReady = (!noDramBoost && (bctl1 & 1u));
            }
            MappedPage mfgTopMap = {};
            if (mapMmio(0x13FBF000ULL, 0x1000u, &mfgTopMap)) {
                uint32_t c1 = rd32(mfgTopMap.va, 0x704u);
                uint32_t c2 = rd32(mfgTopMap.va, 0x708u);
                uint32_t c3 = rd32(mfgTopMap.va, 0x70Cu);
                if (c1 != 0x14u || c2 != 0x4u || c3 != 0x00400400u) {
                    wr32(mfgTopMap.va, 0x704u, 0x00000014u);
                    wr32(mfgTopMap.va, 0x708u, 0x00000004u);
                    wr32(mfgTopMap.va, 0x70Cu, 0x00400400u);
                }
                IOLog("Tb375fcMali: MFG_TOP AXUSER cfg=0x%x/0x%x/0x%x -> 0x%x/0x%x/0x%x\n",
                      c1, c2, c3, rd32(mfgTopMap.va, 0x704u), rd32(mfgTopMap.va, 0x708u), rd32(mfgTopMap.va, 0x70Cu));
                unmapMmio(&mfgTopMap);
            }
        }
    }

    if (!mapMmio(MT6897_MALI_PHYS, MT6897_MALI_MAP_SIZE, &gMali.maliReg)) {
        IOLog("Tb375fcMali: failed to map mali@13000000\n");
        return false;
    }

    uintptr_t mv = gMali.maliReg.va;
    wr32(mv, GPU_INT_CLEAR, 0xFFFFFFFFu);
    wr32(mv, GPU_CMD, GPU_CMD_SOFT_RESET);
    for (int i = 0; i < 200; ++i) {
        uint32_t raw = rd32(mv, GPU_INT_RAWSTAT);
        if (raw != 0xFFFFFFFFu && (raw & GPU_IRQ_RESET_DONE)) break;
        IOSleep(1);
    }
    wr32(mv, GPU_INT_CLEAR, 0xFFFFFFFFu);
    {
        /* v20ao: Keep MT6897 ACE-Lite opt-in (mali-acelite=1) until full MFG/MAIR snoop
         * config is verified; live v20an proved prot=0+SH=2 alone causes stale-descriptor
         * CS_INVALID_INSTRUCTION (ftl=0x41) / MMU translation faults on CSG[1]. */
        uint32_t aceLiteReq = 0u;
        PE_parse_boot_argn("mali-acelite", &aceLiteReq, sizeof(aceLiteReq));
        uint32_t cohFeat = rd32(mv, GPU_COHERENCY_FEATURES);
        gMali.aceLiteActive = false;
        if (aceLiteReq != 0u && cohFeat != 0xFFFFFFFFu && (cohFeat & 1u) != 0u) {
            /* Match stock mali_kbase_mt6897_r44.ko mtk_platform_cpu_cache_request:
             * SMC 0xC2000530(1, 1, 0, 0, 0, 0, 0) pins MT6897 DSU for ACE-Lite.
             * MediaTek SiP SMCs leave x0 == fid (0xC2000530) or 0 on success (~0ULL on unknown). */
            register uint64_t r0 __asm__("x0") = 0xC2000530ULL;
            register uint64_t r1 __asm__("x1") = 1ULL;
            register uint64_t r2 __asm__("x2") = 1ULL;
            register uint64_t r3 __asm__("x3") = 0ULL;
            register uint64_t r4 __asm__("x4") = 0ULL;
            register uint64_t r5 __asm__("x5") = 0ULL;
            register uint64_t r6 __asm__("x6") = 0ULL;
            register uint64_t r7 __asm__("x7") = 0ULL;
            __asm__ volatile("smc #0"
                             : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3),
                               "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7)
                             :: "x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory");
            if (r0 == 0ULL || r0 == 0xC2000530ULL) {
                gMali.aceLiteActive = true;
            }
            IOLog("Tb375fcMali: [v20an-acelite] ATF DSU SMC 0xC2000530(1,1) rc=0x%llx cohFeat=0x%x -> prot=%u\n",
                  (unsigned long long)r0, cohFeat, gMali.aceLiteActive ? 0u : 31u);
        } else {
            IOLog("Tb375fcMali: [v20an-acelite] skipped req=%u cohFeat=0x%x -> prot=31\n",
                  aceLiteReq, cohFeat);
        }
    }
    wr32(mv, GPU_COHERENCY_PROT, gMali.aceLiteActive ? 0u : 31u);
    wr32(mv, L2_PWRON_LO, 1u);
    for (int i = 0; i < 200; ++i) {
        if (rd32(mv, L2_READY_LO) & 1u) break;
        IOSleep(1);
    }
    wr32(mv, GPU_CMD, GPU_CMD_CYCLE_COUNT_START);

    Tb375fcMaliDevInfo &di = gMali.devInfo;
    memset(&di, 0, sizeof(di));
    di.abi_version               = TB375FC_MALI_ABI_VERSION;
    di.gpu_id                    = rd32(mv, GPU_ID_REG);
    di.gpu_rev                   = 0;
    di.csf_id                    = rd32(mv, GPU_CSF_ID);
    di.l2_features               = rd32(mv, GPU_L2_FEATURES);
    di.tiler_features            = rd32(mv, GPU_TILER_FEATURES);
    di.mem_features              = rd32(mv, GPU_MEM_FEATURES);
    di.mmu_features              = rd32(mv, GPU_MMU_FEATURES);
    di.thread_features           = rd32(mv, GPU_THREAD_FEATURES);
    di.max_threads               = rd32(mv, GPU_THREAD_MAX_THREADS);
    di.thread_max_workgroup_size = rd32(mv, GPU_THREAD_MAX_WG_SIZE);
    di.thread_max_barrier_size   = rd32(mv, GPU_THREAD_MAX_BARRIER);
    di.coherency_features        = rd32(mv, GPU_COHERENCY_FEATURES);
    for (uint32_t i = 0; i < 4; ++i) di.texture_features[i] = rd32(mv, GPU_TEX_FEATURES_0 + i * 4u);
    di.as_present                = rd32(mv, GPU_AS_PRESENT);
    di.selected_coherency        = gMali.aceLiteActive ? 1u : 0u;
    di.shader_present            = static_cast<uint64_t>(rd32(mv, GPU_SHADER_PRESENT_LO)) |
                                   (static_cast<uint64_t>(rd32(mv, GPU_SHADER_PRESENT_HI)) << 32);
    di.tiler_present             = static_cast<uint64_t>(rd32(mv, GPU_TILER_PRESENT_LO)) |
                                   (static_cast<uint64_t>(rd32(mv, GPU_TILER_PRESENT_HI)) << 32);
    di.l2_present                = static_cast<uint64_t>(rd32(mv, GPU_L2_PRESENT_LO)) |
                                   (static_cast<uint64_t>(rd32(mv, GPU_L2_PRESENT_HI)) << 32);
    di.timestamp_frequency       = 24000000ULL;

    size_t fwLen = 0;
    uint8_t *fw = loadMaliFwFromVfs(&fwLen);
    if (!fw) {
        IOLog("Tb375fcMali: mali_csffw.bin missing; HW regs ready but MCU offline\n");
        gMali.ready = true;
        return true;
    }

    constexpr uint32_t kTotalPages = kAs0TotalPages; /* 4 MiB CSF arena */
    /* CSF firmware arena is kernel+MCU only (never userspace-mapped): keep out of 128 MiB DATA_SHARED */
    gMali.csfArenaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut,
        static_cast<size_t>(kTotalPages) * 4096ULL, 0x000000FFFFFFF000ULL);
    if (!gMali.csfArenaDesc || gMali.csfArenaDesc->prepare() != kIOReturnSuccess) {
        IOFreeData(fw, fwLen);
        return false;
    }
    gMali.csfArenaVa = static_cast<uint8_t *>(gMali.csfArenaDesc->getBytesNoCopy());
    memset(gMali.csfArenaVa, 0, static_cast<size_t>(kTotalPages) * 4096ULL);

    uint64_t *l0 = reinterpret_cast<uint64_t *>(arenaPageVa(0));
    uint64_t *l1 = reinterpret_cast<uint64_t *>(arenaPageVa(1));
    uint64_t *l2 = reinterpret_cast<uint64_t *>(arenaPageVa(2));
    l0[0] = (arenaPagePa(1) & 0x0000FFFFFFFFF000ULL) | 0x3ULL;
    l1[0] = (arenaPagePa(2) & 0x0000FFFFFFFFF000ULL) | 0x3ULL;
    for (uint32_t l2i = 0; l2i <= 33u; ++l2i) {
        l2[l2i] = (arenaPagePa(3u + l2i) & 0x0000FFFFFFFFF000ULL) | 0x3ULL;
    }
    uint32_t nextPg = 37u;
    uint32_t magic = 0, hdrSize = 0;
    memcpy(&magic, fw, 4);
    memcpy(&hdrSize, fw + 16, 4);
    if (magic == 0xC3F13A6Eu && hdrSize <= fwLen) {
        uint32_t off = 20u;
        while (off + 4u <= hdrSize) {
            uint32_t ehdr = 0;
            memcpy(&ehdr, fw + off, 4);
            uint32_t etype = ehdr & 0xFFu;
            uint32_t esize = (ehdr >> 8) & 0xFFFFFFu;
            if (esize < 4u || off + esize > hdrSize) break;
            if (etype == 0u && esize >= 24u) {
                uint32_t flags = 0, vaStart = 0, vaEnd = 0, dStart = 0, dEnd = 0;
                memcpy(&flags, fw + off + 4u, 4);
                memcpy(&vaStart, fw + off + 8u, 4);
                memcpy(&vaEnd, fw + off + 12u, 4);
                memcpy(&dStart, fw + off + 16u, 4);
                memcpy(&dEnd, fw + off + 20u, 4);
                if ((flags & 0x20u) == 0u && vaEnd > vaStart && vaEnd <= 0x04200000u && dEnd <= fwLen) {
                    uint32_t numPages = (vaEnd - vaStart) / 4096u;
                    uint32_t dataLen  = (dEnd > dStart) ? (dEnd - dStart) : 0u;
                    for (uint32_t p = 0; p < numPages && nextPg < kTotalPages; ++p) {
                        uint32_t pgIdx = nextPg++;
                        uint8_t *dst = arenaPageVa(pgIdx);
                        uint64_t pa  = arenaPagePa(pgIdx);
                        uint32_t pgOff = p * 4096u;
                        if (pgOff < dataLen) {
                            uint32_t cpy = dataLen - pgOff;
                            if (cpy > 4096u) cpy = 4096u;
                            memcpy(dst, fw + dStart + pgOff, cpy);
                        }
                        uint32_t va = vaStart + pgOff;
                        if (va == 0x04000000u) {
                            gMali.sharedIfaceVa = dst;
                            gMali.sharedIfaceSize = numPages * 4096u;
                        }
                        bool isNc = ((flags & 0x10u) != 0u) || ((flags & 0x08u) == 0u);
                        uint32_t l2Idx = (va >> 21) & 0x1FFu;
                        uint32_t l3Idx = (va >> 12) & 0x1FFu;
                        uint64_t *l3   = reinterpret_cast<uint64_t *>(arenaPageVa(3u + l2Idx));
                        uint64_t pte   = (pa & 0x0000FFFFFFFFF000ULL) | 0x3ULL | (1ULL << 10) | (1ULL << 6);
                        if ((flags & 0x02u) == 0u) pte |= (1ULL << 7);
                        if ((flags & 0x04u) == 0u) pte |= (1ULL << 54);
                        if (isNc) pte |= (0ULL << 2) | (2ULL << 8);
                        else      pte |= (1ULL << 2);
                        l3[l3Idx] = pte;
                    }
                }
            }
            off += esize;
        }
    }
    IOFreeData(fw, fwLen);
    gMali.as0DynBasePage = nextPg;
    gMali.as0DynBaseVa   = 0x04080000u;
    uint32_t availPages  = (kTotalPages > nextPg) ? (kTotalPages - nextPg) : 0u;
    gMali.as0DynCount    = (availPages < kAs0MaxDynPages) ? availPages : kAs0MaxDynPages;
    memset(gMali.as0DynUsed, 0, sizeof(gMali.as0DynUsed));
    cacheFlushRange(gMali.csfArenaVa, static_cast<size_t>(kTotalPages) * 4096ULL);

    wr32(mv, MMU_INT_CLEAR, 0xFFFFFFFFu);
    wr32(mv, MMU_INT_MASK, 0xFFFFFFFFu);
    wr64(mv, AS_REG(0, AS_TRANSTAB_LO), arenaPagePa(0) & 0x0000FFFFFFFFF000ULL);
    wr64(mv, AS_REG(0, AS_MEMATTR_LO), 0x4C4C4C4C4C4C8F4CULL);
    wr64(mv, AS_REG(0, AS_TRANSCFG_LO), 6ULL | (7ULL << 6) | (1ULL << 24));
    wr32(mv, AS_REG(0, AS_COMMAND), AS_CMD_UPDATE);
    for (int i = 0; i < 1000; ++i) {
        if ((rd32(mv, AS_REG(0, AS_STATUS)) & 1u) == 0u) break;
        IODelay(10);
    }

    wr32(mv, JOB_INT_CLEAR, 0xFFFFFFFFu);
    wr32(mv, JOB_INT_MASK, 0xFFFFFFFFu);
    wr32(mv, MCU_CONTROL, MCU_CONTROL_AUTO);
    for (int ms = 0; ms < 500; ++ms) {
        if ((rd32(mv, JOB_INT_RAWSTAT) & JOB_INT_GLOBAL_IF) != 0u) break;
        IOSleep(1);
    }

    if (gMali.sharedIfaceVa) {
        cacheFlushRange(gMali.sharedIfaceVa, gMali.sharedIfaceSize);
        FwGlobalControl *glbCtrl = reinterpret_cast<FwGlobalControl *>(gMali.sharedIfaceVa);
        gMali.glbInOff  = (glbCtrl->input_va  >= CSF_SHARED_BASE_VA) ? (glbCtrl->input_va  - CSF_SHARED_BASE_VA) : 0x1000u;
        gMali.glbOutOff = (glbCtrl->output_va >= CSF_SHARED_BASE_VA) ? (glbCtrl->output_va - CSF_SHARED_BASE_VA) : 0x2000u;
        gMali.csgCount  = glbCtrl->group_num ? glbCtrl->group_num : 8u;
        gMali.csgStride = glbCtrl->group_stride ? glbCtrl->group_stride : 0x100u;
        di.fw_iface_ver = glbCtrl->version;
        di.mcu_alive    = (glbCtrl->version != 0u) ? 1u : 0u;
        di.csg_slot_count          = gMali.csgCount;
        di.cs_slot_count           = 8u;
        di.cs_reg_count            = 96u;
        di.scoreboard_slot_count   = 8u;
        di.unpreserved_cs_reg_count = 4u;

        FwCsgControl *csg0 = getCsgCtrl(0);
        if (csg0) {
            gMali.csCount        = csg0->stream_num ? csg0->stream_num : 8u;
            gMali.csStride       = csg0->stream_stride;
            gMali.csgSuspendSize = csg0->suspend_size;
            di.cs_slot_count     = gMali.csCount;
            FwCsControl *cs0 = getCsCtrl(0, 0);
            if (cs0 && cs0->features) {
                di.cs_reg_count          = (cs0->features & 0xFFu) + 1u;
                di.scoreboard_slot_count = (cs0->features >> 8) & 0xFFu;
            }
        }

        FwGlobalInput  *glbIn  = reinterpret_cast<FwGlobalInput  *>(fwVaToCpu(glbCtrl->input_va));
        FwGlobalOutput *glbOut = reinterpret_cast<FwGlobalOutput *>(fwVaToCpu(glbCtrl->output_va));
        if (glbIn && glbOut && di.mcu_alive) {
            cacheFlushRange(glbOut, sizeof(*glbOut));
            uint32_t ack0 = glbOut->ack;
            glbIn->core_en_mask   = di.shader_present;
            glbIn->poweroff_timer = 0x00000100u;
            glbIn->progress_timer = 0x00040000u;
            glbIn->idle_timer     = 0x00010000u; /* short idle timer so idle CSGs yield endpoints */
            glbIn->ack_irq_mask   = 0xFFFFFFFFu;
            uint32_t toggle = GLB_CFG_ALLOC_EN | GLB_CFG_POWEROFF_TIMER | GLB_CFG_PROGRESS_TIMER;
            uint32_t newReq = (ack0 ^ toggle) | GLB_COUNTER_EN | GLB_IDLE_EN;
            glbIn->req = newReq;
            cacheFlushRange(glbIn, sizeof(*glbIn));
            wr32(mv, CSF_DOORBELL(0), 1u);
            bool cfgAcked = false;
            for (int ms = 0; ms < 500; ++ms) {
                cacheFlushRange(glbOut, sizeof(*glbOut));
                if (((glbOut->ack ^ newReq) & toggle) == 0u) { cfgAcked = true; break; }
                IOSleep(1);
            }
            IOLog("Tb375fcMali: GLB_CFG_ALLOC_EN %s (req=0x%x ack=0x%x suspend=%u cs=%u regs=%u sb=%u as0Dyn=%u)\n",
                  cfgAcked ? "ACK" : "TIMEOUT", newReq, glbOut->ack,
                  gMali.csgSuspendSize, di.cs_slot_count, di.cs_reg_count, di.scoreboard_slot_count,
                  gMali.as0DynCount);
        }
    }

    /* Allocate a single zeroed 4 KiB physical scratch page for MMU page-fault self-healing */
    gMali.faultScratchDesc = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, 4096, 4096);
    if (gMali.faultScratchDesc && gMali.faultScratchDesc->prepare() == kIOReturnSuccess) {
        memset(gMali.faultScratchDesc->getBytesNoCopy(), 0, 4096);
        cacheFlushRange(gMali.faultScratchDesc->getBytesNoCopy(), 4096);
        IOByteCount segLen = 0;
        gMali.faultScratchPa = static_cast<uint64_t>(gMali.faultScratchDesc->getPhysicalSegment(0, &segLen));
    }

    gMali.ready = true;
    IOLog("Tb375fcMali: READY (multi-proc) gpu_id=0x%08x shader=0x%llx coh=0x%x fw=0x%08x csg=%u mcu=%u\n",
          di.gpu_id, (unsigned long long)di.shader_present, di.coherency_features,
          di.fw_iface_ver, di.csg_slot_count, di.mcu_alive);
    return true;
}

} // namespace

/* ---- IOService & IOUserClient classes ---- */

class Tb375fcMali : public IOService {
    OSDeclareDefaultStructors(Tb375fcMali)
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

constexpr uint32_t kMaxClientBos    = 16384u;
constexpr uint32_t kMaxClientVms    = 16u;
constexpr uint32_t kMaxClientGroups = 16u;
constexpr uint32_t kSeqHistSize     = 64u;

struct MaliBoEntry {
    bool                in_use;
    bool                is_shared;
    bool                is_host_rw;
    bool                gpu_clean_published;
    IOMemoryDescriptor *desc;
    uint64_t            size;
    uint64_t            pa0;
    uint32_t            import_seed;
};

struct MaliSeqTarget {
    uint64_t seq;
    uint64_t insert[MALI_MAX_QUEUES_PER_GROUP];
};

struct MaliGroupEntry {
    bool     in_use;
    bool     hw_started;
    bool     hw_suspended; /* true after CSG_STATE_SUSPEND; next bind uses CSG_STATE_RESUME */
    int32_t  hw_slot;      /* -1 when not resident, 0..6 when resident on AS(slot+1)+CSG(slot) */
    uint32_t vm_id;
    uint32_t queue_count;
    uint32_t priority;
    uint32_t max_compute_cores;
    uint32_t max_fragment_cores;
    uint32_t max_tiler_cores;
    uint64_t compute_core_mask;
    uint64_t fragment_core_mask;
    uint64_t tiler_core_mask;
    uint8_t  queuePrio[MALI_MAX_QUEUES_PER_GROUP];
    uint32_t suspendFwVa;
    uint32_t suspendDynIdx;
    uint32_t suspendPages;
    uint32_t ringIoDynIdx;
    uint32_t ringIoPages;
    uint32_t ringIoInFwVa[MALI_MAX_QUEUES_PER_GROUP];
    uint32_t ringIoOutFwVa[MALI_MAX_QUEUES_PER_GROUP];
    FwRingIoInput  *ringIoInCpu[MALI_MAX_QUEUES_PER_GROUP];
    FwRingIoOutput *ringIoOutCpu[MALI_MAX_QUEUES_PER_GROUP];
    uint64_t submitted_seq;
    uint64_t completed_seq; /* accessed atomically for lock-free eviction check in FENCE_WAIT */
    MaliSeqTarget seqHist[kSeqHistSize];
    IOBufferMemoryDescriptor *ringDesc[MALI_MAX_QUEUES_PER_GROUP];
    uint64_t ringGpuVa[MALI_MAX_QUEUES_PER_GROUP];
    uint32_t ringSize[MALI_MAX_QUEUES_PER_GROUP];
    uint64_t ringInsert[MALI_MAX_QUEUES_PER_GROUP];
    uint64_t ringExtract[MALI_MAX_QUEUES_PER_GROUP];
};

class Tb375fcMaliUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Tb375fcMaliUserClient)
public:
    task_t          fTask;
    IOLock         *fLock;
    MaliBoEntry    *fBos;
    MaliVm         *fVms;
    MaliGroupEntry *fGroups;
    uint64_t        fSharedBytes;
    uint32_t        fMaxBoHandle;
    bool            fIsSpringBoard;
    bool            fIsBgDaemon;
    uint32_t        fBoundNext;
    thread_t        fBoundTh[4];
    char            fProcName[17];
    bool            fIsWindowServer;

    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                      OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) APPLE_KEXT_OVERRIDE;
};

namespace {

/* Must be called with gMali.schedLock HELD and NO client->fLock held!
 * If permanent == false (LRU eviction), uses CSG_STATE_SUSPEND into the group's private AS0
 * suspend_buf so all 96 CSF registers (including PanVK's cs_subqueue_ctx_reg) and ring pointers
 * are preserved across CSG_STATE_RESUME!
 * If permanent == true (group destroy / client free / hardware fault), uses CSG_STATE_TERMINATE. */
static void evictHwSlotLocked(uint32_t slotIdx, bool permanent) {
    if (slotIdx >= kMaxHwSlots) return;
    MaliHwSlot &slot = gMali.slots[slotIdx];
    Tb375fcMaliUserClient *owner = slot.ownerClient;
    if (!owner) return;

    uint32_t grpIdx = slot.ownerGroupIdx;
    uint32_t vmIdx  = slot.ownerVmIdx;
    uint32_t csgSlot = slotIdx;
    uint32_t asSlot  = slotIdx + 1u;

    uint32_t qCount = 0;
    uint32_t grpSuspFwVa = 0;
    uint64_t targets[MALI_MAX_QUEUES_PER_GROUP] = {};
    FwRingIoOutput *ioOuts[MALI_MAX_QUEUES_PER_GROUP] = {};
    IOLockLock(owner->fLock);
    if (owner->fGroups && grpIdx > 0 && grpIdx < kMaxClientGroups && owner->fGroups[grpIdx].in_use) {
        MaliGroupEntry &g = owner->fGroups[grpIdx];
        qCount = g.queue_count;
        grpSuspFwVa = g.suspendFwVa;
        for (uint32_t q = 0; q < qCount && q < MALI_MAX_QUEUES_PER_GROUP; ++q) {
            targets[q] = g.ringInsert[q];
            ioOuts[q]  = g.ringIoOutCpu[q];
        }
    }
    IOLockUnlock(owner->fLock);

    /* 1. Brief drain on victim queues before SUSPEND/TERMINATE:
     * Mali CSF natively suspends in-flight CSGs via CSG_STATE_SUSPEND and resumes them cleanly on
     * CSG_STATE_RESUME, so LRU eviction (permanent==false) only waits 20ms (not 1500ms!) to avoid
     * stalling other apps waiting on gMali.schedLock. */
    bool allDone = true;
    if (qCount > 0 && gMali.devInfo.mcu_alive) {
        allDone = false;
        const int drainMaxMs = permanent ? 200 : 100;
        for (int ms = 0; ms < drainMaxMs; ++ms) {
            bool done = true;
            for (uint32_t q = 0; q < qCount; ++q) {
                if (!ioOuts[q] || targets[q] == 0) continue;
                cacheFlushRange(ioOuts[q], 64);
                if (ioOuts[q]->extract < targets[q]) {
                    done = false;
                    break;
                }
            }
            if (done) { allDone = true; break; }
            if (ms < 5) IODelay(100);
            else        IOSleep(1);
        }
    }

    /* Check if any queue on this slot hit a hardware CS fault/fatal; if so, force TERMINATE */
    if (!permanent && gMali.sharedIfaceVa && gMali.devInfo.mcu_alive) {
        for (uint32_t q = 0; q < qCount; ++q) {
            FwCsControl *cc = getCsCtrl(csgSlot, q);
            FwCsOutput  *co = cc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(cc->output_va)) : nullptr;
            if (co) {
                cacheFlushRange(co, sizeof(*co));
                if (co->fault != 0u || co->fatal != 0u) {
                    permanent = true;
                    break;
                }
            }
        }
    }

    /* 2. Suspend (LRU eviction) or Terminate (permanent / faulted) CSG on hardware MCU */
    bool didSuspend = false;
    uint64_t savedExtract[MALI_MAX_QUEUES_PER_GROUP] = {};
    if (gMali.sharedIfaceVa && gMali.devInfo.mcu_alive) {
        FwGlobalControl *glbCtrl = reinterpret_cast<FwGlobalControl *>(gMali.sharedIfaceVa);
        FwGlobalInput   *glbIn   = reinterpret_cast<FwGlobalInput  *>(fwVaToCpu(glbCtrl->input_va));
        FwGlobalOutput  *glbOut  = reinterpret_cast<FwGlobalOutput *>(fwVaToCpu(glbCtrl->output_va));
        FwCsgControl    *csgCtrl = getCsgCtrl(csgSlot);
        FwCsgInput      *csgIn   = csgCtrl ? reinterpret_cast<FwCsgInput  *>(fwVaToCpu(csgCtrl->input_va))  : nullptr;
        FwCsgOutput     *csgOut  = csgCtrl ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(csgCtrl->output_va)) : nullptr;
        if (glbIn && glbOut && csgIn && csgOut) {
            if (!permanent && !allDone && grpSuspFwVa != 0u) {
                cacheFlushRange(csgOut, sizeof(*csgOut));
                csgIn->suspend_buf = grpSuspFwVa;
                csgIn->cs_irq_ack  = csgOut->cs_irq_req;
                csgIn->req = (csgOut->ack & ~CSG_REQ_MASK) | CSG_STATE_SUSPEND;
                cacheFlushRange(csgIn, sizeof(*csgIn));
                IOLockLock(gMali.lock);
                cacheFlushRange(glbOut, sizeof(*glbOut));
                glbIn->doorbell_req = glbOut->doorbell_ack ^ (1u << csgSlot);
                cacheFlushRange(glbIn, sizeof(*glbIn));
                wr32(gMali.maliReg.va, CSF_DOORBELL(0), 1u);
                IOLockUnlock(gMali.lock);
                for (int ms = 0; ms < 250; ++ms) {
                    cacheFlushRange(csgOut, sizeof(*csgOut));
                    if ((csgOut->ack & CSG_STATE_MASK) == CSG_STATE_SUSPEND) {
                        didSuspend = true;
                        break;
                    }
                    if (ms < 5) IODelay(100);
                    else        IOSleep(1);
                }
                if (didSuspend) {
                    for (uint32_t q = 0; q < qCount && q < MALI_MAX_QUEUES_PER_GROUP; ++q) {
                        if (ioOuts[q]) {
                            cacheFlushRange(ioOuts[q], 64);
                            savedExtract[q] = ioOuts[q]->extract;
                        }
                    }
                }
            }
            if (!didSuspend) {
                cacheFlushRange(csgOut, sizeof(*csgOut));
                csgIn->cs_irq_ack = csgOut->cs_irq_req;
                csgIn->req = (csgOut->ack & ~CSG_REQ_MASK) | CSG_STATE_TERMINATE;
                cacheFlushRange(csgIn, sizeof(*csgIn));
                IOLockLock(gMali.lock);
                cacheFlushRange(glbOut, sizeof(*glbOut));
                glbIn->doorbell_req = glbOut->doorbell_ack ^ (1u << csgSlot);
                cacheFlushRange(glbIn, sizeof(*glbIn));
                wr32(gMali.maliReg.va, CSF_DOORBELL(0), 1u);
                IOLockUnlock(gMali.lock);
                for (int it = 0; it < 40; ++it) {
                    if (gMali.maliReg.va && (rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & (1u << asSlot)) != 0u) {
                        wr32(gMali.maliReg.va, MMU_INT_CLEAR, (1u << asSlot));
                        wr32(gMali.maliReg.va, AS_REG(asSlot, AS_COMMAND), AS_CMD_UNLOCK);
                    }
                    cacheFlushRange(csgOut, sizeof(*csgOut));
                    if ((csgOut->ack & CSG_STATE_MASK) == CSG_STATE_TERMINATE) break;
                    if (it < 5) IODelay(100);
                    else        maliShortSleepUs(500u);
                }
            }
        }
    }

    /* 3. Disable hardware AS so MMU holds no stale page-table reference */
    hwDisableAs(asSlot);
    if (gMali.maliReg.va && (rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & (1u << asSlot)) != 0u) {
        wr32(gMali.maliReg.va, MMU_INT_CLEAR, (1u << asSlot));
        wr32(gMali.maliReg.va, AS_REG(asSlot, AS_COMMAND), AS_CMD_UNLOCK);
    }

    /* 4. Update victim software state */
    IOLockLock(owner->fLock);
    if (owner->fGroups && grpIdx > 0 && grpIdx < kMaxClientGroups && owner->fGroups[grpIdx].in_use) {
        MaliGroupEntry &g = owner->fGroups[grpIdx];
        if (allDone || permanent || !didSuspend) {
            __atomic_store_n(&g.completed_seq, g.submitted_seq, __ATOMIC_RELEASE);
        }
        g.hw_started   = false;
        g.hw_suspended = didSuspend;
        __atomic_store_n(&g.hw_slot, -1, __ATOMIC_RELEASE);
        if (didSuspend) {
            for (uint32_t q = 0; q < qCount && q < MALI_MAX_QUEUES_PER_GROUP; ++q) {
                g.ringExtract[q] = savedExtract[q];
            }
        } else {
            for (uint32_t q = 0; q < MALI_MAX_QUEUES_PER_GROUP; ++q) {
                g.ringInsert[q]  = 0;
                g.ringExtract[q] = 0;
            }
        }
    }
    if (owner->fVms && vmIdx > 0 && vmIdx < kMaxClientVms && owner->fVms[vmIdx].in_use) {
        owner->fVms[vmIdx].as_slot_mask &= ~(1u << asSlot);
    }
    IOLockUnlock(owner->fLock);

    if (slotIdx == 0u && gMali.wsLock) {
        IOLockLock(gMali.wsLock);
        if (gMali.wsClient == owner && gMali.wsGroupIdx == grpIdx) {
            gMali.wsClient   = nullptr;
            gMali.wsGroupIdx = 0u;
        }
        IOLockUnlock(gMali.wsLock);
    }
    slot.ownerClient   = nullptr;
    slot.ownerGroupIdx = 0;
    slot.ownerVmIdx    = 0;
    slot.pinnedWs      = false;
    gMali.evictCount++;
}

/* Helper to check if a slot's queues have all drained (called with schedLock held, no fLock held). */
static bool isHwSlotIdleLocked(uint32_t slotIdx) {
    MaliHwSlot &slot = gMali.slots[slotIdx];
    Tb375fcMaliUserClient *owner = slot.ownerClient;
    if (!owner) return true;
    uint32_t grpIdx = slot.ownerGroupIdx;
    uint32_t qCount = 0;
    uint64_t ins[MALI_MAX_QUEUES_PER_GROUP] = {};
    FwRingIoOutput *ioOuts[MALI_MAX_QUEUES_PER_GROUP] = {};
    IOLockLock(owner->fLock);
    if (owner->fGroups && grpIdx > 0 && grpIdx < kMaxClientGroups && owner->fGroups[grpIdx].in_use) {
        qCount = owner->fGroups[grpIdx].queue_count;
        for (uint32_t q = 0; q < qCount && q < MALI_MAX_QUEUES_PER_GROUP; ++q) {
            ins[q]    = owner->fGroups[grpIdx].ringInsert[q];
            ioOuts[q] = owner->fGroups[grpIdx].ringIoOutCpu[q];
        }
    }
    IOLockUnlock(owner->fLock);
    for (uint32_t q = 0; q < qCount; ++q) {
        if (!ioOuts[q] || ins[q] == 0) continue;
        cacheFlushRange(ioOuts[q], 64);
        if (ioOuts[q]->extract < ins[q]) return false;
    }
    return true;
}

/* Bind & start/resume (client, grpIdx) on a hardware AS+CSG slot.
 * Must be called with gMali.schedLock HELD and NO client->fLock held!
 * Returns slot index 0..6 on success, or -1 on failure. */
static int32_t ensureGroupResidentLocked(Tb375fcMaliUserClient *client, uint32_t grpIdx) {
    IOLockLock(client->fLock);
    if (!client->fGroups || grpIdx == 0 || grpIdx >= kMaxClientGroups || !client->fGroups[grpIdx].in_use) {
        IOLockUnlock(client->fLock);
        return -1;
    }
    int32_t curSlot = client->fGroups[grpIdx].hw_slot;
    uint32_t vmId   = client->fGroups[grpIdx].vm_id;
    uint32_t qCount = client->fGroups[grpIdx].queue_count;
    if (curSlot >= 0 && curSlot < (int32_t)kMaxHwSlots &&
        gMali.slots[curSlot].ownerClient == client &&
        gMali.slots[curSlot].ownerGroupIdx == grpIdx) {
        gMali.slots[curSlot].lastUseTick = ++gMali.useClock;
        IOLockUnlock(client->fLock);
        return curSlot;
    }
    if (!client->fVms || vmId == 0 || vmId >= kMaxClientVms || !client->fVms[vmId].in_use) {
        IOLockUnlock(client->fLock);
        return -1;
    }
    IOLockUnlock(client->fLock);

    /* Choose target slot: WindowServer pins Slot 0; all other groups share Slots 1..6 */
    uint32_t chosen = UINT32_MAX;
    uint32_t maxSlots = kMaxHwSlots;
    if (gMali.csgCount > 0 && gMali.csgCount < maxSlots) maxSlots = gMali.csgCount;

    if (client->fIsWindowServer && gMali.slots[0].ownerClient == nullptr) {
        chosen = 0;
    } else {
        uint32_t startSlot = client->fIsWindowServer ? 0u : 1u;
        for (uint32_t s = startSlot; s < maxSlots; ++s) {
            if ((gMali.devInfo.as_present & (1u << (s + 1u))) && gMali.slots[s].ownerClient == nullptr) {
                chosen = s;
                break;
            }
        }
        if (chosen == UINT32_MAX) {
            /* Prefer oldest ALREADY-IDLE non-WS slot; fall back to oldest busy slot */
            uint64_t bestIdleTick = UINT64_MAX;
            uint32_t bestIdleSlot = UINT32_MAX;
            uint64_t bestAnyTick  = UINT64_MAX;
            uint32_t bestAnySlot  = UINT32_MAX;
            for (uint32_t s = 1u; s < maxSlots; ++s) {
                if (!(gMali.devInfo.as_present & (1u << (s + 1u)))) continue;
                if (gMali.slots[s].pinnedWs) continue;
                uint64_t t = gMali.slots[s].lastUseTick;
                if (t < bestAnyTick) { bestAnyTick = t; bestAnySlot = s; }
                if (isHwSlotIdleLocked(s) && t < bestIdleTick) { bestIdleTick = t; bestIdleSlot = s; }
            }
            chosen = (bestIdleSlot != UINT32_MAX) ? bestIdleSlot : bestAnySlot;
            if (chosen != UINT32_MAX) {
                evictHwSlotLocked(chosen, false);
            }
        }
    }
    if (chosen == UINT32_MAX) return -1;

    if (!ensureSlotAs0Buffers(chosen, qCount)) {
        IOLog("Tb375fcMali: AS0 buffer alloc failed for slot %u (%s)\n", chosen, client->fProcName);
        return -1;
    }

    MaliHwSlot &slot = gMali.slots[chosen];
    uint32_t csgSlot = chosen;
    uint32_t asSlot  = chosen + 1u;

    /* Snapshot group & VM fields under client->fLock; preserve ring/pointers & per-group AS0 I/O pages on RESUME */
    uint64_t l0Pa = 0;
    uint32_t queueMask = 0;
    uint64_t ringGpuVa[MALI_MAX_QUEUES_PER_GROUP] = {};
    uint32_t ringSize[MALI_MAX_QUEUES_PER_GROUP]  = {};
    uint32_t ringIoInFwVa[MALI_MAX_QUEUES_PER_GROUP]  = {};
    uint32_t ringIoOutFwVa[MALI_MAX_QUEUES_PER_GROUP] = {};
    uint8_t  qPrio[MALI_MAX_QUEUES_PER_GROUP]     = {};
    uint64_t allowC = 0, allowF = 0, allowT = 0;
    uint32_t maxC = 5u, maxF = 5u, maxT = 1u, grpPrio = 1u;
    uint32_t grpSuspFwVa = 0;
    bool     resuming = false;
    bool     hasPendingOnResume = false;

    IOLockLock(client->fLock);
    MaliGroupEntry &g = client->fGroups[grpIdx];
    MaliVm &vm = client->fVms[vmId];
    if (!g.in_use || !vm.in_use) {
        IOLockUnlock(client->fLock);
        return -1;
    }
    l0Pa        = vm.l0Pa;
    allowC      = g.compute_core_mask  ? g.compute_core_mask  : gMali.devInfo.shader_present;
    allowF      = g.fragment_core_mask ? g.fragment_core_mask : gMali.devInfo.shader_present;
    allowT      = g.tiler_core_mask    ? g.tiler_core_mask    : gMali.devInfo.tiler_present;
    maxC        = g.max_compute_cores  ? g.max_compute_cores  : 5u;
    maxF        = g.max_fragment_cores ? g.max_fragment_cores : 5u;
    if (maxC > 5u) maxC = 5u;
    if (maxF > 5u) maxF = 5u;
    maxT        = 1u; /* Mali-G615 has exactly 1 tiler; never ask MCU for 5 tilers */
    /* Give WindowServer CSF priority 2 (overrideable via wsprio=1..3) and cap non-WS Fragment
     * cores to 4/5 (overrideable via bgmaxf=1..5) so dynamic wallpaper / background apps never
     * starve WindowServer compositing or delay ws-display-sync! */
    static uint32_t sWsPrio = 0u, sBgMaxF = 0u, sBgMaxC = 0u, sDaemonMax = 0u;
    if (sWsPrio == 0u) {
        uint32_t p = 15u;
        if (PE_parse_boot_argn("wsprio", &p, sizeof(p)) && p >= 1u && p <= 15u) sWsPrio = p;
        else sWsPrio = 15u;
        uint32_t bf = 5u;
        if (PE_parse_boot_argn("bgmaxf", &bf, sizeof(bf)) && bf >= 1u && bf <= 5u) sBgMaxF = bf;
        else sBgMaxF = 5u;
        uint32_t bc = 5u;
        if (PE_parse_boot_argn("bgmaxc", &bc, sizeof(bc)) && bc >= 1u && bc <= 5u) sBgMaxC = bc;
        else sBgMaxC = 5u;
        uint32_t dm = 2u;
        if (PE_parse_boot_argn("daemonmax", &dm, sizeof(dm)) && dm >= 1u && dm <= 5u) sDaemonMax = dm;
        else sDaemonMax = 2u;
    }
    bool isBgDaemon = false;
    bool isVisualDaemon = false;
    if (!client->fIsWindowServer) {
        const char *pn = client->fProcName;
        /* v20ah (Phase 2B): Give Poster/Widget/Wallpaper 4 cores (F4/C4) at low CSF priority
         * (1..6, strictly below backboardd=15 and foreground apps=9..14) so MercuryPosterExt
         * finishes wallpaper transitions in <25ms instead of stalling 61-142.5ms on 1 core! */
        isVisualDaemon =
            procNameContains(pn, "Poster") ||
            procNameContains(pn, "Widget") ||
            procNameContains(pn, "Wallpaper");
        isBgDaemon = isVisualDaemon ||
            procNameContains(pn, "Chrono") ||
            procNameContains(pn, "MapKit") ||
            procNameContains(pn, "Snapshot") ||
            procNameContains(pn, "Thumbnail") ||
            procNameContains(pn, "DockFolder") ||
            procNameContains(pn, "iconservices");
        const uint32_t capF = isVisualDaemon ? 4u : (isBgDaemon ? sDaemonMax : sBgMaxF);
        const uint32_t capC = isVisualDaemon ? 4u : (isBgDaemon ? sDaemonMax : sBgMaxC);
        if (maxF > capF) maxF = capF;
        if (maxC > capC) maxC = capC;
        if (isBgDaemon && !isVisualDaemon && sDaemonMax == 1u) {
            const uint64_t bgMask = (gMali.devInfo.shader_present & 0x110000ULL);
            if (bgMask != 0ULL) {
                allowC = bgMask;
                allowF = bgMask;
            }
        }
    }
    if (csgSlot == 0u) {
        grpPrio = sWsPrio;
    } else if (isBgDaemon) {
        /* Strictly unique 1..6 band for background daemons so they NEVER out-prioritize foreground apps (9..14) */
        grpPrio = (csgSlot < 7u) ? (7u - csgSlot) : 1u;
    } else {
        uint32_t slotPrio = (csgSlot < 7u) ? (15u - csgSlot) : 8u;
        if (slotPrio >= sWsPrio && sWsPrio > 1u) slotPrio = sWsPrio - 1u;
        grpPrio = slotPrio;
    }
    grpSuspFwVa = g.suspendFwVa ? g.suspendFwVa : slot.fallbackSuspFwVa;
    resuming    = g.hw_suspended && (g.suspendFwVa != 0u);

    for (uint32_t q = 0; q < g.queue_count; ++q) {
        if (g.ringDesc[q] && g.ringIoInCpu[q] && g.ringIoOutCpu[q]) {
            if (!resuming) {
                g.ringInsert[q]  = 0;
                g.ringExtract[q] = 0;
                memset(g.ringDesc[q]->getBytesNoCopy(), 0, g.ringSize[q]);
                cacheFlushRange(g.ringDesc[q]->getBytesNoCopy(), g.ringSize[q]);
                memset(g.ringIoInCpu[q], 0, 64);
                cacheFlushRange(g.ringIoInCpu[q], 64);
                memset(g.ringIoOutCpu[q], 0, 64);
                cacheFlushRange(g.ringIoOutCpu[q], 64);
            } else {
                /* Keep group's persistent ringIoIn/Out intact across CSG_STATE_RESUME */
                g.ringIoInCpu[q]->insert = g.ringInsert[q];
                cacheFlushRange(g.ringIoInCpu[q], 64);
                cacheFlushRange(g.ringIoOutCpu[q], 64);
                if (g.ringInsert[q] > g.ringIoOutCpu[q]->extract) hasPendingOnResume = true;
            }
            ringGpuVa[q]     = g.ringGpuVa[q];
            ringSize[q]      = g.ringSize[q];
            ringIoInFwVa[q]  = g.ringIoInFwVa[q];
            ringIoOutFwVa[q] = g.ringIoOutFwVa[q];
            qPrio[q]         = g.queuePrio[q] & 0xFu;
            queueMask |= (1u << q);
        }
    }
    vm.as_slot_mask |= (1u << asSlot);
    IOLockUnlock(client->fLock);

    /* Program hardware AS(asSlot) */
    hwProgramAs(asSlot, l0Pa);

    /* Program CS & CSG shared interfaces and START or RESUME CSG on hardware MCU */
    bool started = false;
    uint32_t targetState = resuming ? CSG_STATE_RESUME : CSG_STATE_START;
    FwGlobalControl *glbCtrl = gMali.sharedIfaceVa
        ? reinterpret_cast<FwGlobalControl *>(gMali.sharedIfaceVa) : nullptr;
    FwGlobalInput  *glbIn  = glbCtrl ? reinterpret_cast<FwGlobalInput  *>(fwVaToCpu(glbCtrl->input_va))  : nullptr;
    FwGlobalOutput *glbOut = glbCtrl ? reinterpret_cast<FwGlobalOutput *>(fwVaToCpu(glbCtrl->output_va)) : nullptr;
    FwCsgControl   *csgCtrl = getCsgCtrl(csgSlot);
    FwCsgInput     *csgIn   = csgCtrl ? reinterpret_cast<FwCsgInput  *>(fwVaToCpu(csgCtrl->input_va))  : nullptr;
    FwCsgOutput    *csgOut  = csgCtrl ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(csgCtrl->output_va)) : nullptr;
    uint32_t dbId = csgSlot + 1u;

    if (glbIn && glbOut && csgIn && csgOut && gMali.devInfo.mcu_alive && queueMask) {
        for (uint32_t q = 0; q < qCount; ++q) {
            if (!(queueMask & (1u << q))) continue;
            FwCsControl *csCtrl = getCsCtrl(csgSlot, q);
            FwCsInput   *csIn   = csCtrl ? reinterpret_cast<FwCsInput  *>(fwVaToCpu(csCtrl->input_va))  : nullptr;
            FwCsOutput  *csOut  = csCtrl ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(csCtrl->output_va)) : nullptr;
            if (!csIn || !csOut) continue;
            cacheFlushRange(csOut, sizeof(*csOut));
            csIn->ringbuf_base   = ringGpuVa[q];
            csIn->ringbuf_size   = ringSize[q];
            csIn->ringbuf_input  = ringIoInFwVa[q];
            csIn->ringbuf_output = ringIoOutFwVa[q];
            csIn->config         = qPrio[q] | ((dbId & 0xFFu) << 8);
            csIn->ack_irq_mask   = 0xFFFFFFFFu;
            csIn->req            = (csOut->ack & ~CS_REQ_MASK) |
                                   CS_IDLE_SYNC_WAIT | CS_IDLE_EMPTY | CS_STATE_START;
            cacheFlushRange(csIn, sizeof(*csIn));
        }

        cacheFlushRange(csgOut, sizeof(*csgOut));
        csgIn->allow_compute  = allowC;
        csgIn->allow_fragment = allowF;
        csgIn->allow_other    = static_cast<uint32_t>(allowT);
        csgIn->endpoint_req   = (maxC & 0xFFu) | ((maxF & 0xFFu) << 8) |
                                ((maxT & 0xFu) << 16) | (grpPrio << 28);
        csgIn->config         = asSlot;
        csgIn->suspend_buf    = grpSuspFwVa;
        csgIn->protm_suspend_buf = 0;
        csgIn->ack_irq_mask   = 0xFFFFFFFFu;
        csgIn->cs_irq_ack     = csgOut->cs_irq_req;
        csgIn->doorbell_req   = csgOut->doorbell_ack ^ queueMask;
        uint32_t epBit        = (csgOut->ack ^ CSG_ENDPOINT_CONFIG) & CSG_ENDPOINT_CONFIG;
        csgIn->req            = (csgOut->ack & ~CSG_REQ_MASK) | targetState | epBit;
        cacheFlushRange(csgIn, sizeof(*csgIn));

        IOLockLock(gMali.lock);
        cacheFlushRange(glbOut, sizeof(*glbOut));
        glbIn->doorbell_req = glbOut->doorbell_ack ^ (1u << csgSlot);
        cacheFlushRange(glbIn, sizeof(*glbIn));
        wr32(gMali.maliReg.va, CSF_DOORBELL(0), 1u);
        IOLockUnlock(gMali.lock);

        for (int ms = 0; ms < 500; ++ms) {
            cacheFlushRange(csgOut, sizeof(*csgOut));
            uint32_t st = csgOut->ack & CSG_STATE_MASK;
            if (st == targetState || st == CSG_STATE_START) {
                started = true;
                break;
            }
            if (ms < 10) IODelay(100);
            else         IOSleep(1);
        }

        if (resuming && started) {
            gMali.resumeCount++;
            if (hasPendingOnResume) {
                wr32(gMali.maliReg.va, CSF_DOORBELL(dbId), 1u);
            }
        }
        static uint32_t sStartLogs = 0;
        if (!started || sStartLogs++ < 32u) {
            IOLog("Tb375fcMali: CSG[%u] %s proc=%s as=%u q=%u db=%u prio=%u cores=F%u/C%u ep=0x%x evicts=%u resumes=%u\n",
                  csgSlot, started ? (resuming ? "RESUMED" : "STARTED") : "START_TIMEOUT",
                  client->fProcName, asSlot, qCount, dbId, grpPrio, maxF, maxC,
                  csgOut->status_endpoint_current, gMali.evictCount, gMali.resumeCount);
        }
    }

    slot.ownerClient   = client;
    slot.ownerGroupIdx = grpIdx;
    slot.ownerVmIdx    = vmId;
    slot.pinnedWs      = (client->fIsWindowServer && chosen == 0) || (strcmp(client->fProcName, "SpringBoard") == 0);
    slot.lastUseTick   = ++gMali.useClock;

    IOLockLock(client->fLock);
    client->fGroups[grpIdx].hw_started   = started;
    client->fGroups[grpIdx].hw_suspended = false;
    __atomic_store_n(&client->fGroups[grpIdx].hw_slot, static_cast<int32_t>(chosen), __ATOMIC_RELEASE);
    IOLockUnlock(client->fLock);

    if (client->fIsWindowServer && chosen == 0u && gMali.wsLock) {
        IOLockLock(gMali.wsLock);
        gMali.wsClient   = client;
        gMali.wsGroupIdx = grpIdx;
        IOLockUnlock(gMali.wsLock);
    }
    return static_cast<int32_t>(chosen);
}

/* Detect, log, and self-heal any live Mali-G615 MMU page fault on AS1..AS7 (bits 1..7 of MMU_INT_RAWSTAT).
 * On Mali CSF, an unhandled AS page fault stalls that AS forever and locks up all Fragment cores held by
 * its CSG (causing the entire desktop to freeze). Mapping a zeroed scratch page on translation faults +
 * issuing MMU_INT_CLEAR & AS_CMD_UNLOCK lets the faulting draw finish harmlessly while logging exact VA! */
static bool checkAndRecoverMmuFaults(const char *tag) {
    if (!gMali.ready || !gMali.maliReg.va || !gMali.schedLock) return false;
    uintptr_t mv = gMali.maliReg.va;
    uint32_t mmuIrq = rd32(mv, MMU_INT_RAWSTAT);
    if ((mmuIrq & 0xFEu) == 0u) return false;

    IOLockLock(gMali.schedLock);
    mmuIrq = rd32(mv, MMU_INT_RAWSTAT);
    uint32_t faultMask = mmuIrq & 0xFEu;
    if (faultMask == 0u) {
        IOLockUnlock(gMali.schedLock);
        return false;
    }

    uint32_t shRdy  = rd32(mv, 0x0140u);
    uint32_t tlRdy  = rd32(mv, 0x0150u);
    uint32_t gpuFlt = rd32(mv, 0x003Cu);

    for (uint32_t asSlot = 1u; asSlot <= kMaxHwSlots; ++asSlot) {
        if ((faultMask & (1u << asSlot)) == 0u) continue;
        uint32_t csgSlot = asSlot - 1u;
        uint32_t asFlt   = rd32(mv, AS_REG(asSlot, AS_FAULTSTATUS));
        uint64_t asAddr  = static_cast<uint64_t>(rd32(mv, AS_REG(asSlot, AS_FAULTADDR_LO))) |
                           (static_cast<uint64_t>(rd32(mv, AS_REG(asSlot, AS_FAULTADDR_HI))) << 32);

        MaliHwSlot &slot = gMali.slots[csgSlot];
        Tb375fcMaliUserClient *owner = slot.ownerClient;
        const char *proc = owner ? owner->fProcName : "<none>";
        uint32_t vmIdx   = slot.ownerVmIdx;
        uint32_t grpIdx  = slot.ownerGroupIdx;

        uint32_t fnum = ++gMali.mmuFaultCount;
        bool mappedScratch = false;
        uint32_t vmRecs = 0;

        if (owner && owner->fLock && owner->fVms && vmIdx > 0u && vmIdx < kMaxClientVms) {
            IOLockLock(owner->fLock);
            MaliVm &vm = owner->fVms[vmIdx];
            if (vm.in_use && gMali.faultScratchPa != 0ULL &&
                (asAddr & ~4095ULL) != 0ULL && asAddr < 0x0000FFFFFFFF0000ULL &&
                vm.faultRecoveries < 64u) {
                /* Map faulting page to zeroed scratch page so MMU replay completes harmlessly */
                if (vmMapPage(&vm, asAddr & ~4095ULL, gMali.faultScratchPa,
                              MALI_VM_MAP_NOEXEC | MALI_VM_MAP_UNCACHED)) {
                    vm.faultRecoveries++;
                    mappedScratch = true;
                }
            }
            vmRecs = vm.faultRecoveries;
            IOLockUnlock(owner->fLock);
        }

        if (fnum <= 32u || (fnum % 64u) == 0u) {
            IOLog("Tb375fcMali: MMU FAULT #%u [%s] as=%u csg=%u proc=%s flt=0x%x@0x%llx gpuFlt=0x%x mmu=0x%x shRdy=0x%x tlRdy=0x%x scratch=%u(%u)\n",
                  fnum, tag ? tag : "?", asSlot, csgSlot, proc, asFlt, (unsigned long long)asAddr,
                  gpuFlt, mmuIrq, shRdy, tlRdy, mappedScratch ? 1u : 0u, vmRecs);
            if (owner && owner->fGroups && grpIdx > 0u && grpIdx < kMaxClientGroups) {
                uint32_t qc = owner->fGroups[grpIdx].queue_count;
                if (qc > MALI_MAX_QUEUES_PER_GROUP) qc = MALI_MAX_QUEUES_PER_GROUP;
                for (uint32_t qi = 0u; qi < qc; ++qi) {
                    FwCsControl *cc = getCsCtrl(csgSlot, qi);
                    FwCsOutput  *co = cc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(cc->output_va)) : nullptr;
                    if (co) {
                        cacheFlushRange(co, sizeof(*co));
                        IOLog("Tb375fcMali:   fault-csg%u q[%u] cmd=0x%llx blk=%u wait=0x%x sb=0x%x flt=0x%x(0x%llx) ftl=0x%x(0x%llx)\n",
                              csgSlot, qi, (unsigned long long)co->status_cmd_ptr, co->status_blocked_reason,
                              co->status_wait, co->status_scoreboards,
                              co->fault, (unsigned long long)co->fault_info,
                              co->fatal, (unsigned long long)co->fatal_info);
                    }
                }
            }
        }

        if (asSlot == 1u && gMali.wsLock) IOLockLock(gMali.wsLock);
        if (mappedScratch) {
            hwFlushAs(asSlot, true);
        }
        wr32(mv, MMU_INT_CLEAR, (1u << asSlot));
        wr32(mv, AS_REG(asSlot, AS_COMMAND), AS_CMD_UNLOCK);
        for (int i = 0; i < 1000; ++i) {
            if ((rd32(mv, AS_REG(asSlot, AS_STATUS)) & 1u) == 0u) break;
            IODelay(5);
        }
        if (asSlot == 1u && gMali.wsLock) IOLockUnlock(gMali.wsLock);

        /* v20h: Terminate runaway non-WindowServer CSGs at >=4 faults + 2s VM quarantine */
        if (owner && !owner->fIsWindowServer && vmRecs >= 4u && slot.ownerClient == owner) {
            uint64_t qT = 0, qNs = 0;
            clock_get_uptime(&qT);
            absolutetime_to_nanoseconds(qT, &qNs);
            if (owner->fLock && owner->fVms && vmIdx > 0u && vmIdx < kMaxClientVms) {
                IOLockLock(owner->fLock);
                if (owner->fVms[vmIdx].in_use) {
                    owner->fVms[vmIdx].faultQuarantineUntilNs = qNs + 2000000000ULL;
                    owner->fVms[vmIdx].faultRecoveries = 0u;
                }
                IOLockUnlock(owner->fLock);
            }
            IOLog("Tb375fcMali: terminating runaway faulting proc=%s on csg=%u (faults=%u, 2s quarantine)\n",
                  proc, csgSlot, vmRecs);
            evictHwSlotLocked(csgSlot, true);
        }
    }

    IOLockUnlock(gMali.schedLock);
    return true;
}

/* v20: Service Mali CSF CS_TILER_OOM (BIT(26)) per Linux panthor_sched.c + panthor_heap.c:
 * allocate a fresh pageable chunkSz BO in client->fTask, zero its 64B header, map into VM,
 * flush AS, write encoded (va | (chunkSz >> 12)) to csIn->heap_start/end, ack bit 26 in
 * csIn->req, and ring CSG doorbell + DB0! Lock order: slotLock -> gMali.lock (never fLock). */
static bool serviceGroupTilerOom(Tb375fcMaliUserClient *client, uint32_t grpHandle) {
    if (!client || !gMali.sharedIfaceVa || grpHandle == 0u || grpHandle >= kMaxClientGroups) return false;
    int32_t slotIdx = __atomic_load_n(&client->fGroups[grpHandle].hw_slot, __ATOMIC_ACQUIRE);
    if (slotIdx < 0 || slotIdx >= static_cast<int32_t>(kMaxHwSlots)) return false;
    const uint32_t csgSlot = static_cast<uint32_t>(slotIdx);
    IOLock *slotLock = (client->fIsWindowServer && csgSlot == 0u && gMali.wsLock) ? gMali.wsLock : gMali.schedLock;
    uint32_t oomMask = 0u;
    uint32_t vmId = 0u;
    uint32_t qCount = 0u;
    uint32_t vtS[MALI_MAX_QUEUES_PER_GROUP] = {}, vtE[MALI_MAX_QUEUES_PER_GROUP] = {}, fragE[MALI_MAX_QUEUES_PER_GROUP] = {};
    IOLockLock(slotLock);
    if (gMali.slots[csgSlot].ownerClient == client && gMali.slots[csgSlot].ownerGroupIdx == grpHandle) {
        vmId = gMali.slots[csgSlot].ownerVmIdx;
        qCount = client->fGroups[grpHandle].queue_count;
        if (qCount > MALI_MAX_QUEUES_PER_GROUP) qCount = MALI_MAX_QUEUES_PER_GROUP;
        for (uint32_t q = 0u; q < qCount; ++q) {
            FwCsControl *cc = getCsCtrl(csgSlot, q);
            FwCsInput   *ci = cc ? reinterpret_cast<FwCsInput  *>(fwVaToCpu(cc->input_va))  : nullptr;
            FwCsOutput  *co = cc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(cc->output_va)) : nullptr;
            if (!ci || !co) continue;
            cacheFlushRange(co, sizeof(*co));
            if (((co->ack ^ ci->req) & CS_TILER_OOM) != 0u) {
                oomMask |= (1u << q);
                vtS[q]   = co->heap_vt_start;
                vtE[q]   = co->heap_vt_end;
                fragE[q] = co->heap_frag_end;
            }
        }
    }
    IOLockUnlock(slotLock);
    if (oomMask == 0u || vmId == 0u || vmId >= kMaxClientVms) return false;
    bool servicedAny = false;
    for (uint32_t q = 0u; q < qCount; ++q) {
        if ((oomMask & (1u << q)) == 0u) continue;
        uint32_t chunkSz = 2u * 1024u * 1024u;
        bool canGrow = false;
        const uint32_t maxExtra = client->fIsBgDaemon ? 8u : kMaxExtraHeapChunks;
        IOLockLock(client->fLock);
        if (client->fVms && client->fVms[vmId].in_use) {
            if (client->fVms[vmId].heapChunkSize >= 128u * 1024u) chunkSz = client->fVms[vmId].heapChunkSize;
            canGrow = (client->fVms[vmId].heapExtraCount < maxExtra);
        }
        IOLockUnlock(client->fLock);
        uint64_t chunkVa = 0ULL;
        uint32_t extraNow = 0u;
        if (canGrow) {
            IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithOptions(
                client->fTask, kIODirectionInOut | kIOMemoryPageable, chunkSz, 4096);
            if (desc && desc->prepare() == kIOReturnSuccess) {
                IOMemoryMap *kmap = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
                if (kmap) {
                    uint8_t *cpu = reinterpret_cast<uint8_t *>(kmap->getVirtualAddress());
                    if (cpu) {
                        memset(cpu, 0, 4096);
                        cacheFlushRange(cpu, 4096);
                    }
                    kmap->release();
                    IOLockLock(client->fLock);
                    if (client->fVms && client->fVms[vmId].in_use &&
                        client->fVms[vmId].heapExtraCount < maxExtra) {
                        MaliVm &vm = client->fVms[vmId];
                        uint64_t va = vm.nextInternalVa;
                        vm.nextInternalVa += (static_cast<uint64_t>(chunkSz) + 0xFFFFFULL) & ~0xFFFFFULL;
                        if (vmMapRange(&vm, va, desc, 0ULL, chunkSz / 4096ULL, MALI_VM_MAP_NOEXEC)) {
                            vm.heapExtraDescs[vm.heapExtraCount++] = desc;
                            extraNow = vm.heapExtraCount;
                            chunkVa = va;
                            desc = nullptr;
                        }
                    }
                    IOLockUnlock(client->fLock);
                }
                if (desc) { desc->complete(); desc->release(); }
            } else if (desc) {
                desc->release();
            }
        }
        IOLockLock(slotLock);
        if (gMali.slots[csgSlot].ownerClient == client && gMali.slots[csgSlot].ownerGroupIdx == grpHandle) {
            if (chunkVa != 0ULL) {
                IOLockLock(gMali.lock);
                hwFlushAs(csgSlot + 1u, true);
                IOLockUnlock(gMali.lock);
            }
            FwGlobalControl *glbCtrl = reinterpret_cast<FwGlobalControl *>(gMali.sharedIfaceVa);
            FwGlobalInput   *glbIn   = glbCtrl ? reinterpret_cast<FwGlobalInput  *>(fwVaToCpu(glbCtrl->input_va))  : nullptr;
            FwGlobalOutput  *glbOut  = glbCtrl ? reinterpret_cast<FwGlobalOutput *>(fwVaToCpu(glbCtrl->output_va)) : nullptr;
            FwCsgControl    *csgCtrl = getCsgCtrl(csgSlot);
            FwCsgInput      *csgIn   = csgCtrl ? reinterpret_cast<FwCsgInput  *>(fwVaToCpu(csgCtrl->input_va))  : nullptr;
            FwCsgOutput     *csgOut  = csgCtrl ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(csgCtrl->output_va)) : nullptr;
            FwCsControl     *csCtrl  = getCsCtrl(csgSlot, q);
            FwCsInput       *csIn    = csCtrl  ? reinterpret_cast<FwCsInput   *>(fwVaToCpu(csCtrl->input_va))   : nullptr;
            FwCsOutput      *csOut   = csCtrl  ? reinterpret_cast<FwCsOutput  *>(fwVaToCpu(csCtrl->output_va))  : nullptr;
            if (glbIn && glbOut && csgIn && csgOut && csIn && csOut) {
                cacheFlushRange(csOut, sizeof(*csOut));
                if (((csOut->ack ^ csIn->req) & CS_TILER_OOM) != 0u) {
                    const uint64_t enc = (chunkVa != 0ULL)
                        ? ((chunkVa & ~4095ULL) | (static_cast<uint64_t>(chunkSz) >> 12)) : 0ULL;
                    csIn->heap_start = enc;
                    csIn->heap_end   = enc;
                    csIn->req        = (csIn->req & ~CS_TILER_OOM) | (csOut->ack & CS_TILER_OOM);
                    cacheFlushRange(csIn, sizeof(*csIn));
                    cacheFlushRange(csgOut, sizeof(*csgOut));
                    csgIn->doorbell_req = csgOut->doorbell_ack ^ (1u << q);
                    cacheFlushRange(csgIn, sizeof(*csgIn));
                    IOLockLock(gMali.lock);
                    cacheFlushRange(glbOut, sizeof(*glbOut));
                    glbIn->doorbell_req = glbOut->doorbell_ack ^ (1u << csgSlot);
                    cacheFlushRange(glbIn, sizeof(*glbIn));
                    wr32(gMali.maliReg.va, CSF_DOORBELL(0), 1u);
                    IOLockUnlock(gMali.lock);
                    servicedAny = true;
                }
            }
        }
        IOLockUnlock(slotLock);
        static uint32_t sOomLogs = 0u;
        if (__atomic_fetch_add(&sOomLogs, 1u, __ATOMIC_RELAXED) < 48u) {
            IOLog("Tb375fcMali: [tiler-oom] proc=%s csg=%u q=%u +%uKB va=0x%llx (%u/%u vt=%u..%u frag=%u)\n",
                  client->fProcName, csgSlot, q, chunkVa ? (chunkSz >> 10) : 0u,
                  (unsigned long long)chunkVa, extraNow, kMaxExtraHeapChunks, vtS[q], vtE[q], fragE[q]);
        }
    }
    return servicedAny;
}

/* v20h: Rescue WindowServer (backboardd) when any non-WS CSG stalls on CS_FAULT/CS_FATAL or
 * when a background daemon hogs the sole Mali-G615 Tiler for >12ms during a display frame! */
static void sweepStalledNonWsForWs(uint64_t nowNs) {
    if (!gMali.ready || !gMali.schedLock || !gMali.sharedIfaceVa) return;
    IOLockLock(gMali.schedLock);
    uint32_t maxS = (gMali.csgCount > 0u && gMali.csgCount < kMaxHwSlots) ? gMali.csgCount : kMaxHwSlots;
    for (uint32_t s = 1u; s < maxS; ++s) {
        Tb375fcMaliUserClient *other = gMali.slots[s].ownerClient;
        if (!other || other->fIsWindowServer) continue;
        uint32_t grpIdx = gMali.slots[s].ownerGroupIdx;
        uint32_t vmIdx  = gMali.slots[s].ownerVmIdx;
        FwCsgControl *oc = getCsgCtrl(s);
        FwCsgOutput  *oo = oc ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(oc->output_va)) : nullptr;
        uint32_t oep = 0u;
        if (oo) { cacheFlushRange(oo, sizeof(*oo)); oep = oo->status_endpoint_current; }
        bool hasCsFault = false;
        uint32_t fltVal = 0u, ftlVal = 0u;
        uint32_t qc = 1u;
        if (other->fGroups && grpIdx > 0u && grpIdx < kMaxClientGroups) {
            qc = other->fGroups[grpIdx].queue_count;
            if (qc > MALI_MAX_QUEUES_PER_GROUP) qc = MALI_MAX_QUEUES_PER_GROUP;
        }
        for (uint32_t q = 0u; q < qc; ++q) {
            FwCsControl *cc = getCsCtrl(s, q);
            FwCsOutput  *co = cc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(cc->output_va)) : nullptr;
            if (!co) continue;
            cacheFlushRange(co, sizeof(*co));
            if (co->fault != 0u || co->fatal != 0u) {
                hasCsFault = true;
                fltVal = co->fault;
                ftlVal = co->fatal;
                break;
            }
        }
        const bool bgHoldingTiler = (other->fIsBgDaemon && ((oep & 0x10000u) != 0u));
        if (hasCsFault || bgHoldingTiler) {
            IOLog("Tb375fcMali: [v20h-ws-rescue] TERMINATING CSG[%u] proc=%s ep=0x%x flt=0x%x ftl=0x%x bgTiler=%u\n",
                  s, other->fProcName, oep, fltVal, ftlVal, bgHoldingTiler ? 1u : 0u);
            if (other->fLock && other->fVms && vmIdx > 0u && vmIdx < kMaxClientVms) {
                IOLockLock(other->fLock);
                if (other->fVms[vmIdx].in_use && hasCsFault) {
                    other->fVms[vmIdx].faultQuarantineUntilNs = nowNs + 2000000000ULL;
                    other->fVms[vmIdx].faultRecoveries = 0u;
                }
                IOLockUnlock(other->fLock);
            }
            evictHwSlotLocked(s, true);
        }
    }
    IOLockUnlock(gMali.schedLock);
}

} // namespace

OSDefineMetaClassAndStructors(Tb375fcMali, IOService)
OSDefineMetaClassAndStructors(Tb375fcMaliUserClient, IOUserClient)

bool Tb375fcMali::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    setName(TB375FC_MALI_SERVICE_NAME);
    setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
    registerService();
    return true;
}

extern "C" void tb375fc_mali_note_ui_activity(void);
extern "C" uint32_t tb375fc_get_orient_state(void) __attribute__((weak));
extern "C" int sysctl_thread_bind_cpuid(int cpuid);
extern "C" int cpu_number(void);
extern "C" volatile uint32_t sched_run_buckets[8];

IOReturn Tb375fcMali::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                    OSDictionary *properties, IOUserClient **handler) {
    Tb375fcMaliUserClient *uc = new Tb375fcMaliUserClient;
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties) ||
        !uc->attach(this) || !uc->start(this)) {
        uc->release();
        return kIOReturnError;
    }
    static uint32_t sOpenLogs = 0;
    if (sOpenLogs++ < 32u || uc->fIsWindowServer) {
        IOLog("Tb375fcMali: newUserClient #%u proc=%s ws=%d\n", sOpenLogs, uc->fProcName, uc->fIsWindowServer ? 1 : 0);
    }
    if (!uc->fIsWindowServer) {
        tb375fc_mali_note_ui_activity();
    }
    *handler = uc;
    return kIOReturnSuccess;
}

bool Tb375fcMaliUserClient::initWithTask(task_t owningTask, void *securityToken,
                                         UInt32 type, OSDictionary *properties) {
    if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) return false;
    fTask   = owningTask;
    fLock   = IOLockAlloc();
    fBos    = static_cast<MaliBoEntry *>(IOMallocZeroData(sizeof(MaliBoEntry) * kMaxClientBos));
    fVms    = static_cast<MaliVm *>(IOMallocZeroData(sizeof(MaliVm) * kMaxClientVms));
    fGroups = static_cast<MaliGroupEntry *>(IOMallocZeroData(sizeof(MaliGroupEntry) * kMaxClientGroups));
    fSharedBytes = 0;
    memset(fProcName, 0, sizeof(fProcName));
    proc_selfname(fProcName, sizeof(fProcName));
    fIsWindowServer = (strcmp(fProcName, "backboardd") == 0 || strcmp(fProcName, "WindowServer") == 0);
    fIsSpringBoard  = (strcmp(fProcName, "SpringBoard") == 0);
    fIsBgDaemon     = (!fIsWindowServer && !fIsSpringBoard && (
        procNameContains(fProcName, "Poster") ||
        procNameContains(fProcName, "Widget") ||
        procNameContains(fProcName, "Wallpaper") ||
        procNameContains(fProcName, "Chrono") ||
        procNameContains(fProcName, "MapKit") ||
        procNameContains(fProcName, "Snapshot") ||
        procNameContains(fProcName, "Thumbnail") ||
        procNameContains(fProcName, "DockFolder") ||
        procNameContains(fProcName, "iconservices") ||
        procNameContains(fProcName, "ReportCrash")));
    for (uint32_t bi = 0; bi < 4u; ++bi) fBoundTh[bi] = THREAD_NULL;
    fBoundNext = 0u;
    if (fGroups) {
        for (uint32_t i = 0; i < kMaxClientGroups; ++i) fGroups[i].hw_slot = -1;
    }
    return fLock && fBos && fVms && fGroups;
}

IOReturn Tb375fcMaliUserClient::clientClose(void) {
    terminate();
    return kIOReturnSuccess;
}

void Tb375fcMaliUserClient::free(void) {
    MaliMmioGuard mmioGuard("uc-free");
    tb375fc_vdec_close_owner(this);
    /* CRITICAL: Evict and terminate any resident hardware CSG/AS slots owned by this client
     * BEFORE releasing ring buffers, page tables, or BOs! */
    if (gMali.schedLock) {
        IOLockLock(gMali.schedLock);
        for (uint32_t s = 0; s < kMaxHwSlots; ++s) {
            if (gMali.slots[s].ownerClient == this) {
                evictHwSlotLocked(s, true);
            }
        }
        IOLockUnlock(gMali.schedLock);
    }

    if (fGroups) {
        for (uint32_t i = 0; i < kMaxClientGroups; ++i) {
            if (fGroups[i].in_use) {
                if (fGroups[i].suspendPages > 0) {
                    freeAs0Pages(fGroups[i].suspendDynIdx, fGroups[i].suspendPages);
                    fGroups[i].suspendPages = 0;
                    fGroups[i].suspendFwVa = 0;
                }
                if (fGroups[i].ringIoPages > 0) {
                    freeAs0Pages(fGroups[i].ringIoDynIdx, fGroups[i].ringIoPages);
                    fGroups[i].ringIoPages = 0;
                }
                for (uint32_t q = 0; q < fGroups[i].queue_count; ++q) {
                    if (fGroups[i].ringDesc[q]) {
                        fGroups[i].ringDesc[q]->complete();
                        fGroups[i].ringDesc[q]->release();
                    }
                }
            }
        }
        IOFreeData(fGroups, sizeof(MaliGroupEntry) * kMaxClientGroups);
        fGroups = nullptr;
    }
    if (fVms) {
        for (uint32_t i = 0; i < kMaxClientVms; ++i) {
            if (fVms[i].in_use) vmFreeStorage(&fVms[i]);
        }
        IOFreeData(fVms, sizeof(MaliVm) * kMaxClientVms);
        fVms = nullptr;
    }
    if (fBos) {
        for (uint32_t i = 0; i < kMaxClientBos; ++i) {
            if (fBos[i].in_use && fBos[i].desc) {
                if (fBos[i].is_shared && gMali.lock) {
                    IOLockLock(gMali.lock);
                    if (gMali.sharedKmemBytes >= fBos[i].size) gMali.sharedKmemBytes -= fBos[i].size;
                    IOLockUnlock(gMali.lock);
                }
                fBos[i].desc->complete();
                fBos[i].desc->release();
            }
        }
        IOFreeData(fBos, sizeof(MaliBoEntry) * kMaxClientBos);
        fBos = nullptr;
    }
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    IOUserClient::free();
}

IOReturn Tb375fcMaliUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                    IOMemoryDescriptor **memory) {
    if (!memory || type == 0 || type >= kMaxClientBos) return kIOReturnBadArgument;
    IOLockLock(fLock);
    MaliBoEntry &b = fBos[type];
    if (!b.in_use || !b.desc) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    b.desc->retain();
    *memory = b.desc;
    if (options) *options = kIOMapWriteCombineCache;
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn Tb375fcMaliUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                               IOExternalMethodDispatch *, OSObject *, void *) {
    if (!gMali.ready || !args) return kIOReturnNotReady;

    if (!fIsBgDaemon && (selector == MALI_SEL_GROUP_SUBMIT || selector == MALI_SEL_FENCE_WAIT ||
                         selector == MALI_SEL_BO_IMPORT_HOST || selector == MALI_SEL_BO_CREATE ||
                         selector == MALI_SEL_DEV_QUERY || selector == MALI_SEL_GROUP_CREATE)) {
        extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);
        thread_t curTh = current_thread();
        static thread_t sWsSubmitTh = THREAD_NULL;
        static uint32_t sPcoreLogs = 0u;
        if (fIsWindowServer && selector == MALI_SEL_GROUP_SUBMIT) {
            if (__atomic_load_n(&sWsSubmitTh, __ATOMIC_RELAXED) != curTh) {
                __atomic_store_n(&sWsSubmitTh, curTh, __ATOMIC_RELAXED);
                int32_t imp = 63;
                (void)thread_policy_set(curTh, 3u, &imp, 1u);
                int c0 = cpu_number();
                int brc = sysctl_thread_bind_cpuid(7);
                if (__atomic_fetch_add(&sPcoreLogs, 1u, __ATOMIC_RELAXED) < 32u) {
                    IOLog("Tb375fcMali: [pcore] proc=%s sel=%u role=ws-submit cpu %d->7(now=%d) rc=%d\n",
                          fProcName, selector, c0, cpu_number(), brc);
                }
            }
        } else if (fIsWindowServer || fIsSpringBoard) {
            /* v20ah (Phase 2B): Do NOT hard-pin SpringBoard or fg-app threads to single CPU 4/5
             * (which caused SpringBoard + mtkVblankFlipLoop + fg-app to pile onto CPU 5!).
             * Keep imp=63 priority boost for backboardd & SpringBoard so XNU schedules them freely
             * across all Big A715 cores (CPU 4..7) with zero single-core bottleneck! */
            if (curTh != __atomic_load_n(&sWsSubmitTh, __ATOMIC_RELAXED)) {
                bool seen = false;
                for (uint32_t bi = 0u; bi < 4u; ++bi) {
                    if (__atomic_load_n(&fBoundTh[bi], __ATOMIC_RELAXED) == curTh) { seen = true; break; }
                }
                if (!seen) {
                    uint32_t slot = __atomic_fetch_add(&fBoundNext, 1u, __ATOMIC_RELAXED) & 3u;
                    __atomic_store_n(&fBoundTh[slot], curTh, __ATOMIC_RELAXED);
                    int32_t imp = 63;
                    (void)thread_policy_set(curTh, 3u, &imp, 1u);
                    if (__atomic_fetch_add(&sPcoreLogs, 1u, __ATOMIC_RELAXED) < 16u) {
                        IOLog("Tb375fcMali: [pcore] proc=%s sel=%u role=%s prio=63 unbound(cpu=%d)\n",
                              fProcName, selector, fIsWindowServer ? "ws-aux" : "sb", cpu_number());
                    }
                }
            }
        }
    }

    if (selector != MALI_SEL_DEBUG_LOG && selector < MALI_SEL_VDEC_QUERY) {
        __atomic_add_fetch(&gMali.maliMmioUsers, 1u, __ATOMIC_SEQ_CST);
        gpuebEnsureAwake("ext");
    }
    struct ExtMmioRelease {
        bool armed;
        ~ExtMmioRelease() { if (armed) __atomic_sub_fetch(&gMali.maliMmioUsers, 1u, __ATOMIC_RELEASE); }
    } extMmioRel{ selector != MALI_SEL_DEBUG_LOG && selector < MALI_SEL_VDEC_QUERY };
    switch (selector) {
    case MALI_SEL_DEBUG_LOG: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliDebugLogIn))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcMaliDebugLogIn *>(args->structureInput);
        char buf[sizeof(in->msg) + 1];
        memcpy(buf, in->msg, sizeof(in->msg));
        buf[sizeof(in->msg)] = '\0';
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = '\0';
        if (len > 0) IOLog("%s\n", buf);
        return kIOReturnSuccess;
    }

    case MALI_SEL_DEV_QUERY: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliDevInfo))
            return kIOReturnBadArgument;
        Tb375fcMaliDevInfo info = gMali.devInfo;
        uintptr_t mv = gMali.maliReg.va;
        info.current_timestamp = static_cast<uint64_t>(rd32(mv, GPU_TIMESTAMP_LO)) |
                                 (static_cast<uint64_t>(rd32(mv, GPU_TIMESTAMP_HI)) << 32);
        info.pad0 = (&tb375fc_get_orient_state != nullptr) ? tb375fc_get_orient_state() : 0u;
        memcpy(args->structureOutput, &info, sizeof(info));
        args->structureOutputSize = sizeof(info);
        return kIOReturnSuccess;
    }

    case MALI_SEL_BO_CREATE: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliBoCreateIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliBoCreateOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcMaliBoCreateIn *>(args->structureInput);
        uint64_t sz = (in->size + 4095ULL) & ~4095ULL;
        if (sz == 0 || sz > 512ULL * 1024ULL * 1024ULL) return kIOReturnBadArgument;

        IOBufferMemoryDescriptor *desc = nullptr;
        /* Live Boot 155 verified kmem_data_shared_range = 2,113 MiB!
         * On Boot 155, iconservicesagent exceeded the 32 MiB non-WS cap (m=81 MB -> 17.7 ms dc cvac)
         * and WindowServer reached 684 MB RSS. Raise WC caps to 32 MiB/BO, 256 MiB WS, 128 MiB non-WS,
         * 1024 MiB global (still leaving >1,080 MiB of DATA_SHARED free) so zero apps fall back to dc cvac! */
        bool allowShared = false;
        /* v20am: Raised safe kmem_data_shared_range ceilings (global <= 1280 MiB, WS <= 768 MiB,
         * non-WS <= 192 MiB, single BO <= 96 MiB on 2,113 MiB DATA_SHARED) so backboardd never
         * overflows 512 MiB by 10-15 MiB into 23-65 MB BO_CREATE WC fallback dc civac stalls! */
        uint64_t maxSingleShared = 96ULL * 1024ULL * 1024ULL;
        if ((in->flags & MALI_BO_NO_MMAP) == 0 && sz <= maxSingleShared) {
            IOLockLock(fLock);
            bool clientOk = fIsWindowServer
                ? (fSharedBytes + sz <= 768ULL * 1024ULL * 1024ULL)
                : (fSharedBytes + sz <= 192ULL * 1024ULL * 1024ULL);
            IOLockUnlock(fLock);
            if (clientOk) {
                IOLockLock(gMali.lock);
                if (gMali.sharedKmemBytes + sz <= 1280ULL * 1024ULL * 1024ULL) {
                    gMali.sharedKmemBytes += sz;
                    allowShared = true;
                }
                IOLockUnlock(gMali.lock);
            }
        }
        bool usedShared = false;
        if (allowShared) {
            desc = IOBufferMemoryDescriptor::withOptions(
                kIOMemoryKernelUserShared | kIODirectionInOut | kIOMapWriteCombineCache, sz, 4096);
            if (desc && desc->prepare() == kIOReturnSuccess) {
                zeroNoDcZva(desc->getBytesNoCopy(), sz);
                cacheFlushRange(desc->getBytesNoCopy(), sz);
                usedShared = true;
            } else {
                if (desc) { desc->release(); desc = nullptr; }
                IOLockLock(gMali.lock);
                if (gMali.sharedKmemBytes >= sz) gMali.sharedKmemBytes -= sz;
                IOLockUnlock(gMali.lock);
            }
        }
        if (!usedShared) {
            if ((in->flags & MALI_BO_NO_MMAP) == 0) {
                static uint32_t sWcFallLog = 0;
                if (sWcFallLog++ < 8u) {
                    IOLog("Tb375fcMali: BO_CREATE WC fallback proc=%s sz=%llu fSh=%lluMB gSh=%lluMB\n",
                          fProcName, (unsigned long long)sz,
                          (unsigned long long)(fSharedBytes >> 20),
                          (unsigned long long)(gMali.sharedKmemBytes >> 20));
                }
                /* Force userspace to allocate clean Normal-WB anon mmap + BO_IMPORT_HOST */
                return kIOReturnNoMemory;
            }
            desc = IOBufferMemoryDescriptor::inTaskWithOptions(
                fTask, kIODirectionInOut | kIOMemoryPageable, sz, 4096);
            if (!desc || desc->prepare() != kIOReturnSuccess) {
                if (desc) { desc->release(); desc = nullptr; }
                /* Run 33e: fTask hit user_wire_limit -> fall back to kmem_data_shared_range! */
                bool fbOk = false;
                if (sz <= 96ULL * 1024ULL * 1024ULL) {
                    IOLockLock(gMali.lock);
                    if (gMali.sharedKmemBytes + sz <= 1280ULL * 1024ULL * 1024ULL) {
                        gMali.sharedKmemBytes += sz;
                        fbOk = true;
                    }
                    IOLockUnlock(gMali.lock);
                }
                if (fbOk) {
                    desc = IOBufferMemoryDescriptor::withOptions(
                        kIOMemoryKernelUserShared | kIODirectionInOut | kIOMapWriteCombineCache, sz, 4096);
                    if (desc && desc->prepare() == kIOReturnSuccess) {
                        zeroNoDcZva(desc->getBytesNoCopy(), sz);
                        cacheFlushRange(desc->getBytesNoCopy(), sz);
                        usedShared = true;
                    } else {
                        if (desc) { desc->release(); desc = nullptr; }
                        IOLockLock(gMali.lock);
                        if (gMali.sharedKmemBytes >= sz) gMali.sharedKmemBytes -= sz;
                        IOLockUnlock(gMali.lock);
                    }
                }
                if (!usedShared) {
                    static uint32_t sNoMmapFailLog = 0;
                    if (sNoMmapFailLog++ < 12u) {
                        IOLog("Tb375fcMali: BO_CREATE NO_MMAP FAIL proc=%s sz=%llu fSh=%lluMB gSh=%lluMB\n",
                              fProcName, (unsigned long long)sz,
                              (unsigned long long)(fSharedBytes >> 20),
                              (unsigned long long)(gMali.sharedKmemBytes >> 20));
                    }
                    return kIOReturnNoMemory;
                }
            }
            /* Zero & clean NO_MMAP BOs to DRAM so GPU never reads stale uninitialized lines */
            if (!usedShared && sz <= 64ULL * 1024ULL * 1024ULL) {
                IOMemoryMap *kmap = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
                if (kmap) {
                    void *va = reinterpret_cast<void *>(kmap->getVirtualAddress());
                    if (va) {
                        memset(va, 0, sz);
                        cacheFlushRange(va, sz);
                    }
                    kmap->release();
                }
            }
        }

        IOLockLock(fLock);
        uint32_t handle = 0;
        for (uint32_t i = 1; i < kMaxClientBos; ++i) {
            if (!fBos[i].in_use) {
                fBos[i].in_use = true;
                fBos[i].is_shared = usedShared;
                fBos[i].desc = desc;
                fBos[i].size = sz;
                if (usedShared) fSharedBytes += sz;
                handle = i;
                break;
            }
        }
        IOLockUnlock(fLock);
        if (!handle) {
            if (usedShared) {
                IOLockLock(gMali.lock);
                if (gMali.sharedKmemBytes >= sz) gMali.sharedKmemBytes -= sz;
                IOLockUnlock(gMali.lock);
            }
            desc->complete(); desc->release(); return kIOReturnNoResources;
        }

        auto *out = static_cast<Tb375fcMaliBoCreateOut *>(args->structureOutput);
        out->bo_handle = handle;
        out->pad = usedShared ? 0u : 1u; /* 0 = WC (no dc cvac), 1 = cached fTask VM */
        out->size = sz;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_BO_DESTROY: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliHandleIn))
            return kIOReturnBadArgument;
        uint32_t h = static_cast<const Tb375fcMaliHandleIn *>(args->structureInput)->handle;
        if (h == 0 || h >= kMaxClientBos) return kIOReturnBadArgument;
        IOLockLock(fLock);
        IOMemoryDescriptor *desc = nullptr;
        bool wasShared = false;
        uint64_t freedSz = 0;
        if (fBos[h].in_use) {
            desc = fBos[h].desc;
            wasShared = fBos[h].is_shared;
            freedSz = fBos[h].size;
            if (wasShared && fSharedBytes >= freedSz) fSharedBytes -= freedSz;
            fBos[h].in_use = false;
            fBos[h].is_shared = false;
            fBos[h].is_host_rw = false;
            fBos[h].gpu_clean_published = false;
            fBos[h].desc = nullptr;
            fBos[h].size = 0;
            fBos[h].pa0 = 0;
            fBos[h].import_seed = 0;
        }
        IOLockUnlock(fLock);
        if (wasShared) {
            IOLockLock(gMali.lock);
            if (gMali.sharedKmemBytes >= freedSz) gMali.sharedKmemBytes -= freedSz;
            IOLockUnlock(gMali.lock);
        }
        if (desc) { desc->complete(); desc->release(); }
        return kIOReturnSuccess;
    }

    case MALI_SEL_BO_IMPORT_HOST: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliBoImportHostIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliBoCreateOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcMaliBoImportHostIn *>(args->structureInput);
        if ((in->host_ptr & 4095ULL) != 0 || in->size == 0) return kIOReturnBadArgument;
        uint64_t sz = (in->size + 4095ULL) & ~4095ULL;
        bool isReadOnly = false;
        IOMemoryDescriptor *desc = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(in->host_ptr), static_cast<mach_vm_size_t>(sz),
            kIODirectionInOut, fTask);
        if (!desc || desc->prepare() != kIOReturnSuccess) {
            if (desc) desc->release();
            desc = IOMemoryDescriptor::withAddressRange(
                static_cast<mach_vm_address_t>(in->host_ptr), static_cast<mach_vm_size_t>(sz),
                kIODirectionOut, fTask);
            if (!desc || desc->prepare() != kIOReturnSuccess) {
                if (desc) desc->release();
                static uint32_t sImpFailLog = 0;
                if (sImpFailLog++ < 12u) {
                    IOLog("Tb375fcMali: BO_IMPORT_HOST FAIL proc=%s ptr=0x%llx sz=%llu fSh=%lluMB gSh=%lluMB\n",
                          fProcName, (unsigned long long)in->host_ptr, (unsigned long long)sz,
                          (unsigned long long)(fSharedBytes >> 20),
                          (unsigned long long)(gMali.sharedKmemBytes >> 20));
                }
                return kIOReturnNoMemory;
            }
            isReadOnly = true;
            static uint32_t sRoLog = 0;
            if (sRoLog++ < 8u) {
                IOLog("Tb375fcMali: host import (%s) 0x%llx+%llu wired read-only\n",
                      fProcName, (unsigned long long)in->host_ptr, (unsigned long long)sz);
            }
        }
        const bool hasSeed = (in->flags & 0x80000000u) != 0u;
        const bool wantRw  = (in->flags & 0x40000000u) != 0u;
        const uint32_t inSeed = in->flags & 0x1FFFFFFFu;
        if (!fIsBgDaemon && sz >= (4ULL << 20)) {
            tb375fc_mali_note_ui_activity();
        }
        uint64_t pa0 = 0ULL;
        bool gpuClean = false;
        if (hasSeed) {
            IOByteCount segLen0 = 0;
            pa0 = static_cast<uint64_t>(desc->getPhysicalSegment(0, &segLen0)) & ~4095ULL;
            if (pa0 != 0ULL && gMali.lock) {
                IOLockLock(gMali.lock);
                for (uint32_t k = 0u; k < 256u; ++k) {
                    const auto &ce = gMali.gpuCleanRing[k];
                    if (ce.pa0 == pa0 && ce.size == sz && ce.seed == inSeed) {
                        gpuClean = true;
                        gMali.gpuCleanHits++;
                        break;
                    }
                }
                IOLockUnlock(gMali.lock);
            }
        }
        IOLockLock(fLock);
        uint32_t handle = 0;
        for (uint32_t i = 1; i < kMaxClientBos; ++i) {
            if (!fBos[i].in_use) {
                fBos[i].in_use = true;
                fBos[i].is_shared = false;
                fBos[i].is_host_rw = (hasSeed && wantRw && !isReadOnly && pa0 != 0ULL);
                fBos[i].gpu_clean_published = false;
                fBos[i].desc = desc;
                fBos[i].size = sz;
                fBos[i].pa0 = pa0;
                fBos[i].import_seed = inSeed;
                if (i > fMaxBoHandle) fMaxBoHandle = i;
                handle = i;
                break;
            }
        }
        IOLockUnlock(fLock);
        if (!handle) { desc->complete(); desc->release(); return kIOReturnNoResources; }
        auto *out = static_cast<Tb375fcMaliBoCreateOut *>(args->structureOutput);
        out->bo_handle = handle;
        out->pad = (isReadOnly ? 1u : 0u) | (gpuClean ? 2u : 0u);
        out->size = sz;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_VM_CREATE: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliVmCreateOut))
            return kIOReturnBadArgument;

        IOLockLock(fLock);
        uint32_t vmId = 0;
        for (uint32_t i = 1; i < kMaxClientVms; ++i) {
            if (!fVms[i].in_use) {
                MaliVm &v = fVms[i];
                memset(&v, 0, sizeof(v));
                v.in_use = true;
                v.id = i;
                v.as_slot_mask = 0;
                v.ptPagePas = static_cast<uint64_t *>(IOMallocZeroData(sizeof(uint64_t) * kMaxPtPagesPerVm));
                v.nextInternalVa = 0x000000F000000000ULL;
                if (!v.ptPagePas || vmAllocPtPage(&v, &v.l0Pa, &v.l0Va) == UINT32_MAX) {
                    vmFreeStorage(&v);
                    v.in_use = false;
                    IOLockUnlock(fLock);
                    return kIOReturnNoMemory;
                }
                uint64_t nullPgPa = 0;
                uint64_t *nullPgVa = nullptr;
                if (vmAllocPtPage(&v, &nullPgPa, &nullPgVa) != UINT32_MAX) {
                    vmMapPage(&v, 0ULL, nullPgPa, MALI_VM_MAP_NOEXEC | MALI_VM_MAP_UNCACHED);
                }
                vmId = i;
                break;
            }
        }
        IOLockUnlock(fLock);
        if (!vmId) return kIOReturnNoResources;

        auto *out = static_cast<Tb375fcMaliVmCreateOut *>(args->structureOutput);
        out->vm_id = vmId;
        out->as_slot = fIsWindowServer ? 1u : 2u; /* informational; actual AS assigned on submit */
        out->va_start = 0x0000000004200000ULL;
        out->va_size  = 0x000000E000000000ULL;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_VM_DESTROY: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliHandleIn))
            return kIOReturnBadArgument;
        uint32_t id = static_cast<const Tb375fcMaliHandleIn *>(args->structureInput)->handle;
        if (id == 0 || id >= kMaxClientVms) return kIOReturnBadArgument;

        IOLockLock(gMali.schedLock);
        for (uint32_t s = 0; s < kMaxHwSlots; ++s) {
            if (gMali.slots[s].ownerClient == this && gMali.slots[s].ownerVmIdx == id) {
                evictHwSlotLocked(s, true);
            }
        }
        IOLockUnlock(gMali.schedLock);

        IOLockLock(fLock);
        if (fVms[id].in_use) {
            vmFreeStorage(&fVms[id]);
            fVms[id].in_use = false;
        }
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    case MALI_SEL_VM_BIND: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliVmBindIn))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcMaliVmBindIn *>(args->structureInput);
        if (in->vm_id == 0 || in->vm_id >= kMaxClientVms) return kIOReturnBadArgument;

        IOLockLock(fLock);
        MaliVm &vm = fVms[in->vm_id];
        if (!vm.in_use) { IOLockUnlock(fLock); return kIOReturnNotFound; }

        uint64_t pages = (in->size + 4095ULL) / 4096ULL;
        if (in->op == MALI_VM_BIND_UNMAP) {
            vmUnmapRange(&vm, in->va, pages);
        } else {
            if (in->bo_handle == 0 || in->bo_handle >= kMaxClientBos || !fBos[in->bo_handle].in_use) {
                IOLockUnlock(fLock);
                return kIOReturnNotFound;
            }
            IOMemoryDescriptor *desc = fBos[in->bo_handle].desc;
            uint64_t failP = 0, failPa = 0;
            if (!vmMapRange(&vm, in->va, desc, in->bo_offset, pages, in->flags, &failP, &failPa)) {
                uint32_t usedPt = vm.ptPagesUsed;
                IOLockUnlock(fLock);
                IOLog("Tb375fcMali: VM_BIND FAIL proc=%s vm=%u bo=%u va=0x%llx off=0x%llx sz=0x%llx p=%llu pa=0x%llx pt=%u/%u\n",
                      fProcName, in->vm_id, in->bo_handle, (unsigned long long)in->va,
                      (unsigned long long)in->bo_offset, (unsigned long long)in->size,
                      (unsigned long long)failP, (unsigned long long)failPa, usedPt, kMaxPtPagesPerVm);
                return kIOReturnNoMemory;
            }
        }
        uint32_t asMask = vm.as_slot_mask;
        IOLockUnlock(fLock);

        if (asMask) {
            bool isUnmap = (in->op == MALI_VM_BIND_UNMAP);
            if (fIsWindowServer && (asMask == (1u << 1u)) && gMali.wsLock) {
                /* Fast path for WindowServer's pinned AS1: serialize on wsLock, never block on schedLock */
                IOLockLock(gMali.wsLock);
                hwFlushAs(1u, isUnmap);
                IOLockUnlock(gMali.wsLock);
            } else {
                IOLockLock(gMali.schedLock);
                for (uint32_t s = 0; s < kMaxHwSlots; ++s) {
                    if ((asMask & (1u << (s + 1u))) &&
                        gMali.slots[s].ownerClient == this &&
                        gMali.slots[s].ownerVmIdx == in->vm_id) {
                        hwFlushAs(s + 1u, isUnmap);
                    }
                }
                IOLockUnlock(gMali.schedLock);
            }
        }
        return kIOReturnSuccess;
    }

    case MALI_SEL_TILER_HEAP_CREATE: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliTilerHeapCreateIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliTilerHeapCreateOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcMaliTilerHeapCreateIn *>(args->structureInput);
        if (in->vm_id == 0 || in->vm_id >= kMaxClientVms) return kIOReturnBadArgument;
        uint32_t chunkSz = (in->chunk_size + 4095u) & ~4095u;
        if (chunkSz < 128u * 1024u) chunkSz = 256u * 1024u;
        uint32_t cnt = in->initial_chunk_count ? in->initial_chunk_count : 4u;
        if (fIsWindowServer) {
            if (cnt < 16u) cnt = 16u;
            if (cnt > 24u) cnt = 24u;
        } else {
            if (cnt < 12u) cnt = 12u;
            if (cnt > 24u) cnt = 24u;
        }
        uint64_t totalSz = 4096ULL + static_cast<uint64_t>(cnt) * chunkSz;

        /* Zero-kmem_io tiler heap: wire pages in fTask, map transiently in kernel_task to link chunks */
        IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithOptions(
            fTask, kIODirectionInOut | kIOMemoryPageable, totalSz, 4096);
        if (!desc || desc->prepare() != kIOReturnSuccess) {
            if (desc) desc->release();
            return kIOReturnNoMemory;
        }
        IOMemoryMap *kmap = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
        if (!kmap) {
            desc->complete(); desc->release();
            return kIOReturnNoMemory;
        }
        uint8_t *cpuBase = reinterpret_cast<uint8_t *>(kmap->getVirtualAddress());
        memset(cpuBase, 0, totalSz);

        IOLockLock(fLock);
        MaliVm &vm = fVms[in->vm_id];
        if (!vm.in_use) {
            IOLockUnlock(fLock);
            kmap->release(); desc->complete(); desc->release();
            return kIOReturnNotFound;
        }
        vm.heapChunkSize = chunkSz;
        uint64_t baseVa = vm.nextInternalVa;
        vm.nextInternalVa += (totalSz + 0xFFFFFULL) & ~0xFFFFFULL;
        if (!vmMapRange(&vm, baseVa, desc, 0ULL, totalSz / 4096ULL, MALI_VM_MAP_NOEXEC)) {
            IOLockUnlock(fLock);
            kmap->release(); desc->complete(); desc->release();
            return kIOReturnNoMemory;
        }
        for (uint32_t c = 0; c < cnt; ++c) {
            uint64_t *hdr = reinterpret_cast<uint64_t *>(cpuBase + 4096ULL + static_cast<uint64_t>(c) * chunkSz);
            uint64_t nextVa = (c + 1 < cnt) ? (baseVa + 4096ULL + static_cast<uint64_t>(c + 1) * chunkSz) : 0ULL;
            hdr[0] = nextVa ? ((nextVa & ~4095ULL) | (static_cast<uint64_t>(chunkSz) >> 12)) : 0ULL;
        }
        cacheFlushRange(cpuBase, totalSz);
        kmap->release();

        uint32_t asMask = vm.as_slot_mask;
        uint32_t handle = 0;
        for (uint32_t i = 1; i < kMaxClientBos; ++i) {
            if (!fBos[i].in_use) {
                fBos[i].in_use = true;
                fBos[i].is_shared = false;
                fBos[i].desc = desc;
                fBos[i].size = totalSz;
                handle = i;
                break;
            }
        }
        IOLockUnlock(fLock);
        if (!handle) { desc->complete(); desc->release(); return kIOReturnNoResources; }

        if (asMask) {
            IOLockLock(gMali.schedLock);
            for (uint32_t s = 0; s < kMaxHwSlots; ++s) {
                if ((asMask & (1u << (s + 1u))) &&
                    gMali.slots[s].ownerClient == this &&
                    gMali.slots[s].ownerVmIdx == in->vm_id) {
                    hwFlushAs(s + 1u);
                }
            }
            IOLockUnlock(gMali.schedLock);
        }

        auto *out = static_cast<Tb375fcMaliTilerHeapCreateOut *>(args->structureOutput);
        out->handle = handle;
        out->pad = 0;
        out->tiler_heap_ctx_gpu_va   = baseVa;
        out->first_heap_chunk_gpu_va = baseVa + 4096ULL;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_TILER_HEAP_DESTROY: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliHandleIn))
            return kIOReturnBadArgument;
        uint32_t h = static_cast<const Tb375fcMaliHandleIn *>(args->structureInput)->handle;
        if (h == 0 || h >= kMaxClientBos) return kIOReturnBadArgument;
        IOLockLock(fLock);
        IOMemoryDescriptor *desc = nullptr;
        if (fBos[h].in_use) { desc = fBos[h].desc; fBos[h].in_use = false; fBos[h].desc = nullptr; }
        IOLockUnlock(fLock);
        if (desc) { desc->complete(); desc->release(); }
        return kIOReturnSuccess;
    }

    case MALI_SEL_GROUP_CREATE: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliGroupCreateIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliGroupCreateOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcMaliGroupCreateIn *>(args->structureInput);
        if (in->vm_id == 0 || in->vm_id >= kMaxClientVms) return kIOReturnBadArgument;

        /* Pre-allocate per-group private AS0 suspend_buf + ringIoIn/Out pages OUTSIDE fLock */
        uint32_t reqQueues = in->queue_count ? in->queue_count : 1u;
        if (reqQueues > MALI_MAX_QUEUES_PER_GROUP) reqQueues = MALI_MAX_QUEUES_PER_GROUP;
        uint32_t suspFwVa = 0, suspDynIdx = 0, suspPages = 0;
        if (gMali.csgSuspendSize > 0u) {
            uint32_t sp = (gMali.csgSuspendSize + 4095u) / 4096u;
            if (allocAs0Pages(sp, false, &suspFwVa, nullptr, &suspDynIdx)) {
                suspPages = sp;
            }
        }
        uint32_t ioBaseFwVa = 0, ioDynIdx = 0, ioPages = 0;
        uint8_t *ioBaseCpu = nullptr;
        if (allocAs0Pages(reqQueues * 2u, true, &ioBaseFwVa, &ioBaseCpu, &ioDynIdx)) {
            ioPages = reqQueues * 2u;
        } else {
            if (suspPages > 0) freeAs0Pages(suspDynIdx, suspPages);
            return kIOReturnNoMemory;
        }

        IOLockLock(fLock);
        MaliVm &vm = fVms[in->vm_id];
        if (!vm.in_use) {
            IOLockUnlock(fLock);
            if (suspPages > 0) freeAs0Pages(suspDynIdx, suspPages);
            if (ioPages > 0)   freeAs0Pages(ioDynIdx, ioPages);
            return kIOReturnNotFound;
        }

        uint32_t grpHandle = 0;
        for (uint32_t i = 1; i < kMaxClientGroups; ++i) {
            if (!fGroups[i].in_use) {
                MaliGroupEntry &g = fGroups[i];
                memset(&g, 0, sizeof(g));
                g.in_use = true;
                g.hw_slot = -1;
                g.vm_id = in->vm_id;
                g.suspendFwVa   = suspFwVa;
                g.suspendDynIdx = suspDynIdx;
                g.suspendPages  = suspPages;
                g.ringIoDynIdx  = ioDynIdx;
                g.ringIoPages   = ioPages;
                g.queue_count   = reqQueues;
                g.priority           = in->priority;
                g.max_compute_cores  = in->max_compute_cores;
                g.max_fragment_cores = in->max_fragment_cores;
                g.max_tiler_cores    = in->max_tiler_cores;
                g.compute_core_mask  = in->compute_core_mask;
                g.fragment_core_mask = in->fragment_core_mask;
                g.tiler_core_mask    = in->tiler_core_mask;

                for (uint32_t q = 0; q < g.queue_count; ++q) {
                    g.ringIoInFwVa[q]  = ioBaseFwVa + (q * 2u) * 4096u;
                    g.ringIoInCpu[q]   = reinterpret_cast<FwRingIoInput *>(ioBaseCpu + (q * 2u) * 4096u);
                    g.ringIoOutFwVa[q] = ioBaseFwVa + (q * 2u + 1u) * 4096u;
                    g.ringIoOutCpu[q]  = reinterpret_cast<FwRingIoOutput *>(ioBaseCpu + (q * 2u + 1u) * 4096u);
                    g.queuePrio[q] = in->queues[q].priority;
                    uint32_t rsz = in->queues[q].ringbuf_size;
                    if (fIsWindowServer && rsz < 262144u) rsz = 262144u; /* 256 KiB = 2048 packets for WindowServer burst headroom */
                    if (rsz < 65536u) rsz = 65536u;
                    if (!fIsWindowServer && rsz > 65536u) rsz = 65536u;
                    if (rsz > 262144u) rsz = 262144u;
                    rsz = (rsz + 4095u) & ~4095u;
                    /* Ring buffers are kernel+GPU only (never userspace-mapped): omit kIOMemoryKernelUserShared */
                    g.ringDesc[q] = IOBufferMemoryDescriptor::withOptions(
                        kIODirectionInOut, rsz, 4096);
                    if (g.ringDesc[q] && g.ringDesc[q]->prepare() == kIOReturnSuccess) {
                        memset(g.ringDesc[q]->getBytesNoCopy(), 0, rsz);
                        cacheFlushRange(g.ringDesc[q]->getBytesNoCopy(), rsz);
                        uint64_t rva = vm.nextInternalVa;
                        vm.nextInternalVa += (rsz + 0xFFFFFULL) & ~0xFFFFFULL;
                        for (uint32_t off = 0; off < rsz; off += 4096u) {
                            IOByteCount segLen = 0;
                            uint64_t pa = static_cast<uint64_t>(g.ringDesc[q]->getPhysicalSegment(off, &segLen));
                            vmMapPage(&vm, rva + off, pa, MALI_VM_MAP_UNCACHED);
                        }
                        g.ringGpuVa[q] = rva;
                        g.ringSize[q]  = rsz;
                    }
                }
                grpHandle = i;
                break;
            }
        }
        IOLockUnlock(fLock);
        if (!grpHandle) {
            if (suspPages > 0) freeAs0Pages(suspDynIdx, suspPages);
            if (ioPages > 0)   freeAs0Pages(ioDynIdx, ioPages);
            return kIOReturnNoResources;
        }

        /* Pin WindowServer's group onto hardware Slot 0 immediately so its first submit has 0ms setup */
        uint32_t reportedCsg = fIsWindowServer ? 0u : 0xFFFFFFFFu;
        if (fIsWindowServer) {
            IOLockLock(gMali.schedLock);
            int32_t s = ensureGroupResidentLocked(this, grpHandle);
            if (s >= 0) reportedCsg = static_cast<uint32_t>(s);
            IOLockUnlock(gMali.schedLock);
        }

        auto *out = static_cast<Tb375fcMaliGroupCreateOut *>(args->structureOutput);
        out->group_handle = grpHandle;
        out->csg_slot = reportedCsg;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_GROUP_DESTROY: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliHandleIn))
            return kIOReturnBadArgument;
        uint32_t h = static_cast<const Tb375fcMaliHandleIn *>(args->structureInput)->handle;
        if (h == 0 || h >= kMaxClientGroups) return kIOReturnBadArgument;

        IOLockLock(gMali.schedLock);
        for (uint32_t s = 0; s < kMaxHwSlots; ++s) {
            if (gMali.slots[s].ownerClient == this && gMali.slots[s].ownerGroupIdx == h) {
                evictHwSlotLocked(s, true);
            }
        }
        IOLockUnlock(gMali.schedLock);

        uint32_t freeDynIdx = 0, freePages = 0, freeIoIdx = 0, freeIoPages = 0;
        IOLockLock(fLock);
        if (fGroups[h].in_use) {
            freeDynIdx  = fGroups[h].suspendDynIdx;
            freePages   = fGroups[h].suspendPages;
            freeIoIdx   = fGroups[h].ringIoDynIdx;
            freeIoPages = fGroups[h].ringIoPages;
            fGroups[h].suspendPages = 0;
            fGroups[h].suspendFwVa  = 0;
            fGroups[h].ringIoPages  = 0;
            for (uint32_t q = 0; q < fGroups[h].queue_count; ++q) {
                if (fGroups[h].ringDesc[q]) {
                    fGroups[h].ringDesc[q]->complete();
                    fGroups[h].ringDesc[q]->release();
                    fGroups[h].ringDesc[q] = nullptr;
                }
            }
            fGroups[h].in_use = false;
            fGroups[h].hw_started = false;
            fGroups[h].hw_suspended = false;
            fGroups[h].hw_slot = -1;
        }
        IOLockUnlock(fLock);
        if (freePages > 0)   freeAs0Pages(freeDynIdx, freePages);
        if (freeIoPages > 0) freeAs0Pages(freeIoIdx, freeIoPages);
        return kIOReturnSuccess;
    }

    case MALI_SEL_GROUP_SUBMIT: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliGroupSubmitIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliGroupSubmitOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcMaliGroupSubmitIn *>(args->structureInput);
        if (in->group_handle == 0 || in->group_handle >= kMaxClientGroups) return kIOReturnBadArgument;

        uint32_t scnt = in->submit_count;
        if (scnt > MALI_MAX_SUBMITS_PER_CALL) scnt = MALI_MAX_SUBMITS_PER_CALL;
        if (!fIsWindowServer) {
            bool quarantined = false;
            IOLockLock(fLock);
            if (fGroups && fGroups[in->group_handle].in_use) {
                uint32_t qVmId = fGroups[in->group_handle].vm_id;
                if (fVms && qVmId > 0u && qVmId < kMaxClientVms && fVms[qVmId].in_use &&
                    fVms[qVmId].faultQuarantineUntilNs != 0ULL) {
                    uint64_t qt = 0, qns = 0;
                    clock_get_uptime(&qt);
                    absolutetime_to_nanoseconds(qt, &qns);
                    if (qns < fVms[qVmId].faultQuarantineUntilNs) quarantined = true;
                    else fVms[qVmId].faultQuarantineUntilNs = 0ULL;
                }
            }
            IOLockUnlock(fLock);
            if (quarantined) {
                static uint32_t sQuarLogs = 0u;
                if (__atomic_fetch_add(&sQuarLogs, 1u, __ATOMIC_RELAXED) < 16u) {
                    IOLog("Tb375fcMali: [v20h-quarantine] rejecting submit proc=%s grp=%u\n", fProcName, in->group_handle);
                }
                return kIOReturnAborted;
            }
        }

        /* Fast path for WindowServer's permanently pinned Slot 0 (CSG0/AS1/DB1):
         * skip global gMali.schedLock completely so non-WS LRU evictions NEVER stall compositor! */
        bool lockedSched = false;
        int32_t slotIdx = -1;
        if (fIsWindowServer && __atomic_load_n(&fGroups[in->group_handle].hw_slot, __ATOMIC_ACQUIRE) == 0) {
            slotIdx = 0;
        } else {
            IOLockLock(gMali.schedLock);
            lockedSched = true;
            slotIdx = ensureGroupResidentLocked(this, in->group_handle);
            if (slotIdx < 0) {
                IOLockUnlock(gMali.schedLock);
                return kIOReturnNoResources;
            }
        }
        uint32_t dbId = static_cast<uint32_t>(slotIdx) + 1u;

        IOLockLock(fLock);
        MaliGroupEntry &g = fGroups[in->group_handle];
        if (!g.in_use) {
            IOLockUnlock(fLock);
            if (lockedSched) IOLockUnlock(gMali.schedLock);
            return kIOReturnNotFound;
        }

        if (g.hw_started && scnt > 0) {
            uint64_t addrReg = (gMali.devInfo.cs_reg_count >= 4u) ? (gMali.devInfo.cs_reg_count - 4u) : 92u;
            uint64_t valReg  = addrReg + 2u;
            uint64_t waitAll = (gMali.devInfo.scoreboard_slot_count > 0 && gMali.devInfo.scoreboard_slot_count <= 16u)
                               ? ((1ULL << gMali.devInfo.scoreboard_slot_count) - 1ULL) : 0xFFULL;
            /* Sample hardware CSF_GPU_LATEST_FLUSH_ID ONCE for this submit batch:
             * The first active subqueue that executes FLUSH_CACHE2(0x233, batchFlushId)
             * invalidates L2+LSC+OTHER and hardware increments CSF_GPU_LATEST_FLUSH_ID,
             * so all other subqueues (q=1 FRAG, q=2 COMPUTE) in the same submit batch
             * skip the duplicate full-L2 invalidate in hardware at zero cost! */
            uint32_t batchFlushId = rd32(gMali.maliReg.va, CSF_GPU_LATEST_FLUSH_ID);
            uint32_t qFirstFlushed = 0u;
            uint32_t qDirtyMask = 0u;
            uint32_t lastIdxForQ[MALI_MAX_QUEUES_PER_GROUP];
            for (uint32_t qi = 0; qi < MALI_MAX_QUEUES_PER_GROUP; ++qi) lastIdxForQ[qi] = UINT32_MAX;
            for (uint32_t s = 0; s < scnt; ++s) {
                if (in->submits[s].stream_size > 0 && in->submits[s].stream_addr != 0) {
                    uint32_t qq = in->submits[s].queue_index;
                    if (qq >= g.queue_count) qq = 0;
                    lastIdxForQ[qq] = s;
                }
            }
            for (uint32_t s = 0; s < scnt; ++s) {
                const Tb375fcMaliQueueSubmitDesc &sub = in->submits[s];
                /* Mirror mainline Linux panthor_sched.c queue_run_job(): zero-size wait/signal
                 * sync markers emit NO ringbuffer packet and NO pipeline-draining WAIT(waitAll). */
                if (sub.stream_size == 0 || sub.stream_addr == 0) continue;
                uint32_t q = sub.queue_index;
                if (q >= g.queue_count) q = 0;
                if (!g.ringDesc[q] || !g.ringIoInCpu[q]) continue;

                /* 64-byte (8 x u64, 1 cacheline) ringbuffer packet:
                 * Up to 3 entry-flush + 3 CALL + 2 end-of-batch WAIT(waitAll)+ERROR_BARRIER = 8.
                 * Intermediate calls (e.g. 8B req_resource or multi-cmdbuf chunks) omit redundant
                 * WAIT(waitAll) and end-of-batch 0x011 clean because panvk's finish_cs() already
                 * emits cs_wait_slots(all) + cs_flush_caches(CLEAN, CLEAN, NONE, 0) per cmdbuf! */
                uint64_t pkt[8];
                memset(pkt, 0, sizeof(pkt));
                uint32_t n = 0;
                if ((qFirstFlushed & (1u << q)) == 0u) {
                    qFirstFlushed |= (1u << q);
                    pkt[n++] = (2ULL << 56) | (valReg << 48) | static_cast<uint64_t>(batchFlushId);
                    pkt[n++] = (36ULL << 56) | (0ULL << 48) | (valReg << 40) | (0ULL << 16) | 0x233ULL;
                    pkt[n++] = (3ULL << 56) | (1ULL << 16);
                }
                pkt[n++] = (1ULL << 56) | (addrReg << 48) | (sub.stream_addr & 0x0000FFFFFFFFFFFFULL);
                pkt[n++] = (2ULL << 56) | (valReg << 48) | static_cast<uint64_t>(sub.stream_size);
                pkt[n++] = (32ULL << 56) | (addrReg << 40) | (valReg << 32);
                if (s == lastIdxForQ[q]) {
                    pkt[n++] = (3ULL << 56) | (waitAll << 16);
                    pkt[n++] = (47ULL << 56);
                }
                /* Guard against CS ringbuffer wraparound overwrite if queue is backed up */
                if (g.ringIoOutCpu[q] && g.ringSize[q] > sizeof(pkt) * 2u) {
                    for (uint32_t w = 0u; w < 200u; ++w) {
                        cacheFlushRange(g.ringIoOutCpu[q], 64);
                        uint64_t ext = g.ringIoOutCpu[q]->extract;
                        if (g.ringInsert[q] < ext || (g.ringInsert[q] - ext) <= (g.ringSize[q] - sizeof(pkt) * 2u)) break;
                        IODelay(50);
                    }
                }
                uint32_t ringOff = static_cast<uint32_t>(g.ringInsert[q] % g.ringSize[q]);
                uint8_t *ringCpu = static_cast<uint8_t *>(g.ringDesc[q]->getBytesNoCopy());
                memcpy(ringCpu + ringOff, pkt, sizeof(pkt));
                cacheFlushRange(ringCpu + ringOff, sizeof(pkt));

                g.ringInsert[q] += sizeof(pkt);
                qDirtyMask |= (1u << q);
            }
            if (qDirtyMask) {
                /* Publish updated ringInsert ONCE per active queue, then ring CSG doorbell ONCE */
                for (uint32_t q = 0; q < g.queue_count && q < MALI_MAX_QUEUES_PER_GROUP; ++q) {
                    if ((qDirtyMask & (1u << q)) && g.ringIoInCpu[q]) {
                        g.ringIoInCpu[q]->insert = g.ringInsert[q];
                        cacheFlushRange(g.ringIoInCpu[q], 64);
                    }
                }
                uint64_t subT = 0, subNs = 0;
                clock_get_uptime(&subT);
                absolutetime_to_nanoseconds(subT, &subNs);
                __atomic_store_n(&gMali.lastSubmitCyc, readGpuCycles(), __ATOMIC_RELAXED);
                uint64_t prevSub = __atomic_exchange_n(&gMali.lastSubmitNs, subNs, __ATOMIC_RELAXED);
                __atomic_store_n(&gMali.prevSubmitNs, prevSub, __ATOMIC_RELAXED);
                uint64_t wsDt = 0ULL;
                if (fIsWindowServer) {
                    uint64_t prevWs = __atomic_exchange_n(&gMali.wsLastSubNs, subNs, __ATOMIC_RELAXED);
                    __atomic_store_n(&gMali.wsPrevSubNs, prevWs, __ATOMIC_RELAXED);
                    if (prevWs > 0ULL && subNs > prevWs) wsDt = subNs - prevWs;
                }
                /* v20m: Instant BURST wake on frame #1 of heavy WindowServer multi-pass UI frames
                 * (stream_size >= 2048 B -> eliminates 11-15ms @ 264MHz drag-start stutter!), while
                 * keeping tiny 13fps Home Clock ticks at IDLE 264MHz and NEVER boosting when dispOff=1. */
                uint32_t totalStreamBytes = 0u;
                for (uint32_t s = 0; s < scnt; ++s) totalStreamBytes += in->submits[s].stream_size;
                const uint32_t wsStreamBytes = fIsWindowServer ? totalStreamBytes : 0u;
                const uint64_t subDt = (prevSub > 0ULL && subNs > prevSub) ? (subNs - prevSub) : 1000000000ULL;
                uint32_t streak = 0u;
                if (subDt <= 45000000ULL) {
                    streak = __atomic_add_fetch(&gMali.fastSubStreak, 1u, __ATOMIC_RELAXED);
                } else if (subDt > 52000000ULL) {
                    __atomic_store_n(&gMali.fastSubStreak, 0u, __ATOMIC_RELAXED);
                }
                const bool dispOffSub = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
                if (!fIsWindowServer && !fIsBgDaemon) {
                    __atomic_store_n(&gMali.nonWsLastSubNs, subNs, __ATOMIC_RELAXED);
                }
                const uint64_t subTouchNs = __atomic_load_n(&gMali.lastTouchNs, __ATOMIC_RELAXED);
                const bool subTouchRecent = (subTouchNs > 0ULL && subNs <= subTouchNs + 3500000000ULL);
                /* v20ai: Hands-off steady 30/60fps video+danmaku emits ~4-6KB WS composite streams every frame;
                 * keep touch/gesture bursts instant at >=3-4KB, while hands-off video stays cool 948MHz MED
                 * unless a genuinely heavy >=10KB multi-pass blur frame arrives (or ws-display-sync >=4.5ms). */
                const bool wsBurstTrigger = subTouchRecent
                    ? (wsStreamBytes >= 4096u || (wsStreamBytes >= 3072u && wsDt <= 25000000ULL && streak >= 2u))
                    : (wsStreamBytes >= 10240u);
                if (!dispOffSub && fIsWindowServer && wsBurstTrigger) {
                    __atomic_store_n(&gMali.wsHeavyUntilNs, subNs + 220000000ULL, __ATOMIC_RELAXED);
                    const uint64_t gBoost = __atomic_load_n(&gMali.gpuBoostUntilNs, __ATOMIC_RELAXED);
                    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) != 2u && (gBoost == 0ULL || subNs > gBoost)) applyCpuDvfs(2u);
                    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) applyDramDvfs(2u);
                    if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) < 2u) {
                        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));
                    }
                } else if (!dispOffSub && !fIsWindowServer && !fIsBgDaemon && (totalStreamBytes >= 128u || subDt <= 30000000ULL)) {
                    /* v20ah (Phase 2A): NEVER downgrade CPU TURBO->MED or spin IODelay(200) inside
                     * GROUP_SUBMIT under schedLock+fLock! Keep cool MED GPU hold (948MHz@0.806V) for
                     * 60fps video, raise CPU from IDLE->MED if sleeping, and let sustained >=150ms
                     * heavy 3D (FENCE_WAIT >=12ms / sNonWsBusyTicks>=15) handle GPM 3.0 cleanly. */
                    __atomic_store_n(&gMali.wsMedUntilNs, subNs + 180000000ULL, __ATOMIC_RELAXED);
                    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 0u) {
                        applyCpuDvfs(1u);
                    }
                    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) applyDramDvfs(2u);
                    if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) == 0u) {
                        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));
                    }
                } else if (!dispOffSub && (subDt <= 22000000ULL || (streak >= 3u && subDt <= 35000000ULL))) {
                    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 0u) applyCpuDvfs(1u);
                    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) == 0u) applyDramDvfs(1u);
                    if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) == 0u) {
                        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));
                    }
                }
                wr32(gMali.maliReg.va, CSF_DOORBELL(dbId), 1u);
            }
        }
        uint64_t seq = ++g.submitted_seq;
        MaliSeqTarget &st = g.seqHist[seq % kSeqHistSize];
        st.seq = seq;
        for (uint32_t qi = 0; qi < MALI_MAX_QUEUES_PER_GROUP; ++qi) {
            st.insert[qi] = g.ringInsert[qi];
        }
        if (!g.hw_started || scnt == 0) {
            __atomic_store_n(&g.completed_seq, seq, __ATOMIC_RELEASE);
        }
        MaliHwState::MaliGpuCleanEntry pubBuf[16];
        uint32_t pubCnt = 0u;
        if (g.hw_started && scnt > 0 && fMaxBoHandle > 0u) {
            uint32_t hi = (fMaxBoHandle < kMaxClientBos) ? fMaxBoHandle : (kMaxClientBos - 1u);
            for (uint32_t bi = 1u; bi <= hi && pubCnt < 16u; ++bi) {
                if (fBos[bi].in_use && fBos[bi].is_host_rw && !fBos[bi].gpu_clean_published && fBos[bi].pa0 != 0ULL) {
                    fBos[bi].gpu_clean_published = true;
                    pubBuf[pubCnt].pa0 = fBos[bi].pa0;
                    pubBuf[pubCnt].size = fBos[bi].size;
                    pubBuf[pubCnt].seed = fBos[bi].import_seed;
                    pubBuf[pubCnt].pad = 0u;
                    pubCnt++;
                }
            }
        }
        IOLockUnlock(fLock);
        if (lockedSched) IOLockUnlock(gMali.schedLock);
        if (pubCnt > 0u && gMali.lock) {
            IOLockLock(gMali.lock);
            for (uint32_t pi = 0u; pi < pubCnt; ++pi) {
                bool updated = false;
                for (uint32_t k = 0u; k < 256u; ++k) {
                    if (gMali.gpuCleanRing[k].pa0 == pubBuf[pi].pa0 && gMali.gpuCleanRing[k].size == pubBuf[pi].size) {
                        gMali.gpuCleanRing[k].seed = pubBuf[pi].seed;
                        updated = true;
                        break;
                    }
                }
                if (!updated) {
                    gMali.gpuCleanRing[gMali.gpuCleanHead++ & 255u] = pubBuf[pi];
                }
            }
            IOLockUnlock(gMali.lock);
        }

        auto *out = static_cast<Tb375fcMaliGroupSubmitOut *>(args->structureOutput);
        out->fence_seq = seq;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_FENCE_WAIT: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcMaliFenceWaitIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliFenceWaitOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcMaliFenceWaitIn *>(args->structureInput);
        auto *out = static_cast<Tb375fcMaliFenceWaitOut *>(args->structureOutput);
        out->pad = 0;

        uint64_t wantSeq = in->fence_seq;
        if (in->group_handle == 0 || in->group_handle >= kMaxClientGroups || wantSeq == 0) {
            out->signaled = 1u;
            out->current_seq = wantSeq;
            args->structureOutputSize = sizeof(*out);
            return kIOReturnSuccess;
        }

        const bool wsFastFence = fIsWindowServer && gMali.wsLock &&
                                 (__atomic_load_n(&fGroups[in->group_handle].hw_slot, __ATOMIC_ACQUIRE) == 0);
        IOLock *slotLock = wsFastFence ? gMali.wsLock : gMali.schedLock;
        IOLockLock(slotLock);
        IOLockLock(fLock);
        MaliGroupEntry &g = fGroups[in->group_handle];
        uint64_t curComp = __atomic_load_n(&g.completed_seq, __ATOMIC_ACQUIRE);
        if (!g.in_use || curComp >= wantSeq || !g.hw_started || g.hw_slot < 0) {
            IOLockUnlock(fLock);
            IOLockUnlock(slotLock);
            out->signaled = 1u;
            out->current_seq = (curComp >= wantSeq) ? curComp : wantSeq;
            args->structureOutputSize = sizeof(*out);
            return kIOReturnSuccess;
        }
        int32_t slotIdx = g.hw_slot;
        uint32_t qCount = g.queue_count;
        uint32_t vmId   = g.vm_id;
        uint64_t targets[MALI_MAX_QUEUES_PER_GROUP] = {};
        FwRingIoOutput *ioOuts[MALI_MAX_QUEUES_PER_GROUP] = {};
        const MaliSeqTarget &st = g.seqHist[wantSeq % kSeqHistSize];
        for (uint32_t qi = 0; qi < qCount; ++qi) {
            targets[qi] = (st.seq == wantSeq) ? st.insert[qi] : g.ringInsert[qi];
            ioOuts[qi]  = g.ringIoOutCpu[qi];
        }
        IOLockUnlock(fLock);
        IOLockUnlock(slotLock);

        bool done = false;

        auto isDone = [&]() -> bool {
            if (__atomic_load_n(&g.completed_seq, __ATOMIC_ACQUIRE) >= wantSeq) return true;
            int32_t liveSlot = __atomic_load_n(&g.hw_slot, __ATOMIC_ACQUIRE);
            if (liveSlot != slotIdx) {
                if (__atomic_load_n(&g.completed_seq, __ATOMIC_ACQUIRE) >= wantSeq) return true;
                if (in->timeout_ns == 0) return false;
                /* Group was suspended mid-flight by LRU eviction; resume it to finish wantSeq */
                IOLockLock(gMali.schedLock);
                int32_t newSlot = ensureGroupResidentLocked(this, in->group_handle);
                if (newSlot >= 0) {
                    slotIdx = newSlot;
                    wr32(gMali.maliReg.va, CSF_DOORBELL(static_cast<uint32_t>(slotIdx) + 1u), 1u);
                }
                IOLockUnlock(gMali.schedLock);
                return __atomic_load_n(&g.completed_seq, __ATOMIC_ACQUIRE) >= wantSeq;
            }
            for (uint32_t qi = 0; qi < qCount; ++qi) {
                if (!ioOuts[qi] || targets[qi] == 0) continue;
                cacheFlushRange(ioOuts[qi], 64);
                if (ioOuts[qi]->extract < targets[qi]) return false;
            }
            return true;
        };

        struct NonWsWaitGuard {
            bool active;
            explicit NonWsWaitGuard(bool on) : active(on) {
                if (active) __atomic_add_fetch(&gMali.nonWsFenceWaiters, 1u, __ATOMIC_RELAXED);
            }
            ~NonWsWaitGuard() {
                if (active) __atomic_sub_fetch(&gMali.nonWsFenceWaiters, 1u, __ATOMIC_RELAXED);
            }
        };
        NonWsWaitGuard nonWsGuard(in->timeout_ns != 0 && !fIsWindowServer && !fIsSpringBoard && !fIsBgDaemon);
        uint64_t fwStartNs = 0ULL, fwStartCyc = 0ULL;
        if (in->timeout_ns == 0) {
            done = isDone();
        } else {
            uint64_t t0 = 0, tNow = 0, ns0 = 0, nsNow = 0;
            clock_get_uptime(&t0);
            absolutetime_to_nanoseconds(t0, &ns0);
            fwStartNs = ns0;
            fwStartCyc = readGpuCycles();
            uint64_t capNs = (in->timeout_ns > 5000000000ULL) ? 5000000000ULL : in->timeout_ns;
            const uint64_t deadlineNs = ns0 + capNs;

            /* Brief 150us spin for tiny submits, then non-coalesced 200us timer waits
             * (0ms leeway, 0% CPU burn while GPU runs, <=0.2ms wakeup jitter). */
            uint32_t spinMax = (capNs < 150000ULL)
                ? static_cast<uint32_t>((capNs + 14999ULL) / 15000ULL) : 10u;
            for (uint32_t spin = 0; spin < spinMax; ++spin) {
                if (isDone()) { done = true; break; }
                IODelay(15);
            }
            uint32_t sleeps = 0;
            uint64_t nextGpmRefreshNs = 0ULL;
            while (!done) {
                if (isDone()) { done = true; break; }
                clock_get_uptime(&tNow);
                absolutetime_to_nanoseconds(tNow, &nsNow);
                if (nsNow >= deadlineNs) break;
                if (!fIsWindowServer && !fIsSpringBoard && !fIsBgDaemon && nsNow > ns0 && (nsNow - ns0) >= 12000000ULL && nsNow >= nextGpmRefreshNs) {
                    nextGpmRefreshNs = nsNow + 20000000ULL;
                    const bool dispOffFw = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
                    const uint64_t tNsFw = __atomic_load_n(&gMali.lastTouchNs, __ATOMIC_RELAXED);
                    const bool touchFreshFw = (tNsFw > 0ULL && nsNow <= tNsFw + 1500000000ULL);
                    if (!dispOffFw) {
                        __atomic_store_n(&gMali.gpuBoostUntilNs, nsNow + 400000000ULL, __ATOMIC_RELAXED);
                        if (!touchFreshFw) {
                            __atomic_store_n(&gMali.gpuGpmUntilNs, nsNow + 120000000ULL, __ATOMIC_RELAXED);
                            if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) != 1u) applyCpuDvfs(1u);
                        }
                        if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) applyDramDvfs(2u);
                        if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) < 2u) {
                            thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));
                        }
                    }
                }
                ++sleeps;
                if ((sleeps % 5u) == 0u) {
                    if ((rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & 0xFEu) != 0u) {
                        checkAndRecoverMmuFaults("fence-wait");
                        if (isDone()) { done = true; break; }
                    }
                    if (serviceGroupTilerOom(this, in->group_handle)) {
                        if (isDone()) { done = true; break; }
                    }
                }
                if (!fIsWindowServer && (sleeps % 10u) == 0u) {
                    bool csFaulted = false;
                    uint32_t fltQ = 0u, fltC = 0u, ftlC = 0u;
                    uint64_t fltI = 0ULL, ftlI = 0ULL;
                    IOLockLock(gMali.schedLock);
                    uint32_t csSlot = static_cast<uint32_t>(slotIdx);
                    if (csSlot < kMaxHwSlots && gMali.slots[csSlot].ownerClient == this &&
                        gMali.slots[csSlot].ownerGroupIdx == in->group_handle) {
                        for (uint32_t qi = 0u; qi < qCount; ++qi) {
                            FwCsControl *cc = getCsCtrl(csSlot, qi);
                            FwCsOutput  *co = cc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(cc->output_va)) : nullptr;
                            if (!co) continue;
                            cacheFlushRange(co, sizeof(*co));
                            if (co->fault != 0u || co->fatal != 0u) {
                                csFaulted = true;
                                fltQ = qi; fltC = co->fault; fltI = co->fault_info;
                                ftlC = co->fatal; ftlI = co->fatal_info;
                                break;
                            }
                        }
                        if (csFaulted) {
                            IOLog("Tb375fcMali: [v20h-cs-fault] TERMINATING CSG[%u] proc=%s q=%u flt=0x%x(0x%llx) ftl=0x%x(0x%llx)\n",
                                  csSlot, fProcName, fltQ, fltC, (unsigned long long)fltI, ftlC, (unsigned long long)ftlI);
                            evictHwSlotLocked(csSlot, true);
                        }
                    }
                    IOLockUnlock(gMali.schedLock);
                    if (csFaulted) {
                        IOLockLock(fLock);
                        if (fVms && vmId > 0u && vmId < kMaxClientVms && fVms[vmId].in_use) {
                            fVms[vmId].faultQuarantineUntilNs = nsNow + 2000000000ULL;
                            fVms[vmId].faultRecoveries = 0u;
                        }
                        IOLockUnlock(fLock);
                        return kIOReturnError;
                    }
                }
                uint64_t remUs = (deadlineNs - nsNow) / 1000ULL;
                uint32_t stepUs = (sleeps <= 50u) ? 200u : 500u;
                if (remUs < stepUs) stepUs = (remUs > 50u) ? static_cast<uint32_t>(remUs) : 50u;
                maliShortSleepUs(stepUs);
            }
        }

        if (!done && (rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & 0xFEu) != 0u) {
            checkAndRecoverMmuFaults("fence-to");
            if (isDone()) done = true;
        }

        if (done) {
            IOLockLock(fLock);
            if (g.in_use && wantSeq > __atomic_load_n(&g.completed_seq, __ATOMIC_RELAXED)) {
                __atomic_store_n(&g.completed_seq, wantSeq, __ATOMIC_RELEASE);
            }
            IOLockUnlock(fLock);

            static uint32_t sOkLogCount = 0;
            static uint32_t sHeavyLogCount = 0;
            if (in->timeout_ns != 0 && (sOkLogCount < 16u || (!fIsWindowServer && sHeavyLogCount < 60u))) {
                uint64_t endT = 0, endNs = 0;
                clock_get_uptime(&endT);
                absolutetime_to_nanoseconds(endT, &endNs);
                uint64_t dtUs = (endNs > fwStartNs) ? ((endNs - fwStartNs) / 1000ULL) : 1ULL;
                if (sOkLogCount < 16u || dtUs >= 20000ULL) {
                    const uint32_t seqLog = (sOkLogCount < 16u) ? ++sOkLogCount : (100u + ++sHeavyLogCount);
                    uint32_t asSlot = static_cast<uint32_t>(slotIdx) + 1u;
                    uint32_t gpuFlt = rd32(gMali.maliReg.va, 0x003Cu);
                    uint32_t asFlt  = rd32(gMali.maliReg.va, AS_REG(asSlot, AS_FAULTSTATUS));
                    uint64_t endCyc = readGpuCycles();
                    uint64_t dCyc   = (endCyc >= fwStartCyc) ? (endCyc - fwStartCyc) : 0ULL;
                    uint32_t effMhz = dtUs ? static_cast<uint32_t>(dCyc / dtUs) : 0u;
                    uint32_t gfCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU) : 0u;
                    uint32_t sfCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK) : 0u;
                    uint32_t gvCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_VOLT_CUR_GPU) : 0u;
                    uint32_t limSt  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, 0x120u) : 0u;
                    uint32_t tl1    = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;
                    uint32_t tl2    = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;
                    IOLog("Tb375fcMali: HW FENCE OK #%u proc=%s csg=%d seq=%llu gpuFlt=0x%x asFlt=0x%x | cyc=%llu/%lluus(%uMHz) gf=%u/%u gv=%u lim=0x%x ct=%u tlim=%u/%u tc=%u\n",
                          seqLog, fProcName, slotIdx, (unsigned long long)wantSeq, gpuFlt, asFlt,
                          (unsigned long long)dCyc, (unsigned long long)dtUs, effMhz, gfCur, sfCur, gvCur,
                          limSt, __atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED), tl1, tl2,
                          __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED));
                }
            }
        } else if (in->timeout_ns >= 1000000000ULL) {
            /* Only emit heavy diagnostic dump + 15ms status update on genuine >= 1s hangs,
             * never on normal short userspace poll slices (e.g. 8ms WAIT_ANY or 16ms frame checks). */
            uint32_t csgSlot = static_cast<uint32_t>(slotIdx);
            uint32_t asSlot  = csgSlot + 1u;
            uint32_t csgEpCur = 0, csgEpReq = 0, csgState = 0;
            FwGlobalControl *glbCtrl = gMali.sharedIfaceVa ? reinterpret_cast<FwGlobalControl *>(gMali.sharedIfaceVa) : nullptr;
            FwGlobalInput   *glbIn   = glbCtrl ? reinterpret_cast<FwGlobalInput  *>(fwVaToCpu(glbCtrl->input_va))  : nullptr;
            FwGlobalOutput  *glbOut  = glbCtrl ? reinterpret_cast<FwGlobalOutput *>(fwVaToCpu(glbCtrl->output_va)) : nullptr;
            FwCsgControl    *csgCtrl = getCsgCtrl(csgSlot);
            FwCsgInput      *csgIn   = csgCtrl ? reinterpret_cast<FwCsgInput  *>(fwVaToCpu(csgCtrl->input_va))  : nullptr;
            FwCsgOutput     *csgOut  = csgCtrl ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(csgCtrl->output_va)) : nullptr;
            if (glbIn && glbOut && csgIn && csgOut) {
                cacheFlushRange(csgOut, sizeof(*csgOut));
                uint32_t updBit = (csgOut->ack ^ (1u << 5)) & (1u << 5);
                csgIn->req = (csgIn->req & ~(1u << 5)) | updBit;
                cacheFlushRange(csgIn, sizeof(*csgIn));
                IOLockLock(gMali.lock);
                cacheFlushRange(glbOut, sizeof(*glbOut));
                glbIn->doorbell_req = glbOut->doorbell_ack ^ (1u << csgSlot);
                cacheFlushRange(glbIn, sizeof(*glbIn));
                wr32(gMali.maliReg.va, CSF_DOORBELL(0), 1u);
                IOLockUnlock(gMali.lock);
                IOSleep(15);
                cacheFlushRange(csgOut, sizeof(*csgOut));
                csgEpCur = csgOut->status_endpoint_current;
                csgEpReq = csgOut->status_endpoint_req;
                csgState = csgOut->status_state;
            }
            uint32_t shRdy = rd32(gMali.maliReg.va, 0x0140u);
            uint32_t tlRdy = rd32(gMali.maliReg.va, 0x0150u);
            uint32_t mmuIrq = rd32(gMali.maliReg.va, MMU_INT_RAWSTAT);
            uint32_t asFlt  = rd32(gMali.maliReg.va, AS_REG(asSlot, AS_FAULTSTATUS));
            uint64_t asAddr = static_cast<uint64_t>(rd32(gMali.maliReg.va, AS_REG(asSlot, AS_FAULTADDR_LO))) |
                              (static_cast<uint64_t>(rd32(gMali.maliReg.va, AS_REG(asSlot, AS_FAULTADDR_HI))) << 32);
            IOLog("Tb375fcMali: FENCE TIMEOUT proc=%s csg=%u seq=%llu ep=0x%x/0x%x st=0x%x shRdy=0x%x tlRdy=0x%x mmu=0x%x as%u_flt=0x%x@0x%llx vm=%u kmem=%lluM\n",
                  fProcName, csgSlot, (unsigned long long)wantSeq, csgEpCur, csgEpReq, csgState,
                  shRdy, tlRdy, mmuIrq, asSlot, asFlt, (unsigned long long)asAddr, vmId,
                  (unsigned long long)(gMali.sharedKmemBytes >> 20));
            bool anyFault = (asFlt != 0u);
            bool allSyncWaitIdle = (qCount > 0u);
            for (uint32_t qi = 0; qi < qCount; ++qi) {
                FwCsControl *cc = getCsCtrl(csgSlot, qi);
                FwCsOutput  *co = cc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(cc->output_va)) : nullptr;
                uint64_t qe = 0;
                if (ioOuts[qi]) { cacheFlushRange(ioOuts[qi], 64); qe = ioOuts[qi]->extract; }
                if (co) {
                    cacheFlushRange(co, sizeof(*co));
                    if (co->fault != 0u || co->fatal != 0u) anyFault = true;
                    if (co->status_blocked_reason != 3u || co->status_scoreboards != 0u) allSyncWaitIdle = false;
                    IOLog("Tb375fcMali:   q[%u] ext=%llu/%llu ack=0x%x cmd=0x%llx blk=%u wait=0x%x sync=0x%llx:%u sb=0x%x flt=0x%x(0x%llx) ftl=0x%x(0x%llx)\n",
                          qi, (unsigned long long)qe, (unsigned long long)targets[qi],
                          co->ack, (unsigned long long)co->status_cmd_ptr, co->status_blocked_reason,
                          co->status_wait, (unsigned long long)co->status_wait_sync_ptr, co->status_wait_sync_value,
                          co->status_scoreboards,
                          co->fault, (unsigned long long)co->fault_info,
                          co->fatal, (unsigned long long)co->fatal_info);
                } else {
                    allSyncWaitIdle = false;
                }
            }
            if (mmuIrq & (1u << asSlot)) {
                wr32(gMali.maliReg.va, MMU_INT_CLEAR, (1u << asSlot));
                wr32(gMali.maliReg.va, AS_REG(asSlot, AS_COMMAND), 3u);
            }
            /* v18: Never leave ANY 5s-timed-out non-WS CSG wedged on hardware holding tiler/cores,
             * and if starved (ep==0), sweep any other busy non-WS CSG hogging endpoints! */
            if (!fIsWindowServer) {
                if (anyFault || allSyncWaitIdle || csgEpCur != 0u) {
                    IOLockLock(gMali.schedLock);
                    if (gMali.slots[csgSlot].ownerClient == this &&
                        gMali.slots[csgSlot].ownerGroupIdx == in->group_handle) {
                        IOLog("Tb375fcMali: [v18-recover] TERMINATING wedged CSG[%u] proc=%s ep=0x%x flt=%u sync=%u\n",
                              csgSlot, fProcName, csgEpCur, anyFault ? 1u : 0u, allSyncWaitIdle ? 1u : 0u);
                        evictHwSlotLocked(csgSlot, true);
                    }
                    IOLockUnlock(gMali.schedLock);
                } else {
                    IOLockLock(gMali.schedLock);
                    uint32_t maxS = (gMali.csgCount > 0u && gMali.csgCount < kMaxHwSlots) ? gMali.csgCount : kMaxHwSlots;
                    for (uint32_t s = 1u; s < maxS; ++s) {
                        if (s == csgSlot) continue;
                        Tb375fcMaliUserClient *other = gMali.slots[s].ownerClient;
                        if (!other || other->fIsWindowServer) continue;
                        if (isHwSlotIdleLocked(s)) continue;
                        FwCsgControl *oc = getCsgCtrl(s);
                        FwCsgOutput  *oo = oc ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(oc->output_va)) : nullptr;
                        uint32_t oep = 0u;
                        if (oo) { cacheFlushRange(oo, sizeof(*oo)); oep = oo->status_endpoint_current; }
                        if (oep != 0u) {
                            IOLog("Tb375fcMali: [v18-recover] STARVATION-EVICT CSG[%u] proc=%s ep=0x%x (unblocking CSG[%u] proc=%s)\n",
                                  s, other->fProcName, oep, csgSlot, fProcName);
                            evictHwSlotLocked(s, true);
                        }
                    }
                    IOLockUnlock(gMali.schedLock);
                }
            }
        }

        out->signaled = done ? 1u : 0u;
        out->current_seq = done ? wantSeq : __atomic_load_n(&g.completed_seq, __ATOMIC_ACQUIRE);
        args->structureOutputSize = sizeof(*out);
        return done ? kIOReturnSuccess : kIOReturnTimeout;
    }

    case MALI_SEL_GROUP_GET_STATE: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliGroupStateOut))
            return kIOReturnBadArgument;
        auto *out = static_cast<Tb375fcMaliGroupStateOut *>(args->structureOutput);
        out->state = 0;
        out->fatal_queues = 0;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_VDEC_QUERY: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecQueryOut))
            return kIOReturnBadArgument;
        auto *out = static_cast<Tb375fcVdecQueryOut *>(args->structureOutput);
        tb375fc_vdec_query(out);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_VDEC_OPEN: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecOpenIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecOpenOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcVdecOpenIn *>(args->structureInput);
        auto *out = static_cast<Tb375fcVdecOpenOut *>(args->structureOutput);
        tb375fc_vdec_open(this, in, out);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_VDEC_DECODE: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecDecodeIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecDecodeOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcVdecDecodeIn *>(args->structureInput);
        auto *out = static_cast<Tb375fcVdecDecodeOut *>(args->structureOutput);
        tb375fc_vdec_decode(this, fTask, in, out);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_VDEC_POLL: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecPollIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecDecodeOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcVdecPollIn *>(args->structureInput);
        auto *out = static_cast<Tb375fcVdecDecodeOut *>(args->structureOutput);
        tb375fc_vdec_poll(this, fTask, in, out);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_VDEC_RESET: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecResetIn) ||
            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecResetOut))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcVdecResetIn *>(args->structureInput);
        auto *out = static_cast<Tb375fcVdecResetOut *>(args->structureOutput);
        tb375fc_vdec_reset(this, in, out);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case MALI_SEL_VDEC_CLOSE: {
        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecCloseIn))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const Tb375fcVdecCloseIn *>(args->structureInput);
        tb375fc_vdec_close(this, in);
        return kIOReturnSuccess;
    }

    default:
        return kIOReturnUnsupported;
    }
}

static void maliDriverWorker(void *, wait_result_t) {
    extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);
    { int32_t imp = 63; (void)thread_policy_set(current_thread(), 3u, &imp, 1u); }
    IOLog("Tb375fcMali: driver worker starting (mali=4 multi-process IOUserClient prio=63)\n");
    gMali.lock      = IOLockAlloc();
    gMali.schedLock = IOLockAlloc();
    gMali.wsLock    = IOLockAlloc();
    gMali.gpuebLock = IOLockAlloc();
    {
        uint32_t slpArg = 1u;
        PE_parse_boot_argn("mali-gpueb-sleep", &slpArg, sizeof(slpArg));
        gMali.gpuebSleepEn = (slpArg != 0u) ? 1u : 0u;
        IOLog("Tb375fcMali: [mali-gpueb] mali-gpueb-sleep=%u\n", gMali.gpuebSleepEn);
    }
    if (initMaliHardware()) {
        Tb375fcMali *svc = new Tb375fcMali;
        if (svc && svc->init()) {
            svc->attach(IOService::getPlatform());
            svc->start(IOService::getPlatform());
            IOLog("Tb375fcMali: IOService published (NativeSandboxGrantAll=true)!\n");
            tb375fc_mali_publish_agx_accelerator();
            tb375fc_vdec_init_async();
        }
        /* Run 32 3-tier thermal-safe GPU + CPU DVFS governor (separates real touch vs background GPU):
         *   Tier 2 (BURST): within 900ms of real touch/button -> GPU ~997MHz + CPU 1800/2400/2700MHz
         *   Tier 1 (MED):   GPU submit within 250ms, no touch -> GPU ~700MHz + CPU 1400/1800/2000MHz
         *   Tier 0 (IDLE):  quiet -> GPU 265MHz@0.60V + CPU 900/900/900MHz */
        auto commitGpuOpp = [&](uint32_t tier) {
            if (!gMali.gpuebGpr.va || !gMali.gpuebMbox.va || !gMali.gpuebIpiMagic) return;
            if (gMali.gpuebLock) IOLockLock(gMali.gpuebLock);
            uintptr_t mboxVa = gMali.gpuebGpr.va + MBOX0_BASE_OFF;
            GfIpiMsg tx = {}, rx = {};
            if (tier > 0u) {
                const bool wasSlp = (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u);
                tx.magic = gMali.gpuebIpiMagic;
                tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;
                tx.u.power_state = 1u;
                int arc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);
                if (wasSlp) {
                    __atomic_store_n(&gMali.gpuebSleeping, 0u, __ATOMIC_RELEASE);
                    IOLog("Tb375fcMali: [mali-gpueb] ACTIVE_SLEEP 0->1 (rc=%d ret=%d why=commit)\n", arc, rx.u.return_value);
                }
            } else if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u) {
                __atomic_store_n(&gMali.gpuTier, 0u, __ATOMIC_RELEASE);
                if (gMali.gpuebLock) IOLockUnlock(gMali.gpuebLock);
                return;
            }
            uint32_t gIdx = (tier >= 3u) ? gMali.turboGpuIdx : ((tier == 2u) ? gMali.bestGpuIdx : ((tier == 1u) ? gMali.medGpuIdx : gMali.idleGpuIdx));
            uint32_t sIdx = (tier >= 3u) ? gMali.turboStackIdx : ((tier == 2u) ? gMali.bestStackIdx : ((tier == 1u) ? gMali.medStackIdx : gMali.idleStackIdx));
            memset(&tx, 0, sizeof(tx)); memset(&rx, 0, sizeof(rx));
            tx.magic = gMali.gpuebIpiMagic;
            tx.cmd   = CMD_COMMIT;
            tx.target = 0u;
            tx.u.raw[0] = gIdx;
            (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);
            if (gMali.hasStackDomain) {
                memset(&tx, 0, sizeof(tx)); memset(&rx, 0, sizeof(rx));
                tx.magic = gMali.gpuebIpiMagic;
                tx.cmd   = CMD_COMMIT;
                tx.target = 1u;
                tx.u.raw[0] = sIdx;
                (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);
            }
            __atomic_store_n(&gMali.gpuTier, tier, __ATOMIC_RELEASE);
            if (gMali.gpuebLock) IOLockUnlock(gMali.gpuebLock);
        };
        uint64_t prevCyc = readGpuCycles();
        uint64_t prevLogNs = 0;
        { uint64_t t0 = 0; clock_get_uptime(&t0); absolutetime_to_nanoseconds(t0, &prevLogNs); }
        uint32_t tick = 0, logSeq = 0;
        uint64_t dispOffSinceNs = 0ULL;
        for (;;) {
            const bool dispOffPre = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
            const bool deepWait = dispOffPre &&
                (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 3u) &&
                (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) == 0u) &&
                (!gMali.gpuebSleepEn || __atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u);
            if (deepWait) {
                assert_wait_timeout(reinterpret_cast<event_t>(&gMali.dvfsWakeEv),
                                    THREAD_UNINT, 500u, kMillisecondScale);
                thread_block(THREAD_CONTINUE_NULL);
            } else {
                assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&gMali.dvfsWakeEv),
                                                THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,
                                                dispOffPre ? 50000u : 10000u, 0, kMicrosecondScale);
                thread_block(THREAD_CONTINUE_NULL);
            }
            const bool dispOff = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
            tick += deepWait ? 50u : (dispOff ? 5u : 1u);
            uint64_t nowT = 0, nowNs = 0;
            clock_get_uptime(&nowT);
            absolutetime_to_nanoseconds(nowT, &nowNs);
            if (dispOff) {
                if (dispOffSinceNs == 0ULL) dispOffSinceNs = nowNs;
            } else {
                dispOffSinceNs = 0ULL;
                gpuebEnsureAwake("worker-disp-on");
            }
            uint64_t subNs       = __atomic_load_n(&gMali.lastSubmitNs, __ATOMIC_RELAXED);
            uint64_t prevSubNs   = __atomic_load_n(&gMali.prevSubmitNs, __ATOMIC_RELAXED);
            uint32_t fastStreak  = __atomic_load_n(&gMali.fastSubStreak, __ATOMIC_RELAXED);
            uint64_t wsMedNs     = __atomic_load_n(&gMali.wsMedUntilNs, __ATOMIC_RELAXED);
            uint64_t wsHeavyNs   = __atomic_load_n(&gMali.wsHeavyUntilNs, __ATOMIC_RELAXED);
            uint64_t gpuBoostNs  = __atomic_load_n(&gMali.gpuBoostUntilNs, __ATOMIC_RELAXED);
            uint64_t gpuGpmNs    = __atomic_load_n(&gMali.gpuGpmUntilNs, __ATOMIC_RELAXED);
            uint64_t nonWsSubNs  = __atomic_load_n(&gMali.nonWsLastSubNs, __ATOMIC_RELAXED);
            uint64_t touchNs     = __atomic_load_n(&gMali.lastTouchNs, __ATOMIC_RELAXED);
            uint64_t vdecNs      = __atomic_load_n(&gMali.vdecActiveUntilNs, __ATOMIC_RELAXED);
            /* v20ah: True non-WS GPU saturation detection (Phase 2A + 3C):
             * Remove nonWsSubNs<=35ms (which latched 60fps Bilibili video at 1319MHz for 7000 ticks ->
             * thermal meltdown -> 733MHz CPU!) and require >=150ms sustained non-WS waiter saturation
             * before engaging GPM 3.0 CPU-cool, NEVER during active touch/app-open/SpringBoard! */
            static uint32_t sNonWsBusyTicks = 0u;
            static uint32_t sCpuBusyTicks   = 0u;
            const uint32_t nonWsWaiters = __atomic_load_n(&gMali.nonWsFenceWaiters, __ATOMIC_RELAXED);
            const bool gpuActiveNow = (!dispOff && gMali.maliReg.va) && ((rd32(gMali.maliReg.va, GPU_STATUS) & 1u) != 0u);
            const bool nonWsBusyNow = gpuActiveNow && (nonWsWaiters > 0u);
            if (nonWsBusyNow) { if (sNonWsBusyTicks < 100u) ++sNonWsBusyTicks; } else { sNonWsBusyTicks = 0u; }
            if (sNonWsBusyTicks >= 15u) {
                gpuBoostNs = nowNs + 400000000ULL;
                gpuGpmNs   = nowNs + 120000000ULL;
                __atomic_store_n(&gMali.gpuBoostUntilNs, gpuBoostNs, __ATOMIC_RELAXED);
                __atomic_store_n(&gMali.gpuGpmUntilNs,   gpuGpmNs,   __ATOMIC_RELAXED);
            }
            /* v20ad: Use TH_BUCKET_SHARE_FG (1) + TH_BUCKET_SHARE_IN (2) instead of TH_BUCKET_RUN (6)
             * so background daemons NEVER wake idle desktop to 3.35GHz, while 1T FG/UI work boosts immediately! */
            const uint32_t fgRunCnt = (!dispOff)
                ? (__atomic_load_n(&sched_run_buckets[1], __ATOMIC_RELAXED) +
                   __atomic_load_n(&sched_run_buckets[2], __ATOMIC_RELAXED))
                : 0u;
            if (fgRunCnt >= 1u) { if (sCpuBusyTicks < 100u) ++sCpuBusyTicks; } else { sCpuBusyTicks = 0u; }
            if (sCpuBusyTicks >= 3u) {
                __atomic_store_n(&gMali.cpuBusyUntilNs, nowNs + 250000000ULL, __ATOMIC_RELAXED);
            }
            const uint64_t cpuBusyNs = __atomic_load_n(&gMali.cpuBusyUntilNs, __ATOMIC_RELAXED);
            const bool cpuLoadBoost  = (cpuBusyNs > 0ULL && nowNs <= cpuBusyNs);
            const bool activeCadence = (prevSubNs > 0ULL && subNs > prevSubNs && ((subNs - prevSubNs) <= 22000000ULL || (fastStreak >= 3u && (subNs - prevSubNs) <= 35000000ULL)));
            const bool wsMedHold     = (wsMedNs > 0ULL && nowNs <= wsMedNs) || (vdecNs > 0ULL && nowNs <= vdecNs);
            const bool wsHeavyBurst  = (wsHeavyNs > 0ULL && nowNs <= wsHeavyNs);
            const bool gpuLoadBurst  = (gpuBoostNs > 0ULL && nowNs <= gpuBoostNs);
            const bool touchActive   = (touchNs > 0ULL && nowNs <= touchNs + (__atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED) ? 3000000000ULL : 3500000000ULL));
            const bool touchFresh    = (touchNs > 0ULL && nowNs <= touchNs + 1500000000ULL);
            const bool gpuGpmCoolCpu = (tick > 1500u && !touchFresh && !wsHeavyBurst && (sNonWsBusyTicks >= 15u || (gpuGpmNs > 0ULL && nowNs <= gpuGpmNs)));
            uint32_t wantTier = 0u;
            uint32_t wantGpuTier = 0u;
            if (dispOff) {
                wantTier = 3u;     /* SLEEP: safe 1000/1200/1400MHz CPU + dram=3094 + GPU 265MHz@0.60V */
                wantGpuTier = 0u;
            } else if (touchFresh || wsHeavyBurst) {
                wantTier = 2u;     /* v20ap: Short interactive touch/app-open/exit burst -> TURBO CPU + signed OPP[0] 1400MHz GPU (+8.8% BW!) */
                wantGpuTier = 3u;
            } else if (tick <= 1500u) {
                wantTier = 2u;     /* Boot phase stays cool at 1319MHz GPU */
                wantGpuTier = 2u;
            } else if (gpuGpmCoolCpu) {
                wantTier = 1u;     /* Sustained >=150ms heavy 3D (e.g. MaliBench): GPM 3.0 cool MED CPU + full 1319MHz GPU */
                wantGpuTier = 2u;
            } else if (touchActive) {
                wantTier = 2u;
                wantGpuTier = 2u;
            } else if (gpuLoadBurst) {
                wantTier = 1u;     /* Cool MED CPU (1400/1800/2000) + full BURST GPU (1319MHz) + DRAM 8528 */
                wantGpuTier = 2u;
            } else if ((activeCadence && subNs > 0ULL && nowNs <= subNs + 90000000ULL) || wsMedHold) {
                wantTier = (sCpuBusyTicks >= 6u) ? 2u : 1u;
                wantGpuTier = 1u;  /* Cool MED 948MHz@0.806V for 60fps video & steady UI (CPU Turbo on >=60ms FG burst) */
            } else if (cpuLoadBoost) {
                wantTier = 2u;     /* Pure-CPU load boost (JS/compile/C1-C3) + DRAM 8528, keeping GPU cool at 265MHz! */
                wantGpuTier = 0u;
            }
            if (false) {
                wantTier = 1u;
                wantGpuTier = 1u;
            }
            uint32_t gpuCur = __atomic_load_n(&gMali.gpuTier, __ATOMIC_ACQUIRE);
            uint32_t cpuCur = __atomic_load_n(&gMali.cpuTier, __ATOMIC_ACQUIRE);
            uint32_t drCur  = __atomic_load_n(&gMali.dramTier, __ATOMIC_ACQUIRE);
            uint32_t wantDramFloor = (wantTier >= 1u && wantTier <= 2u) ? 2u : 0u;
            static uint32_t sTurboBudgetMs = 0u;
            static uint32_t sCoolRemMs = 0u;
            static uint32_t sIdleCoolMs = 0u;
            static uint32_t sTier2AgeMs = 0u;
            static uint32_t sThrottleHits = 0u;
            static uint64_t sPrevTickNs = 0ULL;
            static uint64_t sLastThermChkNs = 0ULL;
            uint32_t dtTickMs = dispOff ? 50u : 10u;
            if (sPrevTickNs > 0ULL && nowNs > sPrevTickNs) {
                uint64_t dms = (nowNs - sPrevTickNs) / 1000000ULL;
                dtTickMs = (dms < 1ULL) ? 1u : ((dms > 100ULL) ? 100u : static_cast<uint32_t>(dms));
            }
            sPrevTickNs = nowNs;
            uint32_t prevCool = __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED);
            /* Keep late boot phase (10..120s unless user touched) cool so device reaches Lock Screen cold */
            const bool userTouchAct = (touchNs > 0ULL && nowNs <= touchNs + 3500000000ULL);
            const bool bootCoolGate = ((tick > 1000u && tick <= 1500u) || (tick > 1500u && tick <= 12000u && cpuLoadBoost && !userTouchAct && !wsHeavyBurst));
            if (wantTier == 2u && cpuCur == 2u && !bootCoolGate && !gpuGpmCoolCpu && prevCool == 0u) {
                sTurboBudgetMs += dtTickMs;
                sTier2AgeMs += dtTickMs;
                sIdleCoolMs = 0u;
                if (sTier2AgeMs >= 400u && (nowNs - sLastThermChkNs) >= 100000000ULL && gMali.pllMap.va) {
                    sLastThermChkNs = nowNs;
                    uint32_t r1 = rd32(gMali.pllMap.va, 0x80cu);
                    uint32_t r2 = rd32(gMali.pllMap.va, 0xc0cu);
                    uint32_t m1 = static_cast<uint32_t>((52ULL * (r1 & 0x3fffffu)) >> (14u + ((r1 >> 24) & 0x7u)));
                    uint32_t m2 = static_cast<uint32_t>((52ULL * (r2 & 0x3fffffu)) >> (14u + ((r2 >> 24) & 0x7u)));
                    uint32_t tl1 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;
                    uint32_t tl2 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;
                    /* v20ad: Only trip when Big cluster (cpu4..6) is actually throttled (<2300MHz / tl1>=12)
                     * or Prime severely throttled (<2000MHz / tl2>=18); ignore mild Prime 3350->2700 trim! */
                    if (m1 < 2150u || (m1 < 2450u && m2 < 1800u) || tl1 >= 13u || (tl1 >= 9u && tl2 >= 19u)) {
                        ++sThrottleHits;
                    } else {
                        sThrottleHits = 0u;
                    }
                    if (sThrottleHits >= 6u) {
                        __atomic_store_n(&gMali.cpuThermalCool, 1u, __ATOMIC_RELEASE);
                        sCoolRemMs = 5000u;
                        sIdleCoolMs = 0u;
                        IOLog("Tb375fcMali: [cpu-therm] TURBO->SAFE (1700/2200/2400) hits=%u streak=%ums m=%u/%u tl=%u/%u\n",
                              sThrottleHits, sTurboBudgetMs, m1, m2, tl1, tl2);
                        sThrottleHits = 0u;
                    }
                }
            } else {
                sTier2AgeMs = 0u;
                sThrottleHits = 0u;
                uint32_t decay = (wantTier == 0u || wantTier == 3u) ? (dtTickMs * 4u) : (dtTickMs * 2u);
                sTurboBudgetMs = (sTurboBudgetMs > decay) ? (sTurboBudgetMs - decay) : 0u;
                if (prevCool != 0u) {
                    if (wantTier == 0u || wantTier == 3u) sIdleCoolMs += dtTickMs;
                    sCoolRemMs = (sCoolRemMs > dtTickMs) ? (sCoolRemMs - dtTickMs) : 0u;
                    uint32_t tl1 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;
                    uint32_t tl2 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;
                    const bool earlyCool = (sCoolRemMs <= 3000u && tl1 <= 2u && tl2 <= 2u);
                    if (sCoolRemMs == 0u || sIdleCoolMs >= 2000u || earlyCool) {
                        __atomic_store_n(&gMali.cpuThermalCool, 0u, __ATOMIC_RELEASE);
                        sTurboBudgetMs = 0u;
                        sIdleCoolMs = 0u;
                        IOLog("Tb375fcMali: [cpu-therm] cooled -> TURBO ready (2000/3200/3350)\n");
                    }
                }
            }
            uint32_t nowCool = (bootCoolGate || __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
            static uint32_t sAppliedCool = 1u;
            if (cpuCur != wantTier || (wantTier == 2u && nowCool != sAppliedCool)) {
                if (wantTier == 3u && cpuCur != 3u) {
                    IOLog("Tb375fcMali: entering SLEEP (cpu=%u/%u/%uMHz safe-standby dram=3094 gpu=265MHz)\n",
                          gMali.cpuSleepMhz[0], gMali.cpuSleepMhz[1], gMali.cpuSleepMhz[2]);
                }
                if (wantTier == 2u) {
                    sAppliedCool = nowCool;
                    __atomic_store_n(&gMali.cpuTier, 0xFFu, __ATOMIC_RELEASE);
                    uint32_t savedCool = __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED);
                    if (bootCoolGate) __atomic_store_n(&gMali.cpuThermalCool, 1u, __ATOMIC_RELEASE);
                    applyCpuDvfs(2u);
                    if (bootCoolGate) __atomic_store_n(&gMali.cpuThermalCool, savedCool, __ATOMIC_RELEASE);
                } else {
                    applyCpuDvfs(wantTier);
                }
            }
            if (drCur  != wantDramFloor) applyDramDvfs(wantTier);
            if (gpuCur != wantGpuTier) {
                commitGpuOpp(wantGpuTier);
                if (wantGpuTier > gpuCur) gMali.dvfsUpCnt++; else gMali.dvfsDnCnt++;
            } else if (wantGpuTier > 0u && (tick % 200u) == 0u && gMali.gpuebDram.va) {
                uint32_t gfChk = rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU);
                if (gfChk > 0u && gfChk < 350000u && gMali.targetGpuKhz >= 500000u) {
                    commitGpuOpp(wantGpuTier);
                    IOSleep(2);
                    uint32_t gfNew = rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU);
                    IOLog("Tb375fcMali: [mali-wdog] ACTIVE FLOOR DROP RECOVERED gf %u->%u\n", gfChk, gfNew);
                }
            }
            if (dispOff && gMali.gpuebSleepEn &&
                __atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) == 0u &&
                __atomic_load_n(&gMali.cpuTier, __ATOMIC_ACQUIRE) == 3u &&
                __atomic_load_n(&gMali.gpuTier, __ATOMIC_ACQUIRE) == 0u &&
                dispOffSinceNs != 0ULL && nowNs >= dispOffSinceNs + 500000000ULL &&
                (subNs == 0ULL || nowNs >= subNs + 500000000ULL)) {
                gpuebTryEnterSleep();
            }
            const uint64_t logPeriodNs = dispOff ? 30000000000ULL
                                                 : ((tick <= 12000u) ? 5000000000ULL : 10000000000ULL);
            const bool dueLog = (nowNs >= prevLogNs + logPeriodNs);
            if (dueLog) {
                ++logSeq;
                const bool gSlp = (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u);
                uint64_t curCyc = gSlp ? prevCyc : readGpuCycles();
                uint64_t dCyc = (curCyc >= prevCyc) ? (curCyc - prevCyc) : 0ULL;
                uint64_t dtUs = (nowNs > prevLogNs) ? ((nowNs - prevLogNs) / 1000ULL) : 1ULL;
                prevCyc = curCyc;
                prevLogNs = nowNs;
                uint32_t gf = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU) : 0u;
                uint32_t sf = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK) : 0u;
                uint32_t gv = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_VOLT_CUR_GPU) : 0u;
                uint32_t dramMbps = readMt6897DramcMbps();
                uint32_t cmhz[4] = {};
                if (gMali.pllMap.va) {
                    static const uint32_t offs[4] = {0x00cu, 0x40cu, 0x80cu, 0xc0cu};
                    for (int ci = 0; ci < 4; ++ci) {
                        uint32_t r = rd32(gMali.pllMap.va, offs[ci]);
                        cmhz[ci] = static_cast<uint32_t>((52ULL * (r & 0x3fffffu)) >> (14u + ((r >> 24) & 0x7u)));
                    }
                }
                uint32_t creq[3] = {};
                if (gMali.csramMap.va) {
                    static const uint32_t domOff[3] = {0xc10u, 0xd30u, 0xe50u};
                    for (int d = 0; d < 3; ++d) creq[d] = rd32(gMali.csramMap.va + domOff[d], 0x88u);
                }
                uint32_t avgMhz = dtUs ? static_cast<uint32_t>(dCyc / dtUs) : 0u;
                const char *tstr = (wantTier == 3u) ? (gSlp ? "SLEEP-26M" : "SLEEP") : ((wantGpuTier >= 3u) ? "TURBO" : ((wantTier >= 2u) ? "BURST" : ((wantTier == 1u) ? "MED" : "IDLE")));
                uint32_t tl0 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1208u) : 0u;
                uint32_t tl1 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;
                uint32_t tl2 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;
                IOLog("Tb375fcMali: [mali-hw #%u %s] gf=%u sf=%u gv=%u avgMHz=%u sh=0x%x | dram=%u cpu=%u/%u/%u/%u req=%u/%u/%u tlim=%u/%u/%u tc=%u dvfs=%u/%u\n",
                      logSeq, tstr, gf, sf, gv, avgMhz,
                      (!gSlp && gMali.maliReg.va) ? rd32(gMali.maliReg.va, 0x0140u) : 0u,
                      dramMbps, cmhz[0], cmhz[1], cmhz[2], cmhz[3],
                      creq[0]/1000u, creq[1]/1000u, creq[2]/1000u,
                      tl0, tl1, tl2, __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED),
                      gMali.dvfsUpCnt, gMali.dvfsDnCnt);
            }
        }
    }
    (void)thread_terminate(current_thread());
}

/* Snapshot WindowServer CSG0's current submitted_seq at validateSwap() time so kickOnce()
 * waits ONLY for Frame N (never stalling on Frame N+1 submitted early under triple-buffering).
 * Uses dedicated gMali.wsLock (never blocked by non-WS LRU evictions on gMali.schedLock). */
extern "C" uint32_t tb375fc_mali_cur_gpu_mhz(void);
extern "C" uint32_t tb375fc_mali_cur_gpu_mhz(void) {
    if (!gMali.gpuebDram.va) return 0u;
    uint32_t khz = rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU);
    return (khz + 500u) / 1000u;
}

extern "C" uint64_t tb375fc_mali_ws_submitted_seq(void);
extern "C" uint64_t tb375fc_mali_ws_submitted_seq(void) {
    if (!gMali.wsLock || !gMali.devInfo.mcu_alive) return 0ULL;
    uint64_t seq = 0ULL;
    IOLockLock(gMali.wsLock);
    Tb375fcMaliUserClient *owner = gMali.wsClient;
    uint32_t grpIdx = gMali.wsGroupIdx;
    if (owner && owner->fIsWindowServer && owner->fLock && owner->fGroups) {
        IOLockLock(owner->fLock);
        if (grpIdx > 0u && grpIdx < kMaxClientGroups &&
            owner->fGroups[grpIdx].in_use && owner->fGroups[grpIdx].hw_started) {
            seq = owner->fGroups[grpIdx].submitted_seq;
        }
        IOLockUnlock(owner->fLock);
    }
    IOLockUnlock(gMali.wsLock);
    return seq;
}

/* Synchronize NativeLegacyDisplay CPU blit with WindowServer's pinned Mali-G615 CSG0 queue.
 * Uses dedicated gMali.wsLock (never blocked by non-WS LRU evictions on gMali.schedLock). */
extern "C" uint32_t tb375fc_mali_wait_ws_seq(uint64_t wantSeq, uint32_t max_us);
extern "C" uint32_t tb375fc_mali_wait_ws_seq(uint64_t wantSeq, uint32_t max_us) {
    if (!gMali.wsLock || !gMali.devInfo.mcu_alive) return 0u;

    Tb375fcMaliUserClient *owner = nullptr;
    uint32_t qCount = 0u;
    uint32_t grpIdx = 0u;
    uint64_t targetSeq = wantSeq;
    uint64_t targets[MALI_MAX_QUEUES_PER_GROUP] = {};
    FwRingIoOutput *ioOuts[MALI_MAX_QUEUES_PER_GROUP] = {};

    IOLockLock(gMali.wsLock);
    if (gMali.wsClient && gMali.wsClient->fIsWindowServer &&
        gMali.wsClient->fLock && gMali.wsClient->fGroups) {
        owner = gMali.wsClient;
        grpIdx = gMali.wsGroupIdx;
        owner->retain();
        IOLockLock(owner->fLock);
        if (grpIdx > 0u && grpIdx < kMaxClientGroups &&
            owner->fGroups[grpIdx].in_use && owner->fGroups[grpIdx].hw_started) {
            MaliGroupEntry &g = owner->fGroups[grpIdx];
            if (targetSeq == 0ULL || targetSeq > g.submitted_seq) {
                targetSeq = g.submitted_seq;
            }
            if (targetSeq > 0ULL && __atomic_load_n(&g.completed_seq, __ATOMIC_ACQUIRE) < targetSeq) {
                qCount = g.queue_count;
                if (qCount > MALI_MAX_QUEUES_PER_GROUP) qCount = MALI_MAX_QUEUES_PER_GROUP;
                const MaliSeqTarget &st = g.seqHist[targetSeq % kSeqHistSize];
                const bool hasHist = (st.seq == targetSeq);
                for (uint32_t qi = 0u; qi < qCount; ++qi) {
                    targets[qi] = hasHist ? st.insert[qi] : g.ringInsert[qi];
                    ioOuts[qi]  = g.ringIoOutCpu[qi];
                }
            }
        }
        IOLockUnlock(owner->fLock);
    }
    IOLockUnlock(gMali.wsLock);

    if (!owner) return 0u;
    if (qCount == 0u || targetSeq == 0ULL) {
        owner->release();
        return 0u;
    }
    MaliMmioGuard wsMmioGuard("ws-sync");

    auto allDone = [&]() -> bool {
        if (__atomic_load_n(&owner->fGroups[grpIdx].completed_seq, __ATOMIC_ACQUIRE) >= targetSeq) {
            return true;
        }
        for (uint32_t qi = 0u; qi < qCount; ++qi) {
            if (!ioOuts[qi] || targets[qi] == 0u) continue;
            cacheFlushRange(ioOuts[qi], 64);
            if (ioOuts[qi]->extract < targets[qi]) return false;
        }
        return true;
    };

    if (allDone()) {
        uint64_t prev = __atomic_load_n(&owner->fGroups[grpIdx].completed_seq, __ATOMIC_RELAXED);
        while (targetSeq > prev && !__atomic_compare_exchange_n(&owner->fGroups[grpIdx].completed_seq,
                                                                 &prev, targetSeq, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
        owner->release();
        return 0u;
    }

    uint64_t t0 = 0, tNow = 0, ns0 = 0, nsNow = 0;
    const uint64_t wsCyc0 = readGpuCycles();
    clock_get_uptime(&t0);
    absolutetime_to_nanoseconds(t0, &ns0);
    const uint64_t deadlineNs = ns0 + static_cast<uint64_t>(max_us) * 1000ULL;

    bool done = false;
    /* Brief 150us spin then non-coalesced 200us sleep: avoids 1.5ms P-core spin AND 1.5-4ms IOSleep slack */
    uint32_t spinCap = (max_us < 150u) ? ((max_us + 14u) / 15u) : 10u;
    for (uint32_t s = 0u; s < spinCap; ++s) {
        IODelay(15);
        if (allDone()) { done = true; break; }
    }
    uint32_t sleeps = 0u;
    bool wokeIdle = false;
    bool sweptNonWs = false;
    while (!done) {
        clock_get_uptime(&tNow);
        absolutetime_to_nanoseconds(tNow, &nsNow);
        if (nsNow >= deadlineNs) break;
        if ((sleeps % 20u) == 0u && gMali.maliReg.va &&
            (rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & 0xFEu) != 0u) {
            checkAndRecoverMmuFaults("ws-sync-poll");
            if (allDone()) { done = true; break; }
        }
        if (!sweptNonWs && nsNow > ns0 && (nsNow - ns0) >= 12000000ULL) {
            sweptNonWs = true;
            sweepStalledNonWsForWs(nsNow);
            if (allDone()) { done = true; break; }
        }
        const bool dispOffSync = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
        if (!dispOffSync && !wokeIdle && nsNow > ns0 && (nsNow - ns0) >= 3000000ULL &&
            __atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) == 0u) {
            wokeIdle = true;
            __atomic_store_n(&gMali.wsMedUntilNs, nsNow + 300000000ULL, __ATOMIC_RELAXED);
            applyCpuDvfs(1u);
            applyDramDvfs(1u);
            thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));
        }
        uint64_t remUs = (deadlineNs - nsNow) / 1000ULL;
        uint32_t stepUs = (++sleeps <= 160u) ? 50u : 200u;
        if (remUs < stepUs) stepUs = (remUs > 35u) ? static_cast<uint32_t>(remUs) : 35u;
        maliShortSleepUs(stepUs);
        if (allDone()) { done = true; break; }
    }

    if (!done) {
        if (checkAndRecoverMmuFaults("ws-sync") && allDone()) {
            done = true;
        }
    }

    if (done) {
        uint64_t prev = __atomic_load_n(&owner->fGroups[grpIdx].completed_seq, __ATOMIC_RELAXED);
        while (targetSeq > prev && !__atomic_compare_exchange_n(&owner->fGroups[grpIdx].completed_seq,
                                                                 &prev, targetSeq, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    }

    clock_get_uptime(&tNow);
    absolutetime_to_nanoseconds(tNow, &nsNow);
    uint32_t waitedUs = (nsNow > ns0) ? static_cast<uint32_t>((nsNow - ns0) / 1000ULL) : 1u;
    const bool dispOffEnd = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
    if (!dispOffEnd && waitedUs >= 4500u) {
        __atomic_store_n(&gMali.wsHeavyUntilNs, nsNow + 500000000ULL, __ATOMIC_RELAXED);
        if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) < 2u) {
            applyCpuDvfs(2u);
            applyDramDvfs(2u);
            thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));
        }
    }
    const uint64_t wsCyc1 = readGpuCycles();
    const uint32_t wsEffMhz = (wsCyc1 >= wsCyc0 && waitedUs > 0u) ? static_cast<uint32_t>((wsCyc1 - wsCyc0) / waitedUs) : 0u;

    owner->release();

    static uint32_t sSyncWaits = 0u;
    static uint32_t sSyncTimeouts = 0u;
    uint32_t n = ++sSyncWaits;
    if (!done) ++sSyncTimeouts;
    if (n <= 20u || (n % 500u) == 0u || (!done && (sSyncTimeouts <= 32u || (sSyncTimeouts % 32u) == 0u))) {
        if (!done && gMali.maliReg.va) {
            uint32_t mmuRaw = rd32(gMali.maliReg.va, MMU_INT_RAWSTAT);
            uint32_t as1Flt = rd32(gMali.maliReg.va, AS_REG(1u, AS_FAULTSTATUS));
            uint64_t as1Adr = static_cast<uint64_t>(rd32(gMali.maliReg.va, AS_REG(1u, AS_FAULTADDR_LO))) |
                              (static_cast<uint64_t>(rd32(gMali.maliReg.va, AS_REG(1u, AS_FAULTADDR_HI))) << 32);
            uint32_t shRdy  = rd32(gMali.maliReg.va, 0x0140u);
            IOLog("Tb375fcMali: ws-display-sync #%u waited=%uus done=0 seq=%llu timeouts=%u mmu=0x%x as1=0x%x@0x%llx shRdy=0x%x\n",
                  n, waitedUs, (unsigned long long)targetSeq, sSyncTimeouts, mmuRaw, as1Flt, (unsigned long long)as1Adr, shRdy);
            if (sSyncTimeouts == 1u || sSyncTimeouts == 5u) {
                for (uint32_t cs = 0u; cs < 4u; ++cs) {
                    FwCsgControl *cc0 = getCsgCtrl(cs);
                    FwCsgOutput  *co0 = cc0 ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(cc0->output_va)) : nullptr;
                    if (!co0) continue;
                    cacheFlushRange(co0, sizeof(*co0));
                    if (co0->ack == 0u && co0->status_endpoint_req == 0u) continue;
                    IOLog("Tb375fcMali:   [ws-to] CSG[%u] ack=0x%x st=0x%x ep=0x%x/0x%x\n",
                          cs, co0->ack, co0->status_state, co0->status_endpoint_current, co0->status_endpoint_req);
                    for (uint32_t qi = 0u; qi < 3u; ++qi) {
                        FwCsControl *qc = getCsCtrl(cs, qi);
                        FwCsOutput  *qo = qc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(qc->output_va)) : nullptr;
                        if (!qo) continue;
                        cacheFlushRange(qo, sizeof(*qo));
                        IOLog("Tb375fcMali:     q[%u] ack=0x%x cmd=0x%llx blk=%u wait=0x%x sync=0x%llx:%u sb=0x%x flt=0x%x ftl=0x%x\n",
                              qi, qo->ack, (unsigned long long)qo->status_cmd_ptr, qo->status_blocked_reason,
                              qo->status_wait, (unsigned long long)qo->status_wait_sync_ptr, qo->status_wait_sync_value,
                              qo->status_scoreboards, qo->fault, qo->fatal);
                    }
                }
            }
        } else {
            uint32_t gfNow = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU) : 0u;
            uint32_t sfNow = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK) : 0u;
            IOLog("Tb375fcMali: ws-display-sync #%u waited=%uus done=%u seq=%llu timeouts=%u | hw=%uMHz gf=%u/%u sh=0x%x\n",
                  n, waitedUs, (unsigned)done, (unsigned long long)targetSeq, sSyncTimeouts,
                  wsEffMhz, gfNow, sfNow, gMali.maliReg.va ? rd32(gMali.maliReg.va, 0x0140u) : 0u);
        }
    }
    return waitedUs;
}

extern "C" uint32_t tb375fc_mali_wait_ws_idle(uint32_t max_us);
extern "C" uint32_t tb375fc_mali_wait_ws_idle(uint32_t max_us) {
    return tb375fc_mali_wait_ws_seq(0ULL, max_us);
}

extern "C" void tb375fc_mali_note_ui_activity(void);
extern "C" void tb375fc_mali_note_ui_activity(void) {
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    __atomic_store_n(&gMali.lastTouchNs, ns, __ATOMIC_RELAXED);
    /* v20i: Do not fight SLEEP while display is still OFF (prevents 17x entering SLEEP thrash). */
    if (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) != 2u) {
        applyCpuDvfs(2u);
    }
    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) {
        applyDramDvfs(2u);
    }
    if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) < 2u) {
        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));
    }
}
extern "C" void tb375fc_mali_note_vdec_activity(void) {
    if (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u) return;
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    __atomic_store_n(&gMali.vdecActiveUntilNs, ns + 250000000ULL, __ATOMIC_RELAXED);
    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 0u) {
        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));
    }
}
extern "C" void tb375fc_mali_note_display_power(bool on);
extern "C" void tb375fc_mali_note_display_power(bool on) {
    if (on) {
        gpuebEnsureAwake("disp-pwr-on");
        tb375fc_mali_note_ui_activity();
    }
    thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));
}
extern "C" void tb375fc_mali_start_worker(void);
extern "C" void tb375fc_mali_start_worker(void) {
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(maliDriverWorker, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
        thread_deallocate(th);
    }
}

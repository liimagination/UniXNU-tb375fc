#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build M5 Mali-G615 GPU + AGXAccelerator (IOAcceleratorES) kernel archive for TB375FC iPadOS 27.0.1 (24A446).

Produces: m2d-root/gpu-m5/libTb375fcMali.m5.a
  - Embeds TB375FC Mali-G615 Valhall CSF v2.5 firmware (mali_csffw.bin, 290,816 B, sha256=4e410306...)
    directly into kernel .rodata (mali_csffw_embedded.h) so MCU boots at t=65s with zero VFS race.
  - Adapts Tb375fcMaliDriver.cpp (read-only from macos27-firstboot/ram-expansion/kernel/mali-bringup/):
      * Pins iPadOS render server ("backboardd") onto hardware Slot 0 (AS1 + CSG0, prio 2, 256 KiB ring,
        dedicated wsLock, 256 MiB WC budget), while SpringBoard / Preferences / PosterBoard / apps
        share Slots 1..6 via true CSG_STATE_SUSPEND / CSG_STATE_RESUME LRU multiplexing.
      * Unlocks MT6897 LPDDR5X DVFSRC 8528 Mbps + GPUEB OPP0 1400 MHz + CPUHW 2.0/2.8/3.0 GHz.
      * Publishes IOService "Tb375fcMali" (NativeSandboxGrantAll=true) AND late-registered
        "AGXAccelerator : public IOAcceleratorES" (MetalPluginName="NativeAdrenoMetal",
        MetalPluginClassName="NativeAdrenoMetalDevice", BuiltIn=true, IOAccelIndex=0,
        NativeSandboxGrantAll=true).
  - Late-registers BOTH Tb375fcMaliDriver.late.o and Tb375fcAgxAccel.pac.late.o inside
    OSMetaClass::preModLoad/postModLoad after OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily"),
    leaving __mod_init_func size 100% invariant and auditing ALL 168 AGXAccelerator vtable PAC slots
    against 24A446 com.apple.iokit.IOGPUFamily IOAcceleratorES!
"""
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess

HERE = Path(__file__).resolve().parent
BRINGUP = HERE.parent
WORKSPACE = BRINGUP.parents[1]
STAGE4_DIR = BRINGUP / "stage4-drivers"
MACOS_RAM = WORKSPACE / "local-artifacts/macos27-firstboot/ram-expansion"
KC_PATH = WORKSPACE / "UniXNU/out/ipsw/24A446/kernelcache.decompressed"
ACCEL_ABI_JSON = WORKSPACE / "UniXNU/scripts/data/ioaccelerator-base-abi-24A446.json"
MALI_SRC = MACOS_RAM / "kernel/mali-bringup/Tb375fcMaliDriver.cpp"
MALI_ABI_H = MACOS_RAM / "mali-panvk/Tb375fcMaliABI.h"
MALI_FW_BIN = MACOS_RAM / "desktop/mali_csffw.bin"
EXPECTED_FW_SHA256 = "4e41030636f730feef28e0dc00c98b9846beb5f98f0dc5836b616509f3d7d46c"

OUT_DIR = HERE / "gpu-m5/kdriver"
OUT_ARCHIVE = HERE / "gpu-m5/libTb375fcMali.m5.a"


def load_stage4():
    spec = importlib.util.spec_from_file_location("stage4_builder", STAGE4_DIR / "build-stage4-drivers.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def replace_once(text: str, old: str, new: str, label: str) -> str:
    c = text.count(old)
    assert c == 1, f"{label}: expected 1 match, got {c}"
    return text.replace(old, new, 1)


def generate_embedded_fw_header(dst: Path) -> str:
    fw = MALI_FW_BIN.read_bytes()
    h = hashlib.sha256(fw).hexdigest()
    assert h == EXPECTED_FW_SHA256, f"Unexpected mali_csffw.bin sha256={h}"
    assert len(fw) == 290816, f"Unexpected mali_csffw.bin size={len(fw)}"
    assert struct.unpack_from("<I", fw, 0)[0] == 0xC3F13A6E, "Bad mali_csffw.bin magic"
    lines = [
        "/* Generated from TB375FC stock mali_csffw.bin (290,816 B, Valhall CSF v2.5) */",
        "#pragma once",
        "#include <stdint.h>",
        f"static const uint32_t kTb375fcMaliCsfFwSize = {len(fw)}u;",
        "static const uint8_t kTb375fcMaliCsfFwData[] = {",
    ]
    for off in range(0, len(fw), 16):
        chunk = fw[off : off + 16]
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    dst.write_text("\n".join(lines) + "\n")
    return h


AGX_ACCEL_CPP = r"""// SPDX-License-Identifier: MIT
// Late-registered AGXAccelerator : public IOAcceleratorES for TB375FC iPadOS 27.0.1 (24A446).
// Subclasses 24A446 com.apple.iokit.IOGPUFamily IOAcceleratorES (136 B, 168 slots, 0 extra overrides).
// Publishes MetalPluginName="NativeAdrenoMetal" / MetalPluginClassName="NativeAdrenoMetalDevice" so
// iPadOS 27 Metal discovery loads /System/Library/Extensions/NativeAdrenoMetal.bundle in-process.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <string.h>

extern "C" {
void proc_selfname(char *buf, int size);
int proc_selfpid(void);
}

class IOAcceleratorES : public IOService {
    OSDeclareAbstractStructors(IOAcceleratorES)
};
static_assert(sizeof(IOService) == 136 && sizeof(IOAcceleratorES) == 136,
              "24A446 IOAcceleratorES extent must match IOService (136 bytes)");

class AGXAccelerator : public IOAcceleratorES {
    OSDeclareDefaultStructors(AGXAccelerator)
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const OSSymbol *key) const APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const OSString *key) const APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const char *key) const APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AGXAccelerator, IOAcceleratorES)

static volatile uint32_t gAgxPropReads = 0;

static void noteAgxPropRead(const char *key) {
    if (key && (!strcmp(key, "MetalPluginName") || !strcmp(key, "MetalPluginClassName") ||
                !strcmp(key, "IOGLBundleName") || !strcmp(key, "IOGLESBundleName") ||
                !strcmp(key, "IOGLESMetalBundleName") || !strcmp(key, "IOGLESDefaultUseMetal"))) {
        uint32_t n = __atomic_fetch_add(&gAgxPropReads, 1u, __ATOMIC_RELAXED);
        if (n < 48u) {
            char proc[20] = {};
            proc_selfname(proc, sizeof(proc));
            IOLog("AGXAccelerator: property '%s' read by %s[%d] (#%u)\n", key, proc, proc_selfpid(), n + 1u);
        }
    }
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties, IOUserClient **handler) {
    (void)owningTask; (void)securityID; (void)properties;
    if (handler) *handler = nullptr;
    static volatile uint32_t sForeign = 0;
    uint32_t n = __atomic_fetch_add(&sForeign, 1u, __ATOMIC_RELAXED);
    if (n < 16u) {
        char proc[20] = {};
        proc_selfname(proc, sizeof(proc));
        IOLog("AGXAccelerator: foreign newUserClient refused type=0x%x proc=%s[%d]\n",
              (unsigned)type, proc, proc_selfpid());
    }
    return kIOReturnUnsupported;
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const {
    noteAgxPropRead(key ? key->getCStringNoCopy() : nullptr);
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const {
    noteAgxPropRead(key ? key->getCStringNoCopy() : nullptr);
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const {
    noteAgxPropRead(key);
    return IORegistryEntry::copyProperty(key);
}

extern "C" IOService *tb375fc_agx_accelerator_allocate(void) {
    return new AGXAccelerator;
}
"""

PROBE_GLUE_CPP = r"""// SPDX-License-Identifier: MIT
// Non-late bootstrap glue for TB375FC M5 Mali-G615 + AGXAccelerator (IOAcceleratorES).
// Loads com.apple.iokit.IOGPUFamily and runs OSMetaClass::preModLoad/postModLoad for both
// late-registered Mali and AGXAccelerator classes before starting the GPU bring-up worker.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void tb375fc_mali_driver_mod_init(void) __asm("__GLOBAL__sub_I_Tb375fcMaliDriver.cpp");
void tb375fc_agx_accel_mod_init(void) __asm("__GLOBAL__sub_I_Tb375fcAgxAccel.cpp");
IOService *tb375fc_agx_accelerator_allocate(void);
void tb375fc_mali_start_worker(void);
}

static bool gMaliMetaRegistered = false;
static bool gAgxMetaRegistered = false;

extern "C" bool tb375fc_mali_register_metaclasses(void) {
    if (gMaliMetaRegistered) return true;
    OSReturn krGpu = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    IOLog("Tb375fcMali: OSKextLoadKextWithIdentifier(IOGPUFamily) = 0x%x\n", krGpu);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Tb375fcMali: preModLoad failed\n");
        return false;
    }
    tb375fc_mali_driver_mod_init();
    if (krGpu == kOSReturnSuccess) {
        tb375fc_agx_accel_mod_init();
        gAgxMetaRegistered = true;
    }
    OSReturn postKr = OSMetaClass::postModLoad(handle);
    IOLog("Tb375fcMali: postModLoad status=0x%x agx_meta=%d\n", postKr, gAgxMetaRegistered ? 1 : 0);
    gMaliMetaRegistered = (postKr == kOSReturnSuccess);
    return gMaliMetaRegistered;
}

extern "C" void tb375fc_mali_publish_agx_accelerator(void) {
    static bool published = false;
    if (published || !gAgxMetaRegistered) return;
    IOService *root = IOService::getPlatform();
    if (!root) return;
    IOService *accel = tb375fc_agx_accelerator_allocate();
    if (!accel) return;
    OSDictionary *props = OSDictionary::withCapacity(12);
    if (!props || !accel->init(props)) {
        OSSafeReleaseNULL(props);
        accel->release();
        return;
    }
    OSSafeReleaseNULL(props);
    accel->setName("AGXAccelerator");
    accel->setProperty("MetalPluginName", "NativeAdrenoMetal");
    accel->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    accel->setProperty("MetalStatisticsName", "MetalStatistics");
    accel->setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
    accel->setProperty("IOGLESMetalBundleName", "AppleMetalGLRenderer");
    accel->setProperty("IOGLESDefaultUseMetal", kOSBooleanTrue);
    accel->setProperty("BuiltIn", kOSBooleanTrue);
    accel->setProperty("IOAccelIndex", 0ULL, 32);
    accel->setProperty("NativeSandboxGrantAll", kOSBooleanTrue);

    bool attached = accel->attach(root);
    bool started = attached && accel->start(root);
    if (started) {
        accel->registerService();
        published = true;
        IOLog("AGXAccelerator: PUBLISHED (IOAcceleratorES -> MetalPluginName=NativeAdrenoMetal IOGLESBundleName=AppleMetalGLRenderer)\n");
    } else {
        IOLog("AGXAccelerator: attach=%d start=%d FAILED\n", attached ? 1 : 0, started ? 1 : 0);
        if (attached) accel->detach(root);
        accel->release();
    }
}

extern "C" void tb375fc_mali_probe(void) {
    static bool started = false;
    if (started) return;
    started = true;
    uint32_t stage = 0;
    if (!PE_parse_boot_argn("mali", &stage, sizeof(stage)) || stage < 4u) {
        IOLog("Tb375fcMali: skipped (mali=%u < 4)\n", stage);
        return;
    }
    if (!tb375fc_mali_register_metaclasses()) {
        IOLog("Tb375fcMali: metaclass registration failed, aborting probe\n");
        return;
    }
    tb375fc_mali_start_worker();
}
"""


def build_compile_cmd(s4, src: Path, obj: Path, extra_flags: list[str]) -> list[str]:
    crec = json.JSONDecoder().raw_decode((s4.OBJ_DIR / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text())[0]
    cmd = []
    skip_next = False
    for tok in crec["arguments"]:
        if skip_next:
            skip_next = False
            continue
        if tok in ("-MF", "-MJ"):
            skip_next = True
            continue
        if tok in ("-MD", "-MP"):
            continue
        if tok == crec["file"]:
            cmd.append(str(src))
        elif tok == crec["output"]:
            cmd.append(str(obj))
        else:
            cmd.append(tok)
    cmd.extend(["-Wno-unused-parameter", "-Wno-unused-function", "-Wno-deprecated-declarations", *extra_flags])
    return cmd


def main():
    s4 = load_stage4()
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    kc = s4.Image(KC_PATH.read_bytes())
    abi = json.loads(ACCEL_ABI_JSON.read_text())

    # 1. Embed mali_csffw.bin + copy Tb375fcMaliABI.h
    fw_sha = generate_embedded_fw_header(OUT_DIR / "mali_csffw_embedded.h")
    (OUT_DIR / "Tb375fcMaliABI.h").write_bytes(MALI_ABI_H.read_bytes())
    print(f"[1/4] Embedded mali_csffw.bin (290,816 B, sha256={fw_sha[:16]}...)", flush=True)

    # 2. Adapt Tb375fcMaliDriver.cpp for iPadOS 27 (backboardd Slot-0, embedded FW, AGXAccelerator publish)
    drv_txt = MALI_SRC.read_text()
    drv_txt = replace_once(
        drv_txt,
        '#include "../../mali-panvk/Tb375fcMaliABI.h"',
        '#include "Tb375fcMaliABI.h"\n#include "mali_csffw_embedded.h"\n'
        'extern "C" void tb375fc_mali_publish_agx_accelerator(void);',
        "Tb375fcMaliDriver includes",
    )
    old_fw_fn = """static uint8_t *loadMaliFwFromVfs(size_t *len_out) {
    vfs_context_t ctx = vfs_context_kernel();
    if (!ctx) return nullptr;
    vnode_t vp = nullptr;
    if (vnode_lookup("/private/var/ngpu/mali_csffw.bin", 0, &vp, ctx) != 0 || !vp) return nullptr;
    off_t sz = 0;
    if (vnode_size(vp, &sz, ctx) != 0 || sz <= 20 || sz > 2 * 1024 * 1024) {
        vnode_put(vp);
        return nullptr;
    }
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(static_cast<size_t>(sz)));
    if (!buf) { vnode_put(vp); return nullptr; }
    int resid = 0;
    int rc = vn_rdwr(UIO_READ, vp, reinterpret_cast<char *>(buf), static_cast<int>(sz), 0,
                     UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
    vnode_put(vp);
    if (rc != 0 || resid != 0) { IOFreeData(buf, static_cast<size_t>(sz)); return nullptr; }
    *len_out = static_cast<size_t>(sz);
    return buf;
}"""
    new_fw_fn = """static uint8_t *loadMaliFwFromVfs(size_t *len_out) {
    /* Load embedded TB375FC Valhall CSF v2.5 firmware directly from kernel .rodata (zero VFS race). */
    const size_t sz = static_cast<size_t>(kTb375fcMaliCsfFwSize);
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(sz));
    if (!buf) return nullptr;
    memcpy(buf, kTb375fcMaliCsfFwData, sz);
    *len_out = sz;
    IOLog("Tb375fcMali: loaded embedded mali_csffw.bin (%zu B, magic=0x%x)\\n",
          sz, *reinterpret_cast<const uint32_t *>(buf));
    return buf;
}"""
    drv_txt = replace_once(drv_txt, old_fw_fn, new_fw_fn, "Tb375fcMaliDriver embedded FW loader")

    drv_txt = replace_once(
        drv_txt,
        '    fIsWindowServer = (strcmp(fProcName, "WindowServer") == 0);',
        '    fIsWindowServer = (strcmp(fProcName, "backboardd") == 0 || strcmp(fProcName, "WindowServer") == 0);',
        "Tb375fcMaliDriver backboardd Slot-0 pin",
    )

    drv_txt = replace_once(
        drv_txt,
        'constexpr uint32_t GF_REG_FREQ_CUR_GPU = 0x0044u;',
        'constexpr uint32_t GF_REG_FREQ_CUR_GPU   = 0x0044u;\n'
        'constexpr uint32_t GF_REG_FREQ_CUR_STACK = 0x0048u;\n'
        'constexpr uint32_t GF_REG_VOLT_CUR_GPU   = 0x005Cu;\n'
        'constexpr uint32_t GF_REG_PWR_STATUS     = 0x0120u;',
        "Tb375fcMaliDriver GPUEB extra regs",
    )

    drv_txt = replace_once(
        drv_txt,
        'constexpr uint32_t GPU_CMD                = 0x0030u;\n'
        'constexpr uint32_t GPU_CMD_SOFT_RESET     = 0x0101u;\n'
        'constexpr uint32_t GPU_STATUS             = 0x0034u;\n'
        'constexpr uint32_t GPU_TIMESTAMP_LO       = 0x0090u;\n'
        'constexpr uint32_t GPU_TIMESTAMP_HI       = 0x0094u;',
        'constexpr uint32_t GPU_CMD                   = 0x0030u;\n'
        'constexpr uint32_t GPU_CMD_SOFT_RESET        = 0x0101u;\n'
        'constexpr uint32_t GPU_CMD_CYCLE_COUNT_START = 0x0005u;\n'
        'constexpr uint32_t GPU_STATUS                = 0x0034u;\n'
        'constexpr uint32_t GPU_CYCLE_COUNT_LO        = 0x0090u;\n'
        'constexpr uint32_t GPU_CYCLE_COUNT_HI        = 0x0094u;\n'
        'constexpr uint32_t GPU_TIMESTAMP_LO          = 0x0098u;\n'
        'constexpr uint32_t GPU_TIMESTAMP_HI          = 0x009Cu;',
        "Tb375fcMaliDriver cycle counter & timestamp regs",
    )

    drv_txt = replace_once(
        drv_txt,
        '    Tb375fcMaliDevInfo devInfo;\n'
        '};\n'
        '\n'
        'static MaliHwState gMali = {};',
        '    Tb375fcMaliDevInfo devInfo;\n'
        '    uint32_t gpuebIpiMagic;\n'
        '    uint32_t targetGpuKhz;\n'
        '    uint32_t bestGpuIdx;\n'
        '    uint32_t medGpuIdx;\n'
        '    uint32_t idleGpuIdx;\n'
        '    uint32_t bestStackIdx;\n'
        '    uint32_t medStackIdx;\n'
        '    uint32_t idleStackIdx;\n'
        '    bool     hasStackDomain;\n'
        '    MappedPage csramMap;\n'
        '    MappedPage pllMap;\n'
        '    MappedPage dvfsrcMap;\n'
        '    bool     dvfsrcReady;\n'
        '    uint32_t cpuFreqScaleFlag;\n'
        '    uint32_t cpuActVal[3];\n'
        '    uint32_t cpuMedVal[3];\n'
        '    uint32_t cpuIdleVal[3];\n'
        '    uint32_t cpuSleepVal[3];\n'
        '    uint32_t cpuActMhz[3];\n'
        '    uint32_t cpuMedMhz[3];\n'
        '    uint32_t cpuIdleMhz[3];\n'
        '    uint32_t cpuSleepMhz[3];\n'
        '    bool     cpuDvfsReady;\n'
        '    volatile uint32_t cpuTier;\n'
        '    volatile uint32_t gpuTier;\n'
        '    volatile uint32_t dramTier;\n'
        '    uint32_t dvfsUpCnt;\n'
        '    uint32_t dvfsDnCnt;\n'
        '    volatile uint64_t lastSubmitCyc;\n'
        '    volatile uint64_t lastSubmitNs;\n'
        '    volatile uint64_t lastTouchNs;\n'
        '};\n'
        '\n'
        'extern "C" volatile uint32_t gTb375fcDisplayOff __attribute__((weak));\n'
        'static MaliHwState gMali = {};\n'
        'static inline void applyDramDvfs(uint32_t tier) {\n'
        '    if (!gMali.dvfsrcReady || !gMali.dvfsrcMap.va) return;\n'
        '    if (tier > 3u) tier = 3u;\n'
        '    /* Run 33d: dual-DSI 144Hz OVL continuously scans out 2944x1840x4 even when PWM=0;\n'
        '     * zeroing DVFSRC SW_REQ/0x1E8/0x1F4 on screen-off hard-froze MT6897 on Run 33c!\n'
        '     * Keep BOTH IDLE (0) and SLEEP (3) at the silicon-proven safe 3094 Mbps floor. */\n'
        '    const uint32_t floorTier = (tier >= 1u && tier <= 2u) ? 2u : 0u;\n'
        '    if (__atomic_exchange_n(&gMali.dramTier, floorTier, __ATOMIC_ACQ_REL) == floorTier) return;\n'
        '    uint32_t swCur = rd32(gMali.dvfsrcMap.va, 0x018u) & ~0x0000F070u;\n'
        '    if (floorTier >= 1u) {\n'
        '        /* BURST / MED (screen ON): full 8528 Mbps LPDDR5X + VCORE OPP5 */\n'
        '        wr32(gMali.dvfsrcMap.va, 0x018u, swCur | (9u << 12) | (5u << 4));\n'
        '        wr32(gMali.dvfsrcMap.va, 0x1E8u, 0x3FFu);\n'
        '        wr32(gMali.dvfsrcMap.va, 0x1F4u, 0x3FFu);\n'
        '    } else {\n'
        '        /* IDLE / SLEEP safe floor: 3094 Mbps LPDDR5X + reduced VCORE for 144Hz OVL */\n'
        '        wr32(gMali.dvfsrcMap.va, 0x018u, swCur | (4u << 12) | (2u << 4));\n'
        '        wr32(gMali.dvfsrcMap.va, 0x1E8u, 0x80u);\n'
        '        wr32(gMali.dvfsrcMap.va, 0x1F4u, 0x80u);\n'
        '    }\n'
        '}\n'
        'static inline void applyCpuDvfs(uint32_t tier) {\n'
        '    if (!gMali.cpuDvfsReady || !gMali.csramMap.va) return;\n'
        '    if (tier > 3u) tier = 3u;\n'
        '    if (__atomic_exchange_n(&gMali.cpuTier, tier, __ATOMIC_ACQ_REL) == tier) return;\n'
        '    static const uint32_t domOff[3] = {0xc10u, 0xd30u, 0xe50u};\n'
        '    wr32(gMali.csramMap.va, 0xc00u + 0xf9cu, (tier == 2u) ? 1u : 0u);\n'
        '    for (int d = 0; d < 3; ++d) {\n'
        '        uint32_t v = (tier == 2u) ? gMali.cpuActVal[d]\n'
        '                   : ((tier == 1u) ? gMali.cpuMedVal[d]\n'
        '                   : ((tier == 3u) ? gMali.cpuSleepVal[d] : gMali.cpuIdleVal[d]));\n'
        '        wr32(gMali.csramMap.va + domOff[d], 0x88u, v);\n'
        '    }\n'
        '}\n'
        'static inline uint64_t readGpuReg64(uintptr_t mv, uint32_t loOff, uint32_t hiOff) {\n'
        '    uint32_t hi, lo;\n'
        '    do {\n'
        '        hi = rd32(mv, hiOff);\n'
        '        lo = rd32(mv, loOff);\n'
        '    } while (hi != rd32(mv, hiOff));\n'
        '    return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);\n'
        '}\n'
        'static inline uint64_t readGpuCycles(void) {\n'
        '    return gMali.maliReg.va ? readGpuReg64(gMali.maliReg.va, GPU_CYCLE_COUNT_LO, GPU_CYCLE_COUNT_HI) : 0ULL;\n'
        '}\n'
        'static uint32_t readMt6897DramcMbps(void) {\n'
        '    uint32_t vco = 0;\n'
        '    MappedPage phyAo = {}, phyNao = {};\n'
        '    if (mapMmio(0x10238000ULL, 0x2000u, &phyAo) && mapMmio(0x10236000ULL, 0x2000u, &phyNao)) {\n'
        '        uint32_t rE98   = rd32(phyAo.va, 0xE98u);\n'
        '        uint32_t shuLv  = (rE98 & 0xC000u) >> 14;\n'
        '        uint32_t pllId  = (rE98 & 0x02000000u) ? 1u : 0u;\n'
        '        uint32_t shuOff = 0x700u * (shuLv & 1u);\n'
        '        uint32_t sdmOff = (pllId ? 0x928u : 0x908u) + shuOff;\n'
        '        uint32_t divOff = (pllId ? 0x92Cu : 0x90Cu) + shuOff;\n'
        '        uint32_t ck4Off = 0x153Cu + shuOff;\n'
        '        uint32_t fbkOff = 0x910u + shuOff;\n'
        '        uint32_t dqsOff = 0xD94u + shuOff;\n'
        '        uint32_t caOff  = 0x148Cu + shuOff;\n'
        '        if (ck4Off < 0x2000u && caOff < 0x2000u && sdmOff < 0x2000u) {\n'
        '            uint32_t sdmpcw = (rd32(phyNao.va, sdmOff) & 0x7FFF8u) >> 3;\n'
        '            uint32_t posdiv = (rd32(phyNao.va, divOff) & 0x3800u) >> 11;\n'
        '            uint32_t ckdiv4 = (rd32(phyAo.va,  ck4Off) & 0x4u) >> 2;\n'
        '            uint32_t fbksel = (rd32(phyNao.va, fbkOff) & 0x40u) >> 6;\n'
        '            uint32_t dqsop  = (rd32(phyNao.va, dqsOff) & 0x4000000u) >> 26;\n'
        '            uint32_t caDiv4 = (rd32(phyAo.va,  caOff)  & 0x4u) >> 2;\n'
        '            vco = ((26u * (sdmpcw >> 7)) >> posdiv >> 1 >> ckdiv4) << fbksel;\n'
        '            if (dqsop == 1u) vco >>= (caDiv4 ? 2u : 1u);\n'
        '        }\n'
        '    }\n'
        '    if (phyAo.va)  unmapMmio(&phyAo);\n'
        '    if (phyNao.va) unmapMmio(&phyNao);\n'
        '    return vco;\n'
        '}',
        "Tb375fcMaliDriver hw clock state & helpers",
    )

    old_gpueb_commit = """                for (uint32_t tgt = 0u; tgt <= 1u; ++tgt) {
                    memset(&tx, 0, sizeof(tx));
                    memset(&rx, 0, sizeof(rx));
                    tx.magic = ipiMagic;
                    tx.cmd   = CMD_COMMIT;
                    tx.target = tgt;
                    tx.u.raw[0] = bestIdx;
                    int crc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);
                    IOSleep(2);
                    uint32_t newGpuFreq = rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU);
                    IOLog("Tb375fcMali: GPUEB CMD_COMMIT(tgt=%u idx=%u) rc=%d ret=%d -> cur_gpu_freq=%u kHz opp=%u\\n",
                          tgt, bestIdx, crc, rx.u.return_value, newGpuFreq, rd32(gMali.gpuebDram.va, 0x04u));
                    if (newGpuFreq >= 200000u) break;
                }"""
    new_gpueb_commit = """                gMali.gpuebIpiMagic = ipiMagic;
                gMali.targetGpuKhz  = bestFreq;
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
                            uint32_t d = (fk > 884000u) ? (fk - 884000u) : (884000u - fk);
                            if (d < medDiff) { medDiff = d; medIdx = idx; medFreq = fk; }
                        }
                    }
                    gMali.medGpuIdx = medIdx;
                    IOLog("Tb375fcMali: GPUEB 3-tier GPU OPPs: burst=%u(%ukHz) med=%u(%ukHz) idle=%u\\n",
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
                    IOLog("Tb375fcMali: GPUEB CMD_COMMIT(tgt=0 idx=%u idle=%u) rc=%d ret=%d -> cur_gpu_freq=%u kHz cur_stack=%u kHz opp=%u volt=%u\\n",
                          bestIdx, gMali.idleGpuIdx, crc, rx.u.return_value, newGpuFreq,
                          rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK),
                          rd32(gMali.gpuebDram.va, 0x04u),
                          rd32(gMali.gpuebDram.va, GF_REG_VOLT_CUR_GPU));
                }
                /* Probe TARGET_STACK (tgt=1) OPP table & commit if MT6897 exposes dual-domain STACK clocks */
                {
                    uint32_t bestStIdx = 0u, bestStDiff = 0xFFFFFFFFu, bestStFreq = 0u, lastValidStIdx = 0u;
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
                            uint32_t mdiff = (fk > 884000u) ? (fk - 884000u) : (884000u - fk);
                            if (mdiff < medStDiff) { medStDiff = mdiff; medStIdx = idx; }
                        }
                    }
                    if (bestStFreq >= 200000u) {
                        gMali.hasStackDomain = true;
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
                        IOLog("Tb375fcMali: GPUEB CMD_COMMIT(tgt=1 idx=%u med=%u idle=%u %u kHz) rc=%d ret=%d -> gpu=%u stack=%u\\n",
                              bestStIdx, medStIdx, lastValidStIdx, bestStFreq, scrc, rx.u.return_value,
                              rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU),
                              rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK));
                    }
                    IOLog("Tb375fcMali: GPUEB_DRAM[00..68]: 04=%u 08=%u 0c=%u 10=%u 1c=%u 40=%u 44=%u 48=%u 4c=%u 50=%u 5c=%u 60=%u 120=0x%x\\n",
                          rd32(gMali.gpuebDram.va, 0x04u), rd32(gMali.gpuebDram.va, 0x08u),
                          rd32(gMali.gpuebDram.va, 0x0Cu), rd32(gMali.gpuebDram.va, 0x10u),
                          rd32(gMali.gpuebDram.va, 0x1Cu), rd32(gMali.gpuebDram.va, 0x40u),
                          rd32(gMali.gpuebDram.va, 0x44u), rd32(gMali.gpuebDram.va, 0x48u),
                          rd32(gMali.gpuebDram.va, 0x4Cu), rd32(gMali.gpuebDram.va, 0x50u),
                          rd32(gMali.gpuebDram.va, 0x5Cu), rd32(gMali.gpuebDram.va, 0x60u),
                          rd32(gMali.gpuebDram.va, GF_REG_PWR_STATUS));
                }"""
    drv_txt = replace_once(drv_txt, old_gpueb_commit, new_gpueb_commit, "Tb375fcMaliDriver dual-domain GPUEB commit + DRAM dump")

    drv_txt = replace_once(
        drv_txt,
        '        uint32_t gpuMhzArg = 1400u; /* Stock Dimensity 8300 OPP0 (1400 MHz, +16% fill/shader vs 1206; safe with noafbc + MMU healer); override via gpumhz=1206 */',
        '        uint32_t gpuMhzArg = 1206u; /* Run 33g 120Hz smooth touch-burst GPU OPP (1206 MHz, +36% vs 884MHz -> fits 8.3ms budget; med=884MHz, idle=265MHz; override via gpumhz=...) */',
        "Tb375fcMaliDriver active DVFS GPU clock 1206 MHz",
    )

    # Run 33g freeze fix (Run 33f Boot 1 t=479.58s: CSG[2] RESUMED proc=SpringBoard deadlocked SpringBoard!):
    #  1. Pin SpringBoard to its hardware CSG slot (pinnedWs = true) just like backboardd (CSG[0]), so SpringBoard
    #     is NEVER evicted when foreground/background apps fill CSG[2..6].
    #  2. In evictHwSlotLocked, drain up to 100ms (was 20ms) and when allDone==true ALWAYS use clean CSG_STATE_TERMINATE
    #     instead of fragile cross-slot CSG_STATE_SUSPEND/RESUME!
    drv_txt = replace_once(
        drv_txt,
        '        const int drainMaxMs = permanent ? 200 : 20;',
        '        const int drainMaxMs = permanent ? 200 : 100;',
        "Tb375fcMaliDriver 100ms LRU eviction drain",
    )
    drv_txt = replace_once(
        drv_txt,
        '            if (!permanent && grpSuspFwVa != 0u) {',
        '            if (!permanent && !allDone && grpSuspFwVa != 0u) {',
        "Tb375fcMaliDriver clean CSG_STATE_TERMINATE for idle evicted groups",
    )
    drv_txt = replace_once(
        drv_txt,
        '    slot.pinnedWs      = (client->fIsWindowServer && chosen == 0);',
        '    slot.pinnedWs      = (client->fIsWindowServer && chosen == 0) || (strcmp(client->fProcName, "SpringBoard") == 0);',
        "Tb375fcMaliDriver pin SpringBoard CSG slot against LRU eviction",
    )

    old_cpuhw_block = """        if (mapMmio(0x0011b000ULL, 0x2000u, &csramMap)) {
            uint32_t freqScaleFlag = rd32(csramMap.va, 0xc00u + 0x4ccu); /* REG_FREQ_SCALING @ csram+0x4cc */
            uint32_t cciModeBefore = rd32(csramMap.va, 0xc00u + 0xf9cu); /* OFFS_CCI_TBL_MODE @ csram+0xf9c */
            uint32_t cpuBoostArg = 1u;
            PE_parse_boot_argn("cpuboost", &cpuBoostArg, sizeof(cpuBoostArg));
            static const uint32_t domOff[3] = {0xc10u, 0xd30u, 0xe50u};
            /* Full MT6897 Dimensity 8300 max OPPs (L=2200, M=3200, B=3350 MHz) when cpuboost=1 */
            const uint32_t targetMhz[3] = {
                cpuBoostArg ? 2200u : 2000u,
                cpuBoostArg ? 3200u : 2800u,
                cpuBoostArg ? 3350u : 3000u,
            };
            if (boostEn && cpuBoostArg) {
                /* Set CCI/DSU performance table mode = 1 (70% ratio instead of Normal 50%) */
                wr32(csramMap.va, 0xc00u + 0xf9cu, 1u);
            }
            IOLog("Tb375fcMali: CPUHW freqScale=0x%x cciMode=%u->%u\\n",
                  freqScaleFlag, cciModeBefore, rd32(csramMap.va, 0xc00u + 0xf9cu));
            for (int d = 0; d < 3; ++d) {
                uintptr_t base = csramMap.va + domOff[d];
                uint32_t en = rd32(base, 0x84u);
                uint32_t hwSt = rd32(base, 0x8cu);
                uint32_t l0 = rd32(base, 0x00u), l1 = rd32(base, 0x04u), l2 = rd32(base, 0x08u);
                if (boostEn) {
                    uint32_t bestIdx = 0xFFFFFFFFu, bestDiff = 0xFFFFFFFFu, bestVal = 0u, prev = 0xFFFFFFFFu;
                    for (uint32_t i = 0; i < 32u; ++i) {
                        uint32_t v = rd32(base, i * 4u);
                        if (v == 0u || v == prev) continue;
                        prev = v;
                        uint32_t vmhz = (v & 0xFFFu);
                        if (v >= 400000u && v <= 4000000u && (v % 1000u) == 0u) vmhz = v / 1000u;
                        if (vmhz >= 400u && vmhz <= 3600u) {
                            uint32_t diff = (vmhz > targetMhz[d]) ? (vmhz - targetMhz[d]) : (targetMhz[d] - vmhz);
                            if (diff < bestDiff) { bestDiff = diff; bestIdx = i; bestVal = vmhz; }
                        }
                    }
                    if (bestIdx != 0xFFFFFFFFu) {
                        if (!en) wr32(base, 0x84u, 1u);
                        uint32_t writeVal = freqScaleFlag ? (bestVal * 1000u) : bestIdx;
                        wr32(base, 0x88u, writeVal);
                        IOLog("Tb375fcMali: CPUHW dom%d -> set %s=%u (%u MHz) lut0..2=%u/%u/%u hwSt=0x%x\\n",
                              d, freqScaleFlag ? "kHz" : "idx", writeVal, bestVal,
                              l0 & 0xFFFu, l1 & 0xFFFu, l2 & 0xFFFu, hwSt);
                    }
                }
            }
            IOSleep(10);
            unmapMmio(&csramMap);
        }
        logPll("after");
        if (mcuCfgMap.va) unmapMmio(&mcuCfgMap);
        unmapMmio(&pllMap);"""
    new_cpuhw_block = """        if (mapMmio(0x0011b000ULL, 0x2000u, &csramMap)) {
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
            const uint32_t targetActMhz[3] = {
                (cpuBoostArg >= 2u) ? 1800u : 1600u,
                (cpuBoostArg >= 2u) ? 2400u : (cpuBoostArg ? 2000u : 1800u),
                (cpuBoostArg >= 2u) ? 2700u : (cpuBoostArg ? 2200u : 2000u),
            };
            const uint32_t targetMedMhz[3] = { 1400u, 1800u, 2000u };
            const uint32_t targetIdleMhz[3] = { 900u, 900u, 900u };
            /* Run 33f lock-screen crash fix: Run 33e live-proved SLEEP at 480/500/500 MHz (actual M=399/B=465 MHz,
             * MT6363 minimum VPROC OPP) triggers MT6363_REG_TOPSTATUS drop 0x1e->0x00 and silent silicon reset ~80s
             * into screen-off, whereas IDLE at 900/900/900 MHz ran 69+ min with 0 drops/resets. Keep SLEEP at safe 900MHz! */
            const uint32_t targetSleepMhz[3] = { 900u, 900u, 900u };
            if (boostEn && cpuBoostArg) {
                wr32(csramMap.va, 0xc00u + 0xf9cu, 1u);
            }
            IOLog("Tb375fcMali: CPUHW freqScale=0x%x cciMode=%u->%u\\n",
                  freqScaleFlag, cciModeBefore, rd32(csramMap.va, 0xc00u + 0xf9cu));
            gMali.cpuFreqScaleFlag = freqScaleFlag;
            uint32_t validDom = 0u;
            for (int d = 0; d < 3; ++d) {
                uintptr_t base = csramMap.va + domOff[d];
                uint32_t en = rd32(base, 0x84u);
                uint32_t hwSt = rd32(base, 0x8cu);
                uint32_t l0 = rd32(base, 0x00u), l1 = rd32(base, 0x04u), l2 = rd32(base, 0x08u);
                if (boostEn) {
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
                        uint32_t medW  = (medIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (medVal  * 1000u) : medIdx)  : actW;
                        uint32_t idleW = (idleIdx != 0xFFFFFFFFu) ? (freqScaleFlag ? (idleVal * 1000u) : idleIdx) : actW;
                        uint32_t slpW  = (slpIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (slpVal  * 1000u) : slpIdx)  : idleW;
                        gMali.cpuActVal[d]   = actW;
                        gMali.cpuMedVal[d]   = medW;
                        gMali.cpuIdleVal[d]  = idleW;
                        gMali.cpuSleepVal[d] = slpW;
                        gMali.cpuActMhz[d]   = bestVal;
                        gMali.cpuMedMhz[d]   = (medIdx  != 0xFFFFFFFFu) ? medVal  : bestVal;
                        gMali.cpuIdleMhz[d]  = (idleIdx != 0xFFFFFFFFu) ? idleVal : bestVal;
                        gMali.cpuSleepMhz[d] = (slpIdx  != 0xFFFFFFFFu) ? slpVal  : gMali.cpuIdleMhz[d];
                        validDom++;
                        wr32(base, 0x88u, actW);
                        IOLog("Tb375fcMali: CPUHW dom%d -> burst=%u(%uMHz) med=%u(%uMHz) idle=%u(%uMHz) sleep=%u(%uMHz) lut0..2=%u/%u/%u hwSt=0x%x\\n",
                              d, actW, gMali.cpuActMhz[d], medW, gMali.cpuMedMhz[d], idleW, gMali.cpuIdleMhz[d],
                              slpW, gMali.cpuSleepMhz[d], l0 & 0xFFFu, l1 & 0xFFFu, l2 & 0xFFFu, hwSt);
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
        gMali.pllMap = pllMap;"""
    drv_txt = replace_once(drv_txt, old_cpuhw_block, new_cpuhw_block, "Tb375fcMaliDriver CPUHW demand-driven DVFS OPP table")

    drv_txt = replace_once(
        drv_txt,
        '                if (!noDramBoost && (bctl1 & 1u) && dramAfterInit > 0u && dramAfterInit < 5500u) {\n'
        '                    mtkSmc4(0xC2000506ULL, 1ULL /* MTK_SIP_DVFSRC_START */, 0ULL, 0ULL, &startRc, nullptr);\n'
        '                    IOSleep(3);\n'
        '                }\n'
        '                uint32_t dramFinal = readDramcMbps();\n'
        '                uint32_t lvl1 = rd32(dvfsrcMap.va, 0x5F0u);\n'
        '                IOLog("Tb375fcMali: DVFSRC initRc=0x%llx type=%llu startRc=0x%llx bctl=0x%x->0x%x swReq=0x%x->0x%x lvl=0x%x->0x%x | DRAMC %u -> %u -> %u Mbps\\n",\n'
        '                      (unsigned long long)smcRc, (unsigned long long)dramType, (unsigned long long)startRc,\n'
        '                      bctl0, bctl1, sw0, rd32(dvfsrcMap.va, 0x018u), lvl0, lvl1,\n'
        '                      dramBefore, dramAfterInit, dramFinal);\n'
        '                unmapMmio(&dvfsrcMap);',
        '                if (!noDramBoost && (bctl1 & 1u)) {\n'
        '                    /* Release boot lock into live DVFSRC dynamic mode (SW_REQ=OPP9 keeps 8528 Mbps active,\n'
        '                     * while IDLE/SLEEP can dynamically lower LPDDR5X & VCORE for battery life!) */\n'
        '                    mtkSmc4(0xC2000506ULL, 1ULL /* MTK_SIP_DVFSRC_START */, 0ULL, 0ULL, &startRc, nullptr);\n'
        '                    IOSleep(3);\n'
        '                }\n'
        '                uint32_t dramFinal = readDramcMbps();\n'
        '                uint32_t lvl1 = rd32(dvfsrcMap.va, 0x5F0u);\n'
        '                IOLog("Tb375fcMali: DVFSRC initRc=0x%llx type=%llu startRc=0x%llx bctl=0x%x->0x%x swReq=0x%x->0x%x lvl=0x%x->0x%x | DRAMC %u -> %u -> %u Mbps\\n",\n'
        '                      (unsigned long long)smcRc, (unsigned long long)dramType, (unsigned long long)startRc,\n'
        '                      bctl0, bctl1, sw0, rd32(dvfsrcMap.va, 0x018u), lvl0, lvl1,\n'
        '                      dramBefore, dramAfterInit, dramFinal);\n'
        '                gMali.dvfsrcMap = dvfsrcMap;\n'
        '                gMali.dramTier = 2u;\n'
        '                gMali.dvfsrcReady = (!noDramBoost && (bctl1 & 1u));',
        "Tb375fcMaliDriver keep dvfsrcMap permanently mapped for dynamic IDLE/SLEEP scaling",
    )

    drv_txt = replace_once(
        drv_txt,
        '    wr32(mv, L2_PWRON_LO, 1u);\n'
        '    for (int i = 0; i < 200; ++i) {\n'
        '        if (rd32(mv, L2_READY_LO) & 1u) break;\n'
        '        IOSleep(1);\n'
        '    }',
        '    wr32(mv, L2_PWRON_LO, 1u);\n'
        '    for (int i = 0; i < 200; ++i) {\n'
        '        if (rd32(mv, L2_READY_LO) & 1u) break;\n'
        '        IOSleep(1);\n'
        '    }\n'
        '    wr32(mv, GPU_CMD, GPU_CMD_CYCLE_COUNT_START);',
        "Tb375fcMaliDriver start GPU cycle counter",
    )

    # Set shader core poweroff_timer = 0x00000100u (256 * 1024 / 26 MHz = ~10.08 ms)!
    # Previously 0x00100000u was 41.3 SECONDS — keeping all 5 shader cores powered ON continuously
    # between 60s status-bar ticks and cooking MT6897 into the 374 MHz A715 thermal wall!
    # At ~10 ms, cores stay warm across consecutive 8.3ms (120Hz) frames and power down to 0 W when static.
    drv_txt = replace_once(
        drv_txt,
        '            glbIn->poweroff_timer = 0x00100000u;',
        '            glbIn->poweroff_timer = 0x00000100u;',
        "Tb375fcMaliDriver 10ms shader core poweroff_timer",
    )

    drv_txt = replace_once(
        drv_txt,
        '                for (uint32_t q = 0; q < g.queue_count && q < MALI_MAX_QUEUES_PER_GROUP; ++q) {\n'
        '                    if ((qDirtyMask & (1u << q)) && g.ringIoInCpu[q]) {\n'
        '                        g.ringIoInCpu[q]->insert = g.ringInsert[q];\n'
        '                        cacheFlushRange(g.ringIoInCpu[q], 64);\n'
        '                    }\n'
        '                }\n'
        '                wr32(gMali.maliReg.va, CSF_DOORBELL(dbId), 1u);',
        '                for (uint32_t q = 0; q < g.queue_count && q < MALI_MAX_QUEUES_PER_GROUP; ++q) {\n'
        '                    if ((qDirtyMask & (1u << q)) && g.ringIoInCpu[q]) {\n'
        '                        g.ringIoInCpu[q]->insert = g.ringInsert[q];\n'
        '                        cacheFlushRange(g.ringIoInCpu[q], 64);\n'
        '                    }\n'
        '                }\n'
        '                uint64_t subT = 0, subNs = 0;\n'
        '                clock_get_uptime(&subT);\n'
        '                absolutetime_to_nanoseconds(subT, &subNs);\n'
        '                __atomic_store_n(&gMali.lastSubmitCyc, readGpuCycles(), __ATOMIC_RELAXED);\n'
        '                __atomic_store_n(&gMali.lastSubmitNs, subNs, __ATOMIC_RELAXED);\n'
        '                /* GPU submit without touch raises only to Tier 1 (MED) — never locks Tier 2 burst! */\n'
        '                if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 0u) applyCpuDvfs(1u);\n'
        '                if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) == 0u) applyDramDvfs(1u);\n'
        '                wr32(gMali.maliReg.va, CSF_DOORBELL(dbId), 1u);',
        "Tb375fcMaliDriver sample cycle count & boost CPU on submit",
    )

    drv_txt = replace_once(
        drv_txt,
        '                IOLog("Tb375fcMali: HW FENCE OK #%u proc=%s csg=%d seq=%llu gpuFlt=0x%x asFlt=0x%x\\n",\n'
        '                      sOkLogCount, fProcName, slotIdx, (unsigned long long)wantSeq, gpuFlt, asFlt);',
        '                uint64_t endT = 0, endNs = 0;\n'
        '                clock_get_uptime(&endT);\n'
        '                absolutetime_to_nanoseconds(endT, &endNs);\n'
        '                uint64_t endCyc = readGpuCycles();\n'
        '                uint64_t stCyc  = __atomic_load_n(&gMali.lastSubmitCyc, __ATOMIC_RELAXED);\n'
        '                uint64_t stNs   = __atomic_load_n(&gMali.lastSubmitNs, __ATOMIC_RELAXED);\n'
        '                uint64_t dtUs   = (endNs > stNs) ? ((endNs - stNs) / 1000ULL) : 1ULL;\n'
        '                uint64_t dCyc   = (endCyc >= stCyc) ? (endCyc - stCyc) : 0ULL;\n'
        '                uint32_t effMhz = dtUs ? static_cast<uint32_t>(dCyc / dtUs) : 0u;\n'
        '                uint32_t gfCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU) : 0u;\n'
        '                uint32_t sfCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK) : 0u;\n'
        '                IOLog("Tb375fcMali: HW FENCE OK #%u proc=%s csg=%d seq=%llu gpuFlt=0x%x asFlt=0x%x | cyc=%llu/%lluus(%uMHz) gf=%u/%u sh=0x%x\\n",\n'
        '                      sOkLogCount, fProcName, slotIdx, (unsigned long long)wantSeq, gpuFlt, asFlt,\n'
        '                      (unsigned long long)dCyc, (unsigned long long)dtUs, effMhz, gfCur, sfCur,\n'
        '                      rd32(gMali.maliReg.va, 0x0140u));',
        "Tb375fcMaliDriver log active silicon MHz on fence ok",
    )

    drv_txt = replace_once(
        drv_txt,
        '    uint64_t t0 = 0, tNow = 0, ns0 = 0, nsNow = 0;\n'
        '    clock_get_uptime(&t0);\n'
        '    absolutetime_to_nanoseconds(t0, &ns0);',
        '    uint64_t t0 = 0, tNow = 0, ns0 = 0, nsNow = 0;\n'
        '    const uint64_t wsCyc0 = readGpuCycles();\n'
        '    clock_get_uptime(&t0);\n'
        '    absolutetime_to_nanoseconds(t0, &ns0);',
        "Tb375fcMaliDriver sample cycles in ws_sync",
    )

    drv_txt = replace_once(
        drv_txt,
        '    uint32_t waitedUs = (nsNow > ns0) ? static_cast<uint32_t>((nsNow - ns0) / 1000ULL) : 1u;',
        '    uint32_t waitedUs = (nsNow > ns0) ? static_cast<uint32_t>((nsNow - ns0) / 1000ULL) : 1u;\n'
        '    const uint64_t wsCyc1 = readGpuCycles();\n'
        '    const uint32_t wsEffMhz = (wsCyc1 >= wsCyc0 && waitedUs > 0u) ? static_cast<uint32_t>((wsCyc1 - wsCyc0) / waitedUs) : 0u;',
        "Tb375fcMaliDriver compute active ws_sync MHz",
    )

    drv_txt = replace_once(
        drv_txt,
        '            IOLog("Tb375fcMali: ws-display-sync #%u waited=%uus done=0 seq=%llu timeouts=%u mmu=0x%x as1=0x%x@0x%llx shRdy=0x%x\\n",\n'
        '                  n, waitedUs, (unsigned long long)targetSeq, sSyncTimeouts, mmuRaw, as1Flt, (unsigned long long)as1Adr, shRdy);',
        '            IOLog("Tb375fcMali: ws-display-sync #%u waited=%uus done=0 seq=%llu timeouts=%u mmu=0x%x as1=0x%x@0x%llx shRdy=0x%x\\n",\n'
        '                  n, waitedUs, (unsigned long long)targetSeq, sSyncTimeouts, mmuRaw, as1Flt, (unsigned long long)as1Adr, shRdy);\n'
        '            if (sSyncTimeouts == 1u || sSyncTimeouts == 5u) {\n'
        '                for (uint32_t cs = 0u; cs < 4u; ++cs) {\n'
        '                    FwCsgControl *cc0 = getCsgCtrl(cs);\n'
        '                    FwCsgOutput  *co0 = cc0 ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(cc0->output_va)) : nullptr;\n'
        '                    if (!co0) continue;\n'
        '                    cacheFlushRange(co0, sizeof(*co0));\n'
        '                    if (co0->ack == 0u && co0->status_endpoint_req == 0u) continue;\n'
        '                    IOLog("Tb375fcMali:   [ws-to] CSG[%u] ack=0x%x st=0x%x ep=0x%x/0x%x\\n",\n'
        '                          cs, co0->ack, co0->status_state, co0->status_endpoint_current, co0->status_endpoint_req);\n'
        '                    for (uint32_t qi = 0u; qi < 3u; ++qi) {\n'
        '                        FwCsControl *qc = getCsCtrl(cs, qi);\n'
        '                        FwCsOutput  *qo = qc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(qc->output_va)) : nullptr;\n'
        '                        if (!qo) continue;\n'
        '                        cacheFlushRange(qo, sizeof(*qo));\n'
        '                        IOLog("Tb375fcMali:     q[%u] ack=0x%x cmd=0x%llx blk=%u wait=0x%x sync=0x%llx:%u sb=0x%x flt=0x%x ftl=0x%x\\n",\n'
        '                              qi, qo->ack, (unsigned long long)qo->status_cmd_ptr, qo->status_blocked_reason,\n'
        '                              qo->status_wait, (unsigned long long)qo->status_wait_sync_ptr, qo->status_wait_sync_value,\n'
        '                              qo->status_scoreboards, qo->fault, qo->fatal);\n'
        '                    }\n'
        '                }\n'
        '            }',
        "Tb375fcMaliDriver dump CSG[0..3] on ws-display-sync timeout",
    )

    drv_txt = replace_once(
        drv_txt,
        '            IOLog("Tb375fcMali: ws-display-sync #%u waited=%uus done=%u seq=%llu timeouts=%u\\n",\n'
        '                  n, waitedUs, (unsigned)done, (unsigned long long)targetSeq, sSyncTimeouts);',
        '            uint32_t gfNow = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU) : 0u;\n'
        '            uint32_t sfNow = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK) : 0u;\n'
        '            IOLog("Tb375fcMali: ws-display-sync #%u waited=%uus done=%u seq=%llu timeouts=%u | hw=%uMHz gf=%u/%u sh=0x%x\\n",\n'
        '                  n, waitedUs, (unsigned)done, (unsigned long long)targetSeq, sSyncTimeouts,\n'
        '                  wsEffMhz, gfNow, sfNow, gMali.maliReg.va ? rd32(gMali.maliReg.va, 0x0140u) : 0u);',
        "Tb375fcMaliDriver log silicon MHz on ws-display-sync",
    )

    drv_txt = replace_once(
        drv_txt,
        '            IOLog("Tb375fcMali: IOService published (NativeSandboxGrantAll=true)!\\n");\n'
        '        }\n'
        '    }',
        '            IOLog("Tb375fcMali: IOService published (NativeSandboxGrantAll=true)!\\n");\n'
        '            tb375fc_mali_publish_agx_accelerator();\n'
        '        }\n'
        '        /* Run 32 3-tier thermal-safe GPU + CPU DVFS governor (separates real touch vs background GPU):\n'
        '         *   Tier 2 (BURST): within 900ms of real touch/button -> GPU ~997MHz + CPU 1800/2400/2700MHz\n'
        '         *   Tier 1 (MED):   GPU submit within 250ms, no touch -> GPU ~700MHz + CPU 1400/1800/2000MHz\n'
        '         *   Tier 0 (IDLE):  quiet -> GPU 265MHz@0.60V + CPU 900/900/900MHz */\n'
        '        auto commitGpuOpp = [&](uint32_t tier) {\n'
        '            if (!gMali.gpuebGpr.va || !gMali.gpuebMbox.va || !gMali.gpuebIpiMagic) return;\n'
        '            uintptr_t mboxVa = gMali.gpuebGpr.va + MBOX0_BASE_OFF;\n'
        '            GfIpiMsg tx = {}, rx = {};\n'
        '            if (tier > 0u) {\n'
        '                tx.magic = gMali.gpuebIpiMagic;\n'
        '                tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;\n'
        '                tx.u.power_state = 1u;\n'
        '                (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n'
        '            }\n'
        '            uint32_t gIdx = (tier >= 2u) ? gMali.bestGpuIdx : ((tier == 1u) ? gMali.medGpuIdx : gMali.idleGpuIdx);\n'
        '            uint32_t sIdx = (tier >= 2u) ? gMali.bestStackIdx : ((tier == 1u) ? gMali.medStackIdx : gMali.idleStackIdx);\n'
        '            memset(&tx, 0, sizeof(tx)); memset(&rx, 0, sizeof(rx));\n'
        '            tx.magic = gMali.gpuebIpiMagic;\n'
        '            tx.cmd   = CMD_COMMIT;\n'
        '            tx.target = 0u;\n'
        '            tx.u.raw[0] = gIdx;\n'
        '            (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n'
        '            if (gMali.hasStackDomain) {\n'
        '                memset(&tx, 0, sizeof(tx)); memset(&rx, 0, sizeof(rx));\n'
        '                tx.magic = gMali.gpuebIpiMagic;\n'
        '                tx.cmd   = CMD_COMMIT;\n'
        '                tx.target = 1u;\n'
        '                tx.u.raw[0] = sIdx;\n'
        '                (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n'
        '            }\n'
        '            __atomic_store_n(&gMali.gpuTier, tier, __ATOMIC_RELEASE);\n'
        '        };\n'
        '        uint64_t prevCyc = readGpuCycles();\n'
        '        uint64_t prevLogNs = 0;\n'
        '        { uint64_t t0 = 0; clock_get_uptime(&t0); absolutetime_to_nanoseconds(t0, &prevLogNs); }\n'
        '        uint32_t tick = 0, logSeq = 0;\n'
        '        for (;;) {\n'
        '            const bool dispOff = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n'
        '            IOSleep(dispOff ? 50 : 10);\n'
        '            tick += dispOff ? 5u : 1u;\n'
        '            uint64_t nowT = 0, nowNs = 0;\n'
        '            clock_get_uptime(&nowT);\n'
        '            absolutetime_to_nanoseconds(nowT, &nowNs);\n'
        '            uint64_t subNs   = __atomic_load_n(&gMali.lastSubmitNs, __ATOMIC_RELAXED);\n'
        '            uint64_t touchNs = __atomic_load_n(&gMali.lastTouchNs, __ATOMIC_RELAXED);\n'
        '            uint32_t wantTier = 0u;\n'
        '            uint32_t wantGpuTier = 0u;\n'
        '            if (dispOff) {\n'
        '                wantTier = 3u;     /* SLEEP: safe 900MHz CPU (avoids MT6363 min-VPROC reset) + dram=3094 + GPU 265MHz@0.60V */\n'
        '                wantGpuTier = 0u;\n'
        '            } else if (tick <= 1500u || (touchNs > 0ULL && nowNs <= touchNs + 1200000000ULL)) {\n'
        '                wantTier = 2u;\n'
        '                wantGpuTier = 2u;\n'
        '            } else if (subNs > 0ULL && nowNs <= subNs + 500000000ULL) {\n'
        '                wantTier = 1u;\n'
        '                wantGpuTier = 1u;\n'
        '            }\n'
        '            uint32_t gpuCur = __atomic_load_n(&gMali.gpuTier, __ATOMIC_ACQUIRE);\n'
        '            uint32_t cpuCur = __atomic_load_n(&gMali.cpuTier, __ATOMIC_ACQUIRE);\n'
        '            uint32_t drCur  = __atomic_load_n(&gMali.dramTier, __ATOMIC_ACQUIRE);\n'
        '            uint32_t wantDramFloor = (wantTier >= 1u && wantTier <= 2u) ? 2u : 0u;\n'
        '            if (cpuCur != wantTier) {\n'
        '                if (wantTier == 3u) {\n'
        '                    IOLog("Tb375fcMali: entering SLEEP (cpu=%u/%u/%uMHz safe-900 dram=3094 gpu=265MHz)\\n",\n'
        '                          gMali.cpuSleepMhz[0], gMali.cpuSleepMhz[1], gMali.cpuSleepMhz[2]);\n'
        '                }\n'
        '                applyCpuDvfs(wantTier);\n'
        '            }\n'
        '            if (drCur  != wantDramFloor) applyDramDvfs(wantTier);\n'
        '            if (gpuCur != wantGpuTier) {\n'
        '                commitGpuOpp(wantGpuTier);\n'
        '                if (wantGpuTier > gpuCur) gMali.dvfsUpCnt++; else gMali.dvfsDnCnt++;\n'
        '            } else if (wantGpuTier > 0u && (tick % 200u) == 0u && gMali.gpuebDram.va) {\n'
        '                uint32_t gfChk = rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU);\n'
        '                if (gfChk > 0u && gfChk < 350000u && gMali.targetGpuKhz >= 500000u) {\n'
        '                    commitGpuOpp(wantGpuTier);\n'
        '                    IOSleep(2);\n'
        '                    uint32_t gfNew = rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU);\n'
        '                    IOLog("Tb375fcMali: [mali-wdog] ACTIVE FLOOR DROP RECOVERED gf %u->%u\\n", gfChk, gfNew);\n'
        '                }\n'
        '            }\n'
        '            const bool dueLog = ((tick <= 12000u && (tick % 500u) < (dispOff ? 5u : 1u)) || ((tick % 1000u) < (dispOff ? 5u : 1u)));\n'
        '            if (dueLog) {\n'
        '                ++logSeq;\n'
        '                uint64_t curCyc = readGpuCycles();\n'
        '                uint64_t dCyc = (curCyc >= prevCyc) ? (curCyc - prevCyc) : 0ULL;\n'
        '                uint64_t dtUs = (nowNs > prevLogNs) ? ((nowNs - prevLogNs) / 1000ULL) : 1ULL;\n'
        '                prevCyc = curCyc;\n'
        '                prevLogNs = nowNs;\n'
        '                uint32_t gf = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU) : 0u;\n'
        '                uint32_t sf = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK) : 0u;\n'
        '                uint32_t gv = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_VOLT_CUR_GPU) : 0u;\n'
        '                uint32_t dramMbps = readMt6897DramcMbps();\n'
        '                uint32_t cmhz[4] = {};\n'
        '                if (gMali.pllMap.va) {\n'
        '                    static const uint32_t offs[4] = {0x00cu, 0x40cu, 0x80cu, 0xc0cu};\n'
        '                    for (int ci = 0; ci < 4; ++ci) {\n'
        '                        uint32_t r = rd32(gMali.pllMap.va, offs[ci]);\n'
        '                        cmhz[ci] = static_cast<uint32_t>((52ULL * (r & 0x3fffffu)) >> (14u + ((r >> 24) & 0x7u)));\n'
        '                    }\n'
        '                }\n'
        '                uint32_t creq[3] = {};\n'
        '                if (gMali.csramMap.va) {\n'
        '                    static const uint32_t domOff[3] = {0xc10u, 0xd30u, 0xe50u};\n'
        '                    for (int d = 0; d < 3; ++d) creq[d] = rd32(gMali.csramMap.va + domOff[d], 0x88u);\n'
        '                }\n'
        '                uint32_t avgMhz = dtUs ? static_cast<uint32_t>(dCyc / dtUs) : 0u;\n'
        '                const char *tstr = (wantTier == 3u) ? "SLEEP" : ((wantTier >= 2u) ? "BURST" : ((wantTier == 1u) ? "MED" : "IDLE"));\n'
        '                IOLog("Tb375fcMali: [mali-hw #%u %s] gf=%u sf=%u gv=%u avgMHz=%u sh=0x%x | dram=%u cpu=%u/%u/%u/%u req=%u/%u/%u dvfs=%u/%u\\n",\n'
        '                      logSeq, tstr, gf, sf, gv, avgMhz,\n'
        '                      gMali.maliReg.va ? rd32(gMali.maliReg.va, 0x0140u) : 0u,\n'
        '                      dramMbps, cmhz[0], cmhz[1], cmhz[2], cmhz[3],\n'
        '                      creq[0]/1000u, creq[1]/1000u, creq[2]/1000u,\n'
        '                      gMali.dvfsUpCnt, gMali.dvfsDnCnt);\n'
        '            }\n'
        '        }\n'
        '    }',
        "Tb375fcMaliDriver publish AGXAccelerator + demand-driven GPU/CPU DVFS governor",
    )

    old_probe = """extern "C" void tb375fc_mali_probe(void);
extern "C" void tb375fc_mali_probe(void) {
    static bool started = false;
    if (started) return;
    started = true;
    uint32_t stage = 0;
    if (!PE_parse_boot_argn("mali", &stage, sizeof(stage)) || stage < 4u) return;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(maliDriverWorker, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
        thread_deallocate(th);
    }
}"""
    new_probe = """extern "C" void tb375fc_mali_note_ui_activity(void);
extern "C" void tb375fc_mali_note_ui_activity(void) {
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    __atomic_store_n(&gMali.lastTouchNs, ns, __ATOMIC_RELAXED);
    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) != 2u) {
        applyCpuDvfs(2u);
    }
    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) {
        applyDramDvfs(2u);
    }
}
extern "C" void tb375fc_mali_note_display_power(bool on);
extern "C" void tb375fc_mali_note_display_power(bool on) {
    if (on) {
        tb375fc_mali_note_ui_activity();
    }
    /* Run 33d: on screen-off, let maliDriverWorker transition CPU/GPU/DRAM asynchronously
     * within <=10ms via gTb375fcDisplayOff (avoiding synchronous MMIO inside Backlight lock path). */
}
extern "C" void tb375fc_mali_start_worker(void);
extern "C" void tb375fc_mali_start_worker(void) {
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(maliDriverWorker, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
        thread_deallocate(th);
    }
}"""
    drv_txt = replace_once(drv_txt, old_probe, new_probe, "Tb375fcMaliDriver worker export")

    # Run 33e: raise WriteCombine budget (768->1536 MiB WS, 256->384 MiB non-WS, 1536->2304 MiB global;
    # kmem_data_shared_range is 3,693 MiB on TB375FC!) AND add kIOMemoryKernelUserShared fallback for
    # MALI_BO_NO_MMAP so backboardd never hits per-task user_wire_limit (Run 33d t=1211s OOM crash)!
    drv_txt = replace_once(
        drv_txt,
        '        uint64_t maxSingleShared = 32ULL * 1024ULL * 1024ULL;\n'
        '        if ((in->flags & MALI_BO_NO_MMAP) == 0 && sz <= maxSingleShared) {\n'
        '            IOLockLock(fLock);\n'
        '            bool clientOk = fIsWindowServer\n'
        '                ? (fSharedBytes + sz <= 256ULL * 1024ULL * 1024ULL)\n'
        '                : (fSharedBytes + sz <= 128ULL * 1024ULL * 1024ULL);\n'
        '            IOLockUnlock(fLock);\n'
        '            if (clientOk) {\n'
        '                IOLockLock(gMali.lock);\n'
        '                if (gMali.sharedKmemBytes + sz <= 1024ULL * 1024ULL * 1024ULL) {',
        '        uint64_t maxSingleShared = 64ULL * 1024ULL * 1024ULL;\n'
        '        if ((in->flags & MALI_BO_NO_MMAP) == 0 && sz <= maxSingleShared) {\n'
        '            IOLockLock(fLock);\n'
        '            bool clientOk = fIsWindowServer\n'
        '                ? (fSharedBytes + sz <= 1536ULL * 1024ULL * 1024ULL)\n'
        '                : (fSharedBytes + sz <= 384ULL * 1024ULL * 1024ULL);\n'
        '            IOLockUnlock(fLock);\n'
        '            if (clientOk) {\n'
        '                IOLockLock(gMali.lock);\n'
        '                if (gMali.sharedKmemBytes + sz <= 2304ULL * 1024ULL * 1024ULL) {',
        "Tb375fcMaliDriver raise WC budget 1536MiB WS / 384MiB non-WS / 64MiB single / 2304MiB global",
    )
    drv_txt = replace_once(
        drv_txt,
        '        if (!usedShared) {\n'
        '            if ((in->flags & MALI_BO_NO_MMAP) == 0) {\n'
        '                /* Force userspace to allocate clean Normal-WB anon mmap + BO_IMPORT_HOST */\n'
        '                return kIOReturnNoMemory;\n'
        '            }\n'
        '            desc = IOBufferMemoryDescriptor::inTaskWithOptions(\n'
        '                fTask, kIODirectionInOut | kIOMemoryPageable, sz, 4096);\n'
        '            if (!desc || desc->prepare() != kIOReturnSuccess) {\n'
        '                if (desc) desc->release();\n'
        '                return kIOReturnNoMemory;\n'
        '            }',
        '        if (!usedShared) {\n'
        '            if ((in->flags & MALI_BO_NO_MMAP) == 0) {\n'
        '                static uint32_t sWcFallLog = 0;\n'
        '                if (sWcFallLog++ < 8u) {\n'
        '                    IOLog("Tb375fcMali: BO_CREATE WC fallback proc=%s sz=%llu fSh=%lluMB gSh=%lluMB\\n",\n'
        '                          fProcName, (unsigned long long)sz,\n'
        '                          (unsigned long long)(fSharedBytes >> 20),\n'
        '                          (unsigned long long)(gMali.sharedKmemBytes >> 20));\n'
        '                }\n'
        '                /* Force userspace to allocate clean Normal-WB anon mmap + BO_IMPORT_HOST */\n'
        '                return kIOReturnNoMemory;\n'
        '            }\n'
        '            desc = IOBufferMemoryDescriptor::inTaskWithOptions(\n'
        '                fTask, kIODirectionInOut | kIOMemoryPageable, sz, 4096);\n'
        '            if (!desc || desc->prepare() != kIOReturnSuccess) {\n'
        '                if (desc) { desc->release(); desc = nullptr; }\n'
        '                /* Run 33e: fTask hit user_wire_limit -> fall back to kmem_data_shared_range! */\n'
        '                bool fbOk = false;\n'
        '                if (sz <= 64ULL * 1024ULL * 1024ULL) {\n'
        '                    IOLockLock(gMali.lock);\n'
        '                    if (gMali.sharedKmemBytes + sz <= 2560ULL * 1024ULL * 1024ULL) {\n'
        '                        gMali.sharedKmemBytes += sz;\n'
        '                        fbOk = true;\n'
        '                    }\n'
        '                    IOLockUnlock(gMali.lock);\n'
        '                }\n'
        '                if (fbOk) {\n'
        '                    desc = IOBufferMemoryDescriptor::withOptions(\n'
        '                        kIOMemoryKernelUserShared | kIODirectionInOut | kIOMapWriteCombineCache, sz, 4096);\n'
        '                    if (desc && desc->prepare() == kIOReturnSuccess) {\n'
        '                        memset(desc->getBytesNoCopy(), 0, sz);\n'
        '                        cacheFlushRange(desc->getBytesNoCopy(), sz);\n'
        '                        usedShared = true;\n'
        '                    } else {\n'
        '                        if (desc) { desc->release(); desc = nullptr; }\n'
        '                        IOLockLock(gMali.lock);\n'
        '                        if (gMali.sharedKmemBytes >= sz) gMali.sharedKmemBytes -= sz;\n'
        '                        IOLockUnlock(gMali.lock);\n'
        '                    }\n'
        '                }\n'
        '                if (!usedShared) {\n'
        '                    static uint32_t sNoMmapFailLog = 0;\n'
        '                    if (sNoMmapFailLog++ < 12u) {\n'
        '                        IOLog("Tb375fcMali: BO_CREATE NO_MMAP FAIL proc=%s sz=%llu fSh=%lluMB gSh=%lluMB\\n",\n'
        '                              fProcName, (unsigned long long)sz,\n'
        '                              (unsigned long long)(fSharedBytes >> 20),\n'
        '                              (unsigned long long)(gMali.sharedKmemBytes >> 20));\n'
        '                    }\n'
        '                    return kIOReturnNoMemory;\n'
        '                }\n'
        '            }',
        "Tb375fcMaliDriver NO_MMAP kmem_data_shared fallback + OOM diagnostics",
    )
    drv_txt = replace_once(
        drv_txt,
        '            /* Zero & clean NO_MMAP BOs to DRAM so GPU never reads stale uninitialized lines */\n'
        '            if (sz <= 64ULL * 1024ULL * 1024ULL) {',
        '            /* Zero & clean NO_MMAP BOs to DRAM so GPU never reads stale uninitialized lines */\n'
        '            if (!usedShared && sz <= 64ULL * 1024ULL * 1024ULL) {',
        "Tb375fcMaliDriver skip duplicate NO_MMAP zero when usedShared fallback succeeded",
    )
    drv_txt = replace_once(
        drv_txt,
        '        IOMemoryDescriptor *desc = IOMemoryDescriptor::withAddressRange(\n'
        '            static_cast<mach_vm_address_t>(in->host_ptr), static_cast<mach_vm_size_t>(sz),\n'
        '            kIODirectionInOut, fTask);\n'
        '        if (!desc || desc->prepare() != kIOReturnSuccess) {\n'
        '            if (desc) desc->release();\n'
        '            desc = IOMemoryDescriptor::withAddressRange(\n'
        '                static_cast<mach_vm_address_t>(in->host_ptr), static_cast<mach_vm_size_t>(sz),\n'
        '                kIODirectionOut, fTask);\n'
        '            if (!desc || desc->prepare() != kIOReturnSuccess) {\n'
        '                if (desc) desc->release();\n'
        '                return kIOReturnNoMemory;\n'
        '            }\n'
        '            static uint32_t sRoLog = 0;\n'
        '            if (sRoLog++ < 8u) {\n'
        '                IOLog("Tb375fcMali: host import (%s) 0x%llx+%llu wired read-only\\n",\n'
        '                      fProcName, (unsigned long long)in->host_ptr, (unsigned long long)sz);\n'
        '            }\n'
        '        }\n'
        '        IOLockLock(fLock);\n'
        '        uint32_t handle = 0;\n'
        '        for (uint32_t i = 1; i < kMaxClientBos; ++i) {\n'
        '            if (!fBos[i].in_use) {\n'
        '                fBos[i].in_use = true;\n'
        '                fBos[i].desc = desc;\n'
        '                fBos[i].size = sz;\n'
        '                handle = i;\n'
        '                break;\n'
        '            }\n'
        '        }\n'
        '        IOLockUnlock(fLock);\n'
        '        if (!handle) { desc->complete(); desc->release(); return kIOReturnNoResources; }\n'
        '        auto *out = static_cast<Tb375fcMaliBoCreateOut *>(args->structureOutput);\n'
        '        out->bo_handle = handle;\n'
        '        out->pad = 0;',
        '        bool isReadOnly = false;\n'
        '        IOMemoryDescriptor *desc = IOMemoryDescriptor::withAddressRange(\n'
        '            static_cast<mach_vm_address_t>(in->host_ptr), static_cast<mach_vm_size_t>(sz),\n'
        '            kIODirectionInOut, fTask);\n'
        '        if (!desc || desc->prepare() != kIOReturnSuccess) {\n'
        '            if (desc) desc->release();\n'
        '            desc = IOMemoryDescriptor::withAddressRange(\n'
        '                static_cast<mach_vm_address_t>(in->host_ptr), static_cast<mach_vm_size_t>(sz),\n'
        '                kIODirectionOut, fTask);\n'
        '            if (!desc || desc->prepare() != kIOReturnSuccess) {\n'
        '                if (desc) desc->release();\n'
        '                static uint32_t sImpFailLog = 0;\n'
        '                if (sImpFailLog++ < 12u) {\n'
        '                    IOLog("Tb375fcMali: BO_IMPORT_HOST FAIL proc=%s ptr=0x%llx sz=%llu fSh=%lluMB gSh=%lluMB\\n",\n'
        '                          fProcName, (unsigned long long)in->host_ptr, (unsigned long long)sz,\n'
        '                          (unsigned long long)(fSharedBytes >> 20),\n'
        '                          (unsigned long long)(gMali.sharedKmemBytes >> 20));\n'
        '                }\n'
        '                return kIOReturnNoMemory;\n'
        '            }\n'
        '            isReadOnly = true;\n'
        '            static uint32_t sRoLog = 0;\n'
        '            if (sRoLog++ < 8u) {\n'
        '                IOLog("Tb375fcMali: host import (%s) 0x%llx+%llu wired read-only\\n",\n'
        '                      fProcName, (unsigned long long)in->host_ptr, (unsigned long long)sz);\n'
        '            }\n'
        '        }\n'
        '        IOLockLock(fLock);\n'
        '        uint32_t handle = 0;\n'
        '        for (uint32_t i = 1; i < kMaxClientBos; ++i) {\n'
        '            if (!fBos[i].in_use) {\n'
        '                fBos[i].in_use = true;\n'
        '                fBos[i].desc = desc;\n'
        '                fBos[i].size = sz;\n'
        '                handle = i;\n'
        '                break;\n'
        '            }\n'
        '        }\n'
        '        IOLockUnlock(fLock);\n'
        '        if (!handle) { desc->complete(); desc->release(); return kIOReturnNoResources; }\n'
        '        auto *out = static_cast<Tb375fcMaliBoCreateOut *>(args->structureOutput);\n'
        '        out->bo_handle = handle;\n'
        '        out->pad = isReadOnly ? 1u : 0u;',
        "Tb375fcMaliDriver tag read-only host imports (out->pad=1)",
    )

    drv_src = OUT_DIR / "Tb375fcMaliDriver.cpp"
    drv_src.write_text(drv_txt)
    drv_obj = OUT_DIR / "Tb375fcMaliDriver.o"
    deferred_h = OUT_DIR / "stage4_deferred_metaclass.h"
    deferred_h.write_text(
        '#pragma once\n'
        '#include <libkern/c++/OSMetaClass.h>\n'
        '#include <libkern/c++/OSSymbol.h>\n'
        'static inline const OSMetaClass *stage4_lookup_metaclass(const char *name) {\n'
        '    const OSSymbol *sym = OSSymbol::withCStringNoCopy(name);\n'
        '    const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;\n'
        '    if (sym) sym->release();\n'
        '    return mc;\n'
        '}\n'
        '#undef OSDefineMetaClassWithInit\n'
        '#define OSDefineMetaClassWithInit(className, superclassName, init) \\\n'
        '    className::MetaClass className::gMetaClass; \\\n'
        '    const OSMetaClass * const className::metaClass = &className::gMetaClass; \\\n'
        '    const OSMetaClass * const className::superClass = nullptr; \\\n'
        '    className::className(const OSMetaClass *meta) : superclassName(meta) { } \\\n'
        '    className::~className() { } \\\n'
        '    const OSMetaClass * className::getMetaClass() const { return &gMetaClass; }\n'
        '#undef OSMetaClassConstructorInit\n'
        '#define OSMetaClassConstructorInit(className, superclassName, init) \\\n'
        '    className::MetaClass::MetaClass() \\\n'
        '    : OSMetaClass(#className, stage4_lookup_metaclass(#superclassName), sizeof(className)) \\\n'
        '    { init; }\n'
        '#undef OSMetaClassConstructorInitWithZone\n'
        '#define OSMetaClassConstructorInitWithZone(className, superclassName, init, zflags) \\\n'
        '    declareZone(className) \\\n'
        '    className::MetaClass::MetaClass() \\\n'
        '    : OSMetaClass(#className, stage4_lookup_metaclass(#superclassName), sizeof(className), &(className##_zone), nullptr, zflags) \\\n'
        '    { init; }\n'
    )
    cmd = build_compile_cmd(s4, drv_src, drv_obj, ["-I", str(OUT_DIR), "-include", str(deferred_h)])
    res = subprocess.run(cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for Tb375fcMaliDriver.cpp:\n{res.stderr}\n{res.stdout}")
    drv_late, _ = s4.make_late_object(drv_obj, "Tb375fcMaliDriver.cpp")
    print(f"[2/4] Compiled late {drv_late.name} ({drv_late.stat().st_size:,} B)", flush=True)

    # 3. Compile AGXAccelerator : public IOAcceleratorES & audit ALL 168 vtable PAC slots against 24A446
    agx_src = OUT_DIR / "Tb375fcAgxAccel.cpp"
    agx_src.write_text(AGX_ACCEL_CPP)
    agx_obj = OUT_DIR / "Tb375fcAgxAccel.o"
    cmd_agx = build_compile_cmd(s4, agx_src, agx_obj, ["-I", str(OUT_DIR), "-include", str(deferred_h)])
    res = subprocess.run(cmd_agx, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for Tb375fcAgxAccel.cpp:\n{res.stderr}\n{res.stdout}")

    fixups = kc.fixups()
    k_lo, k_hi = s4.kext_text_bounds(kc, "com.apple.iokit.IOGPUFamily")
    vt_va = 0xFFFFFE000832F2E8
    target_slots = [fixups[vt_va + 16 + i * 8] for i in range(168)]

    agx_bytes = bytearray(agx_obj.read_bytes())
    compiled, _, _, _, _ = s4.parse_object_vtable(bytes(agx_bytes), "__ZTV14AGXAccelerator")
    assert len(compiled) == 168, f"Expected 168 AGXAccelerator vtable slots, got {len(compiled)}"

    # Locate __ZTV14AGXAccelerator file offset to enforce exact 24A446 PAC tags across all 168 slots
    off = 32
    commands = []
    for _ in range(struct.unpack_from("<I", agx_bytes, 16)[0]):
        k, sz = struct.unpack_from("<II", agx_bytes, off)
        commands.append((k, off, sz))
        off += sz
    (symtab,) = [o for k, o, _ in commands if k == 2]
    symoff, symcount, strings, _ = struct.unpack_from("<4I", agx_bytes, symtab + 8)
    z_vt_va = None
    for i in range(symcount):
        strx, _, _, _, va = struct.unpack_from("<IBBHQ", agx_bytes, symoff + 16 * i)
        at = strings + strx
        if agx_bytes[at : agx_bytes.index(b"\0", at)].decode() == "__ZTV14AGXAccelerator":
            z_vt_va = va
            break
    sec_va = sec_fileoff = None
    for k, o, _ in commands:
        if k == 0x19:
            sc = struct.unpack_from("<I", agx_bytes, o + 64)[0]
            for idx in range(sc):
                at = o + 72 + idx * 80
                sva, ssz, sfo = struct.unpack_from("<QQI", agx_bytes, at + 32)
                if sva <= z_vt_va < sva + ssz:
                    sec_va, sec_fileoff = sva, sfo
                    break
    assert sec_fileoff is not None

    pac_fixed = 0
    for idx, ((sym_name, raw_qword, _), (tgt_va, auth, key, div, addr_div)) in enumerate(zip(compiled, target_slots)):
        exact_qword = (auth << 63) | (key << 49) | (addr_div << 48) | (div << 32)
        if raw_qword != exact_qword:
            q_fo = sec_fileoff + (z_vt_va + 16 + idx * 8 - sec_va)
            struct.pack_into("<Q", agx_bytes, q_fo, exact_qword)
            pac_fixed += 1
        if idx not in (0, 1, 7):
            assert not (k_lo <= tgt_va < k_hi), f"Unexpected IOGPUFamily override at slot {idx} ({sym_name})"

    agx_pac = OUT_DIR / "Tb375fcAgxAccel.pac.o"
    agx_pac.write_bytes(bytes(agx_bytes))
    s4.KERNEL_TARGET.check_object(agx_pac.read_bytes(), agx_pac.name)
    agx_late, _ = s4.make_late_object(agx_pac, "Tb375fcAgxAccel.cpp")

    # Bind ONLY the audited 24A446 IOAcceleratorES C2/D2 imports via BTI/B stubs!
    undefs = s4.nm_undefined(agx_pac)
    acc_undefs = sorted(u for u in undefs if "IOAcceleratorES" in u)
    c2_va = int(abi["protected_compatible_constructor_aliases"][0], 16)
    d2_va = int(abi["nondeleting_destructor"], 16)
    func_bindings = {}
    for u in acc_undefs:
        if u == "__ZN15IOAcceleratorESC2EPK11OSMetaClass":
            func_bindings[u] = c2_va
        elif u == "__ZN15IOAcceleratorESD2Ev":
            func_bindings[u] = d2_va
        else:
            raise SystemExit(f"Unexpected IOAcceleratorES import: {u}")
    assert set(func_bindings.keys()) == {"__ZN15IOAcceleratorESC2EPK11OSMetaClass", "__ZN15IOAcceleratorESD2Ev"}, (
        f"Expected exact C2/D2 bindings, got {func_bindings}"
    )

    stubs_asm, abs_asm = s4.emit_bti_stubs_asm(func_bindings, None)
    (OUT_DIR / "agx-24A446-bindings.S").write_text(stubs_asm)
    (OUT_DIR / "agx-24A446-abs.S").write_text(abs_asm)
    bind_obj = s4.assemble_bindings(OUT_DIR / "agx-24A446-bindings.S", OUT_DIR / "agx-24A446-bindings.o")
    abs_obj = s4.assemble_bindings(OUT_DIR / "agx-24A446-abs.S", OUT_DIR / "agx-24A446-abs.o")
    print(f"[3/4] Compiled & audited {agx_late.name} (168 slots verified, pac_fixed={pac_fixed}, 2 BTI stubs -> IOGPUFamily)", flush=True)

    # 4. Compile non-late bootstrap glue and archive libTb375fcMali.m5.a
    glue_src = OUT_DIR / "Tb375fcMaliProbeGlue.cpp"
    glue_src.write_text(PROBE_GLUE_CPP)
    glue_obj = OUT_DIR / "Tb375fcMaliProbeGlue.o"
    cmd_glue = build_compile_cmd(s4, glue_src, glue_obj, ["-I", str(OUT_DIR)])
    res = subprocess.run(cmd_glue, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for Tb375fcMaliProbeGlue.cpp:\n{res.stderr}\n{res.stdout}")

    OUT_ARCHIVE.unlink(missing_ok=True)
    subprocess.run(
        ["/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin/llvm-ar", "rcs", str(OUT_ARCHIVE),
         str(drv_late), str(agx_late), str(bind_obj), str(abs_obj), str(glue_obj)],
        check=True,
    )

    # Confirm zero __mod_init_func entries in archive
    oh = subprocess.check_output(["/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin/llvm-objdump", "-h", str(OUT_ARCHIVE)], text=True)
    assert "__mod_init_func" not in oh, "Archive must have ZERO __mod_init_func sections!"

    audit = {
        "archive": str(OUT_ARCHIVE),
        "archive_bytes": OUT_ARCHIVE.stat().st_size,
        "archive_sha256": hashlib.sha256(OUT_ARCHIVE.read_bytes()).hexdigest(),
        "fw_sha256": fw_sha,
        "agx_vtable_slots": 168,
        "agx_pac_aligned": pac_fixed,
        "iogpu_bindings": {k: hex(v) for k, v in func_bindings.items()},
    }
    (OUT_DIR / "abi-audit.json").write_text(json.dumps(audit, indent=2) + "\n")
    print(f"[4/4] PASS: {OUT_ARCHIVE.name} ({OUT_ARCHIVE.stat().st_size:,} B, sha256={audit['archive_sha256'][:16]}..., 0 __mod_init_func)", flush=True)


if __name__ == "__main__":
    main()

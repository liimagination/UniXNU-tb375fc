#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build isolated NativeMetal-on-Mali kernel image inside gpu-native-mali/kdriver/.

Fixes the 1-line gMali.wsClient overwrite in Tb375fcMaliDriver.cpp so SpringBoard
pinning onto CSG[2..3] never clobbers backboardd's CSG[0] ws-display-sync handle,
while leaving m2d-root/gpu-m5/ and Run 33h fallback 100% untouched.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tomllib

KDRV_DIR = Path(__file__).resolve().parent
NATIVE_MALI_DIR = KDRV_DIR.parent
M2D = NATIVE_MALI_DIR.parent
BRINGUP = M2D.parent
WORKSPACE = BRINGUP.parents[1]

STAGE4_DIR = BRINGUP / "stage4-drivers"
M5_KDRV = M2D / "gpu-m5/kdriver"
UPSTREAM = WORKSPACE / "local-artifacts/macos27-firstboot/upstream"
KC_PATH = WORKSPACE / "UniXNU/out/ipsw/24A446/kernelcache.decompressed"
CPU_MATCH_PRELINK = WORKSPACE / "local-artifacts/ipados27-bringup/cpu-match-prelink"
FILESET_REF = M2D / "ipados27-m2d-fileset-ref.macho"
UEFI_MU_SILICIUM = WORKSPACE / "local-artifacts/macos27-firstboot/mu-silicium-prebuilt/uefi-24A446-tb375fc.bin"
LLVM_BIN = Path("/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin")


def load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    KDRV_DIR.mkdir(parents=True, exist_ok=True)
    s4 = load_module("stage4_builder", STAGE4_DIR / "build-stage4-drivers.py")
    m5_mod = load_module("m5_builder", M2D / "build_m5_mali.py")
    k_mod = load_module("m2d_kbuilder", M2D / "build_m2d_kernel.py")

    # 1. Copy Tb375fcMaliDriver.cpp from gpu-m5/kdriver (read-only) and apply isolated NativeMali fixes:
    #    (a) 1-line gMali.wsClient overwrite fix (SpringBoard on CSG[3] never clobbers backboardd on CSG[0])
    #    (b) Non-DC-ZVA volatile zero helper for kIOMapWriteCombineCache BOs
    #    (c) Stock MT6897 OPP0 BURST 1400 MHz + MED 1050 MHz (IDLE remains 265 MHz)
    orig_txt = (M5_KDRV / "Tb375fcMaliDriver.cpp").read_text()

    def replace_exact(src: str, old: str, new: str, label: str, expected: int = 1) -> str:
        c = src.count(old)
        assert c == expected, f"[{label}] expected {expected} occurrence(s), got {c}"
        return src.replace(old, new)

    fixed_txt = replace_exact(
        orig_txt,
        "    if (slot.pinnedWs && gMali.wsLock) {",
        "    if (client->fIsWindowServer && chosen == 0u && gMali.wsLock) {",
        "wsClient fix",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "static void cacheFlushRange(",
        "static inline void zeroNoDcZva(void *ptr, size_t len) {\n"
        "    if (!ptr || len == 0) return;\n"
        "    volatile uint64_t *p64 = reinterpret_cast<volatile uint64_t *>(ptr);\n"
        "    size_t nq = len >> 3;\n"
        "    size_t i = 0;\n"
        "    for (; i + 8u <= nq; i += 8u) {\n"
        "        p64[i + 0u] = 0; p64[i + 1u] = 0; p64[i + 2u] = 0; p64[i + 3u] = 0;\n"
        "        p64[i + 4u] = 0; p64[i + 5u] = 0; p64[i + 6u] = 0; p64[i + 7u] = 0;\n"
        "    }\n"
        "    for (; i < nq; ++i) p64[i] = 0;\n"
        "    volatile uint8_t *p8 = reinterpret_cast<volatile uint8_t *>(ptr) + (nq << 3);\n"
        "    for (size_t r = 0; r < (len & 7u); ++r) p8[r] = 0;\n"
        "}\n\n"
        "static void cacheFlushRange(",
        "zeroNoDcZva helper",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "memset(desc->getBytesNoCopy(), 0, sz);",
        "zeroNoDcZva(desc->getBytesNoCopy(), sz);",
        "WC BO zeroNoDcZva",
        expected=2,
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "uint32_t gpuMhzArg = 1206u;",
        "uint32_t gpuMhzArg = 1320u;",
        "GPU BURST 1320 MHz (zero-MCUPM-throttle sweet spot)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "uint32_t d = (fk > 884000u) ? (fk - 884000u) : (884000u - fk);",
        "uint32_t d = (fk > 948000u) ? (fk - 948000u) : (948000u - fk);",
        "GPU MED 948 MHz (v20 zero-drop smooth sustained tier)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "uint32_t mdiff = (fk > 884000u) ? (fk - 884000u) : (884000u - fk);",
        "uint32_t mdiff = (fk > 948000u) ? (fk - 948000u) : (948000u - fk);",
        "GPU STACK MED 948 MHz",
    )
    # (d) Fix CCI/DSU L3 interconnect stuck at 374 MHz (4.1x L3 slowdown + MT6363 VPROC brownout in SLEEP!):
    #     Keep OFFS_CCI_TBL_MODE=1 unconditionally across BURST/MED/IDLE/SLEEP so CCI never drops to 374 MHz!
    fixed_txt = replace_exact(
        fixed_txt,
        "wr32(gMali.csramMap.va, 0xc00u + 0xf9cu, (tier == 2u) ? 1u : 0u);",
        "wr32(gMali.csramMap.va, 0xc00u + 0xf9cu, 1u);",
        "CCI/L3 safe mode=1 unconditionally (eliminates SLEEP 374MHz VPROC brownout)",
    )
    # (d2) v20h lock-screen standby brownout fix: keep SLEEP CPU OPP at proven-stable IDLE OPP
    #      (1000/1200/1400 MHz -> actual 979/999/1199/1399 MHz) instead of 900/900/900 (which dropped
    #      Mid cluster cl1 to 533 MHz + CCI to 374 MHz, triggering MT6363 VPROC brownout reset on battery!).
    fixed_txt = replace_exact(
        fixed_txt,
        "            const uint32_t targetSleepMhz[3] = { 900u, 900u, 900u };",
        "            const uint32_t targetSleepMhz[3] = { 1000u, 1200u, 1400u };",
        "v20h safe SLEEP CPU OPP 1000/1200/1400 MHz (no cl1=533MHz MT6363 brownout)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                    IOLog(\"Tb375fcMali: entering SLEEP (cpu=%u/%u/%uMHz safe-900 dram=3094 gpu=265MHz)\\n\",",
        "                    IOLog(\"Tb375fcMali: entering SLEEP (cpu=%u/%u/%uMHz safe-standby dram=3094 gpu=265MHz)\\n\",",
        "v20h entering SLEEP log label",
    )
    # (e) Zero-MCUPM-throttle MT6897 OPPs (v14):
    #     v13 live telemetry proved 1400MHz@944mV + CPU 1800/2400/2600 + 400ms MED at max clocks
    #     tripped MT6897 MCUPM PPM after ~10s of sustained gestures, slashing CPU to 1399MHz (-46%)
    #     and GPU to 1093-1190MHz (-15..22%)!
    #     Keeping BURST at 1320MHz (~918mV) + CPU 1700/2200/2400 and cool MED (950MHz, 1500/1900/2100,
    #     120ms window so idle 1-7Hz ticks immediately drop to 265MHz@0.60V IDLE!) avoids the MCUPM
    #     cliff while delivering +11% GPU and +71% CPU over throttled v13!
    fixed_txt = replace_exact(
        fixed_txt,
        "    uint32_t cpuActVal[3];\n"
        "    uint32_t cpuMedVal[3];\n"
        "    uint32_t cpuIdleVal[3];\n"
        "    uint32_t cpuSleepVal[3];\n"
        "    uint32_t cpuActMhz[3];",
        "    uint32_t cpuTurboVal[3];\n"
        "    uint32_t cpuActVal[3];\n"
        "    uint32_t cpuMedVal[3];\n"
        "    uint32_t cpuIdleVal[3];\n"
        "    uint32_t cpuSleepVal[3];\n"
        "    uint32_t cpuTurboMhz[3];\n"
        "    uint32_t cpuActMhz[3];\n"
        "    volatile uint32_t cpuThermalCool;\n"
        "    volatile uint64_t vdecActiveUntilNs;",
        "v20o add cpuTurboVal/Mhz + cpuThermalCool fields to gMali",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        uint32_t v = (tier == 2u) ? gMali.cpuActVal[d]\n"
        "                   : ((tier == 1u) ? gMali.cpuMedVal[d]\n"
        "                   : ((tier == 3u) ? gMali.cpuSleepVal[d] : gMali.cpuIdleVal[d]));",
        "        const bool turboOk = (gMali.cpuTurboVal[d] != 0u) && (__atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_ACQUIRE) == 0u);\n"
        "        uint32_t v = (tier == 2u) ? (turboOk ? gMali.cpuTurboVal[d] : gMali.cpuActVal[d])\n"
        "                   : ((tier == 1u) ? gMali.cpuMedVal[d]\n"
        "                   : ((tier == 3u) ? gMali.cpuSleepVal[d] : gMali.cpuIdleVal[d]));",
        "v20o applyCpuDvfs selects TURBO (1800/3200/3350) when cool else safe BURST (1700/2200/2400)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            const uint32_t targetActMhz[3] = {\n"
        "                (cpuBoostArg >= 2u) ? 1800u : 1600u,\n"
        "                (cpuBoostArg >= 2u) ? 2400u : (cpuBoostArg ? 2000u : 1800u),\n"
        "                (cpuBoostArg >= 2u) ? 2700u : (cpuBoostArg ? 2200u : 2000u),\n"
        "            };\n"
        "            const uint32_t targetMedMhz[3] = { 1400u, 1800u, 2000u };\n"
        "            const uint32_t targetIdleMhz[3] = { 900u, 900u, 900u };",
        "            const uint32_t targetTurboMhz[3] = {\n"
        "                2000u,\n"
        "                (cpuBoostArg >= 1u) ? 3200u : 2400u,\n"
        "                (cpuBoostArg >= 1u) ? 3350u : 2600u,\n"
        "            };\n"
        "            const uint32_t targetActMhz[3] = {\n"
        "                1700u,\n"
        "                (cpuBoostArg >= 1u) ? 2200u : 2000u,\n"
        "                (cpuBoostArg >= 1u) ? 2400u : 2200u,\n"
        "            };\n"
        "            const uint32_t targetMedMhz[3] = { 1600u, 2100u, 2300u };\n"
        "            const uint32_t targetIdleMhz[3] = { 1000u, 1200u, 1400u };",
        "MT6897 CPUHW v20ar peak TURBO (2000/3200/3350) + safe BURST (1700/2200/2400) + smooth video MED (1600/2100/2300)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                    uint32_t bestIdx = 0xFFFFFFFFu, bestDiff = 0xFFFFFFFFu, bestVal = 0u;\n"
        "                    uint32_t medIdx  = 0xFFFFFFFFu, medDiff  = 0xFFFFFFFFu, medVal  = 0u;",
        "                    uint32_t trbIdx  = 0xFFFFFFFFu, trbDiff  = 0xFFFFFFFFu, trbVal  = 0u;\n"
        "                    uint32_t bestIdx = 0xFFFFFFFFu, bestDiff = 0xFFFFFFFFu, bestVal = 0u;\n"
        "                    uint32_t medIdx  = 0xFFFFFFFFu, medDiff  = 0xFFFFFFFFu, medVal  = 0u;",
        "v20o track trbIdx/trbVal in CPUHW LUT scan",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                            uint32_t dAct = (vmhz > targetActMhz[d]) ? (vmhz - targetActMhz[d]) : (targetActMhz[d] - vmhz);\n"
        "                            if (dAct < bestDiff) { bestDiff = dAct; bestIdx = i; bestVal = vmhz; }",
        "                            uint32_t dTrb = (vmhz > targetTurboMhz[d]) ? (vmhz - targetTurboMhz[d]) : (targetTurboMhz[d] - vmhz);\n"
        "                            if (dTrb < trbDiff) { trbDiff = dTrb; trbIdx = i; trbVal = vmhz; }\n"
        "                            uint32_t dAct = (vmhz > targetActMhz[d]) ? (vmhz - targetActMhz[d]) : (targetActMhz[d] - vmhz);\n"
        "                            if (dAct < bestDiff) { bestDiff = dAct; bestIdx = i; bestVal = vmhz; }",
        "v20o match targetTurboMhz in CPUHW LUT scan",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                        uint32_t actW  = freqScaleFlag ? (bestVal * 1000u) : bestIdx;\n"
        "                        uint32_t medW  = (medIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (medVal  * 1000u) : medIdx)  : actW;\n"
        "                        uint32_t idleW = (idleIdx != 0xFFFFFFFFu) ? (freqScaleFlag ? (idleVal * 1000u) : idleIdx) : actW;\n"
        "                        uint32_t slpW  = (slpIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (slpVal  * 1000u) : slpIdx)  : idleW;\n"
        "                        gMali.cpuActVal[d]   = actW;\n"
        "                        gMali.cpuMedVal[d]   = medW;\n"
        "                        gMali.cpuIdleVal[d]  = idleW;\n"
        "                        gMali.cpuSleepVal[d] = slpW;\n"
        "                        gMali.cpuActMhz[d]   = bestVal;\n"
        "                        gMali.cpuMedMhz[d]   = (medIdx  != 0xFFFFFFFFu) ? medVal  : bestVal;\n"
        "                        gMali.cpuIdleMhz[d]  = (idleIdx != 0xFFFFFFFFu) ? idleVal : bestVal;\n"
        "                        gMali.cpuSleepMhz[d] = (slpIdx  != 0xFFFFFFFFu) ? slpVal  : gMali.cpuIdleMhz[d];\n"
        "                        validDom++;\n"
        "                        wr32(base, 0x88u, actW);\n"
        "                        IOLog(\"Tb375fcMali: CPUHW dom%d -> burst=%u(%uMHz) med=%u(%uMHz) idle=%u(%uMHz) sleep=%u(%uMHz) lut0..2=%u/%u/%u hwSt=0x%x\\n\",\n"
        "                              d, actW, gMali.cpuActMhz[d], medW, gMali.cpuMedMhz[d], idleW, gMali.cpuIdleMhz[d],\n"
        "                              slpW, gMali.cpuSleepMhz[d], l0 & 0xFFFu, l1 & 0xFFFu, l2 & 0xFFFu, hwSt);",
        "                        uint32_t actW  = freqScaleFlag ? (bestVal * 1000u) : bestIdx;\n"
        "                        uint32_t trbW  = (trbIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (trbVal  * 1000u) : trbIdx)  : actW;\n"
        "                        uint32_t medW  = (medIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (medVal  * 1000u) : medIdx)  : actW;\n"
        "                        uint32_t idleW = (idleIdx != 0xFFFFFFFFu) ? (freqScaleFlag ? (idleVal * 1000u) : idleIdx) : actW;\n"
        "                        uint32_t slpW  = (slpIdx  != 0xFFFFFFFFu) ? (freqScaleFlag ? (slpVal  * 1000u) : slpIdx)  : idleW;\n"
        "                        gMali.cpuTurboVal[d] = trbW;\n"
        "                        gMali.cpuActVal[d]   = actW;\n"
        "                        gMali.cpuMedVal[d]   = medW;\n"
        "                        gMali.cpuIdleVal[d]  = idleW;\n"
        "                        gMali.cpuSleepVal[d] = slpW;\n"
        "                        gMali.cpuTurboMhz[d] = (trbIdx  != 0xFFFFFFFFu) ? trbVal  : bestVal;\n"
        "                        gMali.cpuActMhz[d]   = bestVal;\n"
        "                        gMali.cpuMedMhz[d]   = (medIdx  != 0xFFFFFFFFu) ? medVal  : bestVal;\n"
        "                        gMali.cpuIdleMhz[d]  = (idleIdx != 0xFFFFFFFFu) ? idleVal : bestVal;\n"
        "                        gMali.cpuSleepMhz[d] = (slpIdx  != 0xFFFFFFFFu) ? slpVal  : gMali.cpuIdleMhz[d];\n"
        "                        validDom++;\n"
        "                        wr32(base, 0x88u, actW);\n"
        "                        IOLog(\"Tb375fcMali: CPUHW dom%d -> turbo=%u(%uMHz) safe=%u(%uMHz) med=%u(%uMHz) idle=%u(%uMHz) lut0..2=%u/%u/%u hwSt=0x%x\\n\",\n"
        "                              d, trbW, gMali.cpuTurboMhz[d], actW, gMali.cpuActMhz[d], medW, gMali.cpuMedMhz[d],\n"
        "                              idleW, gMali.cpuIdleMhz[d], l0 & 0xFFFu, l1 & 0xFFFu, l2 & 0xFFFu, hwSt);",
        "v20o store & log cpuTurboVal/Mhz",
    )
    # (f) v20c thermal-safe zero-thrash zero-drop DVFS:
    #     - BURST (1320 MHz / 8528 DRAM / 1700-2200-2400 CPU): 2.5s after touch/app-open/large-import,
    #       OR 350ms whenever backboardd GPU wait >= 5.2ms (truly heavy Liquid Glass / multi-layer blur
    #       that risks missing the 8.33ms 120Hz frame budget at 948 MHz).
    #       Normal 30-120Hz video/danmaku/UI (2.0-4.5ms) runs indefinitely in cool MED (948 MHz @ 0.806V,
    #       CPU 1500/1900/2100, DRAM 8528) so MT6897 MCUPM NEVER thermally throttles CPU to 733 MHz!
    #     - MED (948 MHz): 85ms hold gated on activeCadence (dt <= 75ms) OR wsMedUntilNs (set inside
    #       ws-display-sync only when a cold IDLE frame actually runs >= 1.8ms). Static desktop HUD/Clock
    #       ticks (0.5-1.5ms every 100-1000ms) NEVER wake DVFS -> 0 idle thrashing, flat 265 MHz @ 0.60V!
    fixed_txt = replace_exact(
        fixed_txt,
        "    IOLog(\"Tb375fcMali: driver worker starting (mali=4 multi-process IOUserClient)\\n\");",
        "    extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);\n"
        "    { int32_t imp = 63; (void)thread_policy_set(current_thread(), 3u, &imp, 1u); }\n"
        "    IOLog(\"Tb375fcMali: driver worker starting (mali=4 multi-process IOUserClient prio=63)\\n\");",
        "maliDriverWorker prio=63 for <50us DVFS wakeup",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            uint64_t subNs   = __atomic_load_n(&gMali.lastSubmitNs, __ATOMIC_RELAXED);\n"
        "            uint64_t touchNs = __atomic_load_n(&gMali.lastTouchNs, __ATOMIC_RELAXED);\n"
        "            uint32_t wantTier = 0u;\n"
        "            uint32_t wantGpuTier = 0u;\n"
        "            if (dispOff) {\n"
        "                wantTier = 3u;     /* SLEEP: safe 900MHz CPU (avoids MT6363 min-VPROC reset) + dram=3094 + GPU 265MHz@0.60V */\n"
        "                wantGpuTier = 0u;\n"
        "            } else if (tick <= 1500u || (touchNs > 0ULL && nowNs <= touchNs + 1200000000ULL)) {\n"
        "                wantTier = 2u;\n"
        "                wantGpuTier = 2u;\n"
        "            } else if (subNs > 0ULL && nowNs <= subNs + 500000000ULL) {",
        "            uint64_t subNs       = __atomic_load_n(&gMali.lastSubmitNs, __ATOMIC_RELAXED);\n"
        "            uint64_t prevSubNs   = __atomic_load_n(&gMali.prevSubmitNs, __ATOMIC_RELAXED);\n"
        "            uint32_t fastStreak  = __atomic_load_n(&gMali.fastSubStreak, __ATOMIC_RELAXED);\n"
        "            uint64_t wsMedNs     = __atomic_load_n(&gMali.wsMedUntilNs, __ATOMIC_RELAXED);\n"
        "            uint64_t wsHeavyNs   = __atomic_load_n(&gMali.wsHeavyUntilNs, __ATOMIC_RELAXED);\n"
        "            uint64_t gpuBoostNs  = __atomic_load_n(&gMali.gpuBoostUntilNs, __ATOMIC_RELAXED);\n"
        "            uint64_t gpuGpmNs    = __atomic_load_n(&gMali.gpuGpmUntilNs, __ATOMIC_RELAXED);\n"
        "            uint64_t nonWsSubNs  = __atomic_load_n(&gMali.nonWsLastSubNs, __ATOMIC_RELAXED);\n"
        "            uint64_t touchNs     = __atomic_load_n(&gMali.lastTouchNs, __ATOMIC_RELAXED);\n"
        "            uint64_t vdecNs      = __atomic_load_n(&gMali.vdecActiveUntilNs, __ATOMIC_RELAXED);\n"
        "            /* v20ah: True non-WS GPU saturation detection (Phase 2A + 3C):\n"
        "             * Remove nonWsSubNs<=35ms (which latched 60fps Bilibili video at 1319MHz for 7000 ticks ->\n"
        "             * thermal meltdown -> 733MHz CPU!) and require >=150ms sustained non-WS waiter saturation\n"
        "             * before engaging GPM 3.0 CPU-cool, NEVER during active touch/app-open/SpringBoard! */\n"
        "            static uint32_t sNonWsBusyTicks = 0u;\n"
        "            static uint32_t sCpuBusyTicks   = 0u;\n"
        "            const uint32_t nonWsWaiters = __atomic_load_n(&gMali.nonWsFenceWaiters, __ATOMIC_RELAXED);\n"
        "            const bool gpuActiveNow = (!dispOff && gMali.maliReg.va) && ((rd32(gMali.maliReg.va, GPU_STATUS) & 1u) != 0u);\n"
        "            const bool nonWsBusyNow = gpuActiveNow && (nonWsWaiters > 0u);\n"
        "            if (nonWsBusyNow) { if (sNonWsBusyTicks < 100u) ++sNonWsBusyTicks; } else { sNonWsBusyTicks = 0u; }\n"
        "            if (sNonWsBusyTicks >= 15u) {\n"
        "                gpuBoostNs = nowNs + 400000000ULL;\n"
        "                gpuGpmNs   = nowNs + 120000000ULL;\n"
        "                __atomic_store_n(&gMali.gpuBoostUntilNs, gpuBoostNs, __ATOMIC_RELAXED);\n"
        "                __atomic_store_n(&gMali.gpuGpmUntilNs,   gpuGpmNs,   __ATOMIC_RELAXED);\n"
        "            }\n"
            "            /* v20ad: Use TH_BUCKET_SHARE_FG (1) + TH_BUCKET_SHARE_IN (2) instead of TH_BUCKET_RUN (6)\n"
            "             * so background daemons NEVER wake idle desktop to 3.35GHz, while 1T FG/UI work boosts immediately! */\n"
            "            const uint32_t fgRunCnt = (!dispOff)\n"
            "                ? (__atomic_load_n(&sched_run_buckets[1], __ATOMIC_RELAXED) +\n"
            "                   __atomic_load_n(&sched_run_buckets[2], __ATOMIC_RELAXED))\n"
            "                : 0u;\n"
            "            if (fgRunCnt >= 1u) { if (sCpuBusyTicks < 100u) ++sCpuBusyTicks; } else { sCpuBusyTicks = 0u; }\n"
            "            if (sCpuBusyTicks >= 3u) {\n"
            "                __atomic_store_n(&gMali.cpuBusyUntilNs, nowNs + 250000000ULL, __ATOMIC_RELAXED);\n"
            "            }\n"
        "            const uint64_t cpuBusyNs = __atomic_load_n(&gMali.cpuBusyUntilNs, __ATOMIC_RELAXED);\n"
        "            const bool cpuLoadBoost  = (cpuBusyNs > 0ULL && nowNs <= cpuBusyNs);\n"
        "            const bool activeCadence = (prevSubNs > 0ULL && subNs > prevSubNs && "
        "((subNs - prevSubNs) <= 22000000ULL || (fastStreak >= 3u && (subNs - prevSubNs) <= 35000000ULL)));\n"
        "            const bool wsMedHold     = (wsMedNs > 0ULL && nowNs <= wsMedNs) || (vdecNs > 0ULL && nowNs <= vdecNs);\n"
        "            const bool wsHeavyBurst  = (wsHeavyNs > 0ULL && nowNs <= wsHeavyNs);\n"
        "            const bool gpuLoadBurst  = (gpuBoostNs > 0ULL && nowNs <= gpuBoostNs);\n"
        "            const bool touchActive   = (touchNs > 0ULL && nowNs <= touchNs + (__atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED) ? 3000000000ULL : 3500000000ULL));\n"
        "            const bool touchFresh    = (touchNs > 0ULL && nowNs <= touchNs + 1500000000ULL);\n"
        "            const bool gpuGpmCoolCpu = (tick > 1500u && !touchFresh && !wsHeavyBurst && (sNonWsBusyTicks >= 15u || (gpuGpmNs > 0ULL && nowNs <= gpuGpmNs)));\n"
        "            uint32_t wantTier = 0u;\n"
        "            uint32_t wantGpuTier = 0u;\n"
        "            if (dispOff) {\n"
        "                wantTier = 3u;     /* SLEEP: safe 1000/1200/1400MHz CPU + dram=3094 + GPU 265MHz@0.60V */\n"
        "                wantGpuTier = 0u;\n"
        "            } else if (tick <= 1500u || touchFresh || wsHeavyBurst) {\n"
        "                wantTier = 2u;     /* v20ah: Touch/app-open/WS-heavy ALWAYS gets full TURBO CPU + 1319MHz GPU! */\n"
        "                wantGpuTier = 2u;\n"
        "            } else if (gpuGpmCoolCpu) {\n"
        "                wantTier = 1u;     /* Sustained >=150ms heavy 3D (e.g. MaliBench): GPM 3.0 cool MED CPU + full 1319MHz GPU */\n"
        "                wantGpuTier = 2u;\n"
        "            } else if (touchActive) {\n"
        "                wantTier = 2u;\n"
        "                wantGpuTier = 2u;\n"
        "            } else if (gpuLoadBurst) {\n"
        "                wantTier = 1u;     /* Cool MED CPU (1400/1800/2000) + full BURST GPU (1319MHz) + DRAM 8528 */\n"
        "                wantGpuTier = 2u;\n"
        "            } else if ((activeCadence && subNs > 0ULL && nowNs <= subNs + 90000000ULL) || wsMedHold) {\n"
        "                wantTier = (sCpuBusyTicks >= 6u) ? 2u : 1u;\n"
        "                wantGpuTier = 1u;  /* Cool MED 948MHz@0.806V for 60fps video & steady UI (CPU Turbo on >=60ms FG burst) */\n"
        "            } else if (cpuLoadBoost) {\n"
        "                wantTier = 2u;     /* Pure-CPU load boost (JS/compile/C1-C3) + DRAM 8528, keeping GPU cool at 265MHz! */\n"
        "                wantGpuTier = 0u;\n"
        "            }\n"
        "            if (false) {",
        "v20ac true GPU_STATUS_ACTIVE + pure-CPU sched_run_buckets[6] DVFS (0 Clock thrash, 0 733MHz meltdown)",
    )
    # (f1b) v20o Closed-loop thermal governor protecting stock peak 1800/3200/3350 MHz TURBO:
    #       Monitors live ARMPLL readback vs requested OPP (detects MCUPM throttling within 300ms)
    #       + caps continuous uninterrupted TURBO to 12s before stepping smoothly to cool 1700/2200/2400.
    #       Also reports eas-info CSRAM thermal limits (0x11bc00 + 0x1208..0x1214) on [mali-hw] heartbeat.
    fixed_txt = replace_exact(
        fixed_txt,
        "            if (cpuCur != wantTier) {\n"
        "                if (wantTier == 3u) {\n"
        "                    IOLog(\"Tb375fcMali: entering SLEEP (cpu=%u/%u/%uMHz safe-standby dram=3094 gpu=265MHz)\\n\",\n"
        "                          gMali.cpuSleepMhz[0], gMali.cpuSleepMhz[1], gMali.cpuSleepMhz[2]);\n"
        "                }\n"
        "                applyCpuDvfs(wantTier);\n"
        "            }",
        "            static uint32_t sTurboBudgetMs = 0u;\n"
        "            static uint32_t sCoolRemMs = 0u;\n"
        "            static uint32_t sIdleCoolMs = 0u;\n"
        "            static uint32_t sTier2AgeMs = 0u;\n"
        "            static uint32_t sThrottleHits = 0u;\n"
        "            static uint64_t sPrevTickNs = 0ULL;\n"
        "            static uint64_t sLastThermChkNs = 0ULL;\n"
        "            uint32_t dtTickMs = dispOff ? 50u : 10u;\n"
        "            if (sPrevTickNs > 0ULL && nowNs > sPrevTickNs) {\n"
        "                uint64_t dms = (nowNs - sPrevTickNs) / 1000000ULL;\n"
        "                dtTickMs = (dms < 1ULL) ? 1u : ((dms > 100ULL) ? 100u : static_cast<uint32_t>(dms));\n"
        "            }\n"
        "            sPrevTickNs = nowNs;\n"
        "            uint32_t prevCool = __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED);\n"
        "            /* Keep late boot phase (10..120s unless user touched) cool so device reaches Lock Screen cold */\n"
        "            const bool userTouchAct = (touchNs > 0ULL && nowNs <= touchNs + 3500000000ULL);\n"
        "            const bool bootCoolGate = ((tick > 1000u && tick <= 1500u) || (tick > 1500u && tick <= 12000u && cpuLoadBoost && !userTouchAct && !wsHeavyBurst));\n"
        "            if (wantTier == 2u && cpuCur == 2u && !bootCoolGate && !gpuGpmCoolCpu && prevCool == 0u) {\n"
        "                sTurboBudgetMs += dtTickMs;\n"
        "                sTier2AgeMs += dtTickMs;\n"
        "                sIdleCoolMs = 0u;\n"
        "                if (sTier2AgeMs >= 400u && (nowNs - sLastThermChkNs) >= 100000000ULL && gMali.pllMap.va) {\n"
        "                    sLastThermChkNs = nowNs;\n"
        "                    uint32_t r1 = rd32(gMali.pllMap.va, 0x80cu);\n"
        "                    uint32_t r2 = rd32(gMali.pllMap.va, 0xc0cu);\n"
        "                    uint32_t m1 = static_cast<uint32_t>((52ULL * (r1 & 0x3fffffu)) >> (14u + ((r1 >> 24) & 0x7u)));\n"
        "                    uint32_t m2 = static_cast<uint32_t>((52ULL * (r2 & 0x3fffffu)) >> (14u + ((r2 >> 24) & 0x7u)));\n"
        "                    uint32_t tl1 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;\n"
        "                    uint32_t tl2 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;\n"
        "                    /* v20ad: Only trip when Big cluster (cpu4..6) is actually throttled (<2300MHz / tl1>=12)\n"
        "                     * or Prime severely throttled (<2000MHz / tl2>=18); ignore mild Prime 3350->2700 trim! */\n"
        "                    if (m1 < 2300u || m2 < 2000u || tl1 >= 12u || tl2 >= 18u) {\n"
        "                        ++sThrottleHits;\n"
        "                    } else {\n"
        "                        sThrottleHits = 0u;\n"
        "                    }\n"
        "                    if (sThrottleHits >= 6u) {\n"
        "                        __atomic_store_n(&gMali.cpuThermalCool, 1u, __ATOMIC_RELEASE);\n"
        "                        sCoolRemMs = 5000u;\n"
        "                        sIdleCoolMs = 0u;\n"
        "                        IOLog(\"Tb375fcMali: [cpu-therm] TURBO->SAFE (1700/2200/2400) hits=%u streak=%ums m=%u/%u tl=%u/%u\\n\",\n"
        "                              sThrottleHits, sTurboBudgetMs, m1, m2, tl1, tl2);\n"
        "                        sThrottleHits = 0u;\n"
        "                    }\n"
        "                }\n"
        "            } else {\n"
        "                sTier2AgeMs = 0u;\n"
        "                sThrottleHits = 0u;\n"
        "                uint32_t decay = (wantTier == 0u || wantTier == 3u) ? (dtTickMs * 4u) : (dtTickMs * 2u);\n"
        "                sTurboBudgetMs = (sTurboBudgetMs > decay) ? (sTurboBudgetMs - decay) : 0u;\n"
        "                if (prevCool != 0u) {\n"
        "                    if (wantTier == 0u || wantTier == 3u) sIdleCoolMs += dtTickMs;\n"
        "                    sCoolRemMs = (sCoolRemMs > dtTickMs) ? (sCoolRemMs - dtTickMs) : 0u;\n"
        "                    uint32_t tl1 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;\n"
        "                    uint32_t tl2 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;\n"
        "                    const bool earlyCool = (sCoolRemMs <= 3000u && tl1 <= 2u && tl2 <= 2u);\n"
        "                    if (sCoolRemMs == 0u || sIdleCoolMs >= 2000u || earlyCool) {\n"
        "                        __atomic_store_n(&gMali.cpuThermalCool, 0u, __ATOMIC_RELEASE);\n"
        "                        sTurboBudgetMs = 0u;\n"
        "                        sIdleCoolMs = 0u;\n"
        "                        IOLog(\"Tb375fcMali: [cpu-therm] cooled -> TURBO ready (2000/3200/3350)\\n\");\n"
        "                    }\n"
        "                }\n"
        "            }\n"
        "            uint32_t nowCool = (bootCoolGate || __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;\n"
        "            static uint32_t sAppliedCool = 1u;\n"
        "            if (cpuCur != wantTier || (wantTier == 2u && nowCool != sAppliedCool)) {\n"
        "                if (wantTier == 3u && cpuCur != 3u) {\n"
        "                    IOLog(\"Tb375fcMali: entering SLEEP (cpu=%u/%u/%uMHz safe-standby dram=3094 gpu=265MHz)\\n\",\n"
        "                          gMali.cpuSleepMhz[0], gMali.cpuSleepMhz[1], gMali.cpuSleepMhz[2]);\n"
        "                }\n"
        "                if (wantTier == 2u) {\n"
        "                    sAppliedCool = nowCool;\n"
        "                    __atomic_store_n(&gMali.cpuTier, 0xFFu, __ATOMIC_RELEASE);\n"
        "                    uint32_t savedCool = __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED);\n"
        "                    if (bootCoolGate) __atomic_store_n(&gMali.cpuThermalCool, 1u, __ATOMIC_RELEASE);\n"
        "                    applyCpuDvfs(2u);\n"
        "                    if (bootCoolGate) __atomic_store_n(&gMali.cpuThermalCool, savedCool, __ATOMIC_RELEASE);\n"
        "                } else {\n"
        "                    applyCpuDvfs(wantTier);\n"
        "                }\n"
        "            }",
        "v20o closed-loop thermal governor for 1800/3200/3350 MHz TURBO",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                IOLog(\"Tb375fcMali: [mali-hw #%u %s] gf=%u sf=%u gv=%u avgMHz=%u sh=0x%x | dram=%u cpu=%u/%u/%u/%u req=%u/%u/%u dvfs=%u/%u\\n\",\n"
        "                      logSeq, tstr, gf, sf, gv, avgMhz,\n"
        "                      gMali.maliReg.va ? rd32(gMali.maliReg.va, 0x0140u) : 0u,\n"
        "                      dramMbps, cmhz[0], cmhz[1], cmhz[2], cmhz[3],\n"
        "                      creq[0]/1000u, creq[1]/1000u, creq[2]/1000u,\n"
        "                      gMali.dvfsUpCnt, gMali.dvfsDnCnt);",
        "                uint32_t tl0 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1208u) : 0u;\n"
        "                uint32_t tl1 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;\n"
        "                uint32_t tl2 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;\n"
        "                IOLog(\"Tb375fcMali: [mali-hw #%u %s] gf=%u sf=%u gv=%u avgMHz=%u sh=0x%x | dram=%u cpu=%u/%u/%u/%u req=%u/%u/%u tlim=%u/%u/%u tc=%u dvfs=%u/%u\\n\",\n"
        "                      logSeq, tstr, gf, sf, gv, avgMhz,\n"
        "                      gMali.maliReg.va ? rd32(gMali.maliReg.va, 0x0140u) : 0u,\n"
        "                      dramMbps, cmhz[0], cmhz[1], cmhz[2], cmhz[3],\n"
        "                      creq[0]/1000u, creq[1]/1000u, creq[2]/1000u,\n"
        "                      tl0, tl1, tl2, __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED),\n"
        "                      gMali.dvfsUpCnt, gMali.dvfsDnCnt);",
        "v20o log CSRAM eas-info thermal limits & tc state on mali-hw heartbeat",
    )
    # (f2) Tighten ws-display-sync sleep step (200us -> 50us), poll MMU faults every ~1ms,
    #      evict stalled/faulted non-WS CSGs at >=12ms so backboardd NEVER stalls 80-435ms,
    #      rescue slow IDLE frames (>=3.8ms -> MED, ignoring 2.2ms idle Clock ticks!),
    #      and trigger wsHeavyUntilNs on heavy blur frames (>=4.2ms -> 500ms BURST)
    fixed_txt = replace_exact(
        fixed_txt,
        "    uint32_t sleeps = 0u;\n"
        "    while (!done) {\n"
        "        clock_get_uptime(&tNow);\n"
        "        absolutetime_to_nanoseconds(tNow, &nsNow);\n"
        "        if (nsNow >= deadlineNs) break;\n"
        "        uint64_t remUs = (deadlineNs - nsNow) / 1000ULL;\n"
        "        uint32_t stepUs = (++sleeps <= 50u) ? 200u : 500u;\n"
        "        if (remUs < stepUs) stepUs = (remUs > 50u) ? static_cast<uint32_t>(remUs) : 50u;",
        "    uint32_t sleeps = 0u;\n"
        "    bool wokeIdle = false;\n"
        "    bool sweptNonWs = false;\n"
        "    while (!done) {\n"
        "        clock_get_uptime(&tNow);\n"
        "        absolutetime_to_nanoseconds(tNow, &nsNow);\n"
        "        if (nsNow >= deadlineNs) break;\n"
        "        if ((sleeps % 20u) == 0u && gMali.maliReg.va &&\n"
        "            (rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & 0xFEu) != 0u) {\n"
        "            checkAndRecoverMmuFaults(\"ws-sync-poll\");\n"
        "            if (allDone()) { done = true; break; }\n"
        "        }\n"
        "        if (!sweptNonWs && nsNow > ns0 && (nsNow - ns0) >= 12000000ULL) {\n"
        "            sweptNonWs = true;\n"
        "            sweepStalledNonWsForWs(nsNow);\n"
        "            if (allDone()) { done = true; break; }\n"
        "        }\n"
        "        const bool dispOffSync = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "        if (!dispOffSync && !wokeIdle && nsNow > ns0 && (nsNow - ns0) >= 3000000ULL &&\n"
        "            __atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) == 0u) {\n"
        "            wokeIdle = true;\n"
        "            __atomic_store_n(&gMali.wsMedUntilNs, nsNow + 300000000ULL, __ATOMIC_RELAXED);\n"
        "            applyCpuDvfs(1u);\n"
        "            applyDramDvfs(1u);\n"
        "            thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));\n"
        "        }\n"
        "        uint64_t remUs = (deadlineNs - nsNow) / 1000ULL;\n"
        "        uint32_t stepUs = (++sleeps <= 160u) ? 50u : 200u;\n"
        "        if (remUs < stepUs) stepUs = (remUs > 35u) ? static_cast<uint32_t>(remUs) : 35u;",
        "v20i ws-display-sync: 50us step, 1ms MMU poll, 12ms non-WS rescue, 3.0ms IDLE->MED rescue (dispOff-guarded)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    uint32_t waitedUs = (nsNow > ns0) ? static_cast<uint32_t>((nsNow - ns0) / 1000ULL) : 1u;",
        "    uint32_t waitedUs = (nsNow > ns0) ? static_cast<uint32_t>((nsNow - ns0) / 1000ULL) : 1u;\n"
        "    const bool dispOffEnd = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "    if (!dispOffEnd && waitedUs >= 4500u) {\n"
        "        __atomic_store_n(&gMali.wsHeavyUntilNs, nsNow + 500000000ULL, __ATOMIC_RELAXED);\n"
        "        if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) < 2u) {\n"
        "            applyCpuDvfs(2u);\n"
        "            applyDramDvfs(2u);\n"
        "            thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));\n"
        "        }\n"
        "    }",
        "v20ah ws-display-sync heavy-blur BURST trigger (>=4.5ms, 500ms hold; 60fps video stays cool 948MHz)",
    )
    # (g) Trigger BURST immediately when any new app opens Tb375fcMali (shader compile + init!)
    fixed_txt = replace_exact(
        fixed_txt,
        "IOReturn Tb375fcMali::newUserClient(",
        "extern \"C\" void tb375fc_mali_note_ui_activity(void);\n\nIOReturn Tb375fcMali::newUserClient(",
        "newUserClient note_ui_activity decl",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    *handler = uc;\n    return kIOReturnSuccess;\n}\n\nbool Tb375fcMaliUserClient::initWithTask(",
        "    if (!uc->fIsWindowServer) {\n"
        "        tb375fc_mali_note_ui_activity();\n"
        "    }\n"
        "    *handler = uc;\n    return kIOReturnSuccess;\n}\n\nbool Tb375fcMaliUserClient::initWithTask(",
        "newUserClient app-launch BURST hook",
    )
    # (h) Assign strictly UNIQUE 4-bit CSG priorities across hardware slots 0..6 (15 for WindowServer,
    #     13..8 for slots 1..6) so Mali CSF v2.5 MCU endpoint allocator can NEVER split Compute vs
    #     Tiler+Fragment across two equal-priority CSGs and deadlock on REQ_RESOURCE (blk=5)!
    #     3-tier shader-core QoS partition:
    #       - WindowServer (backboardd, CSG[0], prio=15): 5/5 cores (F5/C5)
    #       - Foreground apps (SpringBoard, Bilibili, Settings, games): 4/5 cores (bgmaxf/bgmaxc=4)
    #       - Background wallpaper/widget/icon daemons (Poster/Widget/Wallpaper/iconservices/Chrono):
    #         1/5 core (daemonmax=1) so MercuryPosterExtension NEVER starves backboardd below 4/5 cores!
    fixed_txt = replace_exact(
        fixed_txt,
        "static inline void zeroNoDcZva(",
        "static inline bool procNameContains(const char *hay, const char *needle) {\n"
        "    if (!hay || !needle || !*needle) return false;\n"
        "    for (const char *h = hay; *h; ++h) {\n"
        "        const char *a = h;\n"
        "        const char *b = needle;\n"
        "        while (*a && *b && *a == *b) { ++a; ++b; }\n"
        "        if (*b == '\\0') return true;\n"
        "    }\n"
        "    return false;\n"
        "}\n\n"
        "static inline void zeroNoDcZva(",
        "procNameContains helper",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    static uint32_t sWsPrio = 0u, sBgMaxF = 0u;\n"
        "    if (sWsPrio == 0u) {\n"
        "        uint32_t p = 2u;\n"
        "        if (PE_parse_boot_argn(\"wsprio\", &p, sizeof(p)) && p >= 1u && p <= 3u) sWsPrio = p;\n"
        "        else sWsPrio = 2u;\n"
        "        uint32_t bf = 4u;\n"
        "        if (PE_parse_boot_argn(\"bgmaxf\", &bf, sizeof(bf)) && bf >= 1u && bf <= 5u) sBgMaxF = bf;\n"
        "        else sBgMaxF = 4u;\n"
        "    }\n"
        "    if (!client->fIsWindowServer && maxF > sBgMaxF) maxF = sBgMaxF;\n"
        "    grpPrio     = client->fIsWindowServer ? sWsPrio : 1u;",
        "    static uint32_t sWsPrio = 0u, sBgMaxF = 0u, sBgMaxC = 0u, sDaemonMax = 0u;\n"
        "    if (sWsPrio == 0u) {\n"
        "        uint32_t p = 15u;\n"
        "        if (PE_parse_boot_argn(\"wsprio\", &p, sizeof(p)) && p >= 1u && p <= 15u) sWsPrio = p;\n"
        "        else sWsPrio = 15u;\n"
        "        uint32_t bf = 5u;\n"
        "        if (PE_parse_boot_argn(\"bgmaxf\", &bf, sizeof(bf)) && bf >= 1u && bf <= 5u) sBgMaxF = bf;\n"
        "        else sBgMaxF = 5u;\n"
        "        uint32_t bc = 5u;\n"
        "        if (PE_parse_boot_argn(\"bgmaxc\", &bc, sizeof(bc)) && bc >= 1u && bc <= 5u) sBgMaxC = bc;\n"
        "        else sBgMaxC = 5u;\n"
        "        uint32_t dm = 2u;\n"
        "        if (PE_parse_boot_argn(\"daemonmax\", &dm, sizeof(dm)) && dm >= 1u && dm <= 5u) sDaemonMax = dm;\n"
        "        else sDaemonMax = 2u;\n"
        "    }\n"
        "    bool isBgDaemon = false;\n"
        "    bool isVisualDaemon = false;\n"
        "    if (!client->fIsWindowServer) {\n"
        "        const char *pn = client->fProcName;\n"
        "        /* v20ah (Phase 2B): Give Poster/Widget/Wallpaper 4 cores (F4/C4) at low CSF priority\n"
        "         * (1..6, strictly below backboardd=15 and foreground apps=9..14) so MercuryPosterExt\n"
        "         * finishes wallpaper transitions in <25ms instead of stalling 61-142.5ms on 1 core! */\n"
        "        isVisualDaemon =\n"
        "            procNameContains(pn, \"Poster\") ||\n"
        "            procNameContains(pn, \"Widget\") ||\n"
        "            procNameContains(pn, \"Wallpaper\");\n"
        "        isBgDaemon = isVisualDaemon ||\n"
        "            procNameContains(pn, \"Chrono\") ||\n"
        "            procNameContains(pn, \"MapKit\") ||\n"
        "            procNameContains(pn, \"Snapshot\") ||\n"
        "            procNameContains(pn, \"Thumbnail\") ||\n"
        "            procNameContains(pn, \"DockFolder\") ||\n"
        "            procNameContains(pn, \"iconservices\");\n"
        "        const uint32_t capF = isVisualDaemon ? 4u : (isBgDaemon ? sDaemonMax : sBgMaxF);\n"
        "        const uint32_t capC = isVisualDaemon ? 4u : (isBgDaemon ? sDaemonMax : sBgMaxC);\n"
        "        if (maxF > capF) maxF = capF;\n"
        "        if (maxC > capC) maxC = capC;\n"
        "        if (isBgDaemon && !isVisualDaemon && sDaemonMax == 1u) {\n"
        "            const uint64_t bgMask = (gMali.devInfo.shader_present & 0x110000ULL);\n"
        "            if (bgMask != 0ULL) {\n"
        "                allowC = bgMask;\n"
        "                allowF = bgMask;\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    if (csgSlot == 0u) {\n"
        "        grpPrio = sWsPrio;\n"
        "    } else if (isBgDaemon) {\n"
        "        /* Strictly unique 1..6 band for background daemons so they NEVER out-prioritize foreground apps (9..14) */\n"
        "        grpPrio = (csgSlot < 7u) ? (7u - csgSlot) : 1u;\n"
        "    } else {\n"
        "        uint32_t slotPrio = (csgSlot < 7u) ? (15u - csgSlot) : 8u;\n"
        "        if (slotPrio >= sWsPrio && sWsPrio > 1u) slotPrio = sWsPrio - 1u;\n"
        "        grpPrio = slotPrio;\n"
        "    }",
        "Unique 3-tier disjoint CSG priorities (WS=15, App=14..9, BgDaemon=6..1) + 3-tier QoS (WS=5, App=4, BgDaemon=1)",
    )
    # (i) Report 0xFFFFFFFF as csg_slot for unpinned non-WS clients so only WindowServer sees csg_slot == 0
    fixed_txt = replace_exact(
        fixed_txt,
        "        uint32_t reportedCsg = 0;\n"
        "        if (fIsWindowServer) {",
        "        uint32_t reportedCsg = fIsWindowServer ? 0u : 0xFFFFFFFFu;\n"
        "        if (fIsWindowServer) {",
        "Report non-zero csg_slot for unpinned non-WS clients",
    )
    # (j) MT6897 XNU homogeneous-pset P-core pinning (`cpu 0..3` = 1.7GHz Cortex-A510 E-cores,
    #     `cpu 4..6` = 2.2GHz Cortex-A715 P-cores, `cpu 7` = 2.4GHz Cortex-A715 Prime).
    #     Because XNU puts all 8 cores in `processor set 0 of type 0`, `THREAD_PRECEDENCE_POLICY`
    #     alone lets backboardd/SpringBoard/Settings land on A510 E-cores ~50% of wakeups (3.2-4.0x
    #     CPU slowdown: 1.5ms -> 4.2-5.4ms!). Bind critical UI/Metal threads strictly outside locks
    #     via XNU's `sysctl_thread_bind_cpuid(cpu)` once per thread lifetime:
    #       - backboardd GROUP_SUBMIT (_rtSubmitExecutor) -> cpu 7 (2.4GHz Prime A715)
    #       - backboardd CA/import/completion threads     -> cpu 6 (2.2GHz A715)
    #       - SpringBoard UI/Metal/SharedEvent threads    -> cpu 5 (2.2GHz A715)
    #       - Foreground App (Settings/Safari/etc)        -> cpu 4 (2.2GHz A715)
    #       - Background daemons stay unbound (free to run on A510 E-cores cpu 0..3).
    fixed_txt = replace_exact(
        fixed_txt,
        "    fIsWindowServer = (strcmp(fProcName, \"backboardd\") == 0 || strcmp(fProcName, \"WindowServer\") == 0);",
        "    fIsWindowServer = (strcmp(fProcName, \"backboardd\") == 0 || strcmp(fProcName, \"WindowServer\") == 0);\n"
        "    fIsSpringBoard  = (strcmp(fProcName, \"SpringBoard\") == 0);\n"
        "    fIsBgDaemon     = (!fIsWindowServer && !fIsSpringBoard && (\n"
        "        procNameContains(fProcName, \"Poster\") ||\n"
        "        procNameContains(fProcName, \"Widget\") ||\n"
        "        procNameContains(fProcName, \"Wallpaper\") ||\n"
        "        procNameContains(fProcName, \"Chrono\") ||\n"
        "        procNameContains(fProcName, \"MapKit\") ||\n"
        "        procNameContains(fProcName, \"Snapshot\") ||\n"
        "        procNameContains(fProcName, \"Thumbnail\") ||\n"
        "        procNameContains(fProcName, \"DockFolder\") ||\n"
        "        procNameContains(fProcName, \"iconservices\") ||\n"
        "        procNameContains(fProcName, \"ReportCrash\")));\n"
        "    for (uint32_t bi = 0; bi < 4u; ++bi) fBoundTh[bi] = THREAD_NULL;\n"
        "    fBoundNext = 0u;",
        "Tb375fcMaliUserClient classify SpringBoard/BgDaemon and init P-core bind cache",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "extern \"C\" void tb375fc_mali_note_ui_activity(void);\n\n"
        "IOReturn Tb375fcMali::newUserClient(",
        "extern \"C\" void tb375fc_mali_note_ui_activity(void);\n"
        "extern \"C\" uint32_t tb375fc_get_orient_state(void) __attribute__((weak));\n"
        "extern \"C\" int sysctl_thread_bind_cpuid(int cpuid);\n"
        "extern \"C\" int cpu_number(void);\n"
        "extern \"C\" volatile uint32_t sched_run_buckets[8];\n\n"
        "IOReturn Tb375fcMali::newUserClient(",
        "Declare sysctl_thread_bind_cpuid and cpu_number at file scope",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    if (!gMali.ready || !args) return kIOReturnNotReady;\n\n"
        "    switch (selector) {",
        "    if (!gMali.ready || !args) return kIOReturnNotReady;\n\n"
        "    if (!fIsBgDaemon && (selector == MALI_SEL_GROUP_SUBMIT || selector == MALI_SEL_FENCE_WAIT ||\n"
        "                         selector == MALI_SEL_BO_IMPORT_HOST || selector == MALI_SEL_BO_CREATE ||\n"
        "                         selector == MALI_SEL_DEV_QUERY || selector == MALI_SEL_GROUP_CREATE)) {\n"
        "        extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);\n"
        "        thread_t curTh = current_thread();\n"
        "        static thread_t sWsSubmitTh = THREAD_NULL;\n"
        "        static uint32_t sPcoreLogs = 0u;\n"
        "        if (fIsWindowServer && selector == MALI_SEL_GROUP_SUBMIT) {\n"
        "            if (__atomic_load_n(&sWsSubmitTh, __ATOMIC_RELAXED) != curTh) {\n"
        "                __atomic_store_n(&sWsSubmitTh, curTh, __ATOMIC_RELAXED);\n"
        "                int32_t imp = 63;\n"
        "                (void)thread_policy_set(curTh, 3u, &imp, 1u);\n"
        "                int c0 = cpu_number();\n"
        "                int brc = sysctl_thread_bind_cpuid(7);\n"
        "                if (__atomic_fetch_add(&sPcoreLogs, 1u, __ATOMIC_RELAXED) < 32u) {\n"
        "                    IOLog(\"Tb375fcMali: [pcore] proc=%s sel=%u role=ws-submit cpu %d->7(now=%d) rc=%d\\n\",\n"
        "                          fProcName, selector, c0, cpu_number(), brc);\n"
        "                }\n"
        "            }\n"
        "        } else if (fIsWindowServer || fIsSpringBoard) {\n"
        "            /* v20ah (Phase 2B): Do NOT hard-pin SpringBoard or fg-app threads to single CPU 4/5\n"
        "             * (which caused SpringBoard + mtkVblankFlipLoop + fg-app to pile onto CPU 5!).\n"
        "             * Keep imp=63 priority boost for backboardd & SpringBoard so XNU schedules them freely\n"
        "             * across all Big A715 cores (CPU 4..7) with zero single-core bottleneck! */\n"
        "            if (curTh != __atomic_load_n(&sWsSubmitTh, __ATOMIC_RELAXED)) {\n"
        "                bool seen = false;\n"
        "                for (uint32_t bi = 0u; bi < 4u; ++bi) {\n"
        "                    if (__atomic_load_n(&fBoundTh[bi], __ATOMIC_RELAXED) == curTh) { seen = true; break; }\n"
        "                }\n"
        "                if (!seen) {\n"
        "                    uint32_t slot = __atomic_fetch_add(&fBoundNext, 1u, __ATOMIC_RELAXED) & 3u;\n"
        "                    __atomic_store_n(&fBoundTh[slot], curTh, __ATOMIC_RELAXED);\n"
        "                    int32_t imp = 63;\n"
        "                    (void)thread_policy_set(curTh, 3u, &imp, 1u);\n"
        "                    if (__atomic_fetch_add(&sPcoreLogs, 1u, __ATOMIC_RELAXED) < 16u) {\n"
        "                        IOLog(\"Tb375fcMali: [pcore] proc=%s sel=%u role=%s prio=63 unbound(cpu=%d)\\n\",\n"
        "                              fProcName, selector, fIsWindowServer ? \"ws-aux\" : \"sb\", cpu_number());\n"
        "                    }\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "    }\n\n"
        "    switch (selector) {",
        "MT6897 v20ah ws-submit cpu7 + unbound imp=63 for ws-aux/SpringBoard (zero CPU5 pinning collision)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "IOLog(\"Tb375fcMali: CSG[%u] %s proc=%s as=%u q=%u db=%u ep=0x%x evicts=%u resumes=%u\\n\",\n"
        "                  csgSlot, started ? (resuming ? \"RESUMED\" : \"STARTED\") : \"START_TIMEOUT\",\n"
        "                  client->fProcName, asSlot, qCount, dbId,\n"
        "                  csgOut->status_endpoint_current, gMali.evictCount, gMali.resumeCount);",
        "IOLog(\"Tb375fcMali: CSG[%u] %s proc=%s as=%u q=%u db=%u prio=%u cores=F%u/C%u ep=0x%x evicts=%u resumes=%u\\n\",\n"
        "                  csgSlot, started ? (resuming ? \"RESUMED\" : \"STARTED\") : \"START_TIMEOUT\",\n"
        "                  client->fProcName, asSlot, qCount, dbId, grpPrio, maxF, maxC,\n"
        "                  csgOut->status_endpoint_current, gMali.evictCount, gMali.resumeCount);",
        "Log CSG prio and maxF/maxC on START/RESUME",
    )
    # (k) Instant GPU DVFS wakeup on touch/app-open AND idle-GPU submit (eliminates 10ms 265MHz
    #     cold-start GPU lag that turned seq=711 #00 into 12.16ms and seq=719 into 738MHz!).
    # (l) Cross-process GPU-written IOSurface 256-entry PA+seed ring (`gpuCleanRing`): when any
    #     Mali client imports an IOSurface RW and submits GPU work, record (pa0, size, seed).
    #     When backboardd imports that exact physical IOSurface at the exact same seed, return
    #     out->pad |= 2u so backboardd runs 0ms `dsb sy` instead of 16.45ms `dc cvac` over 21MB!
    fixed_txt = replace_exact(
        fixed_txt,
        "    volatile uint64_t lastSubmitNs;\n"
        "    volatile uint64_t lastTouchNs;\n"
        "};",
        "    volatile uint64_t lastSubmitNs;\n"
        "    volatile uint64_t prevSubmitNs;\n"
        "    volatile uint32_t fastSubStreak;\n"
        "    volatile uint64_t wsLastSubNs;\n"
        "    volatile uint64_t wsPrevSubNs;\n"
        "    volatile uint64_t wsMedUntilNs;\n"
        "    volatile uint64_t wsHeavyUntilNs;\n"
        "    volatile uint64_t gpuBoostUntilNs;\n"
        "    volatile uint64_t gpuGpmUntilNs;\n"
        "    volatile uint64_t nonWsLastSubNs;\n"
        "    volatile uint32_t nonWsFenceWaiters;\n"
        "    volatile uint64_t cpuBusyUntilNs;\n"
        "    volatile uint64_t lastTouchNs;\n"
        "    uint32_t dvfsWakeEv;\n"
        "    struct MaliGpuCleanEntry {\n"
        "        uint64_t pa0;\n"
        "        uint64_t size;\n"
        "        uint32_t seed;\n"
        "        uint32_t pad;\n"
        "    };\n"
        "    MaliGpuCleanEntry gpuCleanRing[256];\n"
        "    uint32_t gpuCleanHead;\n"
        "    uint32_t gpuCleanHits;\n"
        "};",
        "MaliHwState dvfsWakeEv and gpuCleanRing fields",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "struct MaliBoEntry {\n"
        "    bool                in_use;\n"
        "    bool                is_shared;\n"
        "    IOMemoryDescriptor *desc;\n"
        "    uint64_t            size;\n"
        "};",
        "struct MaliBoEntry {\n"
        "    bool                in_use;\n"
        "    bool                is_shared;\n"
        "    bool                is_host_rw;\n"
        "    bool                gpu_clean_published;\n"
        "    IOMemoryDescriptor *desc;\n"
        "    uint64_t            size;\n"
        "    uint64_t            pa0;\n"
        "    uint32_t            import_seed;\n"
        "};",
        "MaliBoEntry pa0/import_seed/is_host_rw fields",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    uint64_t        fSharedBytes;\n"
        "    char            fProcName[17];",
        "    uint64_t        fSharedBytes;\n"
        "    uint32_t        fMaxBoHandle;\n"
        "    bool            fIsSpringBoard;\n"
        "    bool            fIsBgDaemon;\n"
        "    uint32_t        fBoundNext;\n"
        "    thread_t        fBoundTh[4];\n"
        "    char            fProcName[17];",
        "Tb375fcMaliUserClient fMaxBoHandle and P-core bind cache fields",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            fBos[h].in_use = false;\n"
        "            fBos[h].is_shared = false;\n"
        "            fBos[h].desc = nullptr;\n"
        "            fBos[h].size = 0;",
        "            fBos[h].in_use = false;\n"
        "            fBos[h].is_shared = false;\n"
        "            fBos[h].is_host_rw = false;\n"
        "            fBos[h].gpu_clean_published = false;\n"
        "            fBos[h].desc = nullptr;\n"
        "            fBos[h].size = 0;\n"
        "            fBos[h].pa0 = 0;\n"
        "            fBos[h].import_seed = 0;",
        "BO_DESTROY clear gpuClean fields",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        IOLockLock(fLock);\n"
        "        uint32_t handle = 0;\n"
        "        for (uint32_t i = 1; i < kMaxClientBos; ++i) {\n"
        "            if (!fBos[i].in_use) {\n"
        "                fBos[i].in_use = true;\n"
        "                fBos[i].desc = desc;\n"
        "                fBos[i].size = sz;\n"
        "                handle = i;\n"
        "                break;\n"
        "            }\n"
        "        }\n"
        "        IOLockUnlock(fLock);\n"
        "        if (!handle) { desc->complete(); desc->release(); return kIOReturnNoResources; }\n"
        "        auto *out = static_cast<Tb375fcMaliBoCreateOut *>(args->structureOutput);\n"
        "        out->bo_handle = handle;\n"
        "        out->pad = isReadOnly ? 1u : 0u;\n"
        "        out->size = sz;",
        "        const bool hasSeed = (in->flags & 0x80000000u) != 0u;\n"
        "        const bool wantRw  = (in->flags & 0x40000000u) != 0u;\n"
        "        const uint32_t inSeed = in->flags & 0x1FFFFFFFu;\n"
        "        if (!fIsBgDaemon && sz >= (4ULL << 20)) {\n"
        "            tb375fc_mali_note_ui_activity();\n"
        "        }\n"
        "        uint64_t pa0 = 0ULL;\n"
        "        bool gpuClean = false;\n"
        "        if (hasSeed) {\n"
        "            IOByteCount segLen0 = 0;\n"
        "            pa0 = static_cast<uint64_t>(desc->getPhysicalSegment(0, &segLen0)) & ~4095ULL;\n"
        "            if (pa0 != 0ULL && gMali.lock) {\n"
        "                IOLockLock(gMali.lock);\n"
        "                for (uint32_t k = 0u; k < 256u; ++k) {\n"
        "                    const auto &ce = gMali.gpuCleanRing[k];\n"
        "                    if (ce.pa0 == pa0 && ce.size == sz && ce.seed == inSeed) {\n"
        "                        gpuClean = true;\n"
        "                        gMali.gpuCleanHits++;\n"
        "                        break;\n"
        "                    }\n"
        "                }\n"
        "                IOLockUnlock(gMali.lock);\n"
        "            }\n"
        "        }\n"
        "        IOLockLock(fLock);\n"
        "        uint32_t handle = 0;\n"
        "        for (uint32_t i = 1; i < kMaxClientBos; ++i) {\n"
        "            if (!fBos[i].in_use) {\n"
        "                fBos[i].in_use = true;\n"
        "                fBos[i].is_shared = false;\n"
        "                fBos[i].is_host_rw = (hasSeed && wantRw && !isReadOnly && pa0 != 0ULL);\n"
        "                fBos[i].gpu_clean_published = false;\n"
        "                fBos[i].desc = desc;\n"
        "                fBos[i].size = sz;\n"
        "                fBos[i].pa0 = pa0;\n"
        "                fBos[i].import_seed = inSeed;\n"
        "                if (i > fMaxBoHandle) fMaxBoHandle = i;\n"
        "                handle = i;\n"
        "                break;\n"
        "            }\n"
        "        }\n"
        "        IOLockUnlock(fLock);\n"
        "        if (!handle) { desc->complete(); desc->release(); return kIOReturnNoResources; }\n"
        "        auto *out = static_cast<Tb375fcMaliBoCreateOut *>(args->structureOutput);\n"
        "        out->bo_handle = handle;\n"
        "        out->pad = (isReadOnly ? 1u : 0u) | (gpuClean ? 2u : 0u);\n"
        "        out->size = sz;",
        "BO_IMPORT_HOST gpuCleanRing lookup and PA/seed tracking",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                __atomic_store_n(&gMali.lastSubmitNs, subNs, __ATOMIC_RELAXED);\n"
        "                /* GPU submit without touch raises only to Tier 1 (MED) — never locks Tier 2 burst! */\n"
        "                if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 0u) applyCpuDvfs(1u);\n"
        "                if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) == 0u) applyDramDvfs(1u);\n"
        "                wr32(gMali.maliReg.va, CSF_DOORBELL(dbId), 1u);",
        "                uint64_t prevSub = __atomic_exchange_n(&gMali.lastSubmitNs, subNs, __ATOMIC_RELAXED);\n"
        "                __atomic_store_n(&gMali.prevSubmitNs, prevSub, __ATOMIC_RELAXED);\n"
        "                uint64_t wsDt = 0ULL;\n"
        "                if (fIsWindowServer) {\n"
        "                    uint64_t prevWs = __atomic_exchange_n(&gMali.wsLastSubNs, subNs, __ATOMIC_RELAXED);\n"
        "                    __atomic_store_n(&gMali.wsPrevSubNs, prevWs, __ATOMIC_RELAXED);\n"
        "                    if (prevWs > 0ULL && subNs > prevWs) wsDt = subNs - prevWs;\n"
        "                }\n"
        "                /* v20m: Instant BURST wake on frame #1 of heavy WindowServer multi-pass UI frames\n"
        "                 * (stream_size >= 2048 B -> eliminates 11-15ms @ 264MHz drag-start stutter!), while\n"
        "                 * keeping tiny 13fps Home Clock ticks at IDLE 264MHz and NEVER boosting when dispOff=1. */\n"
        "                uint32_t totalStreamBytes = 0u;\n"
        "                for (uint32_t s = 0; s < scnt; ++s) totalStreamBytes += in->submits[s].stream_size;\n"
        "                const uint32_t wsStreamBytes = fIsWindowServer ? totalStreamBytes : 0u;\n"
        "                const uint64_t subDt = (prevSub > 0ULL && subNs > prevSub) ? (subNs - prevSub) : 1000000000ULL;\n"
        "                uint32_t streak = 0u;\n"
        "                if (subDt <= 45000000ULL) {\n"
        "                    streak = __atomic_add_fetch(&gMali.fastSubStreak, 1u, __ATOMIC_RELAXED);\n"
        "                } else if (subDt > 52000000ULL) {\n"
        "                    __atomic_store_n(&gMali.fastSubStreak, 0u, __ATOMIC_RELAXED);\n"
        "                }\n"
        "                const bool dispOffSub = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "                if (!fIsWindowServer && !fIsBgDaemon) {\n"
        "                    __atomic_store_n(&gMali.nonWsLastSubNs, subNs, __ATOMIC_RELAXED);\n"
        "                }\n"
        "                const uint64_t subTouchNs = __atomic_load_n(&gMali.lastTouchNs, __ATOMIC_RELAXED);\n"
        "                const bool subTouchRecent = (subTouchNs > 0ULL && subNs <= subTouchNs + 3500000000ULL);\n"
        "                /* v20ai: Hands-off steady 30/60fps video+danmaku emits ~4-6KB WS composite streams every frame;\n"
        "                 * keep touch/gesture bursts instant at >=3-4KB, while hands-off video stays cool 948MHz MED\n"
        "                 * unless a genuinely heavy >=10KB multi-pass blur frame arrives (or ws-display-sync >=4.5ms). */\n"
        "                const bool wsBurstTrigger = subTouchRecent\n"
        "                    ? (wsStreamBytes >= 4096u || (wsStreamBytes >= 3072u && wsDt <= 25000000ULL && streak >= 2u))\n"
        "                    : (wsStreamBytes >= 10240u);\n"
        "                if (!dispOffSub && fIsWindowServer && wsBurstTrigger) {\n"
        "                    __atomic_store_n(&gMali.wsHeavyUntilNs, subNs + 220000000ULL, __ATOMIC_RELAXED);\n"
        "                    const uint64_t gBoost = __atomic_load_n(&gMali.gpuBoostUntilNs, __ATOMIC_RELAXED);\n"
        "                    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) != 2u && (gBoost == 0ULL || subNs > gBoost)) applyCpuDvfs(2u);\n"
        "                    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) applyDramDvfs(2u);\n"
        "                    if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) < 2u) {\n"
        "                        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));\n"
        "                    }\n"
        "                } else if (!dispOffSub && !fIsWindowServer && !fIsBgDaemon && (totalStreamBytes >= 128u || subDt <= 30000000ULL)) {\n"
        "                    /* v20ah (Phase 2A): NEVER downgrade CPU TURBO->MED or spin IODelay(200) inside\n"
        "                     * GROUP_SUBMIT under schedLock+fLock! Keep cool MED GPU hold (948MHz@0.806V) for\n"
        "                     * 60fps video, raise CPU from IDLE->MED if sleeping, and let sustained >=150ms\n"
        "                     * heavy 3D (FENCE_WAIT >=12ms / sNonWsBusyTicks>=15) handle GPM 3.0 cleanly. */\n"
        "                    __atomic_store_n(&gMali.wsMedUntilNs, subNs + 180000000ULL, __ATOMIC_RELAXED);\n"
        "                    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 0u) {\n"
        "                        applyCpuDvfs(1u);\n"
        "                    }\n"
        "                    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) applyDramDvfs(2u);\n"
        "                    if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) == 0u) {\n"
        "                        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));\n"
        "                    }\n"
        "                } else if (!dispOffSub && (subDt <= 22000000ULL || (streak >= 3u && subDt <= 35000000ULL))) {\n"
        "                    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 0u) applyCpuDvfs(1u);\n"
        "                    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) == 0u) applyDramDvfs(1u);\n"
        "                    if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) == 0u) {\n"
        "                        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));\n"
        "                    }\n"
        "                }\n"
        "                wr32(gMali.maliReg.va, CSF_DOORBELL(dbId), 1u);",
        "v20ac GROUP_SUBMIT light-video MED vs heavy-3D BURST + GPM decoupling",
    )
    # (k2) v20ad FENCE_WAIT >=4ms GPM 3.0 immediate CPU-MED decoupling + per-call effMHz/lim diagnostic
    fixed_txt = replace_exact(
        fixed_txt,
        "        if (in->timeout_ns == 0) {\n"
        "            done = isDone();\n"
        "        } else {\n"
        "            uint64_t t0 = 0, tNow = 0, ns0 = 0, nsNow = 0;\n"
        "            clock_get_uptime(&t0);\n"
        "            absolutetime_to_nanoseconds(t0, &ns0);",
        "        struct NonWsWaitGuard {\n"
        "            bool active;\n"
        "            explicit NonWsWaitGuard(bool on) : active(on) {\n"
        "                if (active) __atomic_add_fetch(&gMali.nonWsFenceWaiters, 1u, __ATOMIC_RELAXED);\n"
        "            }\n"
        "            ~NonWsWaitGuard() {\n"
        "                if (active) __atomic_sub_fetch(&gMali.nonWsFenceWaiters, 1u, __ATOMIC_RELAXED);\n"
        "            }\n"
        "        };\n"
        "        NonWsWaitGuard nonWsGuard(in->timeout_ns != 0 && !fIsWindowServer && !fIsSpringBoard && !fIsBgDaemon);\n"
        "        uint64_t fwStartNs = 0ULL, fwStartCyc = 0ULL;\n"
        "        if (in->timeout_ns == 0) {\n"
        "            done = isDone();\n"
        "        } else {\n"
        "            uint64_t t0 = 0, tNow = 0, ns0 = 0, nsNow = 0;\n"
        "            clock_get_uptime(&t0);\n"
        "            absolutetime_to_nanoseconds(t0, &ns0);\n"
        "            fwStartNs = ns0;\n"
        "            fwStartCyc = readGpuCycles();",
        "v20ad FENCE_WAIT per-call start ns & cycle capture",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            uint32_t sleeps = 0;\n"
        "            while (!done) {\n"
        "                if (isDone()) { done = true; break; }\n"
        "                clock_get_uptime(&tNow);\n"
        "                absolutetime_to_nanoseconds(tNow, &nsNow);\n"
        "                if (nsNow >= deadlineNs) break;",
        "            uint32_t sleeps = 0;\n"
        "            uint64_t nextGpmRefreshNs = 0ULL;\n"
        "            while (!done) {\n"
        "                if (isDone()) { done = true; break; }\n"
        "                clock_get_uptime(&tNow);\n"
        "                absolutetime_to_nanoseconds(tNow, &nsNow);\n"
        "                if (nsNow >= deadlineNs) break;\n"
        "                if (!fIsWindowServer && !fIsSpringBoard && !fIsBgDaemon && nsNow > ns0 && (nsNow - ns0) >= 12000000ULL && nsNow >= nextGpmRefreshNs) {\n"
        "                    nextGpmRefreshNs = nsNow + 20000000ULL;\n"
        "                    const bool dispOffFw = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "                    const uint64_t tNsFw = __atomic_load_n(&gMali.lastTouchNs, __ATOMIC_RELAXED);\n"
        "                    const bool touchFreshFw = (tNsFw > 0ULL && nsNow <= tNsFw + 1500000000ULL);\n"
        "                    if (!dispOffFw) {\n"
        "                        __atomic_store_n(&gMali.gpuBoostUntilNs, nsNow + 400000000ULL, __ATOMIC_RELAXED);\n"
        "                        if (!touchFreshFw) {\n"
        "                            __atomic_store_n(&gMali.gpuGpmUntilNs, nsNow + 120000000ULL, __ATOMIC_RELAXED);\n"
        "                            if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) != 1u) applyCpuDvfs(1u);\n"
        "                        }\n"
        "                        if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) applyDramDvfs(2u);\n"
        "                        if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) < 2u) {\n"
        "                            thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));\n"
        "                        }\n"
        "                    }\n"
        "                }",
        "v20ah FENCE_WAIT >=12ms GPM 3.0 CPU decoupling (exempts SpringBoard & fresh touch; 1319MHz for heavy 3D)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            static uint32_t sOkLogCount = 0;\n"
        "            if (in->timeout_ns != 0 && sOkLogCount < 16u) {\n"
        "                sOkLogCount++;\n"
        "                uint32_t asSlot = static_cast<uint32_t>(slotIdx) + 1u;\n"
        "                uint32_t gpuFlt = rd32(gMali.maliReg.va, 0x003Cu);\n"
        "                uint32_t asFlt  = rd32(gMali.maliReg.va, AS_REG(asSlot, AS_FAULTSTATUS));\n"
        "                uint64_t endT = 0, endNs = 0;\n"
        "                clock_get_uptime(&endT);\n"
        "                absolutetime_to_nanoseconds(endT, &endNs);\n"
        "                uint64_t endCyc = readGpuCycles();\n"
        "                uint64_t stCyc  = __atomic_load_n(&gMali.lastSubmitCyc, __ATOMIC_RELAXED);\n"
        "                uint64_t stNs   = __atomic_load_n(&gMali.lastSubmitNs, __ATOMIC_RELAXED);\n"
        "                uint64_t dtUs   = (endNs > stNs) ? ((endNs - stNs) / 1000ULL) : 1ULL;\n"
        "                uint64_t dCyc   = (endCyc >= stCyc) ? (endCyc - stCyc) : 0ULL;\n"
        "                uint32_t effMhz = dtUs ? static_cast<uint32_t>(dCyc / dtUs) : 0u;\n"
        "                uint32_t gfCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU) : 0u;\n"
        "                uint32_t sfCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK) : 0u;\n"
        "                IOLog(\"Tb375fcMali: HW FENCE OK #%u proc=%s csg=%d seq=%llu gpuFlt=0x%x asFlt=0x%x | cyc=%llu/%lluus(%uMHz) gf=%u/%u sh=0x%x\\n\",\n"
        "                      sOkLogCount, fProcName, slotIdx, (unsigned long long)wantSeq, gpuFlt, asFlt,\n"
        "                      (unsigned long long)dCyc, (unsigned long long)dtUs, effMhz, gfCur, sfCur,\n"
        "                      rd32(gMali.maliReg.va, 0x0140u));\n"
        "            }",
        "            static uint32_t sOkLogCount = 0;\n"
        "            static uint32_t sHeavyLogCount = 0;\n"
        "            if (in->timeout_ns != 0 && (sOkLogCount < 16u || (!fIsWindowServer && sHeavyLogCount < 60u))) {\n"
        "                uint64_t endT = 0, endNs = 0;\n"
        "                clock_get_uptime(&endT);\n"
        "                absolutetime_to_nanoseconds(endT, &endNs);\n"
        "                uint64_t dtUs = (endNs > fwStartNs) ? ((endNs - fwStartNs) / 1000ULL) : 1ULL;\n"
        "                if (sOkLogCount < 16u || dtUs >= 20000ULL) {\n"
        "                    const uint32_t seqLog = (sOkLogCount < 16u) ? ++sOkLogCount : (100u + ++sHeavyLogCount);\n"
        "                    uint32_t asSlot = static_cast<uint32_t>(slotIdx) + 1u;\n"
        "                    uint32_t gpuFlt = rd32(gMali.maliReg.va, 0x003Cu);\n"
        "                    uint32_t asFlt  = rd32(gMali.maliReg.va, AS_REG(asSlot, AS_FAULTSTATUS));\n"
        "                    uint64_t endCyc = readGpuCycles();\n"
        "                    uint64_t dCyc   = (endCyc >= fwStartCyc) ? (endCyc - fwStartCyc) : 0ULL;\n"
        "                    uint32_t effMhz = dtUs ? static_cast<uint32_t>(dCyc / dtUs) : 0u;\n"
        "                    uint32_t gfCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU) : 0u;\n"
        "                    uint32_t sfCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_STACK) : 0u;\n"
        "                    uint32_t gvCur  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, GF_REG_VOLT_CUR_GPU) : 0u;\n"
        "                    uint32_t limSt  = gMali.gpuebDram.va ? rd32(gMali.gpuebDram.va, 0x120u) : 0u;\n"
        "                    uint32_t tl1    = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;\n"
        "                    uint32_t tl2    = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;\n"
        "                    IOLog(\"Tb375fcMali: HW FENCE OK #%u proc=%s csg=%d seq=%llu gpuFlt=0x%x asFlt=0x%x | cyc=%llu/%lluus(%uMHz) gf=%u/%u gv=%u lim=0x%x ct=%u tlim=%u/%u tc=%u\\n\",\n"
        "                          seqLog, fProcName, slotIdx, (unsigned long long)wantSeq, gpuFlt, asFlt,\n"
        "                          (unsigned long long)dCyc, (unsigned long long)dtUs, effMhz, gfCur, sfCur, gvCur,\n"
        "                          limSt, __atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED), tl1, tl2,\n"
        "                          __atomic_load_n(&gMali.cpuThermalCool, __ATOMIC_RELAXED));\n"
        "                }\n"
        "            }",
        "v20ac heavy non-WS FENCE_WAIT >=20ms effMHz/gf/sf/gv/tlim diagnostic",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        IOLockUnlock(fLock);\n"
        "        if (lockedSched) IOLockUnlock(gMali.schedLock);\n\n"
        "        auto *out = static_cast<Tb375fcMaliGroupSubmitOut *>(args->structureOutput);",
        "        MaliHwState::MaliGpuCleanEntry pubBuf[16];\n"
        "        uint32_t pubCnt = 0u;\n"
        "        if (g.hw_started && scnt > 0 && fMaxBoHandle > 0u) {\n"
        "            uint32_t hi = (fMaxBoHandle < kMaxClientBos) ? fMaxBoHandle : (kMaxClientBos - 1u);\n"
        "            for (uint32_t bi = 1u; bi <= hi && pubCnt < 16u; ++bi) {\n"
        "                if (fBos[bi].in_use && fBos[bi].is_host_rw && !fBos[bi].gpu_clean_published && fBos[bi].pa0 != 0ULL) {\n"
        "                    fBos[bi].gpu_clean_published = true;\n"
        "                    pubBuf[pubCnt].pa0 = fBos[bi].pa0;\n"
        "                    pubBuf[pubCnt].size = fBos[bi].size;\n"
        "                    pubBuf[pubCnt].seed = fBos[bi].import_seed;\n"
        "                    pubBuf[pubCnt].pad = 0u;\n"
        "                    pubCnt++;\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        IOLockUnlock(fLock);\n"
        "        if (lockedSched) IOLockUnlock(gMali.schedLock);\n"
        "        if (pubCnt > 0u && gMali.lock) {\n"
        "            IOLockLock(gMali.lock);\n"
        "            for (uint32_t pi = 0u; pi < pubCnt; ++pi) {\n"
        "                bool updated = false;\n"
        "                for (uint32_t k = 0u; k < 256u; ++k) {\n"
        "                    if (gMali.gpuCleanRing[k].pa0 == pubBuf[pi].pa0 && gMali.gpuCleanRing[k].size == pubBuf[pi].size) {\n"
        "                        gMali.gpuCleanRing[k].seed = pubBuf[pi].seed;\n"
        "                        updated = true;\n"
        "                        break;\n"
        "                    }\n"
        "                }\n"
        "                if (!updated) {\n"
        "                    gMali.gpuCleanRing[gMali.gpuCleanHead++ & 255u] = pubBuf[pi];\n"
        "                }\n"
        "            }\n"
        "            IOLockUnlock(gMali.lock);\n"
        "        }\n\n"
        "        auto *out = static_cast<Tb375fcMaliGroupSubmitOut *>(args->structureOutput);",
        "GROUP_SUBMIT publish GPU-written host RW BOs to gpuCleanRing outside fLock",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            const bool dispOff = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "            IOSleep(dispOff ? 50 : 10);",
        "            const bool dispOff = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "            assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&gMali.dvfsWakeEv),\n"
        "                                            THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,\n"
        "                                            dispOff ? 50000u : 10000u, 0, kMicrosecondScale);\n"
        "            thread_block(THREAD_CONTINUE_NULL);",
        "Interruptible DVFS worker wait (instant wake on touch/submit)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "extern \"C\" void tb375fc_mali_note_ui_activity(void) {\n"
        "    uint64_t t = 0, ns = 0;\n"
        "    clock_get_uptime(&t);\n"
        "    absolutetime_to_nanoseconds(t, &ns);\n"
        "    __atomic_store_n(&gMali.lastTouchNs, ns, __ATOMIC_RELAXED);\n"
        "    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) != 2u) {\n"
        "        applyCpuDvfs(2u);\n"
        "    }\n"
        "    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) {\n"
        "        applyDramDvfs(2u);\n"
        "    }\n"
        "}",
        "extern \"C\" void tb375fc_mali_note_ui_activity(void) {\n"
        "    uint64_t t = 0, ns = 0;\n"
        "    clock_get_uptime(&t);\n"
        "    absolutetime_to_nanoseconds(t, &ns);\n"
        "    __atomic_store_n(&gMali.lastTouchNs, ns, __ATOMIC_RELAXED);\n"
        "    /* v20i: Do not fight SLEEP while display is still OFF (prevents 17x entering SLEEP thrash). */\n"
        "    if (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u) {\n"
        "        return;\n"
        "    }\n"
        "    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) != 2u) {\n"
        "        applyCpuDvfs(2u);\n"
        "    }\n"
        "    if (__atomic_load_n(&gMali.dramTier, __ATOMIC_RELAXED) != 2u) {\n"
        "        applyDramDvfs(2u);\n"
        "    }\n"
        "    if (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) < 2u) {\n"
        "        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));\n"
        "    }\n"
        "}\n"
        "extern \"C\" void tb375fc_mali_note_vdec_activity(void) {\n"
        "    if (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u) return;\n"
        "    uint64_t t = 0, ns = 0;\n"
        "    clock_get_uptime(&t);\n"
        "    absolutetime_to_nanoseconds(t, &ns);\n"
        "    __atomic_store_n(&gMali.vdecActiveUntilNs, ns + 250000000ULL, __ATOMIC_RELAXED);\n"
        "    if (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 0u) {\n"
        "        thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));\n"
        "    }\n"
        "}",
        "v20i tb375fc_mali_note_ui_activity dispOff guard + instant GPU DVFS wakeup",
    )
    # (m) v18: Never allow a 5s-timed-out non-WS CSG (e.g. MapKit wedged on blk=1/sb=0x8 with ep=0x10404)
    #     to stay live on hardware holding the sole tiler & 4 shader cores forever (which starved CSG[6]
    #     bili-universal to ep=0x0/blk=5 -> black video and kept shRdy=0x30011 lit in IDLE!).
    #     On FENCE TIMEOUT for any non-WS CSG:
    #       1. If it holds endpoints (csgEpCur != 0) or faulted or sync-deadlocked -> TERMINATE & evict it.
    #       2. If it was starved (csgEpCur == 0) -> sweep & TERMINATE any other busy non-WS CSG hogging endpoints!
    fixed_txt = replace_exact(
        fixed_txt,
        "            /* Never leave a faulted or permanently SYNC_WAIT-deadlocked non-WS CSG wedged on hardware */\n"
        "            if ((anyFault || allSyncWaitIdle) && !fIsWindowServer) {\n"
        "                IOLockLock(gMali.schedLock);\n"
        "                if (gMali.slots[csgSlot].ownerClient == this &&\n"
        "                    gMali.slots[csgSlot].ownerGroupIdx == in->group_handle) {\n"
        "                    evictHwSlotLocked(csgSlot, true);\n"
        "                }\n"
        "                IOLockUnlock(gMali.schedLock);\n"
        "            }",
        "            /* v18: Never leave ANY 5s-timed-out non-WS CSG wedged on hardware holding tiler/cores,\n"
        "             * and if starved (ep==0), sweep any other busy non-WS CSG hogging endpoints! */\n"
        "            if (!fIsWindowServer) {\n"
        "                if (anyFault || allSyncWaitIdle || csgEpCur != 0u) {\n"
        "                    IOLockLock(gMali.schedLock);\n"
        "                    if (gMali.slots[csgSlot].ownerClient == this &&\n"
        "                        gMali.slots[csgSlot].ownerGroupIdx == in->group_handle) {\n"
        "                        IOLog(\"Tb375fcMali: [v18-recover] TERMINATING wedged CSG[%u] proc=%s ep=0x%x flt=%u sync=%u\\n\",\n"
        "                              csgSlot, fProcName, csgEpCur, anyFault ? 1u : 0u, allSyncWaitIdle ? 1u : 0u);\n"
        "                        evictHwSlotLocked(csgSlot, true);\n"
        "                    }\n"
        "                    IOLockUnlock(gMali.schedLock);\n"
        "                } else {\n"
        "                    IOLockLock(gMali.schedLock);\n"
        "                    uint32_t maxS = (gMali.csgCount > 0u && gMali.csgCount < kMaxHwSlots) ? gMali.csgCount : kMaxHwSlots;\n"
        "                    for (uint32_t s = 1u; s < maxS; ++s) {\n"
        "                        if (s == csgSlot) continue;\n"
        "                        Tb375fcMaliUserClient *other = gMali.slots[s].ownerClient;\n"
        "                        if (!other || other->fIsWindowServer) continue;\n"
        "                        if (isHwSlotIdleLocked(s)) continue;\n"
        "                        FwCsgControl *oc = getCsgCtrl(s);\n"
        "                        FwCsgOutput  *oo = oc ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(oc->output_va)) : nullptr;\n"
        "                        uint32_t oep = 0u;\n"
        "                        if (oo) { cacheFlushRange(oo, sizeof(*oo)); oep = oo->status_endpoint_current; }\n"
        "                        if (oep != 0u) {\n"
        "                            IOLog(\"Tb375fcMali: [v18-recover] STARVATION-EVICT CSG[%u] proc=%s ep=0x%x (unblocking CSG[%u] proc=%s)\\n\",\n"
        "                                  s, other->fProcName, oep, csgSlot, fProcName);\n"
        "                            evictHwSlotLocked(s, true);\n"
        "                        }\n"
        "                    }\n"
        "                    IOLockUnlock(gMali.schedLock);\n"
        "                }\n"
        "            }",
        "v18 unconditional wedged-CSG termination and starvation sweeper on FENCE TIMEOUT",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "extern \"C\" uint64_t tb375fc_mali_ws_submitted_seq(void);",
        "extern \"C\" uint32_t tb375fc_mali_cur_gpu_mhz(void);\n"
        "extern \"C\" uint32_t tb375fc_mali_cur_gpu_mhz(void) {\n"
        "    if (!gMali.gpuebDram.va) return 0u;\n"
        "    uint32_t khz = rd32(gMali.gpuebDram.va, GF_REG_FREQ_CUR_GPU);\n"
        "    return (khz + 500u) / 1000u;\n"
        "}\n\n"
        "extern \"C\" uint64_t tb375fc_mali_ws_submitted_seq(void);",
        "v19 export tb375fc_mali_cur_gpu_mhz() for real-time display FPS HUD",
    )
    # (n) v20: Dynamic Mali CSF CS_TILER_OOM (BIT(26)) handler matching upstream Linux panthor_sched.c +
    #     panthor_heap.c! Eliminates ALL 5-second MapKit / MercuryPosterExtension / WidgetRenderer
    #     tiler-heap OOM hangs and permanent wrc=-6 shadow BO poisoning!
    fixed_txt = replace_exact(
        fixed_txt,
        "    uint32_t fault;\n"
        "    uint32_t fatal;\n"
        "    uint64_t fault_info;\n"
        "    uint64_t fatal_info;\n"
        "};",
        "    uint32_t fault;\n"
        "    uint32_t fatal;\n"
        "    uint64_t fault_info;\n"
        "    uint64_t fatal_info;\n"
        "    uint32_t reserved3[10];\n"
        "    uint32_t heap_vt_start;\n"
        "    uint32_t heap_vt_end;\n"
        "    uint32_t reserved4;\n"
        "    uint32_t heap_frag_end;\n"
        "    uint64_t heap_address;\n"
        "};\n"
        "constexpr uint32_t CS_TILER_OOM = (1u << 26);\n"
        "constexpr uint32_t kMaxExtraHeapChunks = 64u;",
        "v20k FwCsOutput panthor heap fields + CS_TILER_OOM constant (64 extra chunks for Maps 3D)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    uint64_t *l0Va;\n"
        "    uint64_t nextInternalVa;\n"
        "};",
        "    uint64_t *l0Va;\n"
        "    uint64_t nextInternalVa;\n"
        "    uint64_t faultQuarantineUntilNs;\n"
        "    uint32_t heapChunkSize;\n"
        "    uint32_t heapExtraCount;\n"
        "    IOBufferMemoryDescriptor *heapExtraDescs[kMaxExtraHeapChunks];\n"
        "};",
        "v20h MaliVm dynamic extra tiler heap chunk tracking + faultQuarantineUntilNs",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    vm->ptChunksAlloc = 0;\n"
        "    vm->ptPagesUsed = 0;",
        "    for (uint32_t hc = 0; hc < kMaxExtraHeapChunks; ++hc) {\n"
        "        if (vm->heapExtraDescs[hc]) {\n"
        "            vm->heapExtraDescs[hc]->complete();\n"
        "            vm->heapExtraDescs[hc]->release();\n"
        "            vm->heapExtraDescs[hc] = nullptr;\n"
        "        }\n"
        "    }\n"
        "    vm->heapExtraCount = 0;\n"
        "    vm->heapChunkSize = 0;\n"
        "    vm->faultQuarantineUntilNs = 0;\n"
        "    vm->ptChunksAlloc = 0;\n"
        "    vm->ptPagesUsed = 0;",
        "v20 vmFreeStorage free dynamically grown tiler heap chunks",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        if (fIsWindowServer) {\n"
        "            if (cnt < 16u) cnt = 16u;\n"
        "            if (cnt > 24u) cnt = 24u;\n"
        "        } else {\n"
        "            if (cnt < 4u) cnt = 4u;\n"
        "            if (cnt > 8u) cnt = 8u;\n"
        "        }",
        "        if (fIsWindowServer) {\n"
        "            if (cnt < 16u) cnt = 16u;\n"
        "            if (cnt > 24u) cnt = 24u;\n"
        "        } else {\n"
        "            if (cnt < 12u) cnt = 12u;\n"
        "            if (cnt > 24u) cnt = 24u;\n"
        "        }",
        "v20ai raise non-WS initial tiler heap chunks 12..24 (24MiB -> eliminates MercuryPosterExt tiler-oom)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        uint64_t baseVa = vm.nextInternalVa;\n"
        "        vm.nextInternalVa += (totalSz + 0xFFFFFULL) & ~0xFFFFFULL;",
        "        vm.heapChunkSize = chunkSz;\n"
        "        uint64_t baseVa = vm.nextInternalVa;\n"
        "        vm.nextInternalVa += (totalSz + 0xFFFFFULL) & ~0xFFFFFULL;",
        "v20 record vm.heapChunkSize in TILER_HEAP_CREATE",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    IOLockUnlock(gMali.schedLock);\n"
        "    return true;\n"
        "}\n\n"
        "} // namespace",
        "    IOLockUnlock(gMali.schedLock);\n"
        "    return true;\n"
        "}\n\n"
        "/* v20: Service Mali CSF CS_TILER_OOM (BIT(26)) per Linux panthor_sched.c + panthor_heap.c:\n"
        " * allocate a fresh pageable chunkSz BO in client->fTask, zero its 64B header, map into VM,\n"
        " * flush AS, write encoded (va | (chunkSz >> 12)) to csIn->heap_start/end, ack bit 26 in\n"
        " * csIn->req, and ring CSG doorbell + DB0! Lock order: slotLock -> gMali.lock (never fLock). */\n"
        "static bool serviceGroupTilerOom(Tb375fcMaliUserClient *client, uint32_t grpHandle) {\n"
        "    if (!client || !gMali.sharedIfaceVa || grpHandle == 0u || grpHandle >= kMaxClientGroups) return false;\n"
        "    int32_t slotIdx = __atomic_load_n(&client->fGroups[grpHandle].hw_slot, __ATOMIC_ACQUIRE);\n"
        "    if (slotIdx < 0 || slotIdx >= static_cast<int32_t>(kMaxHwSlots)) return false;\n"
        "    const uint32_t csgSlot = static_cast<uint32_t>(slotIdx);\n"
        "    IOLock *slotLock = (client->fIsWindowServer && csgSlot == 0u && gMali.wsLock) ? gMali.wsLock : gMali.schedLock;\n"
        "    uint32_t oomMask = 0u;\n"
        "    uint32_t vmId = 0u;\n"
        "    uint32_t qCount = 0u;\n"
        "    uint32_t vtS[MALI_MAX_QUEUES_PER_GROUP] = {}, vtE[MALI_MAX_QUEUES_PER_GROUP] = {}, fragE[MALI_MAX_QUEUES_PER_GROUP] = {};\n"
        "    IOLockLock(slotLock);\n"
        "    if (gMali.slots[csgSlot].ownerClient == client && gMali.slots[csgSlot].ownerGroupIdx == grpHandle) {\n"
        "        vmId = gMali.slots[csgSlot].ownerVmIdx;\n"
        "        qCount = client->fGroups[grpHandle].queue_count;\n"
        "        if (qCount > MALI_MAX_QUEUES_PER_GROUP) qCount = MALI_MAX_QUEUES_PER_GROUP;\n"
        "        for (uint32_t q = 0u; q < qCount; ++q) {\n"
        "            FwCsControl *cc = getCsCtrl(csgSlot, q);\n"
        "            FwCsInput   *ci = cc ? reinterpret_cast<FwCsInput  *>(fwVaToCpu(cc->input_va))  : nullptr;\n"
        "            FwCsOutput  *co = cc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(cc->output_va)) : nullptr;\n"
        "            if (!ci || !co) continue;\n"
        "            cacheFlushRange(co, sizeof(*co));\n"
        "            if (((co->ack ^ ci->req) & CS_TILER_OOM) != 0u) {\n"
        "                oomMask |= (1u << q);\n"
        "                vtS[q]   = co->heap_vt_start;\n"
        "                vtE[q]   = co->heap_vt_end;\n"
        "                fragE[q] = co->heap_frag_end;\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    IOLockUnlock(slotLock);\n"
        "    if (oomMask == 0u || vmId == 0u || vmId >= kMaxClientVms) return false;\n"
        "    bool servicedAny = false;\n"
        "    for (uint32_t q = 0u; q < qCount; ++q) {\n"
        "        if ((oomMask & (1u << q)) == 0u) continue;\n"
        "        uint32_t chunkSz = 2u * 1024u * 1024u;\n"
        "        bool canGrow = false;\n"
        "        const uint32_t maxExtra = client->fIsBgDaemon ? 8u : kMaxExtraHeapChunks;\n"
        "        IOLockLock(client->fLock);\n"
        "        if (client->fVms && client->fVms[vmId].in_use) {\n"
        "            if (client->fVms[vmId].heapChunkSize >= 128u * 1024u) chunkSz = client->fVms[vmId].heapChunkSize;\n"
        "            canGrow = (client->fVms[vmId].heapExtraCount < maxExtra);\n"
        "        }\n"
        "        IOLockUnlock(client->fLock);\n"
        "        uint64_t chunkVa = 0ULL;\n"
        "        uint32_t extraNow = 0u;\n"
        "        if (canGrow) {\n"
        "            IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithOptions(\n"
        "                client->fTask, kIODirectionInOut | kIOMemoryPageable, chunkSz, 4096);\n"
        "            if (desc && desc->prepare() == kIOReturnSuccess) {\n"
        "                IOMemoryMap *kmap = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere);\n"
        "                if (kmap) {\n"
        "                    uint8_t *cpu = reinterpret_cast<uint8_t *>(kmap->getVirtualAddress());\n"
        "                    if (cpu) {\n"
        "                        memset(cpu, 0, 4096);\n"
        "                        cacheFlushRange(cpu, 4096);\n"
        "                    }\n"
        "                    kmap->release();\n"
        "                    IOLockLock(client->fLock);\n"
        "                    if (client->fVms && client->fVms[vmId].in_use &&\n"
        "                        client->fVms[vmId].heapExtraCount < maxExtra) {\n"
        "                        MaliVm &vm = client->fVms[vmId];\n"
        "                        uint64_t va = vm.nextInternalVa;\n"
        "                        vm.nextInternalVa += (static_cast<uint64_t>(chunkSz) + 0xFFFFFULL) & ~0xFFFFFULL;\n"
        "                        if (vmMapRange(&vm, va, desc, 0ULL, chunkSz / 4096ULL, MALI_VM_MAP_NOEXEC)) {\n"
        "                            vm.heapExtraDescs[vm.heapExtraCount++] = desc;\n"
        "                            extraNow = vm.heapExtraCount;\n"
        "                            chunkVa = va;\n"
        "                            desc = nullptr;\n"
        "                        }\n"
        "                    }\n"
        "                    IOLockUnlock(client->fLock);\n"
        "                }\n"
        "                if (desc) { desc->complete(); desc->release(); }\n"
        "            } else if (desc) {\n"
        "                desc->release();\n"
        "            }\n"
        "        }\n"
        "        IOLockLock(slotLock);\n"
        "        if (gMali.slots[csgSlot].ownerClient == client && gMali.slots[csgSlot].ownerGroupIdx == grpHandle) {\n"
        "            if (chunkVa != 0ULL) {\n"
        "                IOLockLock(gMali.lock);\n"
        "                hwFlushAs(csgSlot + 1u, true);\n"
        "                IOLockUnlock(gMali.lock);\n"
        "            }\n"
        "            FwGlobalControl *glbCtrl = reinterpret_cast<FwGlobalControl *>(gMali.sharedIfaceVa);\n"
        "            FwGlobalInput   *glbIn   = glbCtrl ? reinterpret_cast<FwGlobalInput  *>(fwVaToCpu(glbCtrl->input_va))  : nullptr;\n"
        "            FwGlobalOutput  *glbOut  = glbCtrl ? reinterpret_cast<FwGlobalOutput *>(fwVaToCpu(glbCtrl->output_va)) : nullptr;\n"
        "            FwCsgControl    *csgCtrl = getCsgCtrl(csgSlot);\n"
        "            FwCsgInput      *csgIn   = csgCtrl ? reinterpret_cast<FwCsgInput  *>(fwVaToCpu(csgCtrl->input_va))  : nullptr;\n"
        "            FwCsgOutput     *csgOut  = csgCtrl ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(csgCtrl->output_va)) : nullptr;\n"
        "            FwCsControl     *csCtrl  = getCsCtrl(csgSlot, q);\n"
        "            FwCsInput       *csIn    = csCtrl  ? reinterpret_cast<FwCsInput   *>(fwVaToCpu(csCtrl->input_va))   : nullptr;\n"
        "            FwCsOutput      *csOut   = csCtrl  ? reinterpret_cast<FwCsOutput  *>(fwVaToCpu(csCtrl->output_va))  : nullptr;\n"
        "            if (glbIn && glbOut && csgIn && csgOut && csIn && csOut) {\n"
        "                cacheFlushRange(csOut, sizeof(*csOut));\n"
        "                if (((csOut->ack ^ csIn->req) & CS_TILER_OOM) != 0u) {\n"
        "                    const uint64_t enc = (chunkVa != 0ULL)\n"
        "                        ? ((chunkVa & ~4095ULL) | (static_cast<uint64_t>(chunkSz) >> 12)) : 0ULL;\n"
        "                    csIn->heap_start = enc;\n"
        "                    csIn->heap_end   = enc;\n"
        "                    csIn->req        = (csIn->req & ~CS_TILER_OOM) | (csOut->ack & CS_TILER_OOM);\n"
        "                    cacheFlushRange(csIn, sizeof(*csIn));\n"
        "                    cacheFlushRange(csgOut, sizeof(*csgOut));\n"
        "                    csgIn->doorbell_req = csgOut->doorbell_ack ^ (1u << q);\n"
        "                    cacheFlushRange(csgIn, sizeof(*csgIn));\n"
        "                    IOLockLock(gMali.lock);\n"
        "                    cacheFlushRange(glbOut, sizeof(*glbOut));\n"
        "                    glbIn->doorbell_req = glbOut->doorbell_ack ^ (1u << csgSlot);\n"
        "                    cacheFlushRange(glbIn, sizeof(*glbIn));\n"
        "                    wr32(gMali.maliReg.va, CSF_DOORBELL(0), 1u);\n"
        "                    IOLockUnlock(gMali.lock);\n"
        "                    servicedAny = true;\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        IOLockUnlock(slotLock);\n"
        "        static uint32_t sOomLogs = 0u;\n"
        "        if (__atomic_fetch_add(&sOomLogs, 1u, __ATOMIC_RELAXED) < 48u) {\n"
        "            IOLog(\"Tb375fcMali: [tiler-oom] proc=%s csg=%u q=%u +%uKB va=0x%llx (%u/%u vt=%u..%u frag=%u)\\n\",\n"
        "                  client->fProcName, csgSlot, q, chunkVa ? (chunkSz >> 10) : 0u,\n"
        "                  (unsigned long long)chunkVa, extraNow, kMaxExtraHeapChunks, vtS[q], vtE[q], fragE[q]);\n"
        "        }\n"
        "    }\n"
        "    return servicedAny;\n"
        "}\n\n"
        "/* v20h: Rescue WindowServer (backboardd) when any non-WS CSG stalls on CS_FAULT/CS_FATAL or\n"
        " * when a background daemon hogs the sole Mali-G615 Tiler for >12ms during a display frame! */\n"
        "static void sweepStalledNonWsForWs(uint64_t nowNs) {\n"
        "    if (!gMali.ready || !gMali.schedLock || !gMali.sharedIfaceVa) return;\n"
        "    IOLockLock(gMali.schedLock);\n"
        "    uint32_t maxS = (gMali.csgCount > 0u && gMali.csgCount < kMaxHwSlots) ? gMali.csgCount : kMaxHwSlots;\n"
        "    for (uint32_t s = 1u; s < maxS; ++s) {\n"
        "        Tb375fcMaliUserClient *other = gMali.slots[s].ownerClient;\n"
        "        if (!other || other->fIsWindowServer) continue;\n"
        "        uint32_t grpIdx = gMali.slots[s].ownerGroupIdx;\n"
        "        uint32_t vmIdx  = gMali.slots[s].ownerVmIdx;\n"
        "        FwCsgControl *oc = getCsgCtrl(s);\n"
        "        FwCsgOutput  *oo = oc ? reinterpret_cast<FwCsgOutput *>(fwVaToCpu(oc->output_va)) : nullptr;\n"
        "        uint32_t oep = 0u;\n"
        "        if (oo) { cacheFlushRange(oo, sizeof(*oo)); oep = oo->status_endpoint_current; }\n"
        "        bool hasCsFault = false;\n"
        "        uint32_t fltVal = 0u, ftlVal = 0u;\n"
        "        uint32_t qc = 1u;\n"
        "        if (other->fGroups && grpIdx > 0u && grpIdx < kMaxClientGroups) {\n"
        "            qc = other->fGroups[grpIdx].queue_count;\n"
        "            if (qc > MALI_MAX_QUEUES_PER_GROUP) qc = MALI_MAX_QUEUES_PER_GROUP;\n"
        "        }\n"
        "        for (uint32_t q = 0u; q < qc; ++q) {\n"
        "            FwCsControl *cc = getCsCtrl(s, q);\n"
        "            FwCsOutput  *co = cc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(cc->output_va)) : nullptr;\n"
        "            if (!co) continue;\n"
        "            cacheFlushRange(co, sizeof(*co));\n"
        "            if (co->fault != 0u || co->fatal != 0u) {\n"
        "                hasCsFault = true;\n"
        "                fltVal = co->fault;\n"
        "                ftlVal = co->fatal;\n"
        "                break;\n"
        "            }\n"
        "        }\n"
        "        const bool bgHoldingTiler = (other->fIsBgDaemon && ((oep & 0x10000u) != 0u));\n"
        "        if (hasCsFault || bgHoldingTiler) {\n"
        "            IOLog(\"Tb375fcMali: [v20h-ws-rescue] TERMINATING CSG[%u] proc=%s ep=0x%x flt=0x%x ftl=0x%x bgTiler=%u\\n\",\n"
        "                  s, other->fProcName, oep, fltVal, ftlVal, bgHoldingTiler ? 1u : 0u);\n"
        "            if (other->fLock && other->fVms && vmIdx > 0u && vmIdx < kMaxClientVms) {\n"
        "                IOLockLock(other->fLock);\n"
        "                if (other->fVms[vmIdx].in_use && hasCsFault) {\n"
        "                    other->fVms[vmIdx].faultQuarantineUntilNs = nowNs + 2000000000ULL;\n"
        "                    other->fVms[vmIdx].faultRecoveries = 0u;\n"
        "                }\n"
        "                IOLockUnlock(other->fLock);\n"
        "            }\n"
        "            evictHwSlotLocked(s, true);\n"
        "        }\n"
        "    }\n"
        "    IOLockUnlock(gMali.schedLock);\n"
        "}\n\n"
        "} // namespace",
        "v20h serviceGroupTilerOom + sweepStalledNonWsForWs",
    )
    # (o) v20h hard Mali CSF isolation:
    #     1. Fast <=20ms CSG_STATE_TERMINATE in evictHwSlotLocked that actively clears/unlocks
    #        re-faulting AS bits during termination AND right after hwDisableAs (kills 435ms stall!).
    #     2. Lower runaway non-WS MMU fault termination threshold 8 -> 4 + set 2s VM fault quarantine.
    #     3. Reject GROUP_SUBMIT during 2s VM fault quarantine BEFORE re-loading CSG onto hardware.
    #     4. Poll MMU_INT_RAWSTAT every ~1ms (5 sleeps) AND detect CS_FAULT/CS_FATAL every ~2ms in FENCE_WAIT.
    fixed_txt = replace_exact(
        fixed_txt,
        "                for (int ms = 0; ms < 200; ++ms) {\n"
        "                    cacheFlushRange(csgOut, sizeof(*csgOut));\n"
        "                    if ((csgOut->ack & CSG_STATE_MASK) == CSG_STATE_TERMINATE) break;\n"
        "                    if (ms < 5) IODelay(100);\n"
        "                    else        IOSleep(1);\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "    }\n\n"
        "    /* 3. Disable hardware AS so MMU holds no stale page-table reference */\n"
        "    hwDisableAs(asSlot);",
        "                for (int it = 0; it < 40; ++it) {\n"
        "                    if (gMali.maliReg.va && (rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & (1u << asSlot)) != 0u) {\n"
        "                        wr32(gMali.maliReg.va, MMU_INT_CLEAR, (1u << asSlot));\n"
        "                        wr32(gMali.maliReg.va, AS_REG(asSlot, AS_COMMAND), AS_CMD_UNLOCK);\n"
        "                    }\n"
        "                    cacheFlushRange(csgOut, sizeof(*csgOut));\n"
        "                    if ((csgOut->ack & CSG_STATE_MASK) == CSG_STATE_TERMINATE) break;\n"
        "                    if (it < 5) IODelay(100);\n"
        "                    else        maliShortSleepUs(500u);\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "    }\n\n"
        "    /* 3. Disable hardware AS so MMU holds no stale page-table reference */\n"
        "    hwDisableAs(asSlot);\n"
        "    if (gMali.maliReg.va && (rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & (1u << asSlot)) != 0u) {\n"
        "        wr32(gMali.maliReg.va, MMU_INT_CLEAR, (1u << asSlot));\n"
        "        wr32(gMali.maliReg.va, AS_REG(asSlot, AS_COMMAND), AS_CMD_UNLOCK);\n"
        "    }",
        "v20h fast <=20ms CSG_STATE_TERMINATE with live AS_CMD_UNLOCK (kills 435ms ws-sync stall)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        /* Terminate runaway non-WindowServer CSGs that keep faulting */\n"
        "        if (owner && !owner->fIsWindowServer && vmRecs >= 8u && slot.ownerClient == owner) {\n"
        "            IOLog(\"Tb375fcMali: terminating runaway faulting proc=%s on csg=%u (faults=%u)\\n\",\n"
        "                  proc, csgSlot, vmRecs);\n"
        "            evictHwSlotLocked(csgSlot, true);\n"
        "        }",
        "        /* v20h: Terminate runaway non-WindowServer CSGs at >=4 faults + 2s VM quarantine */\n"
        "        if (owner && !owner->fIsWindowServer && vmRecs >= 4u && slot.ownerClient == owner) {\n"
        "            uint64_t qT = 0, qNs = 0;\n"
        "            clock_get_uptime(&qT);\n"
        "            absolutetime_to_nanoseconds(qT, &qNs);\n"
        "            if (owner->fLock && owner->fVms && vmIdx > 0u && vmIdx < kMaxClientVms) {\n"
        "                IOLockLock(owner->fLock);\n"
        "                if (owner->fVms[vmIdx].in_use) {\n"
        "                    owner->fVms[vmIdx].faultQuarantineUntilNs = qNs + 2000000000ULL;\n"
        "                    owner->fVms[vmIdx].faultRecoveries = 0u;\n"
        "                }\n"
        "                IOLockUnlock(owner->fLock);\n"
        "            }\n"
        "            IOLog(\"Tb375fcMali: terminating runaway faulting proc=%s on csg=%u (faults=%u, 2s quarantine)\\n\",\n"
        "                  proc, csgSlot, vmRecs);\n"
        "            evictHwSlotLocked(csgSlot, true);\n"
        "        }",
        "v20h runaway MMU fault cutoff 4 + 2s VM quarantine",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        uint32_t scnt = in->submit_count;\n"
        "        if (scnt > MALI_MAX_SUBMITS_PER_CALL) scnt = MALI_MAX_SUBMITS_PER_CALL;\n\n"
        "        /* Fast path for WindowServer's permanently pinned Slot 0 (CSG0/AS1/DB1):",
        "        uint32_t scnt = in->submit_count;\n"
        "        if (scnt > MALI_MAX_SUBMITS_PER_CALL) scnt = MALI_MAX_SUBMITS_PER_CALL;\n"
        "        if (!fIsWindowServer) {\n"
        "            bool quarantined = false;\n"
        "            IOLockLock(fLock);\n"
        "            if (fGroups && fGroups[in->group_handle].in_use) {\n"
        "                uint32_t qVmId = fGroups[in->group_handle].vm_id;\n"
        "                if (fVms && qVmId > 0u && qVmId < kMaxClientVms && fVms[qVmId].in_use &&\n"
        "                    fVms[qVmId].faultQuarantineUntilNs != 0ULL) {\n"
        "                    uint64_t qt = 0, qns = 0;\n"
        "                    clock_get_uptime(&qt);\n"
        "                    absolutetime_to_nanoseconds(qt, &qns);\n"
        "                    if (qns < fVms[qVmId].faultQuarantineUntilNs) quarantined = true;\n"
        "                    else fVms[qVmId].faultQuarantineUntilNs = 0ULL;\n"
        "                }\n"
        "            }\n"
        "            IOLockUnlock(fLock);\n"
        "            if (quarantined) {\n"
        "                static uint32_t sQuarLogs = 0u;\n"
        "                if (__atomic_fetch_add(&sQuarLogs, 1u, __ATOMIC_RELAXED) < 16u) {\n"
        "                    IOLog(\"Tb375fcMali: [v20h-quarantine] rejecting submit proc=%s grp=%u\\n\", fProcName, in->group_handle);\n"
        "                }\n"
        "                return kIOReturnAborted;\n"
        "            }\n"
        "        }\n\n"
        "        /* Fast path for WindowServer's permanently pinned Slot 0 (CSG0/AS1/DB1):",
        "v20h reject runaway faulting non-WS GROUP_SUBMIT during 2s quarantine",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                if ((++sleeps % 100u) == 0u &&\n"
        "                    (rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & 0xFEu) != 0u) {\n"
        "                    checkAndRecoverMmuFaults(\"fence-wait\");\n"
        "                    if (isDone()) { done = true; break; }\n"
        "                }",
        "                ++sleeps;\n"
        "                if ((sleeps % 5u) == 0u) {\n"
        "                    if ((rd32(gMali.maliReg.va, MMU_INT_RAWSTAT) & 0xFEu) != 0u) {\n"
        "                        checkAndRecoverMmuFaults(\"fence-wait\");\n"
        "                        if (isDone()) { done = true; break; }\n"
        "                    }\n"
        "                    if (serviceGroupTilerOom(this, in->group_handle)) {\n"
        "                        if (isDone()) { done = true; break; }\n"
        "                    }\n"
        "                }\n"
        "                if (!fIsWindowServer && (sleeps % 10u) == 0u) {\n"
        "                    bool csFaulted = false;\n"
        "                    uint32_t fltQ = 0u, fltC = 0u, ftlC = 0u;\n"
        "                    uint64_t fltI = 0ULL, ftlI = 0ULL;\n"
        "                    IOLockLock(gMali.schedLock);\n"
        "                    uint32_t csSlot = static_cast<uint32_t>(slotIdx);\n"
        "                    if (csSlot < kMaxHwSlots && gMali.slots[csSlot].ownerClient == this &&\n"
        "                        gMali.slots[csSlot].ownerGroupIdx == in->group_handle) {\n"
        "                        for (uint32_t qi = 0u; qi < qCount; ++qi) {\n"
        "                            FwCsControl *cc = getCsCtrl(csSlot, qi);\n"
        "                            FwCsOutput  *co = cc ? reinterpret_cast<FwCsOutput *>(fwVaToCpu(cc->output_va)) : nullptr;\n"
        "                            if (!co) continue;\n"
        "                            cacheFlushRange(co, sizeof(*co));\n"
        "                            if (co->fault != 0u || co->fatal != 0u) {\n"
        "                                csFaulted = true;\n"
        "                                fltQ = qi; fltC = co->fault; fltI = co->fault_info;\n"
        "                                ftlC = co->fatal; ftlI = co->fatal_info;\n"
        "                                break;\n"
        "                            }\n"
        "                        }\n"
        "                        if (csFaulted) {\n"
        "                            IOLog(\"Tb375fcMali: [v20h-cs-fault] TERMINATING CSG[%u] proc=%s q=%u flt=0x%x(0x%llx) ftl=0x%x(0x%llx)\\n\",\n"
        "                                  csSlot, fProcName, fltQ, fltC, (unsigned long long)fltI, ftlC, (unsigned long long)ftlI);\n"
        "                            evictHwSlotLocked(csSlot, true);\n"
        "                        }\n"
        "                    }\n"
        "                    IOLockUnlock(gMali.schedLock);\n"
        "                    if (csFaulted) {\n"
        "                        IOLockLock(fLock);\n"
        "                        if (fVms && vmId > 0u && vmId < kMaxClientVms && fVms[vmId].in_use) {\n"
        "                            fVms[vmId].faultQuarantineUntilNs = nsNow + 2000000000ULL;\n"
        "                            fVms[vmId].faultRecoveries = 0u;\n"
        "                        }\n"
        "                        IOLockUnlock(fLock);\n"
        "                        return kIOReturnError;\n"
        "                    }\n"
        "                }",
        "v20h poll MMU faults (~1ms), TILER_OOM (~1ms), and fast non-WS CS_FAULT/CS_FATAL termination (~2ms) in FENCE_WAIT",
    )
    # (q) v20j: Expose desired rotation state via Tb375fcMaliDevInfo::pad0 (zero ABI break!) and raise
    #     BO_CREATE single-BO cap 64 -> 128 MiB + non-WS shared cap 384 -> 640 MiB so Apple Maps
    #     2944x1840 4x MSAA Color (82.66 MiB) + Depth (103.32 MiB) allocate cleanly (fixes black canvas).
    fixed_txt = replace_exact(
        fixed_txt,
        "        info.current_timestamp = static_cast<uint64_t>(rd32(mv, GPU_TIMESTAMP_LO)) |\n"
        "                                 (static_cast<uint64_t>(rd32(mv, GPU_TIMESTAMP_HI)) << 32);\n"
        "        memcpy(args->structureOutput, &info, sizeof(info));",
        "        info.current_timestamp = static_cast<uint64_t>(rd32(mv, GPU_TIMESTAMP_LO)) |\n"
        "                                 (static_cast<uint64_t>(rd32(mv, GPU_TIMESTAMP_HI)) << 32);\n"
        "        info.pad0 = (&tb375fc_get_orient_state != nullptr) ? tb375fc_get_orient_state() : 0u;\n"
        "        memcpy(args->structureOutput, &info, sizeof(info));",
        "v20j export live orientation state in MALI_SEL_DEV_QUERY info.pad0",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        uint64_t maxSingleShared = 64ULL * 1024ULL * 1024ULL;\n"
        "        if ((in->flags & MALI_BO_NO_MMAP) == 0 && sz <= maxSingleShared) {\n"
        "            IOLockLock(fLock);\n"
        "            bool clientOk = fIsWindowServer\n"
        "                ? (fSharedBytes + sz <= 1536ULL * 1024ULL * 1024ULL)\n"
        "                : (fSharedBytes + sz <= 384ULL * 1024ULL * 1024ULL);\n"
        "            IOLockUnlock(fLock);\n"
        "            if (clientOk) {\n"
        "                IOLockLock(gMali.lock);\n"
        "                if (gMali.sharedKmemBytes + sz <= 2304ULL * 1024ULL * 1024ULL) {",
        "        /* v20am: Raised safe kmem_data_shared_range ceilings (global <= 1280 MiB, WS <= 768 MiB,\n"
        "         * non-WS <= 192 MiB, single BO <= 96 MiB on 2,113 MiB DATA_SHARED) so backboardd never\n"
        "         * overflows 512 MiB by 10-15 MiB into 23-65 MB BO_CREATE WC fallback dc civac stalls! */\n"
        "        uint64_t maxSingleShared = 96ULL * 1024ULL * 1024ULL;\n"
        "        if ((in->flags & MALI_BO_NO_MMAP) == 0 && sz <= maxSingleShared) {\n"
        "            IOLockLock(fLock);\n"
        "            bool clientOk = fIsWindowServer\n"
        "                ? (fSharedBytes + sz <= 768ULL * 1024ULL * 1024ULL)\n"
        "                : (fSharedBytes + sz <= 192ULL * 1024ULL * 1024ULL);\n"
        "            IOLockUnlock(fLock);\n"
        "            if (clientOk) {\n"
        "                IOLockLock(gMali.lock);\n"
        "                if (gMali.sharedKmemBytes + sz <= 1280ULL * 1024ULL * 1024ULL) {",
        "v20am safe kmem_data_shared ceilings (global<=1280M, WS<=768M, client<=192M, single<=96M)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                if (sz <= 64ULL * 1024ULL * 1024ULL) {\n"
        "                    IOLockLock(gMali.lock);\n"
        "                    if (gMali.sharedKmemBytes + sz <= 2560ULL * 1024ULL * 1024ULL) {",
        "                if (sz <= 96ULL * 1024ULL * 1024ULL) {\n"
        "                    IOLockLock(gMali.lock);\n"
        "                    if (gMali.sharedKmemBytes + sz <= 1280ULL * 1024ULL * 1024ULL) {",
        "v20am cap BO_CREATE NO_MMAP fallback to 96M single / 1280M global",
    )
    # (q2) v20am: Enable MT6897 hardware ACE-Lite GPU coherency (matching stock mali_kbase_mt6897_r44.ko!):
    #      1. Invoke MediaTek ATF DSU power-on SMC 0xC2000530(1,1) before L2_PWRON_LO
    #      2. Write GPU_COHERENCY_PROT = 0 (COHERENCY_ACE_LITE) instead of 31 (COHERENCY_NONE)
    #      3. User AS1..7 leaf PTEs use SH=2 (Outer Shareable) matching XNU ARM_PTE_SH(SH_OUTER_MEMORY)
    #      4. User AS1..7 AS_TRANSCFG = 0x62000006 (PTW_SH=OS, PTW_MEMATTR=WB, R_ALLOCATE); AS0 MCU stays NC!
    #      Boot-arg kill switch: mali-acelite=0 restores legacy COHERENCY_NONE (31).
    fixed_txt = replace_exact(
        fixed_txt,
        "    bool    ready;\n",
        "    bool    ready;\n"
        "    bool    aceLiteActive;\n",
        "v20am add gMali.aceLiteActive state flag",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    if (flags & MALI_VM_MAP_UNCACHED) pte |= (0ULL << 2) | (2ULL << 8);\n"
        "    else                              pte |= (1ULL << 2) | (3ULL << 8);",
        "    if (flags & MALI_VM_MAP_UNCACHED) pte |= (0ULL << 2) | (2ULL << 8);\n"
        "    else if (gMali.aceLiteActive)     pte |= (1ULL << 2) | (2ULL << 8); /* SH=2 Outer Shareable (ACE-Lite) */\n"
        "    else                              pte |= (1ULL << 2) | (3ULL << 8);",
        "v20am vmMakeLeafPte Outer-Shareable SH=2 for ACE-Lite",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    uint64_t transcfg = 6ULL | (7ULL << 6) | (1ULL << 24);",
        "    uint64_t transcfg = gMali.aceLiteActive ? 0x62000006ULL : (6ULL | (7ULL << 6) | (1ULL << 24));",
        "v20am hwProgramAs stock MT6897 ACE-Lite AS_TRANSCFG 0x62000006 (User AS1..7 only; AS0 MCU stays NC)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    for (int i = 0; i < 200; ++i) {\n"
        "        if (rd32(mv, GPU_INT_RAWSTAT) & GPU_IRQ_RESET_DONE) break;\n"
        "        IOSleep(1);\n"
        "    }\n"
        "    wr32(mv, GPU_INT_CLEAR, 0xFFFFFFFFu);\n"
        "    wr32(mv, GPU_COHERENCY_PROT, 31u);\n"
        "    wr32(mv, L2_PWRON_LO, 1u);",
        "    for (int i = 0; i < 200; ++i) {\n"
        "        uint32_t raw = rd32(mv, GPU_INT_RAWSTAT);\n"
        "        if (raw != 0xFFFFFFFFu && (raw & GPU_IRQ_RESET_DONE)) break;\n"
        "        IOSleep(1);\n"
        "    }\n"
        "    wr32(mv, GPU_INT_CLEAR, 0xFFFFFFFFu);\n"
        "    {\n"
        "        /* v20ao: Keep MT6897 ACE-Lite opt-in (mali-acelite=1) until full MFG/MAIR snoop\n"
        "         * config is verified; live v20an proved prot=0+SH=2 alone causes stale-descriptor\n"
        "         * CS_INVALID_INSTRUCTION (ftl=0x41) / MMU translation faults on CSG[1]. */\n"
        "        uint32_t aceLiteReq = 0u;\n"
        "        PE_parse_boot_argn(\"mali-acelite\", &aceLiteReq, sizeof(aceLiteReq));\n"
        "        uint32_t cohFeat = rd32(mv, GPU_COHERENCY_FEATURES);\n"
        "        gMali.aceLiteActive = false;\n"
        "        if (aceLiteReq != 0u && cohFeat != 0xFFFFFFFFu && (cohFeat & 1u) != 0u) {\n"
        "            /* Match stock mali_kbase_mt6897_r44.ko mtk_platform_cpu_cache_request:\n"
        "             * SMC 0xC2000530(1, 1, 0, 0, 0, 0, 0) pins MT6897 DSU for ACE-Lite.\n"
        "             * MediaTek SiP SMCs leave x0 == fid (0xC2000530) or 0 on success (~0ULL on unknown). */\n"
        "            register uint64_t r0 __asm__(\"x0\") = 0xC2000530ULL;\n"
        "            register uint64_t r1 __asm__(\"x1\") = 1ULL;\n"
        "            register uint64_t r2 __asm__(\"x2\") = 1ULL;\n"
        "            register uint64_t r3 __asm__(\"x3\") = 0ULL;\n"
        "            register uint64_t r4 __asm__(\"x4\") = 0ULL;\n"
        "            register uint64_t r5 __asm__(\"x5\") = 0ULL;\n"
        "            register uint64_t r6 __asm__(\"x6\") = 0ULL;\n"
        "            register uint64_t r7 __asm__(\"x7\") = 0ULL;\n"
        "            __asm__ volatile(\"smc #0\"\n"
        "                             : \"+r\"(r0), \"+r\"(r1), \"+r\"(r2), \"+r\"(r3),\n"
        "                               \"+r\"(r4), \"+r\"(r5), \"+r\"(r6), \"+r\"(r7)\n"
        "                             :: \"x8\",\"x9\",\"x10\",\"x11\",\"x12\",\"x13\",\"x14\",\"x15\",\"x16\",\"x17\",\"memory\");\n"
        "            if (r0 == 0ULL || r0 == 0xC2000530ULL) {\n"
        "                gMali.aceLiteActive = true;\n"
        "            }\n"
        "            IOLog(\"Tb375fcMali: [v20an-acelite] ATF DSU SMC 0xC2000530(1,1) rc=0x%llx cohFeat=0x%x -> prot=%u\\n\",\n"
        "                  (unsigned long long)r0, cohFeat, gMali.aceLiteActive ? 0u : 31u);\n"
        "        } else {\n"
        "            IOLog(\"Tb375fcMali: [v20an-acelite] skipped req=%u cohFeat=0x%x -> prot=31\\n\",\n"
        "                  aceLiteReq, cohFeat);\n"
        "        }\n"
        "    }\n"
        "    wr32(mv, GPU_COHERENCY_PROT, gMali.aceLiteActive ? 0u : 31u);\n"
        "    wr32(mv, L2_PWRON_LO, 1u);",
        "v20an enable MT6897 ATF DSU SMC 0xC2000530 + GPU_COHERENCY_PROT=0 ACE-Lite (guard reset 0xFFFFFFFF)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    di.selected_coherency        = 0u;",
        "    di.selected_coherency        = gMali.aceLiteActive ? 1u : 0u;",
        "v20am expose ACE-Lite active status via di.selected_coherency",
    )
    # (r) v20o/v20w: Hook VDEC async bring-up worker + M3a multi-session IOUserClient selectors (20..25).
    fixed_txt = replace_exact(
        fixed_txt,
        "extern \"C\" void tb375fc_mali_publish_agx_accelerator(void);",
        "#include \"../vdec/Tb375fcVdec.h\"\n"
        "#include \"../vdec/Tb375fcVdecAbi.h\"\n"
        "extern \"C\" void tb375fc_mali_publish_agx_accelerator(void);",
        "v20w include Tb375fcVdec.h and Tb375fcVdecAbi.h",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            tb375fc_mali_publish_agx_accelerator();",
        "            tb375fc_mali_publish_agx_accelerator();\n"
        "            tb375fc_vdec_init_async();",
        "v20o launch VDEC M1 async bring-up worker after AGX publish",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "void Tb375fcMaliUserClient::free(void) {",
        "void Tb375fcMaliUserClient::free(void) {\n"
        "    tb375fc_vdec_close_owner(this);",
        "v20w auto-close VDEC sessions on Mali UserClient free",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    case MALI_SEL_GROUP_GET_STATE: {\n"
        "        if (!args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliGroupStateOut))\n"
        "            return kIOReturnBadArgument;\n"
        "        auto *out = static_cast<Tb375fcMaliGroupStateOut *>(args->structureOutput);\n"
        "        out->state = 0;\n"
        "        out->fatal_queues = 0;\n"
        "        args->structureOutputSize = sizeof(*out);\n"
        "        return kIOReturnSuccess;\n"
        "    }\n"
        "\n"
        "    default:\n"
        "        return kIOReturnUnsupported;",
        "    case MALI_SEL_GROUP_GET_STATE: {\n"
        "        if (!args->structureOutput || args->structureOutputSize < sizeof(Tb375fcMaliGroupStateOut))\n"
        "            return kIOReturnBadArgument;\n"
        "        auto *out = static_cast<Tb375fcMaliGroupStateOut *>(args->structureOutput);\n"
        "        out->state = 0;\n"
        "        out->fatal_queues = 0;\n"
        "        args->structureOutputSize = sizeof(*out);\n"
        "        return kIOReturnSuccess;\n"
        "    }\n"
        "\n"
        "    case MALI_SEL_VDEC_QUERY: {\n"
        "        if (!args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecQueryOut))\n"
        "            return kIOReturnBadArgument;\n"
        "        auto *out = static_cast<Tb375fcVdecQueryOut *>(args->structureOutput);\n"
        "        tb375fc_vdec_query(out);\n"
        "        args->structureOutputSize = sizeof(*out);\n"
        "        return kIOReturnSuccess;\n"
        "    }\n"
        "\n"
        "    case MALI_SEL_VDEC_OPEN: {\n"
        "        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecOpenIn) ||\n"
        "            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecOpenOut))\n"
        "            return kIOReturnBadArgument;\n"
        "        const auto *in = static_cast<const Tb375fcVdecOpenIn *>(args->structureInput);\n"
        "        auto *out = static_cast<Tb375fcVdecOpenOut *>(args->structureOutput);\n"
        "        tb375fc_vdec_open(this, in, out);\n"
        "        args->structureOutputSize = sizeof(*out);\n"
        "        return kIOReturnSuccess;\n"
        "    }\n"
        "\n"
        "    case MALI_SEL_VDEC_DECODE: {\n"
        "        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecDecodeIn) ||\n"
        "            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecDecodeOut))\n"
        "            return kIOReturnBadArgument;\n"
        "        const auto *in = static_cast<const Tb375fcVdecDecodeIn *>(args->structureInput);\n"
        "        auto *out = static_cast<Tb375fcVdecDecodeOut *>(args->structureOutput);\n"
        "        tb375fc_vdec_decode(this, fTask, in, out);\n"
        "        args->structureOutputSize = sizeof(*out);\n"
        "        return kIOReturnSuccess;\n"
        "    }\n"
        "\n"
        "    case MALI_SEL_VDEC_POLL: {\n"
        "        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecPollIn) ||\n"
        "            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecDecodeOut))\n"
        "            return kIOReturnBadArgument;\n"
        "        const auto *in = static_cast<const Tb375fcVdecPollIn *>(args->structureInput);\n"
        "        auto *out = static_cast<Tb375fcVdecDecodeOut *>(args->structureOutput);\n"
        "        tb375fc_vdec_poll(this, fTask, in, out);\n"
        "        args->structureOutputSize = sizeof(*out);\n"
        "        return kIOReturnSuccess;\n"
        "    }\n"
        "\n"
        "    case MALI_SEL_VDEC_RESET: {\n"
        "        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecResetIn) ||\n"
        "            !args->structureOutput || args->structureOutputSize < sizeof(Tb375fcVdecResetOut))\n"
        "            return kIOReturnBadArgument;\n"
        "        const auto *in = static_cast<const Tb375fcVdecResetIn *>(args->structureInput);\n"
        "        auto *out = static_cast<Tb375fcVdecResetOut *>(args->structureOutput);\n"
        "        tb375fc_vdec_reset(this, in, out);\n"
        "        args->structureOutputSize = sizeof(*out);\n"
        "        return kIOReturnSuccess;\n"
        "    }\n"
        "\n"
        "    case MALI_SEL_VDEC_CLOSE: {\n"
        "        if (!args->structureInput || args->structureInputSize < sizeof(Tb375fcVdecCloseIn))\n"
        "            return kIOReturnBadArgument;\n"
        "        const auto *in = static_cast<const Tb375fcVdecCloseIn *>(args->structureInput);\n"
        "        tb375fc_vdec_close(this, in);\n"
        "        return kIOReturnSuccess;\n"
        "    }\n"
        "\n"
        "    default:\n"
        "        return kIOReturnUnsupported;",
        "v20w dispatch MALI_SEL_VDEC_QUERY..CLOSE (20..25) in externalMethod",
    )

    # v20ap: 4-tier GPU DVFS (1400 MHz OPP[0] short touch/WS-heavy burst, +6.1% clk / +8.8% BW)
    #        + tighter [cpu-therm] trigger so mild 1T Prime heat never slams a cool Big cluster.
    fixed_txt = replace_exact(
        fixed_txt,
        "    uint32_t gpuebIpiMagic;\n"
        "    uint32_t targetGpuKhz;\n"
        "    uint32_t bestGpuIdx;\n"
        "    uint32_t medGpuIdx;\n"
        "    uint32_t idleGpuIdx;\n"
        "    uint32_t bestStackIdx;\n"
        "    uint32_t medStackIdx;\n"
        "    uint32_t idleStackIdx;",
        "    uint32_t gpuebIpiMagic;\n"
        "    uint32_t targetGpuKhz;\n"
        "    uint32_t turboGpuIdx;\n"
        "    uint32_t bestGpuIdx;\n"
        "    uint32_t medGpuIdx;\n"
        "    uint32_t idleGpuIdx;\n"
        "    uint32_t turboStackIdx;\n"
        "    uint32_t bestStackIdx;\n"
        "    uint32_t medStackIdx;\n"
        "    uint32_t idleStackIdx;",
        "v20ap MaliGlobal turboGpuIdx/turboStackIdx fields",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        uint32_t gpuMhzArg = 1320u; /* Run 33g 120Hz smooth touch-burst GPU OPP (1206 MHz, +36% vs 884MHz -> fits 8.3ms budget; med=884MHz, idle=265MHz; override via gpumhz=...) */\n"
        "        PE_parse_boot_argn(\"gpumhz\", &gpuMhzArg, sizeof(gpuMhzArg));\n"
        "        if (gpuMhzArg < 300u) gpuMhzArg = 300u;\n"
        "        if (gpuMhzArg > 1400u) gpuMhzArg = 1400u;\n"
        "        const uint32_t targetGpuKhz = gpuMhzArg * 1000u;\n"
        "\n"
        "        if (boostEn && gpuOppN > 0 && gpuOppN <= 128) {\n"
        "            uint32_t bestIdx = gpuOppN / 2u;\n"
        "            uint32_t bestDiff = 0xFFFFFFFFu;\n"
        "            uint32_t bestFreq = 0u;\n"
        "            uint32_t f0 = 0u, fMid = 0u, fEnd = 0u;\n"
        "            for (uint32_t idx = 0; idx < gpuOppN; ++idx) {\n"
        "                memset(&tx, 0, sizeof(tx));\n"
        "                memset(&rx, 0, sizeof(rx));\n"
        "                tx.magic = ipiMagic;\n"
        "                tx.cmd   = CMD_GET_FREQ_BY_IDX;\n"
        "                tx.target = 0u;\n"
        "                tx.u.raw[0] = idx;\n"
        "                if (gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx) == 0) {\n"
        "                    uint32_t fk = static_cast<uint32_t>(rx.u.return_value);\n"
        "                    if (idx == 0) f0 = fk;\n"
        "                    if (idx == gpuOppN / 2u) fMid = fk;\n"
        "                    if (idx == gpuOppN - 1u) fEnd = fk;\n"
        "                    if (fk >= 200000u && fk <= 1500000u) {\n"
        "                        uint32_t diff = (fk > targetGpuKhz) ? (fk - targetGpuKhz) : (targetGpuKhz - fk);\n"
        "                        if (diff < bestDiff) { bestDiff = diff; bestIdx = idx; bestFreq = fk; }\n"
        "                    }\n"
        "                }\n"
        "            }\n"
        "            IOLog(\"Tb375fcMali: GPUEB OPP table[0]=%u mid=%u end=%u -> picking idx=%u (%u kHz)\\n\",\n"
        "                  f0, fMid, fEnd, bestIdx, bestFreq);\n"
        "            if (bestFreq > 0u) {\n"
        "                memset(&tx, 0, sizeof(tx));\n"
        "                memset(&rx, 0, sizeof(rx));\n"
        "                tx.magic = ipiMagic;\n"
        "                tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;\n"
        "                tx.u.power_state = 1u;\n"
        "                int arc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "                IOLog(\"Tb375fcMali: GPUEB ACTIVE_SLEEP(1) rc=%d ret=%d\\n\", arc, rx.u.return_value);\n"
        "\n"
        "                gMali.gpuebIpiMagic = ipiMagic;\n"
        "                gMali.targetGpuKhz  = bestFreq;\n"
        "                gMali.bestGpuIdx    = bestIdx;",
        "        uint32_t gpuMhzArg = 1320u; /* Sustained burst GPU OPP (1319 MHz); short touch/WS-heavy bursts use signed OPP[0] (1400 MHz) unless gpumhz= overrides */\n"
        "        const bool hasGpuMhzArg = PE_parse_boot_argn(\"gpumhz\", &gpuMhzArg, sizeof(gpuMhzArg));\n"
        "        if (gpuMhzArg < 300u) gpuMhzArg = 300u;\n"
        "        if (gpuMhzArg > 1400u) gpuMhzArg = 1400u;\n"
        "        const uint32_t targetGpuKhz = gpuMhzArg * 1000u;\n"
        "        const uint32_t turboGpuKhz  = hasGpuMhzArg ? targetGpuKhz : 1400000u;\n"
        "\n"
        "        if (boostEn && gpuOppN > 0 && gpuOppN <= 128) {\n"
        "            uint32_t bestIdx = gpuOppN / 2u;\n"
        "            uint32_t bestDiff = 0xFFFFFFFFu;\n"
        "            uint32_t bestFreq = 0u;\n"
        "            uint32_t turboIdx = 0u;\n"
        "            uint32_t turboDiff = 0xFFFFFFFFu;\n"
        "            uint32_t turboFreq = 0u;\n"
        "            uint32_t f0 = 0u, fMid = 0u, fEnd = 0u;\n"
        "            for (uint32_t idx = 0; idx < gpuOppN; ++idx) {\n"
        "                memset(&tx, 0, sizeof(tx));\n"
        "                memset(&rx, 0, sizeof(rx));\n"
        "                tx.magic = ipiMagic;\n"
        "                tx.cmd   = CMD_GET_FREQ_BY_IDX;\n"
        "                tx.target = 0u;\n"
        "                tx.u.raw[0] = idx;\n"
        "                if (gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx) == 0) {\n"
        "                    uint32_t fk = static_cast<uint32_t>(rx.u.return_value);\n"
        "                    if (idx == 0) f0 = fk;\n"
        "                    if (idx == gpuOppN / 2u) fMid = fk;\n"
        "                    if (idx == gpuOppN - 1u) fEnd = fk;\n"
        "                    if (fk >= 200000u && fk <= 1500000u) {\n"
        "                        uint32_t diff = (fk > targetGpuKhz) ? (fk - targetGpuKhz) : (targetGpuKhz - fk);\n"
        "                        if (diff < bestDiff) { bestDiff = diff; bestIdx = idx; bestFreq = fk; }\n"
        "                        uint32_t tdiff = (fk > turboGpuKhz) ? (fk - turboGpuKhz) : (turboGpuKhz - fk);\n"
        "                        if (tdiff < turboDiff) { turboDiff = tdiff; turboIdx = idx; turboFreq = fk; }\n"
        "                    }\n"
        "                }\n"
        "            }\n"
        "            IOLog(\"Tb375fcMali: GPUEB OPP table[0]=%u mid=%u end=%u -> turbo=%u(%u kHz) burst=%u(%u kHz)\\n\",\n"
        "                  f0, fMid, fEnd, turboIdx, turboFreq, bestIdx, bestFreq);\n"
        "            if (bestFreq > 0u) {\n"
        "                memset(&tx, 0, sizeof(tx));\n"
        "                memset(&rx, 0, sizeof(rx));\n"
        "                tx.magic = ipiMagic;\n"
        "                tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;\n"
        "                tx.u.power_state = 1u;\n"
        "                int arc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "                IOLog(\"Tb375fcMali: GPUEB ACTIVE_SLEEP(1) rc=%d ret=%d\\n\", arc, rx.u.return_value);\n"
        "\n"
        "                gMali.gpuebIpiMagic = ipiMagic;\n"
        "                gMali.targetGpuKhz  = bestFreq;\n"
        "                gMali.turboGpuIdx   = (turboFreq > 0u) ? turboIdx : bestIdx;\n"
        "                gMali.bestGpuIdx    = bestIdx;",
        "v20ap GPU domain turbo 1400MHz OPP selection",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                    uint32_t bestStIdx = 0u, bestStDiff = 0xFFFFFFFFu, bestStFreq = 0u, lastValidStIdx = 0u;\n"
        "                    uint32_t medStIdx = 0u, medStDiff = 0xFFFFFFFFu;\n"
        "                    for (uint32_t idx = 0; idx < gpuOppN; ++idx) {\n"
        "                        memset(&tx, 0, sizeof(tx));\n"
        "                        memset(&rx, 0, sizeof(rx));\n"
        "                        tx.magic = ipiMagic;\n"
        "                        tx.cmd   = CMD_GET_FREQ_BY_IDX;\n"
        "                        tx.target = 1u;\n"
        "                        tx.u.raw[0] = idx;\n"
        "                        if (gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx) != 0) break;\n"
        "                        uint32_t fk = static_cast<uint32_t>(rx.u.return_value);\n"
        "                        if (idx == 0 && (fk < 200000u || fk > 1500000u)) break;\n"
        "                        if (fk >= 200000u && fk <= 1500000u) {\n"
        "                            lastValidStIdx = idx;\n"
        "                            uint32_t diff = (fk > targetGpuKhz) ? (fk - targetGpuKhz) : (targetGpuKhz - fk);\n"
        "                            if (diff < bestStDiff) { bestStDiff = diff; bestStIdx = idx; bestStFreq = fk; }\n"
        "                            uint32_t mdiff = (fk > 948000u) ? (fk - 948000u) : (948000u - fk);\n"
        "                            if (mdiff < medStDiff) { medStDiff = mdiff; medStIdx = idx; }\n"
        "                        }\n"
        "                    }\n"
        "                    if (bestStFreq >= 200000u) {\n"
        "                        gMali.hasStackDomain = true;\n"
        "                        gMali.bestStackIdx   = bestStIdx;",
        "                    uint32_t bestStIdx = 0u, bestStDiff = 0xFFFFFFFFu, bestStFreq = 0u, lastValidStIdx = 0u;\n"
        "                    uint32_t turboStIdx = 0u, turboStDiff = 0xFFFFFFFFu, turboStFreq = 0u;\n"
        "                    uint32_t medStIdx = 0u, medStDiff = 0xFFFFFFFFu;\n"
        "                    for (uint32_t idx = 0; idx < gpuOppN; ++idx) {\n"
        "                        memset(&tx, 0, sizeof(tx));\n"
        "                        memset(&rx, 0, sizeof(rx));\n"
        "                        tx.magic = ipiMagic;\n"
        "                        tx.cmd   = CMD_GET_FREQ_BY_IDX;\n"
        "                        tx.target = 1u;\n"
        "                        tx.u.raw[0] = idx;\n"
        "                        if (gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx) != 0) break;\n"
        "                        uint32_t fk = static_cast<uint32_t>(rx.u.return_value);\n"
        "                        if (idx == 0 && (fk < 200000u || fk > 1500000u)) break;\n"
        "                        if (fk >= 200000u && fk <= 1500000u) {\n"
        "                            lastValidStIdx = idx;\n"
        "                            uint32_t diff = (fk > targetGpuKhz) ? (fk - targetGpuKhz) : (targetGpuKhz - fk);\n"
        "                            if (diff < bestStDiff) { bestStDiff = diff; bestStIdx = idx; bestStFreq = fk; }\n"
        "                            uint32_t tdiff = (fk > turboGpuKhz) ? (fk - turboGpuKhz) : (turboGpuKhz - fk);\n"
        "                            if (tdiff < turboStDiff) { turboStDiff = tdiff; turboStIdx = idx; turboStFreq = fk; }\n"
        "                            uint32_t mdiff = (fk > 948000u) ? (fk - 948000u) : (948000u - fk);\n"
        "                            if (mdiff < medStDiff) { medStDiff = mdiff; medStIdx = idx; }\n"
        "                        }\n"
        "                    }\n"
        "                    if (bestStFreq >= 200000u) {\n"
        "                        gMali.hasStackDomain = true;\n"
        "                        gMali.turboStackIdx  = (turboStFreq >= 200000u) ? turboStIdx : bestStIdx;\n"
        "                        gMali.bestStackIdx   = bestStIdx;",
        "v20ap STACK domain turbo 1400MHz OPP selection",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            uint32_t gIdx = (tier >= 2u) ? gMali.bestGpuIdx : ((tier == 1u) ? gMali.medGpuIdx : gMali.idleGpuIdx);\n"
        "            uint32_t sIdx = (tier >= 2u) ? gMali.bestStackIdx : ((tier == 1u) ? gMali.medStackIdx : gMali.idleStackIdx);",
        "            uint32_t gIdx = (tier >= 3u) ? gMali.turboGpuIdx : ((tier == 2u) ? gMali.bestGpuIdx : ((tier == 1u) ? gMali.medGpuIdx : gMali.idleGpuIdx));\n"
        "            uint32_t sIdx = (tier >= 3u) ? gMali.turboStackIdx : ((tier == 2u) ? gMali.bestStackIdx : ((tier == 1u) ? gMali.medStackIdx : gMali.idleStackIdx));",
        "v20ap commitGpuOpp 4-tier index mapping",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            } else if (tick <= 1500u || touchFresh || wsHeavyBurst) {\n"
        "                wantTier = 2u;     /* v20ah: Touch/app-open/WS-heavy ALWAYS gets full TURBO CPU + 1319MHz GPU! */\n"
        "                wantGpuTier = 2u;",
        "            } else if (touchFresh || wsHeavyBurst) {\n"
        "                wantTier = 2u;     /* v20ap: Short interactive touch/app-open/exit burst -> TURBO CPU + signed OPP[0] 1400MHz GPU (+8.8% BW!) */\n"
        "                wantGpuTier = 3u;\n"
        "            } else if (tick <= 1500u) {\n"
        "                wantTier = 2u;     /* Boot phase stays cool at 1319MHz GPU */\n"
        "                wantGpuTier = 2u;",
        "v20ap engage 1400MHz OPP[0] on touchFresh/wsHeavyBurst",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                    if (m1 < 2300u || m2 < 2000u || tl1 >= 12u || tl2 >= 18u) {",
        "                    if (m1 < 2150u || (m1 < 2450u && m2 < 1800u) || tl1 >= 13u || (tl1 >= 9u && tl2 >= 19u)) {",
        "v20ap avoid slamming cool Big cluster on mild 1T Prime heat",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                const char *tstr = (wantTier == 3u) ? \"SLEEP\" : ((wantTier >= 2u) ? \"BURST\" : ((wantTier == 1u) ? \"MED\" : \"IDLE\"));",
        "                const char *tstr = (wantTier == 3u) ? \"SLEEP\" : ((wantGpuTier >= 3u) ? \"TURBO\" : ((wantTier >= 2u) ? \"BURST\" : ((wantTier == 1u) ? \"MED\" : \"IDLE\")));",
        "v20ap log TURBO label for 1400MHz GPU tier",
    )

    # v20as: Standby power savings in Tb375fcMaliDriver.cpp:
    #   (1) GPUEB CMD_ACTIVE_SLEEP_CONTROL(0) when dispOff != 0 and GPU idle >500ms
    #       (boot-arg mali-gpueb-sleep=1 default; 0 disables; keeps POWER_CONTROL(1) ON!).
    #   (2) Race-free Peterson + gMali.gpuebLock MaliMmioGuard waking GPUEB (0->1) before
    #       ANY Mali MMIO read/write, GPU submit, client teardown, or display-ON wake.
    #   (3) Relax screen-off idle maliDriverWorker wait from 50ms SYS_CRITICAL to 500ms
    #       normal coalesced assert_wait_timeout on &gMali.dvfsWakeEv (instant wakeup on dispOn/submit).
    fixed_txt = replace_exact(
        fixed_txt,
        "    IOLock *wsLock;    /* Dedicated lightweight lock for pinned Slot 0 (WindowServer) so non-WS evictions NEVER stall WS/display */\n",
        "    IOLock *wsLock;    /* Dedicated lightweight lock for pinned Slot 0 (WindowServer) so non-WS evictions NEVER stall WS/display */\n"
        "    IOLock *gpuebLock; /* Leaf lock serializing GPUEB mailbox IPIs & ACTIVE_SLEEP 1<->0 */\n"
        "    volatile uint32_t gpuebSleeping;\n"
        "    volatile uint32_t maliMmioUsers;\n"
        "    uint32_t gpuebSleepEn;\n",
        "v20as MaliHwState add gpuebLock/gpuebSleeping/maliMmioUsers/gpuebSleepEn",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "static MaliHwState gMali = {};\n",
        "static MaliHwState gMali = {};\n"
        "static void gpuebEnsureAwake(const char *why) {\n"
        "    if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_SEQ_CST) == 0u) return;\n"
        "    if (!gMali.gpuebLock || !gMali.gpuebGpr.va || !gMali.gpuebMbox.va || !gMali.gpuebIpiMagic) return;\n"
        "    IOLockLock(gMali.gpuebLock);\n"
        "    if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u) {\n"
        "        uintptr_t mboxVa = gMali.gpuebGpr.va + MBOX0_BASE_OFF;\n"
        "        GfIpiMsg tx = {}, rx = {};\n"
        "        tx.magic = gMali.gpuebIpiMagic;\n"
        "        tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;\n"
        "        tx.u.power_state = 1u;\n"
        "        int rc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "        __atomic_store_n(&gMali.gpuebSleeping, 0u, __ATOMIC_RELEASE);\n"
        "        IOLog(\"Tb375fcMali: [mali-gpueb] ACTIVE_SLEEP 0->1 (rc=%d ret=%d why=%s)\\n\",\n"
        "              rc, rx.u.return_value, why ? why : \"?\");\n"
        "    }\n"
        "    IOLockUnlock(gMali.gpuebLock);\n"
        "}\n"
        "struct MaliMmioGuard {\n"
        "    explicit MaliMmioGuard(const char *why) {\n"
        "        __atomic_add_fetch(&gMali.maliMmioUsers, 1u, __ATOMIC_SEQ_CST);\n"
        "        gpuebEnsureAwake(why);\n"
        "    }\n"
        "    ~MaliMmioGuard() {\n"
        "        __atomic_sub_fetch(&gMali.maliMmioUsers, 1u, __ATOMIC_RELEASE);\n"
        "    }\n"
        "};\n"
        "static void gpuebTryEnterSleep(void) {\n"
        "    if (!gMali.gpuebSleepEn || !gMali.gpuebLock || !gMali.gpuebGpr.va ||\n"
        "        !gMali.gpuebMbox.va || !gMali.gpuebIpiMagic || !gMali.maliReg.va) return;\n"
        "    if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u) return;\n"
        "    IOLockLock(gMali.gpuebLock);\n"
        "    if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) == 0u) {\n"
        "        __atomic_store_n(&gMali.gpuebSleeping, 1u, __ATOMIC_SEQ_CST);\n"
        "        const bool stillOff = (&gTb375fcDisplayOff != nullptr &&\n"
        "                               __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "        const uint32_t users = __atomic_load_n(&gMali.maliMmioUsers, __ATOMIC_SEQ_CST);\n"
        "        const uint32_t nwsW  = __atomic_load_n(&gMali.nonWsFenceWaiters, __ATOMIC_ACQUIRE);\n"
        "        const uint32_t gpuSt = rd32(gMali.maliReg.va, GPU_STATUS);\n"
        "        const uint32_t shRdy = rd32(gMali.maliReg.va, 0x0140u);\n"
        "        uint64_t slpT = 0, slpNs = 0;\n"
        "        clock_get_uptime(&slpT);\n"
        "        absolutetime_to_nanoseconds(slpT, &slpNs);\n"
        "        const uint64_t lastSub = __atomic_load_n(&gMali.lastSubmitNs, __ATOMIC_ACQUIRE);\n"
        "        if (!stillOff || users != 0u || nwsW != 0u || shRdy != 0u ||\n"
        "            (lastSub != 0ULL && slpNs < lastSub + 1000000000ULL)) {\n"
        "            __atomic_store_n(&gMali.gpuebSleeping, 0u, __ATOMIC_RELEASE);\n"
        "        } else {\n"
        "            uintptr_t mboxVa = gMali.gpuebGpr.va + MBOX0_BASE_OFF;\n"
        "            GfIpiMsg tx = {}, rx = {};\n"
        "            tx.magic = gMali.gpuebIpiMagic;\n"
        "            tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;\n"
        "            tx.u.power_state = 0u;\n"
        "            int rc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "            if (rc != 0 || rx.u.return_value < 0) {\n"
        "                __atomic_store_n(&gMali.gpuebSleeping, 0u, __ATOMIC_RELEASE);\n"
        "            }\n"
        "            IOLog(\"Tb375fcMali: [mali-gpueb] ACTIVE_SLEEP 1->0 (rc=%d ret=%d gpu_st=0x%x sh=0x%x)\\n\",\n"
        "                  rc, rx.u.return_value, gpuSt, shRdy);\n"
        "        }\n"
        "    }\n"
        "    IOLockUnlock(gMali.gpuebLock);\n"
        "}\n",
        "v20as GPUEB ACTIVE_SLEEP helpers and race-free MaliMmioGuard",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "void Tb375fcMaliUserClient::free(void) {\n"
        "    tb375fc_vdec_close_owner(this);",
        "void Tb375fcMaliUserClient::free(void) {\n"
        "    MaliMmioGuard mmioGuard(\"uc-free\");\n"
        "    tb375fc_vdec_close_owner(this);",
        "v20as MaliMmioGuard in Tb375fcMaliUserClient::free",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    switch (selector) {\n"
        "    case MALI_SEL_DEBUG_LOG: {",
        "    if (selector != MALI_SEL_DEBUG_LOG && selector < MALI_SEL_VDEC_QUERY) {\n"
        "        __atomic_add_fetch(&gMali.maliMmioUsers, 1u, __ATOMIC_SEQ_CST);\n"
        "        gpuebEnsureAwake(\"ext\");\n"
        "    }\n"
        "    struct ExtMmioRelease {\n"
        "        bool armed;\n"
        "        ~ExtMmioRelease() { if (armed) __atomic_sub_fetch(&gMali.maliMmioUsers, 1u, __ATOMIC_RELEASE); }\n"
        "    } extMmioRel{ selector != MALI_SEL_DEBUG_LOG && selector < MALI_SEL_VDEC_QUERY };\n"
        "    switch (selector) {\n"
        "    case MALI_SEL_DEBUG_LOG: {",
        "v20as guard all Mali MMIO externalMethod selectors against GPUEB sleep",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    if (qCount == 0u || targetSeq == 0ULL) {\n"
        "        owner->release();\n"
        "        return 0u;\n"
        "    }",
        "    if (qCount == 0u || targetSeq == 0ULL) {\n"
        "        owner->release();\n"
        "        return 0u;\n"
        "    }\n"
        "    MaliMmioGuard wsMmioGuard(\"ws-sync\");",
        "v20as MaliMmioGuard in tb375fc_mali_wait_ws_seq",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "    gMali.lock      = IOLockAlloc();\n"
        "    gMali.schedLock = IOLockAlloc();\n"
        "    gMali.wsLock    = IOLockAlloc();",
        "    gMali.lock      = IOLockAlloc();\n"
        "    gMali.schedLock = IOLockAlloc();\n"
        "    gMali.wsLock    = IOLockAlloc();\n"
        "    gMali.gpuebLock = IOLockAlloc();\n"
        "    {\n"
        "        uint32_t slpArg = 1u;\n"
        "        PE_parse_boot_argn(\"mali-gpueb-sleep\", &slpArg, sizeof(slpArg));\n"
        "        gMali.gpuebSleepEn = (slpArg != 0u) ? 1u : 0u;\n"
        "        IOLog(\"Tb375fcMali: [mali-gpueb] mali-gpueb-sleep=%u\\n\", gMali.gpuebSleepEn);\n"
        "    }",
        "v20as allocate gpuebLock and parse mali-gpueb-sleep boot-arg (default 1)",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        auto commitGpuOpp = [&](uint32_t tier) {\n"
        "            if (!gMali.gpuebGpr.va || !gMali.gpuebMbox.va || !gMali.gpuebIpiMagic) return;\n"
        "            uintptr_t mboxVa = gMali.gpuebGpr.va + MBOX0_BASE_OFF;\n"
        "            GfIpiMsg tx = {}, rx = {};\n"
        "            if (tier > 0u) {\n"
        "                tx.magic = gMali.gpuebIpiMagic;\n"
        "                tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;\n"
        "                tx.u.power_state = 1u;\n"
        "                (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "            }\n"
        "            uint32_t gIdx = (tier >= 3u) ? gMali.turboGpuIdx : ((tier == 2u) ? gMali.bestGpuIdx : ((tier == 1u) ? gMali.medGpuIdx : gMali.idleGpuIdx));\n"
        "            uint32_t sIdx = (tier >= 3u) ? gMali.turboStackIdx : ((tier == 2u) ? gMali.bestStackIdx : ((tier == 1u) ? gMali.medStackIdx : gMali.idleStackIdx));\n"
        "            memset(&tx, 0, sizeof(tx)); memset(&rx, 0, sizeof(rx));\n"
        "            tx.magic = gMali.gpuebIpiMagic;\n"
        "            tx.cmd   = CMD_COMMIT;\n"
        "            tx.target = 0u;\n"
        "            tx.u.raw[0] = gIdx;\n"
        "            (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "            if (gMali.hasStackDomain) {\n"
        "                memset(&tx, 0, sizeof(tx)); memset(&rx, 0, sizeof(rx));\n"
        "                tx.magic = gMali.gpuebIpiMagic;\n"
        "                tx.cmd   = CMD_COMMIT;\n"
        "                tx.target = 1u;\n"
        "                tx.u.raw[0] = sIdx;\n"
        "                (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "            }\n"
        "            __atomic_store_n(&gMali.gpuTier, tier, __ATOMIC_RELEASE);\n"
        "        };",
        "        auto commitGpuOpp = [&](uint32_t tier) {\n"
        "            if (!gMali.gpuebGpr.va || !gMali.gpuebMbox.va || !gMali.gpuebIpiMagic) return;\n"
        "            if (gMali.gpuebLock) IOLockLock(gMali.gpuebLock);\n"
        "            uintptr_t mboxVa = gMali.gpuebGpr.va + MBOX0_BASE_OFF;\n"
        "            GfIpiMsg tx = {}, rx = {};\n"
        "            if (tier > 0u) {\n"
        "                const bool wasSlp = (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u);\n"
        "                tx.magic = gMali.gpuebIpiMagic;\n"
        "                tx.cmd   = CMD_ACTIVE_SLEEP_CONTROL;\n"
        "                tx.u.power_state = 1u;\n"
        "                int arc = gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "                if (wasSlp) {\n"
        "                    __atomic_store_n(&gMali.gpuebSleeping, 0u, __ATOMIC_RELEASE);\n"
        "                    IOLog(\"Tb375fcMali: [mali-gpueb] ACTIVE_SLEEP 0->1 (rc=%d ret=%d why=commit)\\n\", arc, rx.u.return_value);\n"
        "                }\n"
        "            } else if (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u) {\n"
        "                __atomic_store_n(&gMali.gpuTier, 0u, __ATOMIC_RELEASE);\n"
        "                if (gMali.gpuebLock) IOLockUnlock(gMali.gpuebLock);\n"
        "                return;\n"
        "            }\n"
        "            uint32_t gIdx = (tier >= 3u) ? gMali.turboGpuIdx : ((tier == 2u) ? gMali.bestGpuIdx : ((tier == 1u) ? gMali.medGpuIdx : gMali.idleGpuIdx));\n"
        "            uint32_t sIdx = (tier >= 3u) ? gMali.turboStackIdx : ((tier == 2u) ? gMali.bestStackIdx : ((tier == 1u) ? gMali.medStackIdx : gMali.idleStackIdx));\n"
        "            memset(&tx, 0, sizeof(tx)); memset(&rx, 0, sizeof(rx));\n"
        "            tx.magic = gMali.gpuebIpiMagic;\n"
        "            tx.cmd   = CMD_COMMIT;\n"
        "            tx.target = 0u;\n"
        "            tx.u.raw[0] = gIdx;\n"
        "            (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "            if (gMali.hasStackDomain) {\n"
        "                memset(&tx, 0, sizeof(tx)); memset(&rx, 0, sizeof(rx));\n"
        "                tx.magic = gMali.gpuebIpiMagic;\n"
        "                tx.cmd   = CMD_COMMIT;\n"
        "                tx.target = 1u;\n"
        "                tx.u.raw[0] = sIdx;\n"
        "                (void)gpuebSendGfIpi(mboxVa, gMali.gpuebMbox.va, tx, &rx);\n"
        "            }\n"
        "            __atomic_store_n(&gMali.gpuTier, tier, __ATOMIC_RELEASE);\n"
        "            if (gMali.gpuebLock) IOLockUnlock(gMali.gpuebLock);\n"
        "        };",
        "v20as serialize commitGpuOpp with gpuebLock and clear gpuebSleeping on wake",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "        uint32_t tick = 0, logSeq = 0;\n"
        "        for (;;) {\n"
        "            const bool dispOff = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "            assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&gMali.dvfsWakeEv),\n"
        "                                            THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,\n"
        "                                            dispOff ? 50000u : 10000u, 0, kMicrosecondScale);\n"
        "            thread_block(THREAD_CONTINUE_NULL);\n"
        "            tick += dispOff ? 5u : 1u;\n"
        "            uint64_t nowT = 0, nowNs = 0;\n"
        "            clock_get_uptime(&nowT);\n"
        "            absolutetime_to_nanoseconds(nowT, &nowNs);",
        "        uint32_t tick = 0, logSeq = 0;\n"
        "        uint64_t dispOffSinceNs = 0ULL;\n"
        "        for (;;) {\n"
        "            const bool dispOffPre = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "            const bool deepWait = dispOffPre &&\n"
        "                (__atomic_load_n(&gMali.cpuTier, __ATOMIC_RELAXED) == 3u) &&\n"
        "                (__atomic_load_n(&gMali.gpuTier, __ATOMIC_RELAXED) == 0u) &&\n"
        "                (!gMali.gpuebSleepEn || __atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u);\n"
        "            if (deepWait) {\n"
        "                assert_wait_timeout(reinterpret_cast<event_t>(&gMali.dvfsWakeEv),\n"
        "                                    THREAD_UNINT, 500u, kMillisecondScale);\n"
        "                thread_block(THREAD_CONTINUE_NULL);\n"
        "            } else {\n"
        "                assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&gMali.dvfsWakeEv),\n"
        "                                                THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,\n"
        "                                                dispOffPre ? 50000u : 10000u, 0, kMicrosecondScale);\n"
        "                thread_block(THREAD_CONTINUE_NULL);\n"
        "            }\n"
        "            const bool dispOff = (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "            tick += deepWait ? 50u : (dispOff ? 5u : 1u);\n"
        "            uint64_t nowT = 0, nowNs = 0;\n"
        "            clock_get_uptime(&nowT);\n"
        "            absolutetime_to_nanoseconds(nowT, &nowNs);\n"
        "            if (dispOff) {\n"
        "                if (dispOffSinceNs == 0ULL) dispOffSinceNs = nowNs;\n"
        "            } else {\n"
        "                dispOffSinceNs = 0ULL;\n"
        "                gpuebEnsureAwake(\"worker-disp-on\");\n"
        "            }",
        "v20as maliDriverWorker 500ms coalesced idle standby wait + dispOffSinceNs tracking",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "            const bool dueLog = ((tick <= 12000u && (tick % 500u) < (dispOff ? 5u : 1u)) || ((tick % 1000u) < (dispOff ? 5u : 1u)));\n"
        "            if (dueLog) {\n"
        "                ++logSeq;\n"
        "                uint64_t curCyc = readGpuCycles();",
        "            if (dispOff && gMali.gpuebSleepEn &&\n"
        "                __atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) == 0u &&\n"
        "                __atomic_load_n(&gMali.cpuTier, __ATOMIC_ACQUIRE) == 3u &&\n"
        "                __atomic_load_n(&gMali.gpuTier, __ATOMIC_ACQUIRE) == 0u &&\n"
        "                dispOffSinceNs != 0ULL && nowNs >= dispOffSinceNs + 500000000ULL &&\n"
        "                (subNs == 0ULL || nowNs >= subNs + 500000000ULL)) {\n"
        "                gpuebTryEnterSleep();\n"
        "            }\n"
        "            const uint64_t logPeriodNs = dispOff ? 30000000000ULL\n"
        "                                                 : ((tick <= 12000u) ? 5000000000ULL : 10000000000ULL);\n"
        "            const bool dueLog = (nowNs >= prevLogNs + logPeriodNs);\n"
        "            if (dueLog) {\n"
        "                ++logSeq;\n"
        "                const bool gSlp = (__atomic_load_n(&gMali.gpuebSleeping, __ATOMIC_ACQUIRE) != 0u);\n"
        "                uint64_t curCyc = gSlp ? prevCyc : readGpuCycles();",
        "v20as engage GPUEB ACTIVE_SLEEP(0) after 500ms idle screen-off + sleep-safe heartbeat",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "                const char *tstr = (wantTier == 3u) ? \"SLEEP\" : ((wantGpuTier >= 3u) ? \"TURBO\" : ((wantTier >= 2u) ? \"BURST\" : ((wantTier == 1u) ? \"MED\" : \"IDLE\")));\n"
        "                uint32_t tl0 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1208u) : 0u;\n"
        "                uint32_t tl1 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;\n"
        "                uint32_t tl2 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;\n"
        "                IOLog(\"Tb375fcMali: [mali-hw #%u %s] gf=%u sf=%u gv=%u avgMHz=%u sh=0x%x | dram=%u cpu=%u/%u/%u/%u req=%u/%u/%u tlim=%u/%u/%u tc=%u dvfs=%u/%u\\n\",\n"
        "                      logSeq, tstr, gf, sf, gv, avgMhz,\n"
        "                      gMali.maliReg.va ? rd32(gMali.maliReg.va, 0x0140u) : 0u,",
        "                const char *tstr = (wantTier == 3u) ? (gSlp ? \"SLEEP-26M\" : \"SLEEP\") : ((wantGpuTier >= 3u) ? \"TURBO\" : ((wantTier >= 2u) ? \"BURST\" : ((wantTier == 1u) ? \"MED\" : \"IDLE\")));\n"
        "                uint32_t tl0 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1208u) : 0u;\n"
        "                uint32_t tl1 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x120cu) : 0u;\n"
        "                uint32_t tl2 = gMali.csramMap.va ? rd32(gMali.csramMap.va, 0xc00u + 0x1210u) : 0u;\n"
        "                IOLog(\"Tb375fcMali: [mali-hw #%u %s] gf=%u sf=%u gv=%u avgMHz=%u sh=0x%x | dram=%u cpu=%u/%u/%u/%u req=%u/%u/%u tlim=%u/%u/%u tc=%u dvfs=%u/%u\\n\",\n"
        "                      logSeq, tstr, gf, sf, gv, avgMhz,\n"
        "                      (!gSlp && gMali.maliReg.va) ? rd32(gMali.maliReg.va, 0x0140u) : 0u,",
        "v20as skip maliReg SHADER_READY read while GPUEB sleeping and tag SLEEP-26M",
    )
    fixed_txt = replace_exact(
        fixed_txt,
        "extern \"C\" void tb375fc_mali_note_display_power(bool on) {\n"
        "    if (on) {\n"
        "        tb375fc_mali_note_ui_activity();\n"
        "    }\n"
        "    /* Run 33d: on screen-off, let maliDriverWorker transition CPU/GPU/DRAM asynchronously\n"
        "     * within <=10ms via gTb375fcDisplayOff (avoiding synchronous MMIO inside Backlight lock path). */\n"
        "}",
        "extern \"C\" void tb375fc_mali_note_display_power(bool on) {\n"
        "    if (on) {\n"
        "        gpuebEnsureAwake(\"disp-pwr-on\");\n"
        "        tb375fc_mali_note_ui_activity();\n"
        "    }\n"
        "    thread_wakeup(reinterpret_cast<event_t>(&gMali.dvfsWakeEv));\n"
        "}",
        "v20as wake GPUEB and dvfsWakeEv immediately on tb375fc_mali_note_display_power",
    )

    drv_src = KDRV_DIR / "Tb375fcMaliDriver.cpp"
    drv_src.write_text(fixed_txt)
    drv_obj = KDRV_DIR / "Tb375fcMaliDriver.o"
    deferred_h = M5_KDRV / "stage4_deferred_metaclass.h"

    cmd = m5_mod.build_compile_cmd(s4, drv_src, drv_obj, ["-I", str(M5_KDRV), "-include", str(deferred_h)])
    res = subprocess.run(cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED:\n{res.stderr}\n{res.stdout}")

    drv_late, _ = s4.make_late_object(drv_obj, "Tb375fcMaliDriver.cpp")
    print(f"[1a/4] Compiled fixed {drv_late.name} ({drv_late.stat().st_size:,} B)", flush=True)

    # 1a-vdec. Compile MT6897 VDEC M1 driver (vdec/Tb375fcVdec.cpp) cleanly into kdriver/Tb375fcVdec.o
    vdec_dir = NATIVE_MALI_DIR / "vdec"
    vdec_src = vdec_dir / "Tb375fcVdec.cpp"
    vdec_obj = KDRV_DIR / "Tb375fcVdec.o"
    vdec_cmd = m5_mod.build_compile_cmd(s4, vdec_src, vdec_obj, ["-I", str(vdec_dir)])
    res = subprocess.run(vdec_cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for Tb375fcVdec.cpp:\n{res.stderr}\n{res.stdout}")
    s4.KERNEL_TARGET.check_object(vdec_obj.read_bytes(), vdec_obj.name)
    oh_v = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(vdec_obj)], text=True)
    assert "__mod_init_func" not in oh_v, "Tb375fcVdec.o must have 0 __mod_init_func sections!"
    print(f"[1a-vdec/4] Compiled {vdec_obj.name} ({vdec_obj.stat().st_size:,} B, KERNEL_TARGET PASS)", flush=True)

    # 1b. Copy patched M2-D IOBufferMemoryDescriptor.cpp (read-only) into gpu-native-mali/kdriver/
    #     and fix the ARM64 DC ZVA Alignment Fault (ESR=0x96000061) when gTbZcPool recycles a
    #     non-cacheable (kIOMapRealTimeCache=0x700 / kIOMapWriteCombineCache=0x400) display IOSurface!
    m2c = load_module("m2c_builder", BRINGUP / "m2c-base/build_m2c_kernel.py")
    orig_iobmd = (M2D / "xnu-src/iokit/Kernel/IOBufferMemoryDescriptor.cpp").read_text()
    fixed_iobmd = replace_exact(
        orig_iobmd,
        "extern uint64_t kvtophys(vm_offset_t va);\n",
        "extern uint64_t kvtophys(vm_offset_t va);\n"
        "extern void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr);\n"
        "extern unsigned int pmap_cache_attributes(ppnum_t pn);\n",
        "IOBMD pmap_set_cache_attributes + pmap_cache_attributes extern decl",
    )
    fixed_iobmd = replace_exact(
        fixed_iobmd,
        "struct TbZcPoolSlot {\n"
        "\tvoid *va;\n"
        "\tuint64_t pa;\n"
        "\tmach_vm_size_t size;\n"
        "\tvolatile uint32_t inUse;\n"
        "};",
        "struct TbZcPoolSlot {\n"
        "\tvoid *va;\n"
        "\tuint64_t pa;\n"
        "\tmach_vm_size_t size;\n"
        "\tvolatile uint32_t inUse;\n"
        "\tvolatile uint32_t clean;\n"
        "};",
        "IOBMD v20am track ZC pool clean state to eliminate 36ms triple flush_dcache64",
    )
    fixed_iobmd = replace_exact(
        fixed_iobmd,
        "\t\t__atomic_store_n(&gTbZcPool[i].inUse, 0u, __ATOMIC_RELEASE);",
        "\t\t__atomic_store_n(&gTbZcPool[i].clean, 1u, __ATOMIC_RELEASE);\n"
        "\t\t__atomic_store_n(&gTbZcPool[i].inUse, 0u, __ATOMIC_RELEASE);",
        "IOBMD v20am mark preallocated ZC pool slots clean after boot flush",
    )
    fixed_iobmd = replace_exact(
        fixed_iobmd,
        "\t\t\t\t\tif (zbuf) {\n"
        "\t\t\t\t\t\tflush_dcache64((addr64_t) zbuf, (unsigned) rc, false);\n"
        "\t\t\t\t\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");",
        "\t\t\t\t\tif (zbuf) {\n"
        "\t\t\t\t\t\t/* v20am: Skip redundant 12ms flush_dcache64 when pool slot is already clean! */\n"
        "\t\t\t\t\t\tif (poolIdx < 0 || __atomic_exchange_n(&gTbZcPool[poolIdx].clean, 0u, __ATOMIC_ACQ_REL) == 0u) {\n"
        "\t\t\t\t\t\t\tflush_dcache64((addr64_t) zbuf, (unsigned) rc, false);\n"
        "\t\t\t\t\t\t}\n"
        "\t\t\t\t\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");",
        "IOBMD v20am skip redundant alloc flush_dcache64 on clean ZC pool slot",
    )
    fixed_iobmd = replace_exact(
        fixed_iobmd,
        "\t\t} else if (options & kIOMapCacheMask) {\n"
        "\t\t\t// Prefetch each page to put entries into the pmap\n"
        "\t\t\tvolatile UInt8 *    startAddr = (UInt8 *)_buffer;\n"
        "\t\t\tvolatile UInt8 *    endAddr   = (UInt8 *)_buffer + capacity;\n"
        "\n"
        "\t\t\twhile (startAddr < endAddr) {\n"
        "\t\t\t\tUInt8 dummyVar = *startAddr;\n"
        "\t\t\t\t(void) dummyVar;\n"
        "\t\t\t\tstartAddr += page_size;\n"
        "\t\t\t}\n"
        "\t\t\tif (zcAllocated && zcAlignedCap) {\n"
        "\t\t\t\tflush_dcache64((addr64_t) _buffer, (unsigned) zcAlignedCap, false);\n"
        "\t\t\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "\t\t\t}\n"
        "\t\t}",
        "\t\t} else if ((options & kIOMapCacheMask) && !zcAllocated) {\n"
        "\t\t\t// Prefetch each page to put entries into the pmap (gTbZcPool is already wired at boot;\n"
        "\t\t\t// skipping prefault + duplicate 12ms flush_dcache64 keeps 0 lines in CPU D-cache!)\n"
        "\t\t\tvolatile UInt8 *    startAddr = (UInt8 *)_buffer;\n"
        "\t\t\tvolatile UInt8 *    endAddr   = (UInt8 *)_buffer + capacity;\n"
        "\n"
        "\t\t\twhile (startAddr < endAddr) {\n"
        "\t\t\t\tUInt8 dummyVar = *startAddr;\n"
        "\t\t\t\t(void) dummyVar;\n"
        "\t\t\t\tstartAddr += page_size;\n"
        "\t\t\t}\n"
        "\t\t}",
        "IOBMD v20am eliminate duplicate 12ms second flush_dcache64 on wired ZC pool",
    )
    fixed_iobmd = replace_exact(
        fixed_iobmd,
        "static constexpr uint32_t kTbZcPoolCount = 5u;",
        "static constexpr uint32_t kTbZcPoolCount = 8u;",
        "IOBMD v20i expand gTbZcPool 5 -> 8 slots (eliminates backboardd contig alloc NULL fallback)",
    )
    fixed_iobmd = replace_exact(
        fixed_iobmd,
        "\tprintf(\"[tb375fc-zc] prealloc pool: %u/%u slots (%llu B < 4GiB) pa=[0x%llx,0x%llx,0x%llx,0x%llx,0x%llx]\\n\",\n"
        "\t    ok, kTbZcPoolCount, (unsigned long long) kTbZcPoolCap,\n"
        "\t    (unsigned long long) gTbZcPool[0].pa, (unsigned long long) gTbZcPool[1].pa,\n"
        "\t    (unsigned long long) gTbZcPool[2].pa, (unsigned long long) gTbZcPool[3].pa,\n"
        "\t    (unsigned long long) gTbZcPool[4].pa);",
        "\tprintf(\"[tb375fc-zc] prealloc pool: %u/%u slots (%llu B < 4GiB) pa=[0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx]\\n\",\n"
        "\t    ok, kTbZcPoolCount, (unsigned long long) kTbZcPoolCap,\n"
        "\t    (unsigned long long) gTbZcPool[0].pa, (unsigned long long) gTbZcPool[1].pa,\n"
        "\t    (unsigned long long) gTbZcPool[2].pa, (unsigned long long) gTbZcPool[3].pa,\n"
        "\t    (unsigned long long) gTbZcPool[4].pa, (unsigned long long) gTbZcPool[5].pa,\n"
        "\t    (unsigned long long) gTbZcPool[6].pa, (unsigned long long) gTbZcPool[7].pa);",
        "IOBMD v20i log all 8 preallocated ZC pool slots",
    )
    fixed_iobmd = replace_exact(
        fixed_iobmd,
        "\t\tif (kInternalFlagZcPool & internalFlags) {\n"
        "\t\t\tbzero(buffer, size);\n"
        "\t\t\tflush_dcache64((addr64_t) buffer, (unsigned) size, false);\n"
        "\t\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "\t\t\tfor (uint32_t pi = 0; pi < kTbZcPoolCount; ++pi) {\n"
        "\t\t\t\tif (gTbZcPool[pi].va == buffer) {\n"
        "\t\t\t\t\t__atomic_store_n(&gTbZcPool[pi].inUse, 0u, __ATOMIC_RELEASE);\n"
        "\t\t\t\t\tbreak;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n",
        "\t\tif (kInternalFlagZcPool & internalFlags) {\n"
        "\t\t\t/* ARM64 DC ZVA in bzero() faults (ESR=0x96000061) on VM_WIMG_RT/WCOMB pages.\n"
        "\t\t\t * Zero via explicit volatile 64-bit stores. If pmap is already WC/RT (!= DEFAULT),\n"
        "\t\t\t * stores bypass CPU D-cache straight to DRAM so dsb sy suffices (saves 12ms flush!). */\n"
        "\t\t\tuint64_t poolBasePa = 0;\n"
        "\t\t\tint freePoolIdx = -1;\n"
        "\t\t\tfor (uint32_t pi = 0; pi < kTbZcPoolCount; ++pi) {\n"
        "\t\t\t\tif (gTbZcPool[pi].va == buffer) {\n"
        "\t\t\t\t\tpoolBasePa = gTbZcPool[pi].pa;\n"
        "\t\t\t\t\tfreePoolIdx = (int) pi;\n"
        "\t\t\t\t\tbreak;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\tbool isNonCacheable = (poolBasePa != 0ULL) && (pmap_cache_attributes((ppnum_t) atop(poolBasePa)) != VM_WIMG_DEFAULT);\n"
        "\t\t\tvolatile uint64_t *zp = (volatile uint64_t *) buffer;\n"
        "\t\t\tsize_t nq = (size_t) size >> 3;\n"
        "\t\t\tsize_t qi = 0;\n"
        "\t\t\tfor (; qi + 8u <= nq; qi += 8u) {\n"
        "\t\t\t\tzp[qi + 0u] = 0; zp[qi + 1u] = 0; zp[qi + 2u] = 0; zp[qi + 3u] = 0;\n"
        "\t\t\t\tzp[qi + 4u] = 0; zp[qi + 5u] = 0; zp[qi + 6u] = 0; zp[qi + 7u] = 0;\n"
        "\t\t\t}\n"
        "\t\t\tfor (; qi < nq; ++qi) zp[qi] = 0;\n"
        "\t\t\tif (!isNonCacheable) {\n"
        "\t\t\t\tflush_dcache64((addr64_t) buffer, (unsigned) size, false);\n"
        "\t\t\t}\n"
        "\t\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "\t\t\tif (freePoolIdx >= 0) {\n"
        "\t\t\t\tif (isNonCacheable || (options & kIOMapCacheMask)) {\n"
        "\t\t\t\t\tsize_t npg = (size_t) gTbZcPool[freePoolIdx].size / page_size;\n"
        "\t\t\t\t\tfor (size_t pg = 0; pg < npg; ++pg) {\n"
        "\t\t\t\t\t\tpmap_set_cache_attributes((ppnum_t) atop(poolBasePa + (uint64_t) pg * page_size), VM_WIMG_DEFAULT);\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "\t\t\t\t}\n"
        "\t\t\t\t__atomic_store_n(&gTbZcPool[freePoolIdx].clean, 1u, __ATOMIC_RELEASE);\n"
        "\t\t\t\t__atomic_store_n(&gTbZcPool[freePoolIdx].inUse, 0u, __ATOMIC_RELEASE);\n"
        "\t\t\t}\n",
        "IOBMD v20am non-DC-ZVA free skipping 12ms flush on WC/RT pages + clean-state reuse",
    )
    fixed_iobmd = replace_exact(
        fixed_iobmd,
        "\t\t\t\t\tif (!zbuf) {\n"
        "\t\t\t\t\t\tzbuf = (void *) IOKernelAllocateWithPhysicalRestrict(kheap,\n"
        "\t\t\t\t\t\t    rc, 0xFFFFFFFFULL, page_size, true, true);\n"
        "\t\t\t\t\t\tif (zbuf) {\n"
        "\t\t\t\t\t\t\tpa = kvtophys((vm_offset_t) zbuf);\n"
        "\t\t\t\t\t\t\tif (pa < 0x40000000ULL || (pa + rc) > 0x100000000ULL) {\n"
        "\t\t\t\t\t\t\t\tIOKernelFreePhysical(kheap, (mach_vm_address_t) zbuf, rc);\n"
        "\t\t\t\t\t\t\t\tzbuf = NULL;\n"
        "\t\t\t\t\t\t\t}\n"
        "\t\t\t\t\t\t}\n"
        "\t\t\t\t\t}\n",
        "\t\t\t\t\t/* v17: NEVER call runtime IOKernelAllocateWithPhysicalRestrict(5290 contig pages)\n"
        "\t\t\t\t\t * when all 5 early-boot gTbZcPool slots are busy! On fragmented RAM it scans all\n"
        "\t\t\t\t\t * 695,917 pages 2x + runs zone_gc() 2x, freezing backboardd for 80-770ms on every\n"
        "\t\t\t\t\t * App Library / Today View / App Exit snapshot! Fall back to pageable in 0.00ms. */\n",
        "IOBMD disable runtime 80-770ms vm_page_find_contiguous stall when gTbZcPool is full",
    )
    iobmd_src = KDRV_DIR / "IOBufferMemoryDescriptor.cpp"
    iobmd_src.write_text(fixed_iobmd)
    iobmd_obj = KDRV_DIR / "IOBufferMemoryDescriptor.cpo"
    iobmd_rec = m2c.load_compile_record("iokit/DEVELOPMENT/IOBufferMemoryDescriptor.cpo.json")
    m2c.compile_from_record(iobmd_rec, iobmd_src, iobmd_obj, prepend_flags=["-I", str(k_mod.VA47_INC_DIR)])
    # Disassembly audit: verify IOBufferMemoryDescriptor::free() has ZERO bzero / dc zva!
    dis_free = subprocess.check_output(
        [str(LLVM_BIN / "llvm-objdump"), "-d", "--disassemble-symbols=__ZN24IOBufferMemoryDescriptor4freeEv", str(iobmd_obj)],
        text=True,
    )
    assert "bzero" not in dis_free and "dc\tzva" not in dis_free, f"DC ZVA / bzero still in IOBMD::free!\n{dis_free}"
    print(f"[1b/4] Compiled fixed {iobmd_obj.name} ({iobmd_obj.stat().st_size:,} B, 0 bzero/dc-zva in free())", flush=True)

    # 1c. Copy m2d-root/gop-m3/NativeLegacyDisplay.cpp (read-only!) into gpu-native-mali/kdriver/
    #     and patch Hardware-VBlank Phase-Locked 120Hz VSync (eliminates 8333us software timer vs
    #     8387us dual-DSI panel beat-frequency drops without touching m2d-root/gop-m3/ or Run 33h!).
    gop_m3_dir = M2D / "gop-m3"
    stage4_gop = STAGE4_DIR / "kexts/GopFramebuffer"
    orig_disp = (gop_m3_dir / "NativeLegacyDisplay.cpp").read_text()
    fixed_disp = replace_exact(
        orig_disp,
        "static uint32_t gMtkDsiCurHz = 144u;",
        "static uint32_t gMtkDsiCurHz = 144u;\n"
        "static volatile uint64_t gMtkDsiPeriodNs = 0ULL;\n"
        "static volatile uint64_t gMtkLastSofAbs = 0ULL;\n"
        "static volatile uint64_t gMtkLastSofCont = 0ULL;\n"
        "static volatile uint32_t gMtkVsyncLockLogs = 0u;\n"
        "/* v20ak (Issue #3a): Live 64-frame telescoping PeriodEstimator on FME_SOF timestamps\n"
        " * (only accepts contiguous 1-frame deltas within +-5% of gMtkDsiPeriodNs, shrinking\n"
        " *  polling jitter by 1/64 -> <0.16us precision). */\n"
        "struct MtkPeriodEstimator {\n"
        "    static constexpr uint32_t kCap = 64u;\n"
        "    uint64_t ringNs[kCap];\n"
        "    uint32_t head;\n"
        "    uint32_t count;\n"
        "    uint32_t gen;\n"
        "    uint32_t updateLogs;\n"
        "    uint64_t lastSofNs;\n"
        "    bool converged;\n"
        "};\n"
        "static MtkPeriodEstimator gMtkPeriodEst = {};\n"
        "static volatile uint32_t gMtkPeriodEstGen = 0u;\n"
        "static inline void mtkPeriodEstReset() {\n"
        "    __atomic_fetch_add(&gMtkPeriodEstGen, 1u, __ATOMIC_RELEASE);\n"
        "}\n"
        "static void mtkRecordSofTimestamp(uint64_t sofCont, uint64_t sofAbs) {\n"
        "    __atomic_store_n(&gMtkLastSofCont, sofCont, __ATOMIC_RELEASE);\n"
        "    __atomic_store_n(&gMtkLastSofAbs, sofAbs, __ATOMIC_RELEASE);\n"
        "    const uint64_t refNs = __atomic_load_n(&gMtkDsiPeriodNs, __ATOMIC_ACQUIRE);\n"
        "    if (refNs < 4000000ULL || refNs > 40000000ULL) return;\n"
        "    uint64_t nowNs = 0ULL;\n"
        "    absolutetime_to_nanoseconds(sofCont, &nowNs);\n"
        "    const uint32_t curGen = __atomic_load_n(&gMtkPeriodEstGen, __ATOMIC_ACQUIRE);\n"
        "    if (gMtkPeriodEst.gen != curGen) {\n"
        "        gMtkPeriodEst.gen = curGen;\n"
        "        gMtkPeriodEst.head = 0u;\n"
        "        gMtkPeriodEst.count = 0u;\n"
        "        gMtkPeriodEst.lastSofNs = 0ULL;\n"
        "        gMtkPeriodEst.converged = false;\n"
        "    }\n"
        "    const uint64_t loNs = (refNs * 19ULL) / 20ULL;\n"
        "    const uint64_t hiNs = (refNs * 21ULL) / 20ULL;\n"
        "    const uint64_t dtNs = (gMtkPeriodEst.lastSofNs != 0ULL && nowNs > gMtkPeriodEst.lastSofNs)\n"
        "        ? (nowNs - gMtkPeriodEst.lastSofNs) : 0ULL;\n"
        "    if (gMtkPeriodEst.count == 0u || dtNs < loNs || dtNs > hiNs) {\n"
        "        gMtkPeriodEst.ringNs[0] = nowNs;\n"
        "        gMtkPeriodEst.head = 1u;\n"
        "        gMtkPeriodEst.count = 1u;\n"
        "        gMtkPeriodEst.lastSofNs = nowNs;\n"
        "        return;\n"
        "    }\n"
        "    const uint32_t slot = gMtkPeriodEst.head & (MtkPeriodEstimator::kCap - 1u);\n"
        "    const uint64_t oldestNs = gMtkPeriodEst.ringNs[slot];\n"
        "    gMtkPeriodEst.ringNs[slot] = nowNs;\n"
        "    gMtkPeriodEst.head++;\n"
        "    gMtkPeriodEst.lastSofNs = nowNs;\n"
        "    if (gMtkPeriodEst.count < MtkPeriodEstimator::kCap) {\n"
        "        gMtkPeriodEst.count++;\n"
        "        return;\n"
        "    }\n"
        "    if (nowNs <= oldestNs) return;\n"
        "    const uint64_t estNs = ((nowNs - oldestNs) + 32ULL) >> 6;\n"
        "    if (estNs < loNs || estNs > hiNs) return;\n"
        "    const bool firstConv = !gMtkPeriodEst.converged;\n"
        "    if (firstConv || ((gMtkPeriodEst.head & 31u) == 0u)) {\n"
        "        const uint64_t newNs = firstConv ? estNs : ((refNs * 3ULL + estNs + 2ULL) >> 2);\n"
        "        gMtkPeriodEst.converged = true;\n"
        "        if (newNs != refNs) {\n"
        "            __atomic_store_n(&gMtkDsiPeriodNs, newNs, __ATOMIC_RELEASE);\n"
        "            if (gMtkPeriodEst.updateLogs < 8u) {\n"
        "                gMtkPeriodEst.updateLogs++;\n"
        "                IOLog(\"NativeLegacyDisplay: PeriodEstimator #%u ref=%lluns est64=%lluns -> %lluns\\n\",\n"
        "                      gMtkPeriodEst.updateLogs,\n"
        "                      (unsigned long long)refNs, (unsigned long long)estNs, (unsigned long long)newNs);\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "static int gMtkVbWaitEvt = 0;\n"
        "static inline void mtkSleepCriticalUs(uint32_t us) {\n"
        "    assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&gMtkVbWaitEvt),\n"
        "                                    THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,\n"
        "                                    us, 0u, kMicrosecondScale);\n"
        "    thread_block(THREAD_CONTINUE_NULL);\n"
        "}\n"
        "static inline void mtkSleepAbsCritical(uint64_t deadlineAbs) {\n"
        "    assert_wait_deadline_with_leeway(reinterpret_cast<event_t>(&gMtkVbWaitEvt),\n"
        "                                     THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,\n"
        "                                     deadlineAbs, 0ULL);\n"
        "    thread_block(THREAD_CONTINUE_NULL);\n"
        "}",
        "NativeLegacyDisplay HW VSync phase-lock globals + 64-frame PeriodEstimator + zero-leeway waits",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    uint64_t t0 = mach_continuous_time();\n"
        "    mtkClearIntsta(reg, mask);\n"
        "    if (reg1) mtkClearIntsta(reg1, mask);\n"
        "    for (uint32_t i = 0; i < 800u; ++i) {\n"
        "        if (((*reg & mask) != 0u) && (!reg1 || ((*reg1 & mask) != 0u))) {\n"
        "            return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);\n"
        "        }\n"
        "        delay_for_interval(25u, 1000u /* NSEC_PER_USEC */);\n"
        "    }",
        "    uint64_t t0 = mach_continuous_time();\n"
        "    /* v20al: Zero-leeway TIMEOUT_URGENCY_SYS_CRITICAL modulo-phase VBlank wait.\n"
        "     * Eliminates XNU delay_for_interval() +12.5% (+922us) timer coalescing overshoot\n"
        "     * that caused 23/245 (85.7% of Bilibili->Home) missed FME_SOF latches (16.75ms cascades)! */\n"
        "    const uint64_t lastSof = __atomic_load_n(&gMtkLastSofCont, __ATOMIC_ACQUIRE);\n"
        "    if (gMtkWaitMode == 1u && gMtkSofReady && lastSof != 0ULL && t0 >= lastSof) {\n"
        "        uint64_t perNs = __atomic_load_n(&gMtkDsiPeriodNs, __ATOMIC_ACQUIRE);\n"
        "        if (perNs == 0ULL) perNs = 8379620ULL;\n"
        "        if (perNs < 6500000ULL) perNs = 6500000ULL;\n"
        "        if (perNs > 17000000ULL) perNs = 17000000ULL;\n"
        "        const uint64_t periodUs = perNs / 1000ULL;\n"
        "        const uint64_t sinceSofUs = tbTicksToUs(t0 - lastSof);\n"
        "        if (sinceSofUs <= 1000000ULL) {\n"
        "            uint64_t sinceSofNs = 0ULL;\n"
        "            absolutetime_to_nanoseconds(t0 - lastSof, &sinceSofNs);\n"
        "            const uint64_t phaseNs = sinceSofNs % perNs;\n"
        "            const uint64_t phaseUs = phaseNs / 1000ULL;\n"
        "            if (phaseUs >= (periodUs - 750ULL) && phaseUs <= (periodUs - 60ULL) &&\n"
        "                ((*reg & 0x3u) == 0x2u) && (!reg1 || ((*reg1 & 0x3u) == 0x2u))) {\n"
        "                mtkClearIntsta(reg, mask);\n"
        "                if (reg1) mtkClearIntsta(reg1, mask);\n"
        "                return 0u;\n"
        "            }\n"
        "            mtkClearIntsta(reg, mask);\n"
        "            if (reg1) mtkClearIntsta(reg1, mask);\n"
        "            const uint64_t targetPhaseNs = perNs - 1050000ULL; /* 1.05ms before SOF = ~710us before FME_CPL */\n"
        "            if (phaseNs < targetPhaseNs) {\n"
        "                const uint64_t remNs = targetPhaseNs - phaseNs;\n"
        "                if (remNs >= 200000ULL) {\n"
        "                    uint64_t remTicks = 0ULL;\n"
        "                    nanoseconds_to_absolutetime(remNs, &remTicks);\n"
        "                    mtkSleepAbsCritical(mach_absolute_time() + remTicks);\n"
        "                }\n"
        "            }\n"
        "        } else {\n"
        "            mtkClearIntsta(reg, mask);\n"
        "            if (reg1) mtkClearIntsta(reg1, mask);\n"
        "        }\n"
        "    } else {\n"
        "        mtkClearIntsta(reg, mask);\n"
        "        if (reg1) mtkClearIntsta(reg1, mask);\n"
        "    }\n"
        "    for (uint32_t i = 0; i < 1200u; ++i) {\n"
        "        if (((*reg & mask) != 0u) && (!reg1 || ((*reg1 & mask) != 0u))) {\n"
        "            return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);\n"
        "        }\n"
        "        mtkSleepCriticalUs(15u);\n"
        "    }",
        "NativeLegacyDisplay v20aq zero-leeway SYS_CRITICAL modulo-phase wait + widened 60us VBlank catch + 15us poll",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    for (uint32_t i = 0; i < 400u; ++i) {\n"
        "        if (((*reg & 0x1u) != 0u) && (!reg1 || ((*reg1 & 0x1u) != 0u))) {\n"
        "            return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);\n"
        "        }\n"
        "        delay_for_interval(25u, 1000u);\n"
        "    }",
        "    for (uint32_t i = 0; i < 1000u; ++i) {\n"
        "        if (((*reg & 0x1u) != 0u) && (!reg1 || ((*reg1 & 0x1u) != 0u))) {\n"
        "            const uint32_t waited = (uint32_t)tbTicksToUs(mach_continuous_time() - t0);\n"
        "            mtkClearIntsta(reg, 0x3u);\n"
        "            if (reg1) mtkClearIntsta(reg1, 0x3u);\n"
        "            return waited;\n"
        "        }\n"
        "        mtkSleepCriticalUs(10u);\n"
        "    }",
        "NativeLegacyDisplay v20al zero-leeway 10us mtkWaitSofLatch + clean FME_CPL/FME_SOF clear",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "static uint32_t mtkMeasureRefreshUs() {\n"
        "    if (!gMtkOvl0) return 0u;\n"
        "    volatile uint32_t *reg = &gMtkOvl0[0x008 / 4];\n"
        "    mtkClearIntsta(reg, 0x2u);\n"
        "    uint64_t t1 = 0, t2 = 0;\n"
        "    for (uint32_t i = 0; i < 1600u; ++i) {\n"
        "        if ((*reg & 0x2u) != 0u) { t1 = mach_continuous_time(); mtkClearIntsta(reg, 0x2u); break; }\n"
        "        delay_for_interval(25u, 1000u);\n"
        "    }\n"
        "    if (!t1) return 0u;\n"
        "    for (uint32_t i = 0; i < 1600u; ++i) {\n"
        "        if ((*reg & 0x2u) != 0u) { t2 = mach_continuous_time(); break; }\n"
        "        delay_for_interval(25u, 1000u);\n"
        "    }\n"
        "    return t2 ? (uint32_t)tbTicksToUs(t2 - t1) : 0u;\n"
        "}",
        "static uint64_t mtkMeasureRefreshNs(uint32_t frames = 24u) {\n"
        "    if (!gMtkOvl0 || frames == 0u) return 0ULL;\n"
        "    volatile uint32_t *reg = &gMtkOvl0[0x008 / 4];\n"
        "    mtkClearIntsta(reg, 0x2u);\n"
        "    uint64_t tStart = 0ULL, tPrev = 0ULL, tLast = 0ULL;\n"
        "    uint64_t minStepNs = ~0ULL;\n"
        "    uint32_t edges = 0u;\n"
        "    for (uint32_t i = 0u; i < 8000u; ++i) {\n"
        "        if ((*reg & 0x2u) != 0u) {\n"
        "            tStart = mach_continuous_time();\n"
        "            tPrev = tStart;\n"
        "            mtkClearIntsta(reg, 0x2u);\n"
        "            break;\n"
        "        }\n"
        "        delay_for_interval(5u, 1000u);\n"
        "    }\n"
        "    if (!tStart) return 0ULL;\n"
        "    const uint32_t maxAttempts = frames + 12u;\n"
        "    for (uint32_t k = 0u; k < maxAttempts && edges < frames; ++k) {\n"
        "        bool got = false;\n"
        "        for (uint32_t i = 0u; i < 8000u; ++i) {\n"
        "            if ((*reg & 0x2u) != 0u) {\n"
        "                const uint64_t tNow = mach_continuous_time();\n"
        "                mtkClearIntsta(reg, 0x2u);\n"
        "                uint64_t stepNs = 0ULL;\n"
        "                absolutetime_to_nanoseconds(tNow - tPrev, &stepNs);\n"
        "                const uint64_t tPrevEdge = tPrev;\n"
        "                tPrev = tNow;\n"
        "                if (stepNs >= 4000000ULL && stepNs <= 40000000ULL) {\n"
        "                    if (minStepNs != ~0ULL && stepNs > (minStepNs * 3ULL) / 2ULL) {\n"
        "                        tStart = tNow;\n"
        "                        tLast = 0ULL;\n"
        "                        edges = 0u;\n"
        "                    } else if (minStepNs != ~0ULL && stepNs * 3ULL < minStepNs * 2ULL) {\n"
        "                        minStepNs = stepNs;\n"
        "                        tStart = tPrevEdge;\n"
        "                        tLast = tNow;\n"
        "                        edges = 1u;\n"
        "                    } else {\n"
        "                        if (stepNs < minStepNs) minStepNs = stepNs;\n"
        "                        tLast = tNow;\n"
        "                        ++edges;\n"
        "                    }\n"
        "                } else {\n"
        "                    tStart = tNow;\n"
        "                    tLast = 0ULL;\n"
        "                    edges = 0u;\n"
        "                }\n"
        "                got = true;\n"
        "                break;\n"
        "            }\n"
        "            delay_for_interval(5u, 1000u);\n"
        "        }\n"
        "        if (!got) break;\n"
        "    }\n"
        "    if (edges == 0u || tLast <= tStart) return 0ULL;\n"
        "    uint64_t spanNs = 0ULL;\n"
        "    absolutetime_to_nanoseconds(tLast - tStart, &spanNs);\n"
        "    return (spanNs + (edges >> 1)) / edges;\n"
        "}\n"
        "static uint32_t mtkMeasureRefreshUs() {\n"
        "    const uint64_t ns = mtkMeasureRefreshNs(24u);\n"
        "    return ns ? (uint32_t)((ns + 500ULL) / 1000ULL) : 0u;\n"
        "}",
        "NativeLegacyDisplay v20ak 24-frame 5us exact-ns mtkMeasureRefreshNs",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    const uint32_t perAfter = mtkMeasureRefreshUs();\n"
        "    if (perAfter >= 4000u && perAfter <= 40000u) gMtkDsiCurHz = (1000000u + perAfter / 2u) / perAfter;\n"
        "    IOLog(\"NativeLegacyDisplay: MT6897 DSI switch -> %uHz (dt=0x%02x) stopUs=(%u,%u) cmdOk=0x%x | period %uus(~%uHz) -> %uus(~%uHz)\\n\",\n"
        "          targetHz, (unsigned)cmdDataId, stopUs0, stopUs1, cmdOk,\n"
        "          perBefore, perBefore ? (1000000u / perBefore) : 0u,\n"
        "          perAfter, perAfter ? (1000000u / perAfter) : 0u);",
        "    const uint64_t perAfterNs = mtkMeasureRefreshNs(24u);\n"
        "    const uint32_t perAfter = perAfterNs ? (uint32_t)((perAfterNs + 500ULL) / 1000ULL) : 0u;\n"
        "    if (perAfterNs >= 4000000ULL && perAfterNs <= 40000000ULL) {\n"
        "        gMtkDsiCurHz = (1000000u + perAfter / 2u) / perAfter;\n"
        "        __atomic_store_n(&gMtkDsiPeriodNs, perAfterNs, __ATOMIC_RELEASE);\n"
        "        mtkPeriodEstReset();\n"
        "    }\n"
        "    IOLog(\"NativeLegacyDisplay: MT6897 DSI switch -> %uHz (dt=0x%02x) stopUs=(%u,%u) cmdOk=0x%x | period %uus(~%uHz) -> %lluns(%uus,~%uHz)\\n\",\n"
        "          targetHz, (unsigned)cmdDataId, stopUs0, stopUs1, cmdOk,\n"
        "          perBefore, perBefore ? (1000000u / perBefore) : 0u,\n"
        "          (unsigned long long)perAfterNs, perAfter, perAfter ? (1000000u / perAfter) : 0u);",
        "NativeLegacyDisplay v20ak publish exact sub-us gMtkDsiPeriodNs and log perNs",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "static volatile uint64_t gMtkDsiPeriodNs = 0ULL;",
        "extern \"C\" int sysctl_thread_bind_cpuid(int cpuid);\n"
        "extern \"C\" int cpu_number(void);\n"
        "static volatile uint64_t gMtkDsiPeriodNs = 0ULL;",
        "Declare sysctl_thread_bind_cpuid and cpu_number at file scope in NativeLegacyDisplay",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "            HalfPresentJob job = gHalfPresJob;\n"
        "            gHalfPresPending = false;\n"
        "            IOLockUnlock(gHalfPresLock);",
        "            HalfPresentJob job = gHalfPresJob;\n"
        "            gHalfPresPending = false;\n"
        "            IOLockUnlock(gHalfPresLock);\n"
        "            static bool sDispBoundPcore = false;\n"
        "            if (!sDispBoundPcore) {\n"
        "                sDispBoundPcore = true;\n"
        "                int c0 = cpu_number();\n"
        "                int brc = sysctl_thread_bind_cpuid(6);\n"
        "                IOLog(\"NativeLegacyDisplay: [pcore] halfPresenterLoop cpu %d->6(now=%d) rc=%d\\n\",\n"
        "                      c0, cpu_number(), brc);\n"
        "            }",
        "NativeLegacyDisplay pin halfPresenterLoop to Cortex-A715 cpu 6 on first frame",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "            bool ok = false;\n"
        "            if (job.isMtkZeroCopy) {",
        "            bool ok = false;\n"
        "            bool completedEarly = false;\n"
        "            if (job.isMtkZeroCopy) {",
        "NativeLegacyDisplay completedEarly flag in halfPresenterLoop",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "            sofUs = mtkWaitSofLatch();",
        "            sofUs = mtkWaitSofLatch();\n"
        "            __atomic_store_n(&gMtkLastSofCont, mach_continuous_time(), __ATOMIC_RELEASE);\n"
        "            __atomic_store_n(&gMtkLastSofAbs, mach_absolute_time(), __ATOMIC_RELEASE);",
        "NativeLegacyDisplay record FME_SOF timestamp (pipe=1)",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "                    const uint64_t tFlip0 = mach_continuous_time();\n"
        "                    mtkFlipPhys(job.zcPhys, (uint32_t)job.srcStride);\n"
        "                    const uint64_t flipUs = tbTicksToUs(mach_continuous_time() - tFlip0);\n"
        "                    const uint32_t sofUs = mtkWaitSofLatch();\n"
        "                    const uint64_t tNowFlip = mach_continuous_time();\n"
        "                    const uint64_t dtPrevUs = gMtkLastFlipTicks ? tbTicksToUs(tNowFlip - gMtkLastFlipTicks) : 0ULL;\n"
        "                    gMtkLastFlipTicks = tNowFlip;\n"
        "                    if (gMtkZcLock) IOLockLock(gMtkZcLock);\n"
        "                    gMtkShownSlot = job.zcSlot;\n"
        "                    gMtkDirectBoot = false;\n"
        "                    gMtkShownStride = (uint32_t)job.srcStride;\n"
        "                    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n"
        "                    tb375fc_backlight_on_frame_presented();\n"
        "                    ok = true;\n"
        "                    const uint32_t nFlip = ++gMtkFlipCount;\n"
        "                    bool traceNow = false;\n"
        "                    if (gMtkTraceLeft > 0u) { gMtkTraceLeft = gMtkTraceLeft - 1u; traceNow = true; }\n"
        "                    if (traceNow || nFlip <= 16u || (nFlip % 120u) == 0u) {\n"
        "                        IOLog(\"NativeLegacyDisplay: ZC flip #%u pipe=0 slot=%d pa=0x%08x stride=%llu want=%llu wsWait=%uus vbWait=%uus flip=%lluus sofWait=%uus total=%lluus dt=%lluus\\n\",\n"
        "                              nFlip, job.zcSlot, job.zcPhys, (unsigned long long)job.srcStride,\n"
        "                              (unsigned long long)job.wantWsSeq,\n"
        "                              wsWaitUs, vbUs, (unsigned long long)flipUs, sofUs,\n"
        "                              (unsigned long long)tbTicksToUs(tNowFlip - tConv0),\n"
        "                              (unsigned long long)dtPrevUs);\n"
        "                    }",
        "                    const uint64_t tFlip0 = mach_continuous_time();\n"
        "                    mtkFlipPhys(job.zcPhys, (uint32_t)job.srcStride);\n"
        "                    const uint64_t flipUs = tbTicksToUs(mach_continuous_time() - tFlip0);\n"
        "                    if (gMtkZcLock) IOLockLock(gMtkZcLock);\n"
        "                    gMtkShownSlot = job.zcSlot;\n"
        "                    gMtkDirectBoot = false;\n"
        "                    gMtkShownStride = (uint32_t)job.srcStride;\n"
        "                    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n"
        "                    ok = true;\n"
        "                    /* FME_CPL already confirmed OVL0+OVL1 finished 100% of slot_{N-1}, and\n"
        "                     * mtkFlipPhys programmed slot_N for the upcoming FME_SOF (~340us away).\n"
        "                     * Retire Swap N BEFORE mtkWaitSofLatch + IOLog + OSSafeReleaseNULL (~650us\n"
        "                     * earlier) so backboardd never loses its 120Hz tick race by 150us, while\n"
        "                     * still waiting for FME_SOF before starting Swap N+1! */\n"
        "                    uint64_t copyEndEarly;\n"
        "                    __asm__ volatile(\"isb\\n\\tmrs %0, cntpct_el0\" : \"=r\"(copyEndEarly));\n"
        "                    job.display->halfPresentComplete(job.request, true, job.length, copyEndEarly - copyStart, false);\n"
        "                    completedEarly = true;\n"
        "                    const uint32_t sofUs = mtkWaitSofLatch();\n"
        "                    const uint64_t tNowFlip = mach_continuous_time();\n"
        "                    mtkRecordSofTimestamp(tNowFlip, mach_absolute_time());\n"
        "                    const uint64_t dtPrevUs = gMtkLastFlipTicks ? tbTicksToUs(tNowFlip - gMtkLastFlipTicks) : 0ULL;\n"
        "                    gMtkLastFlipTicks = tNowFlip;\n"
        "                    tb375fc_backlight_on_frame_presented();\n"
        "                    const uint32_t nFlip = ++gMtkFlipCount;\n"
        "                    bool traceNow = false;\n"
        "                    if (gMtkTraceLeft > 0u) { gMtkTraceLeft = gMtkTraceLeft - 1u; traceNow = true; }\n"
        "                    if (traceNow || nFlip <= 16u || (nFlip % 120u) == 0u) {\n"
        "                        IOLog(\"NativeLegacyDisplay: ZC flip #%u pipe=0 slot=%d pa=0x%08x stride=%llu want=%llu wsWait=%uus vbWait=%uus flip=%lluus sofWait=%uus total=%lluus dt=%lluus\\n\",\n"
        "                              nFlip, job.zcSlot, job.zcPhys, (unsigned long long)job.srcStride,\n"
        "                              (unsigned long long)job.wantWsSeq,\n"
        "                              wsWaitUs, vbUs, (unsigned long long)flipUs, sofUs,\n"
        "                              (unsigned long long)tbTicksToUs(tNowFlip - tConv0),\n"
        "                              (unsigned long long)dtPrevUs);\n"
        "                    }",
        "NativeLegacyDisplay zero-race FME_CPL retire before FME_SOF wait & IOLog",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "            job.display->halfPresentComplete(job.request, ok, job.length, copyEnd - copyStart, job.isHalf);\n"
        "            job.display->release();",
        "            if (!completedEarly) {\n"
        "                job.display->halfPresentComplete(job.request, ok, job.length, copyEnd - copyStart, job.isHalf);\n"
        "            }\n"
        "            job.display->release();",
        "NativeLegacyDisplay skip duplicate halfPresentComplete when completedEarly",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    void armVsync() {\n"
        "        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;\n"
        "        vsyncArmed=true;vsyncNext=mach_absolute_time()+vsyncInterval;\n"
        "        vsyncTimer->wakeAtTime(vsyncNext);native_legacy_vsync_observed(0,vsyncHz);\n"
        "    }\n"
        "    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}\n"
        "    void vsyncTick() {\n"
        "        vsyncArmed=false;\n"
        "        if(!vsyncTimer)return;\n"
        "        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}\n"
        "        const uint64_t now=mach_absolute_time();\n"
        "        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);\n"
        "        native_legacy_vsync_observed(1,vsyncHz);\n"
        "        vsyncNext+=vsyncInterval;\n"
        "        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}\n"
        "        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);\n"
        "    }",
        "    void syncHwVsyncInterval() {\n"
        "        if (!gMtkZcOn || vsyncHz != 120u || gMtkDsiCurHz < 115u || gMtkDsiCurHz > 125u) return;\n"
        "        const uint64_t perNs = __atomic_load_n(&gMtkDsiPeriodNs, __ATOMIC_ACQUIRE);\n"
        "        if (perNs >= 7800000ULL && perNs <= 9000000ULL) {\n"
        "            uint64_t hwInt = 0;\n"
        "            nanoseconds_to_absolutetime(perNs, &hwInt);\n"
        "            if (hwInt > 0 && hwInt != vsyncInterval) {\n"
        "                vsyncInterval = hwInt;\n"
        "                if (__atomic_fetch_add(&gMtkVsyncLockLogs, 1u, __ATOMIC_RELAXED) < 4u) {\n"
        "                    IOLog(\"NativeLegacyDisplay: VSync HW-locked period=%lluns (abs=%llu, hz=%u)\\n\",\n"
        "                          (unsigned long long)perNs, (unsigned long long)hwInt, vsyncHz);\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    uint64_t phaseLockVsyncNext(uint64_t now, uint64_t next) const {\n"
        "        if (!gMtkZcOn || vsyncHz != 120u || gMtkDsiCurHz < 115u || gMtkDsiCurHz > 125u || vsyncInterval == 0) return next;\n"
        "        const uint64_t sof = __atomic_load_n(&gMtkLastSofAbs, __ATOMIC_ACQUIRE);\n"
        "        if (sof == 0 || now < sof || (now - sof) > vsyncInterval * 12ULL) return next;\n"
        "        /* v20: Wake backboardd 1.8ms BEFORE FME_SOF (~1.45ms before FME_CPL, tunable via\n"
        "         * vsync-lead-us=0..3500) so CPU prep overlaps OVL scanout of Swap N-1, giving heavy\n"
        "         * blur GPU passes (5.0-7.2ms) +1.8ms headroom to hit 120Hz with zero tearing/race! */\n"
        "        static uint32_t sLeadUs = 0xFFFFFFFFu;\n"
        "        if (sLeadUs == 0xFFFFFFFFu) {\n"
        "            uint32_t lv = 1800u;\n"
        "            if (PE_parse_boot_argn(\"vsync-lead-us\", &lv, sizeof(lv)) && lv <= 3500u) sLeadUs = lv;\n"
        "            else sLeadUs = 1800u;\n"
        "            IOLog(\"NativeLegacyDisplay: VSync phase lead=%uus\\n\", sLeadUs);\n"
        "        }\n"
        "        uint64_t offAbs = 0;\n"
        "        uint64_t phaseOrigin = sof;\n"
        "        if (sLeadUs > 0u) {\n"
        "            nanoseconds_to_absolutetime((uint64_t)sLeadUs * 1000ULL, &offAbs);\n"
        "            phaseOrigin = (sof > offAbs) ? (sof - offAbs) : sof;\n"
        "        } else {\n"
        "            nanoseconds_to_absolutetime(250000ULL, &offAbs);\n"
        "            phaseOrigin = sof + offAbs;\n"
        "        }\n"
        "        if (next < phaseOrigin) return next;\n"
        "        const uint64_t rem = (next - phaseOrigin) % vsyncInterval;\n"
        "        int64_t err = (rem <= (vsyncInterval >> 1))\n"
        "            ? -(int64_t)rem\n"
        "            : (int64_t)(vsyncInterval - rem);\n"
        "        const int64_t maxStep = (int64_t)(vsyncInterval >> 2);\n"
        "        if (err > maxStep) err = maxStep;\n"
        "        if (err < -maxStep) err = -maxStep;\n"
        "        const uint64_t adj = (uint64_t)((int64_t)next + err);\n"
        "        return (adj >= now + (vsyncInterval >> 1)) ? adj : next;\n"
        "    }\n"
        "    void armVsync() {\n"
        "        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;\n"
        "        syncHwVsyncInterval();\n"
        "        const uint64_t now=mach_absolute_time();\n"
        "        vsyncArmed=true;vsyncNext=phaseLockVsyncNext(now,now+vsyncInterval);\n"
        "        vsyncTimer->wakeAtTime(vsyncNext);native_legacy_vsync_observed(0,vsyncHz);\n"
        "    }\n"
        "    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}\n"
        "    void vsyncTick() {\n"
        "        vsyncArmed=false;\n"
        "        if(!vsyncTimer)return;\n"
        "        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}\n"
        "        syncHwVsyncInterval();\n"
        "        const uint64_t now=mach_absolute_time();\n"
        "        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);\n"
        "        native_legacy_vsync_observed(1,vsyncHz);\n"
        "        vsyncNext+=vsyncInterval;\n"
        "        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}\n"
        "        vsyncNext=phaseLockVsyncNext(now,vsyncNext);\n"
        "        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);\n"
        "    }",
        "NativeLegacyDisplay HW-VBlank phase-locked armVsync + vsyncTick",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "        startVsync();startDirect();return true;",
        "        startDirect();startVsync();return true;",
        "NativeLegacyDisplay startDirect before startVsync so gMtkDsiPeriodNs is measured first",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "        unsigned locked=0;PE_parse_boot_argn(\"vsync-fixed\",&locked,sizeof(locked));\n"
        "        const uint64_t interval=(1ull<<32)/hz;\n"
        "        uint64_t machTime=0;nanoseconds_to_absolutetime(interval*1000000000ull>>32,&machTime);\n"
        "        words[0]=interval;words[1]=machTime;\n"
        "        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}",
        "        /* NT36532 dual-DSI panel is fixed-refresh 120Hz (no VRR). Default locked=1 so\n"
        "         * QuartzCore ProMotion does not downclock decelerating animations to 80Hz/60Hz\n"
        "         * (2:1 judder 16.8/8.4ms on a fixed 120Hz LCD!). Override via vsync-fixed=0. */\n"
        "        unsigned locked = (gMtkZcOn && hz == 120u) ? 1u : 0u;\n"
        "        PE_parse_boot_argn(\"vsync-fixed\", &locked, sizeof(locked));\n"
        "        uint64_t interval=(1ull<<32)/hz;\n"
        "        uint64_t machTime=0;\n"
        "        if (gMtkZcOn && hz == 120u) {\n"
        "            const uint64_t perNs = __atomic_load_n(&gMtkDsiPeriodNs, __ATOMIC_ACQUIRE);\n"
        "            if (perNs >= 7800000ULL && perNs <= 9000000ULL) {\n"
        "                interval = ((perNs << 32) + 500000000ULL) / 1000000000ULL;\n"
        "                nanoseconds_to_absolutetime(perNs, &machTime);\n"
        "                static uint32_t sRefAttrLogs = 0u;\n"
        "                if (__atomic_fetch_add(&sRefAttrLogs, 1u, __ATOMIC_RELAXED) < 4u) {\n"
        "                    IOLog(\"NativeLegacyDisplay: getRefreshAttributes HW-locked perNs=%llu interval=0x%llx mach=%llu fixed=%u locked=%u\\n\",\n"
        "                          (unsigned long long)perNs, (unsigned long long)interval, (unsigned long long)machTime, fixed ? 1u : 0u, locked);\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        if (machTime == 0) nanoseconds_to_absolutetime((interval * 1000000000ull) >> 32, &machTime);\n"
        "        words[0]=interval;words[1]=machTime;\n"
        "        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}",
        "NativeLegacyDisplay publish exact measured HW fixed-120Hz period in getRefreshAttributes",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "        case 'T': case 't':\n"
        "            gMtkTraceLeft = 24u;\n"
        "            IOLog(\"NativeLegacyDisplay: MT6897 ZC flip trace armed (next 24 flips)\\n\");",
        "        case 'T': case 't':\n"
        "            gMtkTraceLeft = 48u;\n"
        "            IOLog(\"NativeLegacyDisplay: MT6897 ZC flip trace armed (next 48 flips)\\n\");\n"
        "            break;\n"
        "        case 'H':\n"
        "            gMtkHudEn = !gMtkHudEn;\n"
        "            IOLog(\"NativeLegacyDisplay: [fps-hud] toggled -> %u\\n\", gMtkHudEn ? 1u : 0u);\n"
        "            break;\n"
        "        case 'h': {\n"
        "            uint32_t fps10 = 0u, lastDt = 0u;\n"
        "            mtkHudComputeStats(&fps10, &lastDt);\n"
        "            uint32_t gmhz = (&tb375fc_mali_cur_gpu_mhz) ? tb375fc_mali_cur_gpu_mhz() : 0u;\n"
        "            IOLog(\"NativeLegacyDisplay: [fps-hud] en=%u fps=%u.%u dt=%u.%ums gpu=%uMHz flips=%u\\n\",\n"
        "                  gMtkHudEn ? 1u : 0u, fps10 / 10u, fps10 % 10u, lastDt / 1000u, (lastDt % 1000u) / 100u,\n"
        "                  gmhz, gMtkFlipCount);\n"
        "            break;\n"
        "        }\n"
        "        case '_':",
        "NativeLegacyDisplay extend @@TB375FC_DSI:T@@ and add @@TB375FC_DSI:H/h@@ FPS HUD toggle",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "        case '_':\n            break;",
        "",
        "NativeLegacyDisplay remove dummy case separator",
    )
    # v19 Plan A: Real-time on-screen hardware FPS monitor HUD (464x36 pill at x=1952,y=8, ~12us/frame,
    # 100% cacheline-aligned on every row, toggleable live via @@TB375FC_DSI:H@@ or boot-arg fps-hud=0).
    fixed_disp = replace_exact(
        fixed_disp,
        "struct MtkZcSlot {\n"
        "    OSObject *surface;\n"
        "    IOMemoryDescriptor *memory;\n"
        "    uint32_t phys;\n"
        "    uint32_t stride;\n"
        "    uint64_t used;\n"
        "};\n"
        "static constexpr unsigned kMtkZcSlots = 4u;\n"
        "static constexpr uint32_t kMtkRightOff = 0x16d4u;\n"
        "static MtkZcSlot gMtkZcSlots[kMtkZcSlots] = {};\n"
        "static IOLock *gMtkZcLock = nullptr;",
        "extern \"C\" uint32_t tb375fc_mali_cur_gpu_mhz(void) __attribute__((weak_import));\n"
        "struct MtkZcSlot {\n"
        "    OSObject *surface;\n"
        "    IOMemoryDescriptor *memory;\n"
        "    IOMemoryMap *hudMap;\n"
        "    uint32_t phys;\n"
        "    uint32_t stride;\n"
        "    uint64_t used;\n"
        "};\n"
        "static constexpr unsigned kMtkZcSlots = 4u;\n"
        "static constexpr uint32_t kMtkRightOff = 0x16d4u;\n"
        "static MtkZcSlot gMtkZcSlots[kMtkZcSlots] = {};\n"
        "static IOLock *gMtkZcLock = nullptr;\n"
        "static volatile bool gMtkHudEn = true;\n"
        "static constexpr uint32_t kHudRing = 64u;\n"
        "static uint64_t gMtkHudFlipUs[kHudRing] = {};\n"
        "static uint32_t gMtkHudDtUs[kHudRing] = {};\n"
        "static uint32_t gMtkHudHead = 0u;\n"
        "static uint32_t gMtkHudSamples = 0u;\n"
        "static void mtkHudRecordFlip(uint64_t nowTicks, uint64_t dtUs) {\n"
        "    const uint64_t nowUs = tbTicksToUs(nowTicks);\n"
        "    const uint32_t idx = gMtkHudHead & (kHudRing - 1u);\n"
        "    gMtkHudFlipUs[idx] = nowUs;\n"
        "    gMtkHudDtUs[idx] = (dtUs > 250000ULL) ? 250000u : (uint32_t)dtUs;\n"
        "    gMtkHudHead++;\n"
        "    if (gMtkHudSamples < kHudRing) gMtkHudSamples++;\n"
        "}\n"
        "static void mtkHudComputeStats(uint32_t *outFps10, uint32_t *outLastDtUs) {\n"
        "    const uint32_t n = gMtkHudSamples;\n"
        "    if (n == 0u) { *outFps10 = 0u; *outLastDtUs = 0u; return; }\n"
        "    const uint32_t lastIdx = (gMtkHudHead - 1u) & (kHudRing - 1u);\n"
        "    const uint64_t newestUs = gMtkHudFlipUs[lastIdx];\n"
        "    const uint32_t lastDt = gMtkHudDtUs[lastIdx];\n"
        "    *outLastDtUs = lastDt;\n"
        "    uint64_t oldestUs = newestUs;\n"
        "    uint32_t winCnt = 1u;\n"
        "    for (uint32_t k = 1u; k < n; ++k) {\n"
        "        const uint64_t ts = gMtkHudFlipUs[(gMtkHudHead - 1u - k) & (kHudRing - 1u)];\n"
        "        if (ts > newestUs || (newestUs - ts) > 500000ULL) break;\n"
        "        oldestUs = ts;\n"
        "        winCnt++;\n"
        "    }\n"
        "    uint32_t fps10 = 0u;\n"
        "    if (winCnt >= 2u && newestUs > oldestUs) {\n"
        "        const uint64_t span = newestUs - oldestUs;\n"
        "        fps10 = (uint32_t)((((uint64_t)(winCnt - 1u) * 10000000ULL) + (span >> 1)) / span);\n"
        "    } else if (lastDt > 0u && lastDt < 200000u) {\n"
        "        fps10 = (uint32_t)((10000000ULL + (lastDt >> 1)) / lastDt);\n"
        "    }\n"
        "    if (fps10 > 1440u) fps10 = 1440u;\n"
        "    *outFps10 = fps10;\n"
        "}\n"
        "static const uint8_t *mtkHudGlyph5x7(char c) {\n"
        "    static const uint8_t kBlank[7] = {0,0,0,0,0,0,0};\n"
        "    static const uint8_t kDig[10][7] = {\n"
        "        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, /* 0 */\n"
        "        {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* 1 */\n"
        "        {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, /* 2 */\n"
        "        {0x0E,0x11,0x01,0x06,0x01,0x11,0x0E}, /* 3 */\n"
        "        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, /* 4 */\n"
        "        {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, /* 5 */\n"
        "        {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, /* 6 */\n"
        "        {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, /* 7 */\n"
        "        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* 8 */\n"
        "        {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, /* 9 */\n"
        "    };\n"
        "    static const uint8_t kDot[7] = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};\n"
        "    static const uint8_t kF[7]   = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};\n"
        "    static const uint8_t kP[7]   = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};\n"
        "    static const uint8_t kS[7]   = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};\n"
        "    static const uint8_t km[7]   = {0x00,0x00,0x1A,0x15,0x15,0x15,0x15};\n"
        "    static const uint8_t ks[7]   = {0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E};\n"
        "    static const uint8_t kM[7]   = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};\n"
        "    static const uint8_t kH[7]   = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};\n"
        "    static const uint8_t kz[7]   = {0x00,0x00,0x1F,0x02,0x04,0x08,0x1F};\n"
        "    static const uint8_t kBar[7] = {0x04,0x04,0x04,0x04,0x04,0x04,0x04};\n"
        "    static const uint8_t kDsh[7] = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};\n"
        "    if (c >= '0' && c <= '9') return kDig[c - '0'];\n"
        "    switch (c) {\n"
        "        case '.': return kDot; case 'F': return kF; case 'P': return kP;\n"
        "        case 'S': return kS; case 'm': return km; case 's': return ks;\n"
        "        case 'M': return kM; case 'H': return kH; case 'z': return kz;\n"
        "        case '|': return kBar; case '-': return kDsh; default: return kBlank;\n"
        "    }\n"
        "}\n"
        "static void mtkHudDrawStr(uint8_t *fbBase, uint32_t stride, uint32_t x0, uint32_t y0, const char *str, uint32_t color) {\n"
        "    for (uint32_t ci = 0u; str[ci] != '\\0'; ++ci) {\n"
        "        const uint8_t *g = mtkHudGlyph5x7(str[ci]);\n"
        "        const uint32_t gx = x0 + ci * 12u;\n"
        "        for (uint32_t row = 0u; row < 7u; ++row) {\n"
        "            const uint8_t bits = g[row];\n"
        "            if (!bits) continue;\n"
        "            uint32_t *r0 = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(y0 + row * 2u) * stride);\n"
        "            uint32_t *r1 = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(y0 + row * 2u + 1u) * stride);\n"
        "            for (uint32_t col = 0u; col < 5u; ++col) {\n"
        "                if (bits & (1u << (4u - col))) {\n"
        "                    const uint32_t px = gx + col * 2u;\n"
        "                    r0[px] = color; r0[px + 1u] = color;\n"
        "                    r1[px] = color; r1[px + 1u] = color;\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "static void mtkDrawFpsHud(int slot, uint32_t stride) {\n"
        "    if (!gMtkHudEn || slot < 0 || slot >= (int)kMtkZcSlots || stride < 2944u * 4u) return;\n"
        "    IOMemoryMap *hmap = nullptr;\n"
        "    if (gMtkZcLock) IOLockLock(gMtkZcLock);\n"
        "    if (gMtkZcSlots[slot].hudMap) { hmap = gMtkZcSlots[slot].hudMap; hmap->retain(); }\n"
        "    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n"
        "    if (!hmap) return;\n"
        "    static constexpr uint32_t kHudX = 1952u;\n"
        "    static constexpr uint32_t kHudY = 8u;\n"
        "    static constexpr uint32_t kHudW = 464u;\n"
        "    static constexpr uint32_t kHudH = 36u;\n"
        "    const uint64_t needBytes = (uint64_t)(kHudY + kHudH) * (uint64_t)stride;\n"
        "    uint8_t *fbBase = reinterpret_cast<uint8_t *>(hmap->getVirtualAddress());\n"
        "    if (!fbBase || hmap->getLength() < needBytes) { hmap->release(); return; }\n"
        "    /* 1. Fill opaque dark pill background + 1px border */\n"
        "    static constexpr uint32_t kBg = 0xFF141820u;\n"
        "    static constexpr uint32_t kBd = 0xFF3E4A5Eu;\n"
        "    for (uint32_t dy = 0u; dy < kHudH; ++dy) {\n"
        "        uint32_t *row = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(kHudY + dy) * stride) + kHudX;\n"
        "        const bool edgeY = (dy == 0u || dy == kHudH - 1u);\n"
        "        const uint32_t fill = edgeY ? kBd : kBg;\n"
        "        for (uint32_t dx = 0u; dx < kHudW; ++dx) row[dx] = fill;\n"
        "        row[0] = kBd; row[kHudW - 1u] = kBd;\n"
        "    }\n"
        "    /* 2. Compute rolling 500ms hardware flip FPS + last frame dt + live GPU MHz */\n"
        "    uint32_t fps10 = 0u, lastDtUs = 0u;\n"
        "    mtkHudComputeStats(&fps10, &lastDtUs);\n"
        "    const uint32_t gpuMhz = (&tb375fc_mali_cur_gpu_mhz) ? tb375fc_mali_cur_gpu_mhz() : 0u;\n"
        "    const uint32_t fpsColor = (fps10 >= 1000u) ? 0xFF34E878u\n"
        "                            : (fps10 >= 550u)  ? 0xFFFFC840u\n"
        "                            : (fps10 >= 200u)  ? 0xFF66D8FFu : 0xFFA0AABBu;\n"
        "    char fpsStr[16];\n"
        "    snprintf(fpsStr, sizeof(fpsStr), \"%3u.%u FPS\", fps10 / 10u, fps10 % 10u);\n"
        "    mtkHudDrawStr(fbBase, stride, kHudX + 10u, kHudY + 11u, fpsStr, fpsColor);\n"
        "    char dtStr[20];\n"
        "    uint32_t dt10 = (lastDtUs + 50u) / 100u;\n"
        "    if (dt10 > 999u) dt10 = 999u;\n"
        "    snprintf(dtStr, sizeof(dtStr), \"%2u.%ums\", dt10 / 10u, dt10 % 10u);\n"
        "    mtkHudDrawStr(fbBase, stride, kHudX + 130u, kHudY + 11u, dtStr, 0xFFD8E0EAu);\n"
        "    char gpuStr[16];\n"
        "    snprintf(gpuStr, sizeof(gpuStr), \"%4uM\", gpuMhz);\n"
        "    mtkHudDrawStr(fbBase, stride, kHudX + 216u, kHudY + 11u, gpuStr, 0xFF7CC4FFu);\n"
        "    /* 3. Right-side 60-frame live frame-time sparkline (120x26 px, clamped to 33ms) */\n"
        "    static constexpr uint32_t kGx = kHudX + 332u;\n"
        "    static constexpr uint32_t kGy = kHudY + 5u;\n"
        "    static constexpr uint32_t kGw = 120u;\n"
        "    static constexpr uint32_t kGh = 26u;\n"
        "    for (uint32_t gy = 0u; gy < kGh; ++gy) {\n"
        "        uint32_t *r = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(kGy + gy) * stride) + kGx;\n"
        "        const uint32_t c = (gy == 19u || gy == 13u) ? 0xFF283242u : 0xFF0C1016u;\n"
        "        for (uint32_t gx = 0u; gx < kGw; ++gx) r[gx] = c;\n"
        "    }\n"
        "    const uint32_t bars = (gMtkHudSamples < 60u) ? gMtkHudSamples : 60u;\n"
        "    for (uint32_t bi = 0u; bi < bars; ++bi) {\n"
        "        const uint32_t idx = (gMtkHudHead - bars + bi) & (kHudRing - 1u);\n"
        "        const uint32_t dt = gMtkHudDtUs[idx];\n"
        "        uint32_t bh = (dt * kGh + 16500u) / 33000u;\n"
        "        if (bh < 2u) bh = 2u;\n"
        "        if (bh > kGh) bh = kGh;\n"
        "        const uint32_t bc = (dt <= 10500u) ? 0xFF34E878u\n"
        "                          : (dt <= 18500u) ? 0xFFFFC840u : 0xFFFF5A5Fu;\n"
        "        const uint32_t bx = kGx + (60u - bars + bi) * 2u;\n"
        "        for (uint32_t gy = kGh - bh; gy < kGh; ++gy) {\n"
        "            uint32_t *r = reinterpret_cast<uint32_t *>(fbBase + (uint64_t)(kGy + gy) * stride);\n"
        "            r[bx] = bc; r[bx + 1u] = bc;\n"
        "        }\n"
        "    }\n"
        "    /* 4. Flush ONLY the 36x464 HUD strip (66 KB = 1044 cache lines, ~5us) to DRAM for OVL DMA */\n"
        "    for (uint32_t dy = 0u; dy < kHudH; ++dy) {\n"
        "        flush_dcache64(reinterpret_cast<addr64_t>(fbBase + (uint64_t)(kHudY + dy) * stride + (uint64_t)kHudX * 4ULL),\n"
        "                       kHudW * 4u, false);\n"
        "    }\n"
        "    __asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "    hmap->release();\n"
        "}",
        "NativeLegacyDisplay add v19 Plan A real-time on-screen FPS monitor HUD",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    for (unsigned k = 0; k < kMtkZcSlots; ++k) {\n"
        "        if (old[k].memory) { old[k].memory->complete(); old[k].memory->release(); }\n"
        "        if (old[k].surface) old[k].surface->release();\n"
        "    }",
        "    for (unsigned k = 0; k < kMtkZcSlots; ++k) {\n"
        "        if (old[k].hudMap) old[k].hudMap->release();\n"
        "        if (old[k].memory) { old[k].memory->complete(); old[k].memory->release(); }\n"
        "        if (old[k].surface) old[k].surface->release();\n"
        "    }",
        "NativeLegacyDisplay release hudMap on ZC teardown",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    OSObject *oldSurf = nullptr;\n"
        "    IOMemoryDescriptor *oldMem = nullptr;\n"
        "    if (gMtkZcLock) IOLockLock(gMtkZcLock);\n"
        "    oldSurf = gMtkZcSlots[pick].surface;\n"
        "    oldMem = gMtkZcSlots[pick].memory;\n"
        "    gMtkZcSlots[pick] = { surface, memory, (uint32_t)pa, stride, gMtkClock };\n"
        "    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n"
        "    if (oldMem) { oldMem->complete(); oldMem->release(); }",
        "    IOMemoryMap *hudMap = memory->map(kIOMapAnywhere | kIOMapCopybackCache);\n"
        "    OSObject *oldSurf = nullptr;\n"
        "    IOMemoryDescriptor *oldMem = nullptr;\n"
        "    IOMemoryMap *oldHudMap = nullptr;\n"
        "    if (gMtkZcLock) IOLockLock(gMtkZcLock);\n"
        "    oldSurf = gMtkZcSlots[pick].surface;\n"
        "    oldMem = gMtkZcSlots[pick].memory;\n"
        "    oldHudMap = gMtkZcSlots[pick].hudMap;\n"
        "    gMtkZcSlots[pick] = { surface, memory, hudMap, (uint32_t)pa, stride, gMtkClock };\n"
        "    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n"
        "    if (oldHudMap) oldHudMap->release();\n"
        "    if (oldMem) { oldMem->complete(); oldMem->release(); }",
        "NativeLegacyDisplay map persistent cached hudMap on ZC slot pin",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "struct MtkFlipReq {\n"
        "    int slot;\n"
        "    uint32_t phys;\n"
        "    uint32_t stride;\n"
        "    uint32_t wsWaitUs;\n"
        "    uint32_t stallUs;\n"
        "};",
        "struct MtkFlipReq {\n"
        "    int slot;\n"
        "    uint32_t phys;\n"
        "    uint32_t stride;\n"
        "    uint32_t wsWaitUs;\n"
        "    uint32_t stallUs;\n"
        "    uint64_t wantWsSeq;\n"
        "};",
        "NativeLegacyDisplay v20i add wantWsSeq to MtkFlipReq",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "                    gMtkFlipReq = { job.zcSlot, job.zcPhys, (uint32_t)job.srcStride, wsWaitUs, stallUs };",
        "                    gMtkFlipReq = { job.zcSlot, job.zcPhys, (uint32_t)job.srcStride, wsWaitUs, stallUs, job.wantWsSeq };",
        "NativeLegacyDisplay v20i pass wantWsSeq in pipe=1 MtkFlipReq",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    unsigned pipeArg = 0u;\n"
        "    PE_parse_boot_argn(\"mtk-zc-pipe\", &pipeArg, sizeof(pipeArg));\n"
        "    gMtkZcPipeEn = (pipeArg != 0u);",
        "    /* v20i: Default Stage-2 VBlank pipelined ZC flip ON (override via mtk-zc-pipe=0) so\n"
        "     * backboardd renders Frame N+1 in parallel while mtkVblankFlipLoop waits vbWait for Frame N! */\n"
        "    unsigned pipeArg = 1u;\n"
        "    PE_parse_boot_argn(\"mtk-zc-pipe\", &pipeArg, sizeof(pipeArg));\n"
        "    gMtkZcPipeEn = (pipeArg != 0u);\n"
        "    unsigned hudArg = 1u;\n"
        "    PE_parse_boot_argn(\"fps-hud\", &hudArg, sizeof(hudArg));\n"
        "    gMtkHudEn = (hudArg != 0u);",
        "NativeLegacyDisplay v20i default mtk-zc-pipe=1 + fps-hud=1",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "                    const uint32_t vbUs = mtkWaitVblank();",
        "                    mtkDrawFpsHud(job.zcSlot, (uint32_t)job.srcStride);\n"
        "                    const uint32_t vbUs = mtkWaitVblank();",
        "NativeLegacyDisplay draw FPS HUD before VBlank flip (pipe=0)",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "                    gMtkLastFlipTicks = tNowFlip;\n"
        "                    tb375fc_backlight_on_frame_presented();",
        "                    gMtkLastFlipTicks = tNowFlip;\n"
        "                    mtkHudRecordFlip(tNowFlip, dtPrevUs);\n"
        "                    tb375fc_backlight_on_frame_presented();",
        "NativeLegacyDisplay record flip timestamps into FPS HUD ring (pipe=0)",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "static void mtkVblankFlipLoop(void *, wait_result_t) {\n"
        "    extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);\n"
        "    int32_t imp = 63;\n"
        "    (void)thread_policy_set(current_thread(), 3u, &imp, 1u);\n"
        "    for (;;) {\n"
        "        IOLockLock(gMtkFlipLock);\n"
        "        while (!gMtkFlipPending) {\n"
        "            IOLockSleep(gMtkFlipLock, (void *)&gMtkFlipPending, THREAD_UNINT);\n"
        "        }\n"
        "        MtkFlipReq req = gMtkFlipReq;\n"
        "        gMtkFlipPending = false;\n"
        "        IOLockUnlock(gMtkFlipLock);\n"
        "\n"
        "        const uint32_t vbUs = mtkWaitVblank();\n"
        "        if (gMtkWaitMode == 1u && gMtkSofReady && gMtkOvl0) {\n"
        "            mtkClearIntsta(&gMtkOvl0[0x008 / 4], 0x1u);\n"
        "            if (gMtkOvl1Ready && gMtkOvl1) mtkClearIntsta(&gMtkOvl1[0x008 / 4], 0x1u);\n"
        "        }\n"
        "        const uint64_t tFlip0 = mach_continuous_time();\n"
        "        uint32_t sofUs = 0u;\n"
        "        if (gMtkZcOn) {\n"
        "            mtkFlipPhys(req.phys, req.stride);\n"
        "            const uint64_t flipUsInner = tbTicksToUs(mach_continuous_time() - tFlip0);\n"
        "            sofUs = mtkWaitSofLatch();\n"
        "            __atomic_store_n(&gMtkLastSofCont, mach_continuous_time(), __ATOMIC_RELEASE);\n"
        "            __atomic_store_n(&gMtkLastSofAbs, mach_absolute_time(), __ATOMIC_RELEASE);\n"
        "            (void)flipUsInner;\n"
        "            if (gMtkZcLock) IOLockLock(gMtkZcLock);\n"
        "            gMtkShownSlot = req.slot;\n"
        "            gMtkDirectBoot = false;\n"
        "            gMtkShownStride = req.stride;\n"
        "            if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n"
        "            tb375fc_backlight_on_frame_presented();\n"
        "        }\n"
        "        const uint64_t flipUs = tbTicksToUs(mach_continuous_time() - tFlip0);\n"
        "        IOLockLock(gMtkFlipLock);\n"
        "        gMtkFlipBusy = false;\n"
        "        IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipBusy, false);\n"
        "        IOLockUnlock(gMtkFlipLock);\n"
        "\n"
        "        const uint32_t nFlip = ++gMtkFlipCount;\n"
        "        if (nFlip <= 16u || (nFlip % 120u) == 0u) {\n"
        "            IOLog(\"NativeLegacyDisplay: ZC flip #%u pipe=1 slot=%d pa=0x%08x stride=%u wsWait=%uus stall=%uus vbWait=%uus sofWait=%uus flip=%lluus\\n\",\n"
        "                  nFlip, req.slot, req.phys, req.stride, req.wsWaitUs, req.stallUs, vbUs, sofUs, (unsigned long long)flipUs);\n"
        "        }\n"
        "    }\n"
        "}",
        "static void mtkVblankFlipLoop(void *, wait_result_t) {\n"
        "    extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);\n"
        "    int32_t imp = 63;\n"
        "    (void)thread_policy_set(current_thread(), 3u, &imp, 1u);\n"
        "    {\n"
        "        extern int cpu_number(void);\n"
        "        int c0 = cpu_number();\n"
        "        int brc = sysctl_thread_bind_cpuid(5);\n"
        "        IOLog(\"NativeLegacyDisplay: [pcore] mtkVblankFlipLoop cpu %d->5(now=%d) rc=%d\\n\", c0, cpu_number(), brc);\n"
        "    }\n"
        "    for (;;) {\n"
        "        IOLockLock(gMtkFlipLock);\n"
        "        while (!gMtkFlipPending) {\n"
        "            IOLockSleep(gMtkFlipLock, (void *)&gMtkFlipPending, THREAD_UNINT);\n"
        "        }\n"
        "        MtkFlipReq req = gMtkFlipReq;\n"
        "        gMtkFlipPending = false;\n"
        "        IOLockUnlock(gMtkFlipLock);\n"
        "        /* v20al: Pinned to P-core cpu=5 at imp=63 with zero-leeway SYS_CRITICAL VBlank waits!\n"
        "         * Draw HUD BEFORE mtkWaitVblank so 66KB cache flush never eats into 300us FME_CPL->FME_SOF window! */\n"
        "        if (gMtkZcOn) {\n"
        "            mtkDrawFpsHud(req.slot, req.stride);\n"
        "        }\n"
        "        const uint32_t vbUs = mtkWaitVblank();\n"
        "        if (gMtkWaitMode == 1u && gMtkSofReady && gMtkOvl0) {\n"
        "            mtkClearIntsta(&gMtkOvl0[0x008 / 4], 0x1u);\n"
        "            if (gMtkOvl1Ready && gMtkOvl1) mtkClearIntsta(&gMtkOvl1[0x008 / 4], 0x1u);\n"
        "        }\n"
        "        const uint64_t tFlip0 = mach_continuous_time();\n"
        "        uint32_t sofUs = 0u;\n"
        "        uint64_t flipUsInner = 0ULL;\n"
        "        uint64_t dtPrevUs = 0ULL;\n"
        "        if (gMtkZcOn) {\n"
        "            mtkFlipPhys(req.phys, req.stride);\n"
        "            flipUsInner = tbTicksToUs(mach_continuous_time() - tFlip0);\n"
        "            sofUs = mtkWaitSofLatch();\n"
        "            const uint64_t tNowFlip = mach_continuous_time();\n"
        "            mtkRecordSofTimestamp(tNowFlip, mach_absolute_time());\n"
        "            dtPrevUs = gMtkLastFlipTicks ? tbTicksToUs(tNowFlip - gMtkLastFlipTicks) : 0ULL;\n"
        "            gMtkLastFlipTicks = tNowFlip;\n"
        "            mtkHudRecordFlip(tNowFlip, dtPrevUs);\n"
        "            if (gMtkZcLock) IOLockLock(gMtkZcLock);\n"
        "            gMtkShownSlot = req.slot;\n"
        "            gMtkDirectBoot = false;\n"
        "            gMtkShownStride = req.stride;\n"
        "            if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n"
        "            tb375fc_backlight_on_frame_presented();\n"
        "        }\n"
        "        IOLockLock(gMtkFlipLock);\n"
        "        gMtkFlipBusy = false;\n"
        "        IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipBusy, false);\n"
        "        IOLockUnlock(gMtkFlipLock);\n"
        "\n"
        "        const uint32_t nFlip = ++gMtkFlipCount;\n"
        "        bool traceNow = false;\n"
        "        if (gMtkTraceLeft > 0u) { gMtkTraceLeft = gMtkTraceLeft - 1u; traceNow = true; }\n"
        "        if (traceNow || nFlip <= 16u || (nFlip % 120u) == 0u) {\n"
        "            IOLog(\"NativeLegacyDisplay: ZC flip #%u pipe=1 slot=%d pa=0x%08x stride=%u want=%llu wsWait=%uus stall=%uus vbWait=%uus flip=%lluus sofWait=%uus dt=%lluus\\n\",\n"
        "                  nFlip, req.slot, req.phys, req.stride, (unsigned long long)req.wantWsSeq,\n"
        "                  req.wsWaitUs, req.stallUs, vbUs, (unsigned long long)flipUsInner, sofUs, (unsigned long long)dtPrevUs);\n"
        "        }\n"
        "    }\n"
        "}",
        "NativeLegacyDisplay v20i P-core5 HUD-pre-VBlank traced pipe=1 flip loop",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    void gpuComplete(int status) {",
        "    void kickVsyncFromWake() { armVsync(); }\n"
        "    void gpuComplete(int status) {",
        "NativeLegacyDisplay v20i public non-virtual kickVsyncFromWake helper",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "extern \"C\" void native_legacy_direct_snapshot(void) {if(gDirectDisplay)gDirectDisplay->snapshot();}",
        "extern \"C\" void native_legacy_direct_snapshot(void) {if(gDirectDisplay)gDirectDisplay->snapshot();}\n"
        "extern \"C\" void tb375fc_display_kick_vsync(void) {\n"
        "    if (!gDirectDisplay) return;\n"
        "    if (IOWorkLoop *loop = gDirectDisplay->getWorkLoop()) {\n"
        "        loop->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {\n"
        "            static_cast<NativeLegacyDisplay *>(owner)->kickVsyncFromWake();\n"
        "            return kIOReturnSuccess;\n"
        "        }, gDirectDisplay);\n"
        "    }\n"
        "}",
        "NativeLegacyDisplay v20i export tb375fc_display_kick_vsync for power-button wake",
    )
    # v20as: Display standby power savings in NativeLegacyDisplay.cpp:
    #   (a) Export native_legacy_panel_off (updated on setPowerState & tb375fc_display_standby_notify).
    #   (b) Default ON (disp-off-60hz=1): drop dual-DSI scanout 120Hz -> 60Hz on screen-off (~1.3 GB/s saved),
    #       restore boot target (120Hz/144Hz) on wake, serialized on dedicated mtkStandbyWorker + gMtkDsiOpLock.
    #   (c) Opt-in & live-testable (dsi-sleep=1 boot-arg, default 0; live CDC @@TB375FC_DSI:SLEEP1/0@@):
    #       stop VDO mode + send MIPI DCS 0x28 (20ms) + 0x10 (120ms), keeping panel reset/bias/vddio HIGH
    #       (preserves NT36532 touch SRAM!). Wake via DCS 0x11 (120ms) + 0x29 (20ms) + start VDO + 120Hz.
    #   (d) Flip guards in mtkVblankFlipLoop (pipe=1) & halfPresenterLoop (pipe=0) ensure clean wake before flip.
    fixed_disp = replace_exact(
        fixed_disp,
        "extern \"C\" int sysctl_thread_bind_cpuid(int cpuid);\n"
        "extern \"C\" int cpu_number(void);\n"
        "static volatile uint64_t gMtkDsiPeriodNs = 0ULL;",
        "extern \"C\" int sysctl_thread_bind_cpuid(int cpuid);\n"
        "extern \"C\" int cpu_number(void);\n"
        "extern \"C\" volatile uint32_t native_legacy_panel_off = 0u;\n"
        "static volatile uint64_t gMtkDsiPeriodNs = 0ULL;\n"
        "static IOLock *gMtkDsiOpLock = nullptr;\n"
        "static IOLock *gMtkStandbyLock = nullptr;\n"
        "static bool gMtkStandbyInit = false;\n"
        "static uint32_t gMtkBootTargetHz = 120u;\n"
        "static uint32_t gMtkDispOff60HzEn = 1u;\n"
        "static volatile uint32_t gMtkDsiSleepMode = 0u;\n"
        "static volatile uint32_t gMtkDsiInSleep = 0u;\n"
        "static volatile uint32_t gMtkStandbyWantOff = 0u;\n"
        "static volatile uint32_t gMtkStandbySeq = 0u;\n"
        "static void mtkDsiExitSleep(const char *why);",
        "NativeLegacyDisplay v20as export native_legacy_panel_off + standby/DCS sleep state",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "        const uint32_t vbUs = mtkWaitVblank();\n"
        "        if (gMtkWaitMode == 1u && gMtkSofReady && gMtkOvl0) {\n"
        "            mtkClearIntsta(&gMtkOvl0[0x008 / 4], 0x1u);\n"
        "            if (gMtkOvl1Ready && gMtkOvl1) mtkClearIntsta(&gMtkOvl1[0x008 / 4], 0x1u);\n"
        "        }\n"
        "        const uint64_t tFlip0 = mach_continuous_time();\n"
        "        uint32_t sofUs = 0u;\n"
        "        uint64_t flipUsInner = 0ULL;",
        "        if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {\n"
        "            mtkDsiExitSleep(\"flip-pipe1\");\n"
        "        }\n"
        "        const uint32_t vbUs = mtkWaitVblank();\n"
        "        if (gMtkWaitMode == 1u && gMtkSofReady && gMtkOvl0) {\n"
        "            mtkClearIntsta(&gMtkOvl0[0x008 / 4], 0x1u);\n"
        "            if (gMtkOvl1Ready && gMtkOvl1) mtkClearIntsta(&gMtkOvl1[0x008 / 4], 0x1u);\n"
        "        }\n"
        "        const uint64_t tFlip0 = mach_continuous_time();\n"
        "        uint32_t sofUs = 0u;\n"
        "        uint64_t flipUsInner = 0ULL;",
        "NativeLegacyDisplay v20as guard pipe=1 flip against DCS sleep",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "                    mtkDrawFpsHud(job.zcSlot, (uint32_t)job.srcStride);\n"
        "                    const uint32_t vbUs = mtkWaitVblank();",
        "                    mtkDrawFpsHud(job.zcSlot, (uint32_t)job.srcStride);\n"
        "                    if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {\n"
        "                        mtkDsiExitSleep(\"flip-pipe0\");\n"
        "                    }\n"
        "                    const uint32_t vbUs = mtkWaitVblank();",
        "NativeLegacyDisplay v20as guard pipe=0 flip against DCS sleep",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "static void mtkSwitchDsiRefresh(uint32_t targetHz, uint8_t cmdDataId) {\n"
        "    if (!gMtkZcOn || !gMtkDsi0 || !gMtkDsi1 || !gMtkDsiSaved) {\n"
        "        IOLog(\"NativeLegacyDisplay: MT6897 DSI switch skipped (zc=%u dsi=%p/%p saved=%u)\\n\",\n"
        "              gMtkZcOn ? 1u : 0u, (const void *)gMtkDsi0, (const void *)gMtkDsi1, gMtkDsiSaved ? 1u : 0u);\n"
        "        return;\n"
        "    }\n"
        "    const uint32_t perBefore = mtkMeasureRefreshUs();",
        "static void mtkApplyDsiTimingsAndPanelHz(uint32_t targetHz, uint8_t cmdDataId, uint32_t *outCmdOk) {\n"
        "    uint32_t hsa0, hbp0, hfp0, vfp0, hsa1, hbp1, hfp1, vfp1;\n"
        "    if (targetHz == 144u) {\n"
        "        hsa0 = gMtkDsiBootHsa0; hbp0 = gMtkDsiBootHbp0; hfp0 = gMtkDsiBootHfp0; vfp0 = gMtkDsiBootVfp0;\n"
        "        hsa1 = gMtkDsiBootHsa1; hbp1 = gMtkDsiBootHbp1; hfp1 = gMtkDsiBootHfp1; vfp1 = gMtkDsiBootVfp1;\n"
        "    } else {\n"
        "        const bool isSyncPulse = ((gMtkDsiBootMode0 & 3u) == 1u);\n"
        "        const uint32_t newHsa = isSyncPulse ? 20u : 28u;\n"
        "        const uint32_t newHbp = isSyncPulse ? 256u : 284u;\n"
        "        const uint32_t newHfp = 260u;\n"
        "        const uint32_t newVfp = (targetHz == 60u) ? 2076u : 26u;\n"
        "        hsa0 = newHsa; hbp0 = newHbp; hfp0 = (gMtkDsiBootHfp0 & ~0x7FFFu) | (newHfp & 0x7FFFu); vfp0 = newVfp;\n"
        "        hsa1 = newHsa; hbp1 = newHbp; hfp1 = (gMtkDsiBootHfp1 & ~0x7FFFu) | (newHfp & 0x7FFFu); vfp1 = newVfp;\n"
        "    }\n"
        "    gMtkDsi0[0x050 / 4] = hsa0; gMtkDsi1[0x050 / 4] = hsa1;\n"
        "    gMtkDsi0[0x054 / 4] = hbp0; gMtkDsi1[0x054 / 4] = hbp1;\n"
        "    gMtkDsi0[0x058 / 4] = hfp0; gMtkDsi1[0x058 / 4] = hfp1;\n"
        "    gMtkDsi0[0x028 / 4] = vfp0; gMtkDsi1[0x028 / 4] = vfp1;\n"
        "    __asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "    const uint8_t b2 = (targetHz == 144u) ? 0x80u : 0x91u;\n"
        "    const uint8_t b3 = (targetHz == 144u) ? 0x00u : 0x40u;\n"
        "    uint32_t cmdOk = 0u;\n"
        "    if (mtkDsiSendCmdDual(cmdDataId, 0xFFu, 0x10u)) cmdOk |= 1u;\n"
        "    if (mtkDsiSendCmdDual(cmdDataId, 0xFBu, 0x01u)) cmdOk |= 2u;\n"
        "    if (mtkDsiSendCmdDual(cmdDataId, 0xB2u, b2))    cmdOk |= 4u;\n"
        "    if (mtkDsiSendCmdDual(cmdDataId, 0xB3u, b3))    cmdOk |= 8u;\n"
        "    if (outCmdOk) *outCmdOk = cmdOk;\n"
        "}\n"
        "static void mtkDsiStartVdoRegs(void) {\n"
        "    gMtkDsi0[0x000 / 4] = 0u;\n"
        "    gMtkDsi1[0x000 / 4] = 0u;\n"
        "    gMtkDsi0[0x014 / 4] = gMtkDsiBootMode0;\n"
        "    gMtkDsi1[0x014 / 4] = gMtkDsiBootMode1;\n"
        "    gMtkDsi1[0x010 / 4] = gMtkDsiBootCon1;\n"
        "    __asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "    if (gMtkDmutx0) gMtkDmutx0[0x020 / 4] = 1u;\n"
        "    if (gMtkOmutx0) gMtkOmutx0[0x020 / 4] = 1u;\n"
        "    if (gMtkDmutx1) gMtkDmutx1[0x020 / 4] = 1u;\n"
        "    if (gMtkOmutx1) gMtkOmutx1[0x020 / 4] = 1u;\n"
        "    __asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "    gMtkDsi0[0x000 / 4] = 0u;\n"
        "    __asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "    gMtkDsi0[0x000 / 4] = 1u;\n"
        "    __asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "}\n"
        "static void mtkDsiExitSleepLocked(const char *why, uint32_t targetHz) {\n"
        "    if (!__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE)) return;\n"
        "    if (!gMtkZcOn || !gMtkDsi0 || !gMtkDsi1 || !gMtkDsiSaved) {\n"
        "        __atomic_store_n(&gMtkDsiInSleep, 0u, __ATOMIC_RELEASE);\n"
        "        return;\n"
        "    }\n"
        "    uint32_t slpOk = 0u, hzOk = 0u;\n"
        "    if (mtkDsiSendCmdDual(0x05u, 0x11u, 0x00u)) slpOk |= 1u;\n"
        "    IOSleep(120);\n"
        "    if (mtkDsiSendCmdDual(0x05u, 0x29u, 0x00u)) slpOk |= 2u;\n"
        "    IOSleep(20);\n"
        "    mtkApplyDsiTimingsAndPanelHz(targetHz, 0x15u, &hzOk);\n"
        "    mtkDsiStartVdoRegs();\n"
        "    __atomic_store_n(&gMtkDsiInSleep, 0u, __ATOMIC_RELEASE);\n"
        "    IOSleep(25);\n"
        "    const uint64_t perNs = mtkMeasureRefreshNs(12u);\n"
        "    const uint32_t perUs = perNs ? (uint32_t)((perNs + 500ULL) / 1000ULL) : 0u;\n"
        "    if (perNs >= 4000000ULL && perNs <= 40000000ULL) {\n"
        "        gMtkDsiCurHz = (1000000u + perUs / 2u) / perUs;\n"
        "        __atomic_store_n(&gMtkDsiPeriodNs, perNs, __ATOMIC_RELEASE);\n"
        "        mtkPeriodEstReset();\n"
        "    }\n"
        "    IOLog(\"NativeLegacyDisplay: [dsi-sleep] EXIT(%s) -> %uHz slpOk=0x%x hzOk=0x%x per=%lluns(~%uHz)\\n\",\n"
        "          why ? why : \"?\", targetHz, slpOk, hzOk, (unsigned long long)perNs, gMtkDsiCurHz);\n"
        "}\n"
        "static void mtkDsiExitSleep(const char *why) {\n"
        "    if (!__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE)) return;\n"
        "    if (gMtkDsiOpLock) IOLockLock(gMtkDsiOpLock);\n"
        "    mtkDsiExitSleepLocked(why, gMtkBootTargetHz);\n"
        "    if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);\n"
        "}\n"
        "static void mtkDsiEnterSleep(const char *why) {\n"
        "    if (!gMtkZcOn || !gMtkDsi0 || !gMtkDsi1 || !gMtkDsiSaved) return;\n"
        "    if (gMtkDsiOpLock) IOLockLock(gMtkDsiOpLock);\n"
        "    if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {\n"
        "        if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);\n"
        "        return;\n"
        "    }\n"
        "    bool lockedFlip = false;\n"
        "    if (gMtkFlipLock) {\n"
        "        uint64_t tWait = mach_continuous_time();\n"
        "        IOLockLock(gMtkFlipLock);\n"
        "        while (gMtkFlipBusy && tbTicksToUs(mach_continuous_time() - tWait) < 25000ULL) {\n"
        "            IOLockUnlock(gMtkFlipLock);\n"
        "            delay_for_interval(200u, 1000u);\n"
        "            IOLockLock(gMtkFlipLock);\n"
        "        }\n"
        "        gMtkFlipBusy = true;\n"
        "        IOLockUnlock(gMtkFlipLock);\n"
        "        lockedFlip = true;\n"
        "    }\n"
        "    (void)mtkWaitVblank();\n"
        "    gMtkDsi0[0x014 / 4] = 0u;\n"
        "    gMtkDsi1[0x014 / 4] = 0u;\n"
        "    gMtkDsi0[0x000 / 4] = 0u;\n"
        "    gMtkDsi1[0x000 / 4] = 0u;\n"
        "    __asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "    const uint32_t stopUs0 = mtkDsiPollIdle(gMtkDsi0, 50000u);\n"
        "    const uint32_t stopUs1 = mtkDsiPollIdle(gMtkDsi1, 50000u);\n"
        "    /* Send MIPI DCS 0x28 (Display Off) + 0x10 (Sleep In) — keep reset/bias/vddio HIGH! */\n"
        "    uint32_t slpOk = 0u;\n"
        "    if (mtkDsiSendCmdDual(0x05u, 0x28u, 0x00u)) slpOk |= 1u;\n"
        "    IOSleep(20);\n"
        "    if (mtkDsiSendCmdDual(0x05u, 0x10u, 0x00u)) slpOk |= 2u;\n"
        "    IOSleep(120);\n"
        "    __atomic_store_n(&gMtkDsiInSleep, 1u, __ATOMIC_RELEASE);\n"
        "    if (lockedFlip) {\n"
        "        IOLockLock(gMtkFlipLock);\n"
        "        gMtkFlipBusy = false;\n"
        "        IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipBusy, false);\n"
        "        IOLockUnlock(gMtkFlipLock);\n"
        "    }\n"
        "    IOLog(\"NativeLegacyDisplay: [dsi-sleep] ENTER(%s) stopUs=(%u,%u) cmdOk=0x%x (CMD mode halted, rails kept HIGH)\\n\",\n"
        "          why ? why : \"?\", stopUs0, stopUs1, slpOk);\n"
        "    if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);\n"
        "}\n"
        "static void mtkSwitchDsiRefresh(uint32_t targetHz, uint8_t cmdDataId) {\n"
        "    if (!gMtkZcOn || !gMtkDsi0 || !gMtkDsi1 || !gMtkDsiSaved) {\n"
        "        IOLog(\"NativeLegacyDisplay: MT6897 DSI switch skipped (zc=%u dsi=%p/%p saved=%u)\\n\",\n"
        "              gMtkZcOn ? 1u : 0u, (const void *)gMtkDsi0, (const void *)gMtkDsi1, gMtkDsiSaved ? 1u : 0u);\n"
        "        return;\n"
        "    }\n"
        "    if (gMtkDsiOpLock) IOLockLock(gMtkDsiOpLock);\n"
        "    if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {\n"
        "        mtkDsiExitSleepLocked(\"switch-hz\", targetHz);\n"
        "        if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);\n"
        "        return;\n"
        "    }\n"
        "    const uint32_t perBefore = mtkMeasureRefreshUs();",
        "NativeLegacyDisplay v20as add mtkDsiEnterSleep/ExitSleep (DCS 0x28/0x10/0x11/0x29) + gMtkDsiOpLock",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    mtkDumpDsiRegs(\"after\");\n"
        "}",
        "    mtkDumpDsiRegs(\"after\");\n"
        "    if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);\n"
        "}\n"
        "static void mtkStandbyWorker(void *, wait_result_t) {\n"
        "    uint32_t seenSeq = 0u;\n"
        "    for (;;) {\n"
        "        IOLockLock(gMtkStandbyLock);\n"
        "        while (seenSeq == __atomic_load_n(&gMtkStandbySeq, __ATOMIC_ACQUIRE)) {\n"
        "            IOLockSleep(gMtkStandbyLock, (void *)&gMtkStandbySeq, THREAD_UNINT);\n"
        "        }\n"
        "        seenSeq = __atomic_load_n(&gMtkStandbySeq, __ATOMIC_ACQUIRE);\n"
        "        const bool wantOff = (__atomic_load_n(&gMtkStandbyWantOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "        IOLockUnlock(gMtkStandbyLock);\n"
        "        if (!gMtkZcOn || !gMtkDsiSaved) continue;\n"
        "        if (wantOff) {\n"
        "            /* Wait 300ms for final lock fade-out frames to complete at 120Hz before downclocking/sleeping */\n"
        "            for (uint32_t w = 0u; w < 15u; ++w) {\n"
        "                if (__atomic_load_n(&gMtkStandbyWantOff, __ATOMIC_ACQUIRE) == 0u) break;\n"
        "                IOSleep(20);\n"
        "            }\n"
        "            if (__atomic_load_n(&gMtkStandbyWantOff, __ATOMIC_ACQUIRE) == 0u) continue;\n"
        "            const bool useDsiSleep = (__atomic_load_n(&gMtkDsiSleepMode, __ATOMIC_ACQUIRE) != 0u);\n"
        "            if (useDsiSleep) {\n"
        "                mtkDsiEnterSleep(\"standby\");\n"
        "            } else {\n"
        "                if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {\n"
        "                    if (gMtkDsiOpLock) IOLockLock(gMtkDsiOpLock);\n"
        "                    mtkDsiExitSleepLocked(\"sleep-mode-off\", gMtkDispOff60HzEn ? 60u : gMtkBootTargetHz);\n"
        "                    if (gMtkDsiOpLock) IOLockUnlock(gMtkDsiOpLock);\n"
        "                } else if (gMtkDispOff60HzEn && gMtkDsiCurHz > 65u) {\n"
        "                    mtkSwitchDsiRefresh(60u, 0x15u);\n"
        "                }\n"
        "            }\n"
        "        } else {\n"
        "            if (__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE) != 0u) {\n"
        "                mtkDsiExitSleep(\"standby-wake\");\n"
        "            } else if (gMtkDsiCurHz < (gMtkBootTargetHz - 5u) || gMtkDsiCurHz > (gMtkBootTargetHz + 5u)) {\n"
        "                mtkSwitchDsiRefresh(gMtkBootTargetHz, 0x15u);\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "}\n"
        "extern \"C\" void tb375fc_display_standby_notify(bool off);\n"
        "extern \"C\" void tb375fc_display_standby_notify(bool off) {\n"
        "    __atomic_store_n(&native_legacy_panel_off, off ? 1u : 0u, __ATOMIC_RELEASE);\n"
        "    if (!gMtkStandbyLock) return;\n"
        "    IOLockLock(gMtkStandbyLock);\n"
        "    __atomic_store_n(&gMtkStandbyWantOff, off ? 1u : 0u, __ATOMIC_RELEASE);\n"
        "    __atomic_add_fetch(&gMtkStandbySeq, 1u, __ATOMIC_ACQ_REL);\n"
        "    IOLockWakeup(gMtkStandbyLock, (void *)&gMtkStandbySeq, false);\n"
        "    IOLockUnlock(gMtkStandbyLock);\n"
        "}\n"
        "extern \"C\" void tb375fc_dsi_set_sleep_mode(uint32_t on);\n"
        "extern \"C\" void tb375fc_dsi_set_sleep_mode(uint32_t on) {\n"
        "    const uint32_t en = (on != 0u) ? 1u : 0u;\n"
        "    __atomic_store_n(&gMtkDsiSleepMode, en, __ATOMIC_RELEASE);\n"
        "    IOLog(\"NativeLegacyDisplay: [dsi-sleep] mode -> %u (panel_off=%u in_sleep=%u curHz=%u)\\n\",\n"
        "          en, (unsigned)__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE),\n"
        "          (unsigned)__atomic_load_n(&gMtkDsiInSleep, __ATOMIC_ACQUIRE), gMtkDsiCurHz);\n"
        "    if (gMtkStandbyLock && __atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0u) {\n"
        "        IOLockLock(gMtkStandbyLock);\n"
        "        __atomic_add_fetch(&gMtkStandbySeq, 1u, __ATOMIC_ACQ_REL);\n"
        "        IOLockWakeup(gMtkStandbyLock, (void *)&gMtkStandbySeq, false);\n"
        "        IOLockUnlock(gMtkStandbyLock);\n"
        "    }\n"
        "}",
        "NativeLegacyDisplay v20as mtkStandbyWorker + tb375fc_display_standby_notify + tb375fc_dsi_set_sleep_mode",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "    if (!gMtkZcLock) gMtkZcLock = IOLockAlloc();\n"
        "    mtkProbeVblankSource();\n"
        "    gMtkZcOn = true;\n"
        "    gMtkDirectBoot = true;\n"
        "    gMtkShownSlot = -1;\n"
        "    gMtkPendingSlot = -1;\n"
        "    /* Run 33g: auto-switch dual-DSI NT36532 panel from 144Hz -> native 120Hz at boot\n"
        "     * (expands H-blanking 2.6x for AP500U/AP501U WGP stylus + 1:1 iPadOS ProMotion match;\n"
        "     * pass dsi-144hz=1 to keep 144Hz or toggle live via @@TB375FC_DSI:2/6/4@@). */\n"
        "    unsigned dsi144 = 0u;\n"
        "    PE_parse_boot_argn(\"dsi-144hz\", &dsi144, sizeof(dsi144));\n"
        "    if (dsi144 == 0u && gMtkDsiSaved) {\n"
        "        mtkSwitchDsiRefresh(120u, 0x15u);\n"
        "    }",
        "    if (!gMtkZcLock) gMtkZcLock = IOLockAlloc();\n"
        "    if (!gMtkDsiOpLock) gMtkDsiOpLock = IOLockAlloc();\n"
        "    if (!gMtkStandbyLock) gMtkStandbyLock = IOLockAlloc();\n"
        "    unsigned off60Arg = 1u;\n"
        "    PE_parse_boot_argn(\"disp-off-60hz\", &off60Arg, sizeof(off60Arg));\n"
        "    gMtkDispOff60HzEn = (off60Arg != 0u) ? 1u : 0u;\n"
        "    unsigned dsiSlpArg = 1u;\n"
        "    PE_parse_boot_argn(\"dsi-sleep\", &dsiSlpArg, sizeof(dsiSlpArg));\n"
        "    __atomic_store_n(&gMtkDsiSleepMode, (dsiSlpArg != 0u) ? 1u : 0u, __ATOMIC_RELEASE);\n"
        "    if (!gMtkStandbyInit && gMtkStandbyLock) {\n"
        "        gMtkStandbyInit = true;\n"
        "        thread_t sth = nullptr;\n"
        "        if (kernel_thread_start(mtkStandbyWorker, nullptr, &sth) == KERN_SUCCESS && sth) {\n"
        "            thread_deallocate(sth);\n"
        "        }\n"
        "    }\n"
        "    mtkProbeVblankSource();\n"
        "    gMtkZcOn = true;\n"
        "    gMtkDirectBoot = true;\n"
        "    gMtkShownSlot = -1;\n"
        "    gMtkPendingSlot = -1;\n"
        "    /* Run 33g: auto-switch dual-DSI NT36532 panel from 144Hz -> native 120Hz at boot\n"
        "     * (expands H-blanking 2.6x for AP500U/AP501U WGP stylus + 1:1 iPadOS ProMotion match;\n"
        "     * pass dsi-144hz=1 to keep 144Hz or toggle live via @@TB375FC_DSI:2/6/4@@). */\n"
        "    unsigned dsi144 = 0u;\n"
        "    PE_parse_boot_argn(\"dsi-144hz\", &dsi144, sizeof(dsi144));\n"
        "    gMtkBootTargetHz = (dsi144 != 0u) ? 144u : 120u;\n"
        "    IOLog(\"NativeLegacyDisplay: [standby] disp-off-60hz=%u dsi-sleep=%u bootTargetHz=%u\\n\",\n"
        "          gMtkDispOff60HzEn, (unsigned)gMtkDsiSleepMode, gMtkBootTargetHz);\n"
        "    if (dsi144 == 0u && gMtkDsiSaved) {\n"
        "        mtkSwitchDsiRefresh(120u, 0x15u);\n"
        "    }",
        "NativeLegacyDisplay v20as init standby locks, boot-args disp-off-60hz=1 & dsi-sleep=0, start mtkStandbyWorker",
    )
    fixed_disp = replace_exact(
        fixed_disp,
        "        if(status==kIOReturnSuccess){\n"
        "            if(ordinal==1){\n"
        "                gBlitPrevMode = -1;\n"
        "                armVsync();\n"
        "                tb375fc_backlight_display_power(true);\n"
        "            }else{\n"
        "                tb375fc_backlight_display_power(false);\n"
        "            }\n"
        "        }",
        "        if(status==kIOReturnSuccess){\n"
        "            __atomic_store_n(&native_legacy_panel_off, (ordinal == 0) ? 1u : 0u, __ATOMIC_RELEASE);\n"
        "            if(ordinal==1){\n"
        "                gBlitPrevMode = -1;\n"
        "                armVsync();\n"
        "                tb375fc_backlight_display_power(true);\n"
        "            }else{\n"
        "                tb375fc_backlight_display_power(false);\n"
        "            }\n"
        "        }",
        "NativeLegacyDisplay v20as update native_legacy_panel_off in setPowerState",
    )
    # v20aq: iPadOS 27 (24A446) backboardd never registers legacy vsync clients on kLegacyVsyncClients (0x1ab8)
    # and 24A446 IOMobileFramebufferLegacy has no macOS SupportRelbufInfoCb/doSwapInfoNotify; real 120Hz pacing
    # is driven by getRefreshAttributes + 64-frame PeriodEstimator + mtkWaitVblank (60us catch window, 15us poll).
    # Keep default vsync-lead-us=1800us cleanly if any legacy vsync client ever registers.
    disp_src = KDRV_DIR / "NativeLegacyDisplay.cpp"
    disp_src.write_text(fixed_disp)
    disp_obj = KDRV_DIR / "NativeLegacyDisplay.o"
    disp_cmd = json.loads((stage4_gop / "NativeLegacyDisplay.command.json").read_text())
    disp_cmd = [
        str(disp_obj) if tok == str(stage4_gop / "NativeLegacyDisplay.o")
        else str(gop_m3_dir) if tok == str(stage4_gop)
        else str(disp_src) if tok.endswith("/NativeLegacyDisplay.cpp")
        else tok
        for tok in disp_cmd
    ] + ["-I", str(UPSTREAM / "drivers/GopFramebuffer")]
    res = subprocess.run(disp_cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for isolated NativeLegacyDisplay.cpp:\n{res.stderr}\n{res.stdout}")

    # Exact 379-slot PAC vtable + call-site blraa/braa alignment (identical to build_m3_gop.py)
    kc_disp = s4.Image(KC_PATH.read_bytes())
    orig_classes = json.loads(s4.ORIG_CLASSES_PATH.read_text())
    mfb_info = orig_classes["classes"]["IOMobileFramebufferLegacy"]
    leg_vt_va = int(mfb_info["vtable"], 16)
    fixups = kc_disp.fixups()
    target_slots = [fixups[leg_vt_va + 16 + i * 8] for i in range(mfb_info["slots"])]

    disp_bytes = bytearray(disp_obj.read_bytes())
    compiled, _, _, _, _ = s4.parse_object_vtable(bytes(disp_bytes), "__ZTV19NativeLegacyDisplay")
    assert len(compiled) == 379, f"Expected 379 slots, got {len(compiled)}"
    commands = []
    off = 32
    for _ in range(struct.unpack_from("<I", disp_bytes, 16)[0]):
        k_cmd, sz_cmd = struct.unpack_from("<II", disp_bytes, off)
        commands.append((k_cmd, off, sz_cmd))
        off += sz_cmd
    (symtab_off,) = [o for k_cmd, o, _ in commands if k_cmd == 2]
    symoff, symcount, strings_off, _ = struct.unpack_from("<4I", disp_bytes, symtab_off + 8)
    vt_va = None
    for si in range(symcount):
        strx, _, _, _, va_s = struct.unpack_from("<IBBHQ", disp_bytes, symoff + 16 * si)
        at = strings_off + strx
        if disp_bytes[at : disp_bytes.index(b"\0", at)].decode() == "__ZTV19NativeLegacyDisplay":
            vt_va = va_s
            break
    sec_va = sec_fileoff = None
    text_va = text_sz = text_fileoff = None
    for k_cmd, o, _ in commands:
        if k_cmd == 0x19:
            sc = struct.unpack_from("<I", disp_bytes, o + 64)[0]
            for sidx in range(sc):
                at = o + 72 + sidx * 80
                sname = disp_bytes[at : at + 16].split(b"\x00", 1)[0].decode("latin1")
                sva, ssz, sfo = struct.unpack_from("<QQI", disp_bytes, at + 32)
                if sname == "__text":
                    text_va, text_sz, text_fileoff = sva, ssz, sfo
                if sva <= vt_va < sva + ssz:
                    sec_va, sec_fileoff = sva, sfo
    assert text_fileoff is not None and sec_fileoff is not None
    synth_div_map = {}
    for slot_idx in (261, 307, 312, 319, 375):
        clang_div = (compiled[slot_idx][1] >> 32) & 0xFFFF
        apple_div = target_slots[slot_idx][3]
        synth_div_map[clang_div] = (slot_idx, apple_div)
    patched_sites = 0
    for off_in_text in range(0, text_sz - 4, 4):
        fo = text_fileoff + off_in_text
        insn, next_insn = struct.unpack_from("<II", disp_bytes, fo)
        if (insn & 0xFFE0001E) == 0xF2E00010:
            rd = insn & 0x1F
            imm16 = (insn >> 5) & 0xFFFF
            if (next_insn & 0xFFDFFC00) == 0xD71F0800 and (next_insn & 0x1F) == rd and imm16 in synth_div_map:
                _, apple_div = synth_div_map[imm16]
                struct.pack_into("<I", disp_bytes, fo, (insn & ~(0xFFFF << 5)) | (apple_div << 5))
                patched_sites += 1
    assert patched_sites >= 9, f"Expected >= 9 synthetic blraa/braa PAC sites, patched {patched_sites}"
    pure_callsite_divs = {216: 0xBD70, 214: 0xB486, 257: 0x358B}
    for idx, ((_, raw_qword, _), (_, auth, key, div, addr_div)) in enumerate(zip(compiled, target_slots)):
        eff_div = pure_callsite_divs.get(idx, div)
        exact_qword = (auth << 63) | (key << 49) | (addr_div << 48) | (eff_div << 32)
        if raw_qword != exact_qword:
            q_fileoff = sec_fileoff + (vt_va + 16 + idx * 8 - sec_va)
            struct.pack_into("<Q", disp_bytes, q_fileoff, exact_qword)
    repaired_disp = KDRV_DIR / "NativeLegacyDisplay.pac.o"
    repaired_disp.write_bytes(bytes(disp_bytes))
    s4.KERNEL_TARGET.check_object(repaired_disp.read_bytes(), repaired_disp.name)
    disp_late, _ = s4.make_late_object(repaired_disp, "NativeLegacyDisplay.cpp")
    gop_arc = KDRV_DIR / "libGopFramebuffer.nativemali.a"
    gop_arc.unlink(missing_ok=True)
    subprocess.run([
        str(LLVM_BIN / "llvm-ar"), "rcs", str(gop_arc),
        str(disp_late),
        str(stage4_gop / "NativeGOPPresenter.late.o"),
        str(gop_m3_dir / "gop-24A446-bindings.o"),
        str(gop_m3_dir / "gop-24A446-abs.o"),
        str(stage4_gop / "LegacyDisplayWeakDefaults.o"),
        str(gop_m3_dir / "LegacyDisplayGlue24A446.o"),
    ], check=True)
    print(f"[1c/4] Compiled & PAC-aligned {gop_arc.name} ({gop_arc.stat().st_size:,} B, {patched_sites} PAC call sites)", flush=True)

    # 1d. Copy patched M2-D kern_exec.c (read-only!) into gpu-native-mali/kdriver/ and force
    #     LaunchServices .csstore boot-refresh (forceDrop = 1 by default; overridable via ls-drop=0)
    #     so ExtensionKit (WebContentExtension / GPUExtension / NetworkingExtension) NEVER fails to
    #     spawn across reboots (fixes Safari blank white pages AND Apple Books blank black pages!).
    orig_kexec = (M2D / "xnu-src/bsd/kern/kern_exec.c").read_text()
    fixed_kexec = replace_exact(
        orig_kexec,
        "\t\t\tunsigned forceDrop = 0;\n"
        "\t\t\tPE_parse_boot_argn(\"ls-drop\", &forceDrop, sizeof(forceDrop));",
        "\t\t\t/* v18: Always refresh LaunchServices .csstore on boot so ExtensionKit\n"
        "\t\t\t * (WebContentExtension / GPUExtension / NetworkingExtension for Safari & Books)\n"
        "\t\t\t * never breaks across reboots; override with ls-drop=0 if needed. */\n"
        "\t\t\tunsigned forceDrop = 1;\n"
        "\t\t\tPE_parse_boot_argn(\"ls-drop\", &forceDrop, sizeof(forceDrop));",
        "kern_exec.c v18 default forceDrop=1 for ExtensionKit .csstore refresh",
    )
    fixed_kexec = replace_exact(
        fixed_kexec,
        "\t{\n"
        "\t    uint32_t aud_en = 0;\n"
        "\t    if (PE_parse_boot_argn(\"audio\", &aud_en, sizeof(aud_en)) && aud_en >= 1) {\n"
        "\t        volatile int aud_hal_st = 0, aud_hal_rc = -1;\n"
        "\t        static const char aud_hal_s[] = \"/private/var/ngpu/audio\", aud_hal_p[] = \"/System/Library/Audio/Plug-Ins/HAL\";\n"
        "\t        native_gpu_addon_mount(p, scratch, 0x800, aud_hal_s, sizeof(aud_hal_s), aud_hal_p, sizeof(aud_hal_p),\n"
        "\t            \"/System/Library/Audio/Plug-Ins/HAL\",\n"
        "\t            \"/System/Library/Audio/Plug-Ins/HAL/ShengAudio.driver/Info.plist\", &aud_hal_st, &aud_hal_rc);\n"
        "\t        printf(\"M5-AUDIO: hal=(%d/%d)\\n\", aud_hal_st, aud_hal_rc);\n"
        "\t    }\n"
        "\t}",
        "\t{\n"
        "\t    uint32_t aud_en = 0;\n"
        "\t    if (PE_parse_boot_argn(\"audio\", &aud_en, sizeof(aud_en)) && aud_en >= 1) {\n"
        "\t        /* v20l: Remove stale persistent v20i BTAudioHALPlugin.driver copy from /private/var/ngpu/audio\n"
        "\t         * BEFORE MNT_UNION HAL mount. XNU union readdir does NOT deduplicate upper+lower entries,\n"
        "\t         * so having BTAudioHALPlugin.driver in BOTH upper bindfs and lower sealed OS rootfs caused\n"
        "\t         * audiomxd to load BTAudioHALPlugin TWICE and race Skywalk AudioPipe}0 port 0 -> EBUSY (err 16)!\n"
        "\t         * Removing the upper copy exposes the single sealed-OS BTAudioHALPlugin cleanly via MNT_UNION. */\n"
        "\t        static const char *const kBtHalRmFiles[4] = {\n"
        "\t            \"/private/var/ngpu/audio/BTAudioHALPlugin.driver/_CodeSignature/CodeResources\",\n"
        "\t            \"/private/var/ngpu/audio/BTAudioHALPlugin.driver/SpatialAudio.loctable\",\n"
        "\t            \"/private/var/ngpu/audio/BTAudioHALPlugin.driver/Info.plist\",\n"
        "\t            \"/private/var/ngpu/audio/BTAudioHALPlugin.driver/BTAudioHALPlugin\",\n"
        "\t        };\n"
        "\t        static const char *const kBtHalRmDirs[2] = {\n"
        "\t            \"/private/var/ngpu/audio/BTAudioHALPlugin.driver/_CodeSignature\",\n"
        "\t            \"/private/var/ngpu/audio/BTAudioHALPlugin.driver\",\n"
        "\t        };\n"
        "\t        int bt_rm_f = 0, bt_rm_d = 0;\n"
        "\t        vfs_context_t aud_ctx = vfs_context_current();\n"
        "\t        for (int fi = 0; fi < 4; ++fi) {\n"
        "\t            int ures = 0;\n"
        "\t            struct unlink_args ureq = {.path = scratch + 0xc00};\n"
        "\t            if (!copyout(kBtHalRmFiles[fi], ureq.path, strlen(kBtHalRmFiles[fi]) + 1) &&\n"
        "\t                !unlink(p, &ureq, &ures)) {\n"
        "\t                bt_rm_f++;\n"
        "\t            }\n"
        "\t        }\n"
        "\t        for (int di = 0; di < 2; ++di) {\n"
        "\t            int rres = 0;\n"
        "\t            struct rmdir_args rreq = {.path = scratch + 0xc00};\n"
        "\t            if (!copyout(kBtHalRmDirs[di], rreq.path, strlen(kBtHalRmDirs[di]) + 1) &&\n"
        "\t                !rmdir(p, &rreq, &rres)) {\n"
        "\t                bt_rm_d++;\n"
        "\t            }\n"
        "\t        }\n"
        "\t        /* v20k: Overlay isolated Built-In Speaker ShengAudio HAL (DeviceUID=Speaker, 'bltn', 'taps'=1)\n"
        "\t         * staged inside NativeAdrenoMetal.bundle/audio/ so VirtualAudio picks Device_Speaker_Aspen\n"
        "\t         * (native Apple speaker icon + Bluetooth A2DP auto-routing priority over built-in speaker!). */\n"
        "\t        static const struct { const char *src; const char *dst; uint32_t mode; } kSaUpd[2] = {\n"
        "\t            {\"/private/var/ngpu/addons/NativeAdrenoMetal.bundle/audio/ShengAudio.bin\",\n"
        "\t             \"/private/var/ngpu/audio/ShengAudio.driver/ShengAudio\", 0755},\n"
        "\t            {\"/private/var/ngpu/addons/NativeAdrenoMetal.bundle/audio/CodeResources\",\n"
        "\t             \"/private/var/ngpu/audio/ShengAudio.driver/_CodeSignature/CodeResources\", 0644},\n"
        "\t        };\n"
        "\t        int sa_copied = 0, sa_same = 0, sa_err = 0;\n"
        "\t        for (int si = 0; si < 2; ++si) {\n"
        "\t            vnode_t svp = NULLVP;\n"
        "\t            int e = vnode_open(kSaUpd[si].src, FREAD, 0, 0, &svp, aud_ctx);\n"
        "\t            if (e) { sa_err = e; continue; }\n"
        "\t            struct vnode_attr sva;\n"
        "\t            VATTR_INIT(&sva);\n"
        "\t            VATTR_WANTED(&sva, va_data_size);\n"
        "\t            e = vnode_getattr(svp, &sva, aud_ctx);\n"
        "\t            uint64_t fsz = (!e) ? sva.va_data_size : 0;\n"
        "\t            uint8_t *fbuf = (!e && fsz > 0 && fsz <= 2u * 1024u * 1024u) ? kalloc_data((size_t)fsz, Z_WAITOK) : NULL;\n"
        "\t            if (fbuf) {\n"
        "\t                int resid = (int)fsz;\n"
        "\t                e = vn_rdwr(UIO_READ, svp, (caddr_t)fbuf, (int)fsz, 0, UIO_SYSSPACE, IO_NOAUTH | IO_UNIT, vfs_context_ucred(aud_ctx), &resid, p);\n"
        "\t                if (!e && resid == 0) {\n"
        "\t                    int pe = native_gpu_addon_parents(p, scratch, kSaUpd[si].dst);\n"
        "\t                    if (!pe) {\n"
        "\t                        int we = native_gpu_addon_write(kSaUpd[si].dst, fbuf, fsz, kSaUpd[si].mode, aud_ctx);\n"
        "\t                        if (we == -1) sa_same++;\n"
        "\t                        else if (we == 0) sa_copied++;\n"
        "\t                        else sa_err = we;\n"
        "\t                    } else {\n"
        "\t                        sa_err = pe;\n"
        "\t                    }\n"
        "\t                } else {\n"
        "\t                    sa_err = e ? e : EIO;\n"
        "\t                }\n"
        "\t                kfree_data(fbuf, (size_t)fsz);\n"
        "\t            } else if (!e) {\n"
        "\t                sa_err = ENOMEM;\n"
        "\t            }\n"
        "\t            vnode_close(svp, FREAD, aud_ctx);\n"
        "\t        }\n"
        "\t        volatile int aud_hal_st = 0, aud_hal_rc = -1;\n"
        "\t        static const char aud_hal_s[] = \"/private/var/ngpu/audio\", aud_hal_p[] = \"/System/Library/Audio/Plug-Ins/HAL\";\n"
        "\t        native_gpu_addon_mount(p, scratch, 0x800, aud_hal_s, sizeof(aud_hal_s), aud_hal_p, sizeof(aud_hal_p),\n"
        "\t            \"/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/BTAudioHALPlugin\",\n"
        "\t            \"/System/Library/Audio/Plug-Ins/HAL/ShengAudio.driver/Info.plist\", &aud_hal_st, &aud_hal_rc);\n"
        "\t        /* v20m/bench: One-shot trigger for tb375fc-ipa-install to install dev.unishelf.hub & dev.tb375fc.malibench\n"
        "\t         * by removing ALL_DONE only while either per-app .sha256 marker is missing. */\n"
        "\t        int us_has = 0, mb_has = 0, us_rm_done = 0;\n"
        "\t        vnode_t us_vp = NULLVP;\n"
        "\t        if (!vnode_open(\"/private/var/mobile/Library/Caches/tb375fc-ipa-installed-v2/dev.unishelf.hub.sha256\",\n"
        "\t                        FREAD, 0, 0, &us_vp, aud_ctx)) {\n"
        "\t            us_has = 1;\n"
        "\t            vnode_close(us_vp, FREAD, aud_ctx);\n"
        "\t        }\n"
        "\t        vnode_t mb_vp = NULLVP;\n"
        "\t        if (!vnode_open(\"/private/var/mobile/Library/Caches/tb375fc-ipa-installed-v2/dev.tb375fc.malibench.sha256\",\n"
        "\t                        FREAD, 0, 0, &mb_vp, aud_ctx)) {\n"
        "\t            mb_has = 1;\n"
        "\t            vnode_close(mb_vp, FREAD, aud_ctx);\n"
        "\t        }\n"
        "\t        if (!us_has || !mb_has) {\n"
        "\t            static const char kIpaAllDone[] = \"/private/var/mobile/Library/Caches/tb375fc-ipa-installed-v2/ALL_DONE\";\n"
        "\t            int ures = 0;\n"
        "\t            struct unlink_args ureq = {.path = scratch + 0xc00};\n"
        "\t            if (!copyout(kIpaAllDone, ureq.path, sizeof(kIpaAllDone)) &&\n"
        "\t                !unlink(p, &ureq, &ures)) {\n"
        "\t                us_rm_done = 1;\n"
        "\t            }\n"
        "\t        }\n"
        "\t        printf(\"M5-AUDIO: bt_hal_rm=(f=%d d=%d) sa_v20k=(copy=%d same=%d err=%d) hal=(%d/%d) apps=(us=%d mb=%d rm_done=%d)\\n\",\n"
        "\t               bt_rm_f, bt_rm_d, sa_copied, sa_same, sa_err, aud_hal_st, aud_hal_rc, us_has, mb_has, us_rm_done);\n"
        "\t    }\n"
        "\t}",
        "kern_exec.c v20l remove duplicate upper BTAudioHALPlugin.driver before MNT_UNION HAL mount",
    )
    fixed_kexec = replace_exact(
        fixed_kexec,
        "\t    \"<key>com.apple.watchdogd</key><true/>\\n\"\n"
        "\t    \"</dict></plist>\\n\";",
        "\t    \"<key>com.apple.DocumentManager.DockFolderViewService</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.filesystems.fskitd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.prngseedd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.peakpowermanagerd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.watchdogd</key><true/>\\n\"\n"
        "\t    \"</dict></plist>\\n\";",
        "kern_exec.c v20ah disable DockFolderViewService crash loop + fskitd/prngseedd/peakpowermanagerd",
    )
    fixed_kexec = replace_exact(
        fixed_kexec,
        "\tint mig_err = m5_write_root_file_posix(p, scratch, \"/private/var/db/com.apple.xpc.launchd/disabled.migrated\", \"\", 0, 0644, 0, &mig_sz);",
        "\tint mig_err = m5_write_root_file_posix(p, scratch, \"/private/var/db/com.apple.xpc.launchd/disabled.migrated\", \"\", 0, 0644, 0, &mig_sz);\n"
        "\t/* v20ah (Phase 2E + 4A): Ensure /private/var/mobile/Documents and cross-process AIR shader cache dir exist */\n"
        "\t(void)native_gpu_addon_parents(p, scratch, \"/private/var/mobile/Documents/.keep\");\n"
        "\t(void)native_gpu_addon_parents(p, scratch, \"/private/var/tmp/NativeAdrenoMetal.cache/air-v3/.keep\");",
        "kern_exec.c v20ah create Documents and cross-process shader cache directory",
    )
    fixed_kexec = replace_exact(
        fixed_kexec,
        "\t        static const char *const kCats[6] = {\n"
        "\t            \"panic\", \"ResetCounter\", \"backboardd\", \"SpringBoard\", \"JetsamEvent\", \"thermal\"\n"
        "\t        };\n"
        "\t        char best[6][96];\n"
        "\t        int best_dir[6] = {-1, -1, -1, -1, -1, -1};\n"
        "\t        int cat_cnt[6] = {0, 0, 0, 0, 0, 0};",
        "\t        static const char *const kCats[12] = {\n"
        "\t            \"panic\", \"ResetCounter\", \"backboardd\", \"SpringBoard\", \"JetsamEvent\", \"thermal\",\n"
        "\t            \"DockFolderViewService\", \"WorldClockWidget\", \"LauncherControlExtension\", \"chronod\",\n"
        "\t            \"mediaplaybackd\", \"com.apple.WebKit.GPU\"\n"
        "\t        };\n"
        "\t        char best[12][96];\n"
        "\t        int best_dir[12] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};\n"
        "\t        int cat_cnt[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};",
        "kern_exec.c v20ah expand M5-CRASH-LATEST to 12 categories (+mediaplaybackd, WebKit.GPU)",
    )
    fixed_kexec = replace_exact(
        fixed_kexec,
        "\t                        for (int ci = 0; ci < 6; ++ci) {",
        "\t                        for (int ci = 0; ci < 12; ++ci) {",
        "kern_exec.c v20ah scan all 12 crash categories",
    )
    fixed_kexec = replace_exact(
        fixed_kexec,
        "\t        for (int ci = 0; ci < 6 && dbuf; ++ci) {\n"
        "\t            if (best_dir[ci] < 0) continue;\n"
        "\t            char fpath[256];\n"
        "\t            snprintf(fpath, sizeof(fpath), \"%s/%s\", kScanDirs[best_dir[ci]], best[ci]);\n"
        "\t            vnode_t fvp = NULLVP;\n"
        "\t            char head[641];\n"
        "\t            head[0] = 0;\n"
        "\t            int rbytes = -1;\n"
        "\t            if (!vnode_lookup(fpath, 0, &fvp, ctx)) {\n"
        "\t                int resid = 640;\n"
        "\t                if (vn_rdwr(UIO_READ, fvp, head, 640, 0, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, p) == 0) {\n"
        "\t                    rbytes = 640 - resid;\n"
        "\t                    if (rbytes < 0) rbytes = 0;\n"
        "\t                    if (rbytes > 640) rbytes = 640;\n"
        "\t                    head[rbytes] = 0;\n"
        "\t                    for (int k = 0; k < rbytes; ++k) {\n"
        "\t                        unsigned char c = (unsigned char)head[k];\n"
        "\t                        if (c < 0x20 || c >= 0x7f) head[k] = ' ';\n"
        "\t                    }\n"
        "\t                }\n"
        "\t                vnode_put(fvp);\n"
        "\t            }\n"
        "\t            printf(\"M5-CRASH-LATEST[%s cnt=%d]: %s | (%dB) %s\\n\", kCats[ci], cat_cnt[ci], best[ci], rbytes, head);\n"
        "\t        }",
        "\t        for (int ci = 0; ci < 12 && dbuf; ++ci) {\n"
        "\t            if (best_dir[ci] < 0) continue;\n"
        "\t            char fpath[256];\n"
        "\t            snprintf(fpath, sizeof(fpath), \"%s/%s\", kScanDirs[best_dir[ci]], best[ci]);\n"
        "\t            vnode_t fvp = NULLVP;\n"
        "\t            char head[321];\n"
        "\t            char detail[769];\n"
        "\t            char frames[961];\n"
        "\t            char images[961];\n"
        "\t            head[0] = 0; detail[0] = 0; frames[0] = 0; images[0] = 0;\n"
        "\t            int rbytes = -1;\n"
        "\t            if (!vnode_lookup(fpath, 0, &fvp, ctx)) {\n"
        "\t                char *ibuf = kalloc_data(65536, Z_WAITOK);\n"
        "\t                if (ibuf) {\n"
        "\t                    int resid = 65535;\n"
        "\t                    if (vn_rdwr(UIO_READ, fvp, ibuf, 65535, 0, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, p) == 0) {\n"
        "\t                        rbytes = 65535 - resid;\n"
        "\t                        if (rbytes < 0) rbytes = 0;\n"
        "\t                        if (rbytes > 65535) rbytes = 65535;\n"
        "\t                        ibuf[rbytes] = 0;\n"
        "\t                        int hlen = rbytes < 320 ? rbytes : 320;\n"
        "\t                        memcpy(head, ibuf, hlen); head[hlen] = 0;\n"
        "\t                        for (int k = 0; k < hlen; ++k) { unsigned char c = (unsigned char)head[k]; if (c < 0x20 || c >= 0x7f) head[k] = ' '; }\n"
        "\t                        const char *hit = strnstr(ibuf, \"\\\"exception\\\"\", (size_t)rbytes);\n"
        "\t                        if (!hit) hit = strnstr(ibuf, \"\\\"termination\\\"\", (size_t)rbytes);\n"
        "\t                        if (!hit) hit = strnstr(ibuf, \"\\\"faultingThread\\\"\", (size_t)rbytes);\n"
        "\t                        if (hit) {\n"
        "\t                            int rem = (int)((ibuf + rbytes) - hit);\n"
        "\t                            int dlen = rem < 768 ? rem : 768;\n"
        "\t                            memcpy(detail, hit, dlen); detail[dlen] = 0;\n"
        "\t                            for (int k = 0; k < dlen; ++k) { unsigned char c = (unsigned char)detail[k]; if (c < 0x20 || c >= 0x7f) detail[k] = ' '; }\n"
        "\t                        }\n"
        "\t                        if (ci == 3 || ci >= 6) {\n"
        "\t                            const char *trig = strnstr(ibuf, \"\\\"triggered\\\":true\", (size_t)rbytes);\n"
        "\t                            const char *fhit = trig ? strnstr(trig, \"\\\"frames\\\"\", (size_t)((ibuf + rbytes) - trig)) : strnstr(ibuf, \"\\\"frames\\\"\", (size_t)rbytes);\n"
        "\t                            if (fhit) {\n"
        "\t                                int frem = (int)((ibuf + rbytes) - fhit);\n"
        "\t                                int flen = frem < 960 ? frem : 960;\n"
        "\t                                memcpy(frames, fhit, flen); frames[flen] = 0;\n"
        "\t                                for (int k = 0; k < flen; ++k) { unsigned char c = (unsigned char)frames[k]; if (c < 0x20 || c >= 0x7f) frames[k] = ' '; }\n"
        "\t                            }\n"
        "\t                            const char *ihit = strnstr(ibuf, \"\\\"usedImages\\\"\", (size_t)rbytes);\n"
        "\t                            if (ihit) {\n"
        "\t                                int irem = (int)((ibuf + rbytes) - ihit);\n"
        "\t                                int ilen = irem < 960 ? irem : 960;\n"
        "\t                                memcpy(images, ihit, ilen); images[ilen] = 0;\n"
        "\t                                for (int k = 0; k < ilen; ++k) { unsigned char c = (unsigned char)images[k]; if (c < 0x20 || c >= 0x7f) images[k] = ' '; }\n"
        "\t                            }\n"
        "\t                        }\n"
        "\t                    }\n"
        "\t                    kfree_data(ibuf, 65536);\n"
        "\t                }\n"
        "\t                vnode_put(fvp);\n"
        "\t            }\n"
        "\t            printf(\"M5-CRASH-LATEST[%s cnt=%d]: %s | (%dB) %s\\n\", kCats[ci], cat_cnt[ci], best[ci], rbytes, head);\n"
        "\t            if (detail[0]) printf(\"M5-CRASH-DETAIL[%s]: %s\\n\", kCats[ci], detail);\n"
        "\t            if (frames[0]) printf(\"M5-CRASH-FRAMES[%s]: %s\\n\", kCats[ci], frames);\n"
        "\t            if (images[0]) printf(\"M5-CRASH-IMAGES[%s]: %s\\n\", kCats[ci], images);\n"
        "\t        }",
        "kern_exec.c v20j dump full exception + symbolicated frames + usedImages for Batch-2 crash targets",
    )
    fixed_kexec = replace_exact(
        fixed_kexec,
        "\t/* Use excpath, which contains the copyin-ed exec path */\n"
        "\tDTRACE_PROC1(exec, uintptr_t, excpath);",
        "\t/* v20am: Block DockFolderViewService prewarm crash-loop (17x SIGSEGV in DesktopServicesPriv\n"
        "\t * TNode::GetNodeFromPath far=0x10 before Metal loads -> Corpse + ReportCrashService +\n"
        "\t * coresymbolicationd storms causing 33.5ms Home-exit frame drops!). */\n"
        "\tif (excpath && strcmp(excpath, \"/Applications/DockFolderViewService.app/DockFolderViewService\") == 0) {\n"
        "\t\tstatic volatile uint32_t sDockBlockCnt = 0u;\n"
        "\t\tuint32_t bc = __atomic_add_fetch(&sDockBlockCnt, 1u, __ATOMIC_RELAXED);\n"
        "\t\tif (bc <= 4u) {\n"
        "\t\t\tprintf(\"[tb375fc-dockf] suppressed DockFolderViewService crash-loop spawn #%u\\n\", bc);\n"
        "\t\t}\n"
        "\t\terror = EPERM;\n"
        "\t\tgoto bad_notrans;\n"
        "\t}\n"
        "\t/* Use excpath, which contains the copyin-ed exec path */\n"
        "\tDTRACE_PROC1(exec, uintptr_t, excpath);",
        "kern_exec.c v20am suppress DockFolderViewService Home-exit SIGSEGV/Corpse storm",
    )
    # v20as: Port UniXNU#366 locationd AB-BA deadlock fix (inject OS_ACTIVITY_MODE=off for
    # /usr/libexec/locationd unless already present in envv[]; locationd-state-fix=1 default,
    # 0 disables; active on iPadOS 27 without #if XNU_TARGET_OS_OSX).
    fixed_kexec = replace_exact(
        fixed_kexec,
        "\t\timgp->ip_argspace -= new_ptr_size; /* to hold envv[] entry */\n"
        "\t\timgp->ip_envc++;\n"
        "\t}\n"
        "\n"
        "\t/* Save space for envv[] NULL terminator */",
        "\t\timgp->ip_argspace -= new_ptr_size; /* to hold envv[] entry */\n"
        "\t\timgp->ip_envc++;\n"
        "\t}\n"
        "\n"
        "\t/*\n"
        "\t * v20as (UniXNU#366): Prevent locationd AB-BA deadlock between main-thread\n"
        "\t * SCNetworkReachability (reachPerformAndUnlock -> CLDispatchSilo sync) and\n"
        "\t * libsystem_trace os_state state dumps (locationd-state-fix=1 default; 0 disables).\n"
        "\t */\n"
        "\t{\n"
        "\t\tstatic const char kLocdArg[] __attribute__((section(\"__DATA_CONST,__const\"))) = \"locationd-state-fix\";\n"
        "\t\tstatic const char kLocdPath[] __attribute__((section(\"__DATA_CONST,__const\"))) = \"/usr/libexec/locationd\";\n"
        "\t\tstatic const char kLocdEnv[] __attribute__((section(\"__DATA_CONST,__const\"))) = \"OS_ACTIVITY_MODE=off\";\n"
        "\t\tstatic int locd_fix_enabled = -1;\n"
        "\t\tconst char *exec_path = imgp->ip_strings ? (imgp->ip_strings + strlen(EXECUTABLE_KEY)) : NULL;\n"
        "\t\tif (exec_path != NULL && strcmp(exec_path, kLocdPath) == 0) {\n"
        "\t\t\tint enabled = __atomic_load_n(&locd_fix_enabled, __ATOMIC_RELAXED);\n"
        "\t\t\tif (enabled < 0) {\n"
        "\t\t\t\tint v = 1;\n"
        "\t\t\t\tPE_parse_boot_argn(kLocdArg, &v, sizeof(v));\n"
        "\t\t\t\tenabled = (v != 0) ? 1 : 0;\n"
        "\t\t\t\t__atomic_store_n(&locd_fix_enabled, enabled, __ATOMIC_RELAXED);\n"
        "\t\t\t}\n"
        "\t\t\tif (enabled != 0) {\n"
        "\t\t\t\tconst size_t key_len = sizeof(\"OS_ACTIVITY_MODE=\") - 1;\n"
        "\t\t\t\tbool has_env = false;\n"
        "\t\t\t\tfor (const char *cur = imgp->ip_endargv; cur < imgp->ip_strendp;) {\n"
        "\t\t\t\t\tsize_t slen = strlen(cur);\n"
        "\t\t\t\t\tif (strncmp(cur, kLocdEnv, key_len) == 0) {\n"
        "\t\t\t\t\t\thas_env = true;\n"
        "\t\t\t\t\t\tbreak;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t\tcur += slen + 1;\n"
        "\t\t\t\t}\n"
        "\t\t\t\tif (!has_env) {\n"
        "\t\t\t\t\terror = exec_add_user_string(imgp, CAST_USER_ADDR_T(kLocdEnv), UIO_SYSSPACE, TRUE);\n"
        "\t\t\t\t\tif (error) {\n"
        "\t\t\t\t\t\tgoto bad;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t\tif (imgp->ip_argspace < new_ptr_size) {\n"
        "\t\t\t\t\t\terror = E2BIG;\n"
        "\t\t\t\t\t\tgoto bad;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t\timgp->ip_argspace -= new_ptr_size;\n"
        "\t\t\t\t\timgp->ip_envc++;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\n"
        "\t/* Save space for envv[] NULL terminator */",
        "kern_exec.c v20as port UniXNU#366 locationd OS_ACTIVITY_MODE=off deadlock fix",
    )
    kexec_src = KDRV_DIR / "kern_exec.c"
    kexec_src.write_text(fixed_kexec)
    kexec_obj = KDRV_DIR / "kern_exec.o"
    kexec_cmd = json.loads((M2D / "xnu-objs/kern_exec.command.json").read_text())
    orig_kexec_c = str(M2D / "xnu-src/bsd/kern/kern_exec.c")
    orig_kexec_o = str(M2D / "xnu-objs/kern_exec.o")
    kexec_cmd = [
        str(kexec_src) if tok == orig_kexec_c
        else str(kexec_obj) if tok == orig_kexec_o
        else tok
        for tok in kexec_cmd
    ]
    res = subprocess.run(kexec_cmd, cwd=s4.OBJ_DIR / "bsd/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for isolated kern_exec.c:\n{res.stderr}\n{res.stdout}")
    print(f"[1d/4] Compiled fixed {kexec_obj.name} ({kexec_obj.stat().st_size:,} B, default ls-drop=1)", flush=True)

    # 1e. Copy m2d-root/wifi-m6/* (read-only!) into gpu-native-mali/kdriver/wifi-iso/
    #     and fix BOTH iPadOS 27 (24A446) auto-join AND v20aj Wi-Fi 5GHz TX / stale-cache join:
    #       (a) Answer APPLE80211_IOC_RSSI_BOUNDS (106, 16B) with {1, -127, 0, -80}
    #       (b) Answer APPLE80211_IOC_BEACON_SCAN_CACHE (390, 2280B) with separate cursor + 30s age filter
    #       (c) Wire kScanCacheClear (90) to actually clear scan cache & cursors; log BSSID on SET assoc
    #       (d) Fix wf_send_mgmt_frame missing SPE_IDX_SEL=1 (BIT(10)) in DW6 (matching proven wf_tx0_send_eth)
    #           with automatic FR=1+SPE1 -> FR=0+SPE1 -> FR=1+SPE0 Auth fallback for BT+5GHz coex!
    #       (e) Tighten stale scan eviction (90s -> 25s), prefer fresher scan entries on equal RSSI (-65 dBm),
    #           and auto-rescan + retry by SSID (dropping stale cached BSSID & failed channel/band) on Auth timeout!
    wifi_m6_dir = M2D / "wifi-m6"
    wifi_mod = load_module("m6_wifi_builder", M2D / "build_m6_wifi.py")
    wifi_iso = KDRV_DIR / "wifi-iso"
    wifi_iso.mkdir(parents=True, exist_ok=True)
    for hdr_name in ("Tb375fcConnSysABI.h", "Tb375fcWifiCrypto.h", "stage4_deferred_metaclass.h"):
        shutil.copy2(wifi_m6_dir / hdr_name, wifi_iso / hdr_name)

    orig_wbridge = (wifi_m6_dir / "Tb375fcWifiBridge.h").read_text()
    fixed_wbridge = replace_exact(
        orig_wbridge,
        "int  tb375fc_wifi_bss_count(void);",
        "int  tb375fc_wifi_bss_count(void);\n"
        "void tb375fc_wifi_clear_scan_cache(void);",
        "Tb375fcWifiBridge declare tb375fc_wifi_clear_scan_cache",
    )
    (wifi_iso / "Tb375fcWifiBridge.h").write_text(fixed_wbridge)

    orig_weng = (wifi_m6_dir / "Tb375fcWifiEngine.h").read_text()
    fixed_weng = replace_exact(
        orig_weng,
        "extern \"C\" {\n"
        "extern void read_random(void *buffer, unsigned int numBytes);\n"
        "extern uint64_t mach_continuous_time(void);\n"
        "extern kern_return_t thread_policy_set(thread_t thread, uint32_t flavor, int32_t *policy_info, uint32_t count);\n"
        "}",
        "extern \"C\" {\n"
        "extern void read_random(void *buffer, unsigned int numBytes);\n"
        "extern uint64_t mach_continuous_time(void);\n"
        "extern kern_return_t thread_policy_set(thread_t thread, uint32_t flavor, int32_t *policy_info, uint32_t count);\n"
        "extern void delay_for_interval(uint32_t interval, uint32_t scale_factor);\n"
        "extern int sysctl_thread_bind_cpuid(int cpuid);\n"
        "extern int cpu_number(void);\n"
        "extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));\n"
        "}",
        "Tb375fcWifiEngine declare delay_for_interval + sysctl_thread_bind_cpuid + cpu_number + weak gTb375fcDisplayOff",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "    bool      rx_thread_running;\n",
        "    bool      rx_thread_running;\n"
        "    volatile uint64_t last_activity_ms;\n"
        "    uint32_t rx_wake_flag;\n",
        "Tb375fcWifiEngine v20as add last_activity_ms and rx_wake_flag to WifiState",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "static bool wf_tx15_submit(const void *pkt, uint32_t len) {\n"
        "    if (!g_wf.initialized || !pkt || len == 0 || len > WF_TX15_BUF_STRIDE) return false;\n"
        "    IOLockLock(g_wf.tx_lock);\n"
        "    uint32_t idx = g_wf.tx15_cidx;\n"
        "    uint32_t buf_off = DMA_OFF_TX15_BUFS + idx * WF_TX15_BUF_STRIDE;\n"
        "    io_copy_to(wf_dma_va(buf_off), pkt, len, g_cs.dma_pool.is_wc);\n"
        "    wf_write_desc(DMA_OFF_TX15_RING, idx, wf_dma_pa(buf_off), len, true);\n"
        "    g_wf.tx15_cidx = (idx + 1U) % WF_TX15_SZ;\n"
        "    cs_w32(g_cs.connsys.va, OFF_WFDMA0_TX15 + 0x8U, g_wf.tx15_cidx);\n"
        "    IOLockUnlock(g_wf.tx_lock);\n"
        "    return true;\n"
        "}",
        "static inline void wf_wake_poller(void) {\n"
        "    __atomic_store_n(&g_wf.last_activity_ms, wf_continuous_ms(), __ATOMIC_RELEASE);\n"
        "    __atomic_store_n(&g_wf.rx_wake_flag, 1U, __ATOMIC_RELEASE);\n"
        "    thread_wakeup(reinterpret_cast<event_t>(&g_wf.rx_wake_flag));\n"
        "}\n\n"
        "static void wf_wait_poller_ms(uint32_t ms) {\n"
        "    if (__atomic_exchange_n(&g_wf.rx_wake_flag, 0U, __ATOMIC_ACQ_REL) != 0U) return;\n"
        "    uint64_t deadline = 0ULL;\n"
        "    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);\n"
        "    assert_wait_deadline(reinterpret_cast<event_t>(&g_wf.rx_wake_flag), THREAD_UNINT, deadline);\n"
        "    if (__atomic_exchange_n(&g_wf.rx_wake_flag, 0U, __ATOMIC_ACQ_REL) != 0U) {\n"
        "        clear_wait(current_thread(), THREAD_AWAKENED);\n"
        "    } else {\n"
        "        thread_block(THREAD_CONTINUE_NULL);\n"
        "    }\n"
        "}\n\n"
        "static bool wf_tx15_submit(const void *pkt, uint32_t len) {\n"
        "    if (!g_wf.initialized || !pkt || len == 0 || len > WF_TX15_BUF_STRIDE) return false;\n"
        "    IOLockLock(g_wf.tx_lock);\n"
        "    uint32_t idx = g_wf.tx15_cidx;\n"
        "    uint32_t buf_off = DMA_OFF_TX15_BUFS + idx * WF_TX15_BUF_STRIDE;\n"
        "    io_copy_to(wf_dma_va(buf_off), pkt, len, g_cs.dma_pool.is_wc);\n"
        "    wf_write_desc(DMA_OFF_TX15_RING, idx, wf_dma_pa(buf_off), len, true);\n"
        "    g_wf.tx15_cidx = (idx + 1U) % WF_TX15_SZ;\n"
        "    cs_w32(g_cs.connsys.va, OFF_WFDMA0_TX15 + 0x8U, g_wf.tx15_cidx);\n"
        "    IOLockUnlock(g_wf.tx_lock);\n"
        "    wf_wake_poller();\n"
        "    return true;\n"
        "}",
        "Tb375fcWifiEngine v20as add wf_wake_poller/wf_wait_poller_ms and wake on TX15",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "    IOLockUnlock(g_wf.tx_lock);\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "static int wf_eth_tx_bridge_cb(",
        "    IOLockUnlock(g_wf.tx_lock);\n"
        "    wf_wake_poller();\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "static int wf_eth_tx_bridge_cb(",
        "Tb375fcWifiEngine v20as wake RX poller immediately on TX0",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "static void wf_free_tx0_token(uint32_t tok) {\n"
        "    if (tok >= WF_TX0_SZ) return;\n"
        "    IOLockLock(g_wf.tx_lock);\n"
        "    uint32_t w = tok >> 6;\n"
        "    uint64_t bit = 1ULL << (tok & 63U);\n"
        "    if ((g_wf.tok_free[w] & bit) == 0ULL) {\n"
        "        g_wf.tok_free[w] |= bit;\n"
        "        g_wf.free_token_count++;\n"
        "        g_wf.tx_freed++;\n"
        "    }\n"
        "    IOLockUnlock(g_wf.tx_lock);\n"
        "}",
        "static void wf_free_tx0_token_locked(uint32_t tok) {\n"
        "    if (tok >= WF_TX0_SZ) return;\n"
        "    uint32_t w = tok >> 6;\n"
        "    uint64_t bit = 1ULL << (tok & 63U);\n"
        "    if ((g_wf.tok_free[w] & bit) == 0ULL) {\n"
        "        g_wf.tok_free[w] |= bit;\n"
        "        g_wf.free_token_count++;\n"
        "        g_wf.tx_freed++;\n"
        "    }\n"
        "}",
        "Tb375fcWifiEngine v20ak wf_free_tx0_token_locked for batched RX3 unlock",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "            IOLockUnlock(g_wf.tx_lock);\n"
        "            (void)wf_drain_rx3_safe();\n"
        "            if (retry > 0) IODelay(25);\n"
        "            IOLockLock(g_wf.tx_lock);",
        "            IOLockUnlock(g_wf.tx_lock);\n"
        "            (void)wf_drain_rx3_safe();\n"
        "            if (retry > 0) delay_for_interval(50u, 1000u);\n"
        "            IOLockLock(g_wf.tx_lock);",
        "Tb375fcWifiEngine v20ak replace IODelay(25) busy-spin in wf_tx0_send_eth with sleeping wait",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "    uint32_t max_words = (len - 8U) / 4U;\n"
        "    uint32_t idx = 0, got = 0;\n"
        "    uint32_t last_p1 = 0U;\n"
        "    while (got < total_cnt) {",
        "    if (total_cnt == 0U || !g_wf.tx_lock) return;\n"
        "    uint32_t max_words = (len - 8U) / 4U;\n"
        "    uint32_t idx = 0, got = 0;\n"
        "    uint32_t last_p1 = 0U;\n"
        "    IOLockLock(g_wf.tx_lock);\n"
        "    while (got < total_cnt) {",
        "Tb375fcWifiEngine v20ak batch tx_lock acquire around wf_handle_msdu_report loop",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "        idx++;\n"
        "        got++;\n"
        "        if (tok < WF_TX0_SZ) wf_free_tx0_token(tok);\n"
        "    }\n"
        "}",
        "        idx++;\n"
        "        got++;\n"
        "        if (tok < WF_TX0_SZ) wf_free_tx0_token_locked(tok);\n"
        "    }\n"
        "    IOLockUnlock(g_wf.tx_lock);\n"
        "}",
        "Tb375fcWifiEngine v20ak batch tx_lock release in wf_handle_msdu_report",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "static void wf_rx_poller_thread(void *, wait_result_t) {\n"
        "    kprintf(\"[tb375fc-wifi] RX poller thread started (cached=%d tx0=%u rx0=%u rx3=%u)\\n\",\n"
        "            g_cs.dma_pool_cached.va ? 1 : 0, WF_TX0_SZ, WF_RX0_SZ, WF_RX3_SZ);\n"
        "    int32_t imp = 55; /* High priority P-core steering during Wi-Fi bursts */\n"
        "    (void)thread_policy_set(current_thread(), 3u, &imp, 1u);\n"
        "    uint32_t burstTail = 0;\n"
        "    while (g_wf.rx_thread_running) {\n"
        "        uint32_t work = 0;\n"
        "        work += wf_drain_rx_ring(OFF_WFDMA0_RX2, DMA_OFF_RX2_RING, DMA_OFF_RX2_BUFS, WF_RX2_SZ, &g_wf.rx2_idx, 2U, g_wf.rx_tmp_buf);\n"
        "        work += wf_drain_rx3_safe();\n"
        "        uint32_t rx0 = wf_drain_rx_ring(OFF_WFDMA0_RX0, DMA_OFF_RX0_RING, DMA_OFF_RX0_BUFS, WF_RX0_SZ, &g_wf.rx0_idx, 0U, g_wf.rx_tmp_buf);\n"
        "        work += rx0;\n"
        "        if (rx0 > 0U) work += wf_drain_rx3_safe();\n"
        "        work += wf_drain_rx_ring(OFF_WFDMA0_RX1, DMA_OFF_RX1_RING, DMA_OFF_RX1_BUFS, WF_RX1_SZ, &g_wf.rx1_idx, 1U, g_wf.rx_tmp_buf);\n"
        "        if (work > 0U) {\n"
        "            burstTail = 16U;\n"
        "        } else if (burstTail > 0U) {\n"
        "            burstTail--;\n"
        "            IODelay(50);\n"
        "        } else {\n"
        "            IOSleep(1);\n"
        "        }\n"
        "    }\n"
        "    (void)thread_terminate(current_thread());\n"
        "}",
        "static void wf_rx_poller_thread(void *, wait_result_t) {\n"
        "    /* v20ak (Issue #3b): Pin Wi-Fi RX poller to E-core cpu 1 (no imp=55 P-core preemption)\n"
        "     * and replace IODelay(50) busy-spin with true sleeping wait + idle backoff! */\n"
        "    const int c0 = cpu_number();\n"
        "    const int brc = sysctl_thread_bind_cpuid(1);\n"
        "    kprintf(\"[tb375fc-wifi] RX poller thread started (cached=%d tx0=%u rx0=%u rx3=%u ecore cpu %d->1(now=%d) rc=%d)\\n\",\n"
        "            g_cs.dma_pool_cached.va ? 1 : 0, WF_TX0_SZ, WF_RX0_SZ, WF_RX3_SZ, c0, cpu_number(), brc);\n"
        "    uint32_t burstTail = 0U;\n"
        "    uint32_t idleTicks = 0U;\n"
        "    __atomic_store_n(&g_wf.last_activity_ms, wf_continuous_ms(), __ATOMIC_RELEASE);\n"
        "    while (g_wf.rx_thread_running) {\n"
        "        uint32_t work = 0;\n"
        "        work += wf_drain_rx_ring(OFF_WFDMA0_RX2, DMA_OFF_RX2_RING, DMA_OFF_RX2_BUFS, WF_RX2_SZ, &g_wf.rx2_idx, 2U, g_wf.rx_tmp_buf);\n"
        "        work += wf_drain_rx3_safe();\n"
        "        uint32_t rx0 = wf_drain_rx_ring(OFF_WFDMA0_RX0, DMA_OFF_RX0_RING, DMA_OFF_RX0_BUFS, WF_RX0_SZ, &g_wf.rx0_idx, 0U, g_wf.rx_tmp_buf);\n"
        "        work += rx0;\n"
        "        if (rx0 > 0U) work += wf_drain_rx3_safe();\n"
        "        work += wf_drain_rx_ring(OFF_WFDMA0_RX1, DMA_OFF_RX1_RING, DMA_OFF_RX1_BUFS, WF_RX1_SZ, &g_wf.rx1_idx, 1U, g_wf.rx_tmp_buf);\n"
        "        if (work > 0U) {\n"
        "            burstTail = 4U;\n"
        "            idleTicks = 0U;\n"
        "            __atomic_store_n(&g_wf.last_activity_ms, wf_continuous_ms(), __ATOMIC_RELEASE);\n"
        "        } else if (burstTail > 0U) {\n"
        "            burstTail--;\n"
        "            delay_for_interval(150u, 1000u);\n"
        "        } else {\n"
        "            const uint64_t now_ms = wf_continuous_ms();\n"
        "            const uint64_t last_ms = __atomic_load_n(&g_wf.last_activity_ms, __ATOMIC_ACQUIRE);\n"
        "            const bool dispOff = (&gTb375fcDisplayOff != nullptr &&\n"
        "                                  __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "            if (last_ms != 0ULL && now_ms <= last_ms + 1000ULL) {\n"
        "                if (idleTicks <= 20U) idleTicks++;\n"
        "                wf_wait_poller_ms((idleTicks > 20U) ? 3U : 1U);\n"
        "            } else {\n"
        "                idleTicks = 21U;\n"
        "                wf_wait_poller_ms(dispOff ? 60U : 15U);\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    (void)thread_terminate(current_thread());\n"
        "}",
        "Tb375fcWifiEngine v20as adaptive idle backoff (1-3ms active, 15ms screen-ON quiet, 60ms screen-OFF) + instant TX wake",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "    uint8_t   cmd_seq;\n"
        "    uint16_t  mgmt_seq;\n"
        "    uint8_t   ch_token;",
        "    uint8_t   cmd_seq;\n"
        "    uint16_t  mgmt_seq;\n"
        "    uint8_t   ch_token;\n"
        "    uint8_t   mgmt_tx_mode; /* 0=FR1+SPE1, 1=FR0+SPE1, 2=FR1+SPE0 */",
        "Tb375fcWifiEngine add mgmt_tx_mode field",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "static bool wf_send_mgmt_frame(const uint8_t *frame, uint32_t flen, uint8_t wlan_idx, uint8_t band) {\n"
        "    if (!frame || flen < 24U || 32U + flen > WF_TX15_BUF_STRIDE) return false;\n"
        "    uint8_t buf[WF_TX15_BUF_STRIDE];\n"
        "    uint16_t fc = wf_le16(frame);\n"
        "    uint32_t ftype = (fc >> 2) & 0x3U;\n"
        "    uint32_t fsub  = (fc >> 4) & 0xFU;\n"
        "    uint32_t total = 32U + flen;\n"
        "    uint32_t eth_off_w = (8U + 24U) >> 1; /* (pse_hdr=8 + mac_hdr=24)/2 = 16 */\n"
        "    uint32_t rate_code = (band == 2U) ? 0x004BU : 0x0000U; /* OFDM 6M (5G) or CCK 1M (2.4G) */\n"
        "    uint8_t pid = static_cast<uint8_t>(32U + ((++g_wf.mgmt_seq) & 0x3FU));\n"
        "\n"
        "    Connac2xTxd txd = {};\n"
        "    txd.dw[0] = (total & 0xFFFFU) | (eth_off_w << 16) | (2U << 23) | (0U << 25);\n"
        "    txd.dw[1] = (wlan_idx & 0x3FFU) | (1U << 10) | (12U << 11) | (2U << 16) | (0U << 24) | (1U << 31);\n"
        "    txd.dw[2] = fsub | (ftype << 4) | (31U << 16) | (1U << 31); /* FR=1 desc, life=31 */\n"
        "    txd.dw[3] = (15U << 11) | (1U << 28); /* retry=15, BA_DISABLE=1 */\n"
        "    txd.dw[5] = pid | (1U << 9); /* TXS_TO_MCU=1 */\n"
        "    txd.dw[6] = (rate_code << 16);\n"
        "    txd.dw[7] = (fsub << 16) | (ftype << 20);\n"
        "\n"
        "    memcpy(buf, &txd, 32U);\n"
        "    memcpy(buf + 32U, frame, flen);\n"
        "    return wf_tx15_submit(buf, total);\n"
        "}",
        "static bool wf_send_mgmt_frame_mode(const uint8_t *frame, uint32_t flen, uint8_t wlan_idx, uint8_t band, uint8_t tx_mode) {\n"
        "    if (!frame || flen < 24U || 32U + flen > WF_TX15_BUF_STRIDE) return false;\n"
        "    uint8_t buf[WF_TX15_BUF_STRIDE];\n"
        "    uint16_t fc = wf_le16(frame);\n"
        "    uint32_t ftype = (fc >> 2) & 0x3U;\n"
        "    uint32_t fsub  = (fc >> 4) & 0xFU;\n"
        "    uint32_t total = 32U + flen;\n"
        "    uint32_t eth_off_w = (8U + 24U) >> 1; /* (pse_hdr=8 + mac_hdr=24)/2 = 16 */\n"
        "    uint32_t rate_code = (band == 2U) ? 0x004BU : 0x0000U; /* OFDM 6M (5G) or CCK 1M (2.4G) */\n"
        "    uint8_t pid = static_cast<uint8_t>(32U + ((++g_wf.mgmt_seq) & 0x3FU));\n"
        "    const bool use_fr  = (tx_mode != 1U);\n"
        "    const bool use_spe = (tx_mode != 2U);\n"
        "\n"
        "    Connac2xTxd txd = {};\n"
        "    txd.dw[0] = (total & 0xFFFFU) | (eth_off_w << 16) | (2U << 23) | (0U << 25);\n"
        "    txd.dw[1] = (wlan_idx & 0x3FFU) | (1U << 10) | (12U << 11) | (2U << 16) | (0U << 24) | (1U << 31);\n"
        "    txd.dw[2] = fsub | (ftype << 4) | (31U << 16) | (use_fr ? (1U << 31) : 0U);\n"
        "    txd.dw[3] = (15U << 11) | (1U << 28); /* retry=15, BA_DISABLE=1 */\n"
        "    txd.dw[5] = pid | (1U << 9); /* TXS_TO_MCU=1 */\n"
        "    txd.dw[6] = (use_fr ? (rate_code << 16) : 0U) | (use_spe ? (1U << 10) : 0U);\n"
        "    txd.dw[7] = (fsub << 16) | (ftype << 20);\n"
        "\n"
        "    memcpy(buf, &txd, 32U);\n"
        "    memcpy(buf + 32U, frame, flen);\n"
        "    return wf_tx15_submit(buf, total);\n"
        "}\n"
        "\n"
        "static bool wf_send_mgmt_frame(const uint8_t *frame, uint32_t flen, uint8_t wlan_idx, uint8_t band) {\n"
        "    return wf_send_mgmt_frame_mode(frame, flen, wlan_idx, band, g_wf.mgmt_tx_mode);\n"
        "}",
        "Tb375fcWifiEngine fix wf_send_mgmt_frame SPE_IDX_SEL=1 + mode fallback",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "        } else if (eid == EID_CH_PRIVILEGE && plen >= 4U) {\n"
        "            g_wf.evt_ch_grant_tok = pl[1];\n"
        "            g_wf.evt_ch_grant_status = pl[2];\n"
        "            g_wf.evt_ch_grant_cnt++;",
        "        } else if (eid == EID_CH_PRIVILEGE && plen >= 4U) {\n"
        "            g_wf.evt_ch_grant_tok = pl[1];\n"
        "            g_wf.evt_ch_grant_status = pl[2];\n"
        "            g_wf.evt_ch_grant_cnt++;\n"
        "            kprintf(\"[tb375fc-wifi] CH_PRIV grant bss=%u tok=%u st=%u dbdc=%u plen=%u\\n\",\n"
        "                    pl[0], pl[1], pl[2], (plen > 3U) ? pl[3] : 0xFFU, plen);",
        "Tb375fcWifiEngine log EID_CH_PRIVILEGE grant details",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "                if (age <= 90000ULL) {",
        "                if (age <= 25000ULL) {",
        "Tb375fcWifiEngine tighten stale scan eviction 90s -> 25s",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "static void wf_disconnect_internal(bool send_deauth) {",
        "static void wifi_clear_scan_cache(void) {\n"
        "    if (!g_wf.state_lock) return;\n"
        "    IOLockLock(g_wf.state_lock);\n"
        "    g_wf.scan_count = 0U;\n"
        "    IOLockUnlock(g_wf.state_lock);\n"
        "}\n"
        "\n"
        "static void wf_disconnect_internal(bool send_deauth) {",
        "Tb375fcWifiEngine add wifi_clear_scan_cache",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "    /* Step 1: Locate target AP in scan cache (auto-scan if not found) */\n"
        "    auto find_ap = [&](Tb375fcWifiScanEntry *found) -> bool {\n"
        "        IOLockLock(g_wf.state_lock);\n"
        "        int best = -1;\n"
        "        for (uint32_t i = 0; i < g_wf.scan_count; ++i) {\n"
        "            const Tb375fcWifiScanEntry &e = g_wf.scan_list[i];\n"
        "            if (bssid_given && memcmp(e.bssid, in.bssid, 6U) != 0) continue;\n"
        "            if (!bssid_given) {\n"
        "                if (e.ssid_len != target_ssid_len || memcmp(e.ssid, in.ssid, target_ssid_len) != 0) continue;\n"
        "            }\n"
        "            if (in.channel != 0 && e.channel != in.channel) continue;\n"
        "            if (in.band != 0 && e.band != in.band) continue;\n"
        "            if (best < 0 || e.rssi > g_wf.scan_list[best].rssi) best = static_cast<int>(i);\n"
        "        }\n"
        "        bool ok = (best >= 0);\n"
        "        if (ok) *found = g_wf.scan_list[best];\n"
        "        IOLockUnlock(g_wf.state_lock);\n"
        "        return ok;\n"
        "    };\n"
        "\n"
        "    Tb375fcWifiScanEntry ap = {};\n"
        "    if (!find_ap(&ap) && (in.flags & 1U) == 0U) {\n"
        "        Tb375fcWifiScanIn sin = { 0U, 60U };\n"
        "        Tb375fcWifiScanOut *sout = static_cast<Tb375fcWifiScanOut *>(IOMallocData(sizeof(Tb375fcWifiScanOut)));\n"
        "        if (sout) {\n"
        "            wifi_cmd_scan(sin, sout);\n"
        "            IOFreeData(sout, sizeof(Tb375fcWifiScanOut));\n"
        "        }\n"
        "        find_ap(&ap);\n"
        "    }",
        "    /* Step 1: Locate freshest matching AP in scan cache (auto-scan if not found or stale) */\n"
        "    auto find_ap = [&](Tb375fcWifiScanEntry *found, uint64_t *found_age_ms,\n"
        "                       bool use_bssid, const uint8_t *excl_bssid, uint8_t excl_ch,\n"
        "                       bool prefer_2g) -> bool {\n"
        "        uint64_t now_ms = wf_continuous_ms();\n"
        "        IOLockLock(g_wf.state_lock);\n"
        "        int best = -1;\n"
        "        uint64_t best_age = ~0ULL;\n"
        "        for (uint32_t i = 0; i < g_wf.scan_count; ++i) {\n"
        "            const Tb375fcWifiScanEntry &e = g_wf.scan_list[i];\n"
        "            if (use_bssid && memcmp(e.bssid, in.bssid, 6U) != 0) continue;\n"
        "            if (!use_bssid) {\n"
        "                if (e.ssid_len != target_ssid_len || memcmp(e.ssid, in.ssid, target_ssid_len) != 0) continue;\n"
        "            }\n"
        "            if (excl_bssid && memcmp(e.bssid, excl_bssid, 6U) == 0 && (excl_ch == 0U || e.channel == excl_ch)) continue;\n"
        "            if (in.channel != 0 && e.channel != in.channel) continue;\n"
        "            if (in.band != 0 && e.band != in.band) continue;\n"
        "            uint64_t age = (now_ms >= g_wf.scan_seen_ms[i]) ? (now_ms - g_wf.scan_seen_ms[i]) : 0ULL;\n"
        "            if (best < 0) {\n"
        "                best = static_cast<int>(i); best_age = age;\n"
        "                continue;\n"
        "            }\n"
        "            const Tb375fcWifiScanEntry &b = g_wf.scan_list[best];\n"
        "            const bool e_fresh = (age <= 20000ULL);\n"
        "            const bool b_fresh = (best_age <= 20000ULL);\n"
        "            bool take = false;\n"
        "            if (e_fresh != b_fresh) {\n"
        "                take = e_fresh;\n"
        "            } else if (prefer_2g && e.band != b.band) {\n"
        "                take = (e.band == 1U);\n"
        "            } else if (static_cast<int>(e.rssi) >= static_cast<int>(b.rssi) + 6) {\n"
        "                take = true;\n"
        "            } else if (static_cast<int>(b.rssi) >= static_cast<int>(e.rssi) + 6) {\n"
        "                take = false;\n"
        "            } else if (age + 5000ULL < best_age) {\n"
        "                take = true;\n"
        "            }\n"
        "            if (take) { best = static_cast<int>(i); best_age = age; }\n"
        "        }\n"
        "        bool ok = (best >= 0);\n"
        "        if (ok) {\n"
        "            *found = g_wf.scan_list[best];\n"
        "            if (found_age_ms) *found_age_ms = best_age;\n"
        "        }\n"
        "        IOLockUnlock(g_wf.state_lock);\n"
        "        return ok;\n"
        "    };\n"
        "\n"
        "    Tb375fcWifiScanEntry ap = {};\n"
        "    uint64_t ap_age_ms = 0ULL;\n"
        "    bool have_ap = find_ap(&ap, &ap_age_ms, bssid_given, nullptr, 0U, false);\n"
        "    if (!have_ap && bssid_given && target_ssid_len > 0U) {\n"
        "        have_ap = find_ap(&ap, &ap_age_ms, false, nullptr, 0U, false);\n"
        "    }\n"
        "    if ((!have_ap || ap_age_ms > 20000ULL) && (in.flags & 1U) == 0U) {\n"
        "        Tb375fcWifiScanIn sin = { 0U, 55U };\n"
        "        Tb375fcWifiScanOut *sout = static_cast<Tb375fcWifiScanOut *>(IOMallocData(sizeof(Tb375fcWifiScanOut)));\n"
        "        if (sout) {\n"
        "            wifi_cmd_scan(sin, sout);\n"
        "            IOFreeData(sout, sizeof(Tb375fcWifiScanOut));\n"
        "        }\n"
        "        have_ap = find_ap(&ap, &ap_age_ms, bssid_given, nullptr, 0U, false);\n"
        "        if ((!have_ap || ap_age_ms > 15000ULL) && target_ssid_len > 0U) {\n"
        "            Tb375fcWifiScanEntry fresh_ap = {};\n"
        "            uint64_t fresh_age = ~0ULL;\n"
        "            if (find_ap(&fresh_ap, &fresh_age, false, nullptr, 0U, false) && (!have_ap || fresh_age + 5000ULL < ap_age_ms)) {\n"
        "                ap = fresh_ap; ap_age_ms = fresh_age; have_ap = true;\n"
        "            }\n"
        "        }\n"
        "    }",
        "Tb375fcWifiEngine freshness-aware find_ap + stale BSSID bypass",
    )
    fixed_weng = replace_exact(
        fixed_weng,
        "    memcpy(out->bssid, ap.bssid, 6U);\n"
        "    out->channel = ap.channel;\n"
        "    out->band = ap.band;\n"
        "    out->rssi = ap.rssi;\n"
        "    out->security = ap.security;\n"
        "\n"
        "    /* Step 3: Request Channel Privilege */\n"
        "    uint8_t tok = ++g_wf.ch_token;\n"
        "    if (tok == 0) tok = ++g_wf.ch_token;\n"
        "    uint32_t prev_grant = g_wf.evt_ch_grant_cnt;\n"
        "    wf_cmd_ch_priv(0U, tok, ap.channel, ap.band, 5000U);\n"
        "    bool granted = false;\n"
        "    for (int i = 0; i < 200; ++i) {\n"
        "        if (g_wf.evt_ch_grant_cnt != prev_grant) { granted = true; break; }\n"
        "        IOSleep(10);\n"
        "    }\n"
        "    if (!granted) {\n"
        "        out->rc = -5; out->failed_step = 5;\n"
        "        return out->rc;\n"
        "    }\n"
        "\n"
        "    /* Step 4: Create STA Record at state 1 */\n"
        "    bool use_qos = (ap.flags & 1U) != 0U;\n"
        "    bool use_ht  = (ap.flags & 2U) != 0U;\n"
        "    wf_cmd_update_sta_record(ap.bssid, 1U, 0U, ap.band, false, false);\n"
        "    IOSleep(20);\n"
        "\n"
        "    /* Step 5: 802.11 Open Authentication */\n"
        "    g_wf.state = WIFI_STATE_AUTH;\n"
        "    bool auth_ok = false;\n"
        "    for (int attempt = 0; attempt < 4 && !auth_ok; ++attempt) {\n"
        "        uint8_t auth[30];\n"
        "        wf_put_le16(auth + 0, 0x00B0U);\n"
        "        wf_put_le16(auth + 2, 0U);\n"
        "        memcpy(auth + 4, ap.bssid, 6U);\n"
        "        memcpy(auth + 10, WF_OWN_MAC, 6U);\n"
        "        memcpy(auth + 16, ap.bssid, 6U);\n"
        "        wf_put_le16(auth + 22, static_cast<uint16_t>((++g_wf.mgmt_seq) << 4));\n"
        "        wf_put_le16(auth + 24, 0U); /* Open System */\n"
        "        wf_put_le16(auth + 26, 1U); /* Seq 1 */\n"
        "        wf_put_le16(auth + 28, 0U); /* Status 0 */\n"
        "        uint32_t prev_a = g_wf.auth_rx_cnt;\n"
        "        wf_send_mgmt_frame(auth, sizeof(auth), WF_AP_WLAN_IDX, ap.band);\n"
        "        for (int i = 0; i < 40; ++i) {\n"
        "            if (g_wf.auth_rx_cnt != prev_a) {\n"
        "                out->status_code = g_wf.auth_rx_status;\n"
        "                if (g_wf.auth_rx_status == 0U) auth_ok = true;\n"
        "                break;\n"
        "            }\n"
        "            IOSleep(10);\n"
        "        }\n"
        "        if (g_wf.auth_rx_cnt != prev_a && g_wf.auth_rx_status != 0U) break;\n"
        "    }\n"
        "    if (!auth_ok) {\n"
        "        wf_cmd_ch_priv(1U, tok, ap.channel, ap.band, 0U);\n"
        "        wf_cmd_remove_sta_record();\n"
        "        g_wf.state = WIFI_STATE_READY;\n"
        "        out->rc = -6; out->failed_step = 6;\n"
        "        return out->rc;\n"
        "    }",
        "    uint8_t tok = 0;\n"
        "    bool use_qos = (ap.flags & 1U) != 0U;\n"
        "    bool use_ht  = (ap.flags & 2U) != 0U;\n"
        "    bool auth_ok = false;\n"
        "    for (int join_try = 0; join_try < 2 && !auth_ok; ++join_try) {\n"
        "        memcpy(g_wf.bssid, ap.bssid, 6U);\n"
        "        g_wf.channel = ap.channel;\n"
        "        g_wf.band = ap.band;\n"
        "        g_wf.rssi = ap.rssi;\n"
        "        g_wf.security = ap.security;\n"
        "        g_wf.group_cipher = ap.group_cipher ? ap.group_cipher : 4U;\n"
        "        g_wf.ap_flags = ap.flags;\n"
        "        g_wf.beacon_interval = ap.beacon_interval ? ap.beacon_interval : 100U;\n"
        "        g_wf.mgmt_tx_mode = 0U;\n"
        "        use_qos = (ap.flags & 1U) != 0U;\n"
        "        use_ht  = (ap.flags & 2U) != 0U;\n"
        "        memcpy(out->bssid, ap.bssid, 6U);\n"
        "        out->channel = ap.channel;\n"
        "        out->band = ap.band;\n"
        "        out->rssi = ap.rssi;\n"
        "        out->security = ap.security;\n"
        "        kprintf(\"[tb375fc-wifi] JOIN TRY#%d ssid=\\\"%s\\\" bssid=%02x:%02x:%02x:%02x:%02x:%02x ch=%u(%uG) sec=%u age=%llums bssid_given=%u\\n\",\n"
        "                join_try, g_wf.ssid, ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5],\n"
        "                ap.channel, (ap.band == 2U) ? 5U : 2U, ap.security,\n"
        "                (unsigned long long)ap_age_ms, bssid_given ? 1U : 0U);\n"
        "\n"
        "        /* Step 3: Request Channel Privilege */\n"
        "        tok = ++g_wf.ch_token;\n"
        "        if (tok == 0) tok = ++g_wf.ch_token;\n"
        "        uint32_t prev_grant = g_wf.evt_ch_grant_cnt;\n"
        "        wf_cmd_ch_priv(0U, tok, ap.channel, ap.band, 5000U);\n"
        "        bool granted = false;\n"
        "        for (int i = 0; i < 200; ++i) {\n"
        "            if (g_wf.evt_ch_grant_cnt != prev_grant) { granted = true; break; }\n"
        "            IOSleep(10);\n"
        "        }\n"
        "        if (!granted) {\n"
        "            out->rc = -5; out->failed_step = 5;\n"
        "            return out->rc;\n"
        "        }\n"
        "\n"
        "        /* Step 4: Create STA Record at state 1 */\n"
        "        wf_cmd_update_sta_record(ap.bssid, 1U, 0U, ap.band, false, false);\n"
        "        IOSleep(20);\n"
        "\n"
        "        /* Step 5: 802.11 Open Authentication (try FR1+SPE1, then FR0+SPE1, then FR1+SPE0) */\n"
        "        g_wf.state = WIFI_STATE_AUTH;\n"
        "        for (int attempt = 0; attempt < 4 && !auth_ok; ++attempt) {\n"
        "            uint8_t tx_mode = (attempt <= 1) ? 0U : ((attempt == 2) ? 1U : 2U);\n"
        "            uint8_t auth[30];\n"
        "            wf_put_le16(auth + 0, 0x00B0U);\n"
        "            wf_put_le16(auth + 2, 0U);\n"
        "            memcpy(auth + 4, ap.bssid, 6U);\n"
        "            memcpy(auth + 10, WF_OWN_MAC, 6U);\n"
        "            memcpy(auth + 16, ap.bssid, 6U);\n"
        "            wf_put_le16(auth + 22, static_cast<uint16_t>((++g_wf.mgmt_seq) << 4));\n"
        "            wf_put_le16(auth + 24, 0U); /* Open System */\n"
        "            wf_put_le16(auth + 26, 1U); /* Seq 1 */\n"
        "            wf_put_le16(auth + 28, 0U); /* Status 0 */\n"
        "            uint32_t prev_a = g_wf.auth_rx_cnt;\n"
        "            wf_send_mgmt_frame_mode(auth, sizeof(auth), WF_AP_WLAN_IDX, ap.band, tx_mode);\n"
        "            for (int i = 0; i < 40; ++i) {\n"
        "                if (g_wf.auth_rx_cnt != prev_a) {\n"
        "                    out->status_code = g_wf.auth_rx_status;\n"
        "                    if (g_wf.auth_rx_status == 0U) {\n"
        "                        g_wf.mgmt_tx_mode = tx_mode;\n"
        "                        auth_ok = true;\n"
        "                    }\n"
        "                    break;\n"
        "                }\n"
        "                IOSleep(10);\n"
        "            }\n"
        "            if (g_wf.auth_rx_cnt != prev_a && g_wf.auth_rx_status != 0U) break;\n"
        "        }\n"
        "        if (!auth_ok) {\n"
        "            wf_cmd_ch_priv(1U, tok, ap.channel, ap.band, 0U);\n"
        "            wf_cmd_remove_sta_record();\n"
        "            g_wf.state = WIFI_STATE_READY;\n"
        "            if (join_try == 0 && target_ssid_len > 0U && (in.flags & 1U) == 0U) {\n"
        "                kprintf(\"[tb375fc-wifi] Auth timeout on ch=%u(%uG) -> rescanning & retrying SSID without stale BSSID\\n\",\n"
        "                        ap.channel, (ap.band == 2U) ? 5U : 2U);\n"
        "                Tb375fcWifiScanIn sin = { 0U, 50U };\n"
        "                Tb375fcWifiScanOut *sout = static_cast<Tb375fcWifiScanOut *>(IOMallocData(sizeof(Tb375fcWifiScanOut)));\n"
        "                if (sout) {\n"
        "                    wifi_cmd_scan(sin, sout);\n"
        "                    IOFreeData(sout, sizeof(Tb375fcWifiScanOut));\n"
        "                }\n"
        "                Tb375fcWifiScanEntry alt_ap = {};\n"
        "                uint64_t alt_age = ~0ULL;\n"
        "                bssid_given = false;\n"
        "                if (find_ap(&alt_ap, &alt_age, false, ap.bssid, ap.channel, ap.band == 2U)) {\n"
        "                    ap = alt_ap; ap_age_ms = alt_age;\n"
        "                    continue;\n"
        "                }\n"
        "            }\n"
        "            out->rc = -6; out->failed_step = 6;\n"
        "            return out->rc;\n"
        "        }\n"
        "    }",
        "Tb375fcWifiEngine Auth TX mode fallback + stale-BSSID rescan retry",
    )
    (wifi_iso / "Tb375fcWifiEngine.h").write_text(fixed_weng)

    orig_connsys = (wifi_m6_dir / "Tb375fcConnSys.cpp").read_text()
    fixed_connsys = replace_exact(
        orig_connsys,
        "extern \"C\" int tb375fc_wifi_bss_count(void) {\n"
        "    if (!g_wf.state_lock) return 0;\n"
        "    IOLockLock(g_wf.state_lock);\n"
        "    int n = static_cast<int>(g_wf.scan_count);\n"
        "    IOLockUnlock(g_wf.state_lock);\n"
        "    return n;\n"
        "}",
        "extern \"C\" int tb375fc_wifi_bss_count(void) {\n"
        "    if (!g_wf.state_lock) return 0;\n"
        "    IOLockLock(g_wf.state_lock);\n"
        "    int n = static_cast<int>(g_wf.scan_count);\n"
        "    IOLockUnlock(g_wf.state_lock);\n"
        "    return n;\n"
        "}\n"
        "\n"
        "extern \"C\" void tb375fc_wifi_clear_scan_cache(void) {\n"
        "    wifi_clear_scan_cache();\n"
        "}",
        "Tb375fcConnSys export tb375fc_wifi_clear_scan_cache",
    )
    cs_src = wifi_iso / "Tb375fcConnSys.cpp"
    cs_src.write_text(fixed_connsys)

    orig_wifinet = (wifi_m6_dir / "Tb375fcWifiNet.cpp").read_text()
    fixed_wifinet = replace_exact(
        orig_wifinet,
        "    kCurrentNetwork      = 103,\n"
        "    kChannelsInfo        = 207,\n"
        "    kHwSupportedChannels = 254,\n"
        "    kAbortScan           = 382,",
        "    kCurrentNetwork      = 103,\n"
        "    kRssiBounds          = 106,\n"
        "    kChannelsInfo        = 207,\n"
        "    kHwSupportedChannels = 254,\n"
        "    kAbortScan           = 382,\n"
        "    kBeaconScanCache     = 390,",
        "Tb375fcWifiNet add kRssiBounds(106) and kBeaconScanCache(390)",
    )
    fixed_wifinet = replace_exact(
        fixed_wifinet,
        "static unsigned                     gScanCursor = 0;",
        "static unsigned                     gScanCursor = 0;\n"
        "static unsigned                     gBeaconScanCursor = 0;\n"
        "static uint64_t                     gBeaconRefreshAfter = 0ULL;",
        "Tb375fcWifiNet add gBeaconScanCursor and refresh throttle",
    )
    fixed_wifinet = replace_exact(
        fixed_wifinet,
        "                kprintf(\"[tb375fc-wifinet] SET assoc(656) auth=(%x/%x) ssid=\\\"%.*s\\\" keylen=%u cipher=%u\\n\",\n"
        "                        wire.r656.auth_lower, wire.r656.auth_upper,\n"
        "                        (int)(net.ssid_length <= 32U ? net.ssid_length : 32U), net.ssid,\n"
        "                        net.key_length, net.key_cipher);\n"
        "            } else {\n"
        "                if (wire.r592.version != 1U) return EINVAL;\n"
        "                net = wire.r592.network;\n"
        "                gAssocModern = false;\n"
        "                kprintf(\"[tb375fc-wifinet] SET assoc(592) auth=(%x/%x) ssid=\\\"%.*s\\\" keylen=%u cipher=%u\\n\",\n"
        "                        wire.r592.auth_lower, wire.r592.auth_upper,\n"
        "                        (int)(net.ssid_length <= 32U ? net.ssid_length : 32U), net.ssid,\n"
        "                        net.key_length, net.key_cipher);",
        "                kprintf(\"[tb375fc-wifinet] SET assoc(656) auth=(%x/%x) ssid=\\\"%.*s\\\" bssid=%02x:%02x:%02x:%02x:%02x:%02x keylen=%u cipher=%u\\n\",\n"
        "                        wire.r656.auth_lower, wire.r656.auth_upper,\n"
        "                        (int)(net.ssid_length <= 32U ? net.ssid_length : 32U), net.ssid,\n"
        "                        net.bssid[0], net.bssid[1], net.bssid[2], net.bssid[3], net.bssid[4], net.bssid[5],\n"
        "                        net.key_length, net.key_cipher);\n"
        "            } else {\n"
        "                if (wire.r592.version != 1U) return EINVAL;\n"
        "                net = wire.r592.network;\n"
        "                gAssocModern = false;\n"
        "                kprintf(\"[tb375fc-wifinet] SET assoc(592) auth=(%x/%x) ssid=\\\"%.*s\\\" bssid=%02x:%02x:%02x:%02x:%02x:%02x keylen=%u cipher=%u\\n\",\n"
        "                        wire.r592.auth_lower, wire.r592.auth_upper,\n"
        "                        (int)(net.ssid_length <= 32U ? net.ssid_length : 32U), net.ssid,\n"
        "                        net.bssid[0], net.bssid[1], net.bssid[2], net.bssid[3], net.bssid[4], net.bssid[5],\n"
        "                        net.key_length, net.key_cipher);",
        "Tb375fcWifiNet log bssid on SET assoc",
    )
    fixed_wifinet = replace_exact(
        fixed_wifinet,
        "        case kScanCacheClear:\n"
        "        case kLocale:",
        "        case kScanCacheClear:\n"
        "            tb375fc_wifi_clear_scan_cache();\n"
        "            gScanCursor = 0;\n"
        "            gBeaconScanCursor = 0;\n"
        "            return 0;\n"
        "        case kLocale:",
        "Tb375fcWifiNet wire kScanCacheClear to engine cache clear",
    )
    fixed_wifinet = replace_exact(
        fixed_wifinet,
        "    case kRssi:\n"
        "    case kNoise: {",
        "    /* 24A446 wifid initializes auto-join RSSI threshold to +7 dBm unless GET type=106\n"
        "     * (16B: {version, min_dbm, max_dbm, threshold_dbm}) succeeds! Without this, every\n"
        "     * saved AP (-65 dBm < +7) is rejected with 'Below minimum RSSI threshold'. */\n"
        "    case kRssiBounds: {\n"
        "        if (rq.req_len < 16U) return EINVAL;\n"
        "        const int32_t bounds[4] = { 1, -127, 0, -80 };\n"
        "        return copy_out(rq, bounds, sizeof(bounds));\n"
        "    }\n"
        "    case kRssi:\n"
        "    case kNoise: {",
        "Tb375fcWifiNet implement kRssiBounds(106) for 24A446 auto-join",
    )
    fixed_wifinet = replace_exact(
        fixed_wifinet,
        "    case kScanResult: {\n"
        "        __atomic_fetch_add(&gScanReadSinceReq, 1U, __ATOMIC_RELAXED);\n"
        "        int count = tb375fc_wifi_bss_count();\n"
        "        if (gScanCursor >= static_cast<unsigned>(count)) {\n"
        "            if (gScanEioLogCount++ < 12U) {\n"
        "                kprintf(\"[tb375fc-wifinet] kScanResult end-of-list (returned %u/%d)\\n\", gScanCursor, count);\n"
        "            }\n"
        "            gScanCursor = 0;\n"
        "            return EIO; /* end-of-list sentinel expected by Apple80211 */\n"
        "        }\n"
        "        Tb375fcWifiScanEntry e;\n"
        "        uint8_t ies[512];\n"
        "        uint16_t ilen = 0;\n"
        "        uint64_t seen_ms = 0;\n"
        "        if (tb375fc_wifi_bss_get(static_cast<int>(gScanCursor), &e, ies, sizeof(ies), &ilen, &seen_ms) != 0) {\n"
        "            gScanCursor = 0;\n"
        "            return EIO;\n"
        "        }\n"
        "        gScanCursor++;\n"
        "        fill_scan_result(sp->res, e, ies, ilen, seen_ms, rq.req_len);\n"
        "        if (gScanResLogCount++ < 24U) {\n"
        "            kprintf(\"[tb375fc-wifinet] scan_result[%u/%d] ch=%u rssi=%d age=%ums ie=%u ssid=\\\"%.*s\\\"\\n\",\n"
        "                    gScanCursor, count, sp->res.ch.channel, (int)sp->res.rssi, sp->res.age_ms,\n"
        "                    (unsigned)sp->res.elements_length, (int)sp->res.ssid_length, sp->res.ssid);\n"
        "        }\n"
        "        return copy_out(rq, &sp->res, sizeof(sp->res));\n"
        "    }",
        "    case kScanResult:\n"
        "    case kBeaconScanCache: {\n"
        "        const bool is_beacon = (type == kBeaconScanCache);\n"
        "        if (is_beacon && (rq.req_len != sizeof(a80211_scan_result) || !rq.req_data)) return EINVAL;\n"
        "        if (!gPower) return ENETDOWN;\n"
        "        if (!is_beacon) __atomic_fetch_add(&gScanReadSinceReq, 1U, __ATOMIC_RELAXED);\n"
        "        unsigned &cursor = is_beacon ? gBeaconScanCursor : gScanCursor;\n"
        "        if (is_beacon && cursor == 0U && st.state < WIFI_STATE_AUTH &&\n"
        "            !__atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE) &&\n"
        "            mach_absolute_time() >= __atomic_load_n(&gBeaconRefreshAfter, __ATOMIC_ACQUIRE)) {\n"
        "            if (!__atomic_exchange_n(&gScanning, 1U, __ATOMIC_ACQ_REL)) {\n"
        "                if (tb375fc_wifi_async_scan(nullptr, 0U) == 0) {\n"
        "                    uint64_t nextDl = 0;\n"
        "                    clock_interval_to_deadline(15000, kMillisecondScale, &nextDl);\n"
        "                    __atomic_store_n(&gBeaconRefreshAfter, nextDl, __ATOMIC_RELEASE);\n"
        "                } else {\n"
        "                    __atomic_store_n(&gScanning, 0U, __ATOMIC_RELEASE);\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        int count = tb375fc_wifi_bss_count();\n"
        "        Tb375fcWifiScanEntry e;\n"
        "        uint8_t ies[512];\n"
        "        uint16_t ilen = 0;\n"
        "        uint64_t seen_ms = 0;\n"
        "        while (cursor < static_cast<unsigned>(count)) {\n"
        "            if (tb375fc_wifi_bss_get(static_cast<int>(cursor++), &e, ies, sizeof(ies), &ilen, &seen_ms) != 0) {\n"
        "                break;\n"
        "            }\n"
        "            fill_scan_result(sp->res, e, ies, ilen, seen_ms, rq.req_len);\n"
        "            if (sp->res.age_ms > 30000U) continue;\n"
        "            if (!is_beacon && gScanResLogCount++ < 24U) {\n"
        "                kprintf(\"[tb375fc-wifinet] scan_result[%u/%d] ch=%u rssi=%d age=%ums ie=%u ssid=\\\"%.*s\\\"\\n\",\n"
        "                        cursor, count, sp->res.ch.channel, (int)sp->res.rssi, sp->res.age_ms,\n"
        "                        (unsigned)sp->res.elements_length, (int)sp->res.ssid_length, sp->res.ssid);\n"
        "            }\n"
        "            return copy_out(rq, &sp->res, sizeof(sp->res));\n"
        "        }\n"
        "        if (!is_beacon && gScanEioLogCount++ < 12U) {\n"
        "            kprintf(\"[tb375fc-wifinet] kScanResult end-of-list (returned %u/%d)\\n\", cursor, count);\n"
        "        }\n"
        "        cursor = 0;\n"
        "        return EIO; /* end-of-list sentinel expected by Apple80211 */\n"
        "    }",
        "Tb375fcWifiNet add kBeaconScanCache(390) and 30s stale scan filter",
    )
    fixed_wifinet = replace_exact(
        fixed_wifinet,
        "extern void kprintf(const char *fmt, ...);\n}",
        "extern void kprintf(const char *fmt, ...);\n"
        "extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));\n}",
        "Tb375fcWifiNet v20as declare weak gTb375fcDisplayOff",
    )
    fixed_wifinet = replace_exact(
        fixed_wifinet,
        "        if (tick <= 24) logIOKitBusy(quietSeen);\n"
        "        if (!gIf) continue;",
        "        if (tick <= 24) logIOKitBusy(quietSeen);\n"
        "        if (&gTb375fcDisplayOff != nullptr && __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u) continue;\n"
        "        if (!gIf) continue;",
        "Tb375fcWifiNet v20as skip 5s wifiTrafficWatch kprintf while display is OFF",
    )
    wn_src = wifi_iso / "Tb375fcWifiNet.cpp"
    wn_src.write_text(fixed_wifinet)
    wn_crec = json.JSONDecoder().raw_decode((s4.OBJ_DIR / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text())[0]
    def _iso_wifi_cmd(src_p: Path, obj_p: Path) -> list[str]:
        cmd = wifi_mod.build_compile_cmd(s4, src_p, obj_p, [])
        return [f"-I{wifi_iso}" if tok == f"-I{wifi_m6_dir}" else tok for tok in cmd]
    cs_o = wifi_iso / "Tb375fcConnSys.o"
    subprocess.run(_iso_wifi_cmd(cs_src, cs_o), cwd=wn_crec["directory"], check=True)
    s4.KERNEL_TARGET.check_object(cs_o.read_bytes(), cs_o.name)
    cs_late, _ = s4.make_late_object(cs_o, "Tb375fcConnSys.cpp")
    wn_o = wifi_iso / "Tb375fcWifiNet.o"
    subprocess.run(_iso_wifi_cmd(wn_src, wn_o), cwd=wn_crec["directory"], check=True)
    s4.KERNEL_TARGET.check_object(wn_o.read_bytes(), wn_o.name)
    wn_late, _ = s4.make_late_object(wn_o, "Tb375fcWifiNet.cpp")
    wifi_arc = KDRV_DIR / "libTb375fcWifi.nativemali.a"
    wifi_arc.unlink(missing_ok=True)
    subprocess.run([
        str(LLVM_BIN / "llvm-ar"), "rcs", str(wifi_arc),
        str(cs_late),
        str(wn_late),
        str(wifi_m6_dir / "Tb375fcWifiProbeGlue.o"),
    ], check=True)
    oh_w = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(wifi_arc)], text=True)
    assert "__mod_init_func" not in oh_w, "Wi-Fi archive must have 0 __mod_init_func sections!"
    print(f"[1e/4] Compiled isolated {wifi_arc.name} ({wifi_arc.stat().st_size:,} B, SPE_IDX_SEL=1 + Auth fallback + E-core sleep-wait + batched RX3)", flush=True)

    # 1f. Copy m2d-root/bt-m8/Tb375fcBluetooth.cpp (read-only!) into gpu-native-mali/kdriver/
    #     and add H4 HCI auto-reconnect shim (matching TB710FU fix):
    #       - Widen 0x0c1c Write_Page_Scan_Activity from 0x0800/0x0012 (0.88% duty) to
    #         0x0100/0x0024 (160ms/22.5ms, 14% duty, 16x higher reconnect capture rate!)
    #       - Enable Interlaced Page Scan (0 -> 1) on 0x0c47 Write_Page_Scan_Type
    #       - Log 0x0c01 Set_Event_Mask, 0x0c05 Set_Event_Filter, 0x0c18 Write_Page_Timeout,
    #         0x0c1a Write_Scan_Enable, and C2H conn_req / conn_complete / cmd_complete!
    bt_m8_dir = M2D / "bt-m8"
    bt_mod = load_module("m8_bt_builder", bt_m8_dir / "build_m8_bt.py")
    orig_bt = (bt_m8_dir / "Tb375fcBluetooth.cpp").read_text()
    fixed_bt = replace_exact(
        orig_bt,
        "/* =========================================================================\n"
        " * Worker Thread: Boots MT6897 BT + Pumps H4 Bytes Between BEIF and UART.SK\n"
        " * ========================================================================= */",
        "/* =========================================================================\n"
        " * v19 H4 HCI Auto-Reconnect Shim (Page Scan Activity / Interlaced + Diag)\n"
        " * ========================================================================= */\n"
        "static uint32_t bt_h4_expected_len(const uint8_t *b, uint32_t have) {\n"
        "    if (have == 0u) return 0u;\n"
        "    switch (b[0]) {\n"
        "        case 0x01u: return (have >= 4u) ? (4u + (uint32_t)b[3]) : 0u;\n"
        "        case 0x02u: return (have >= 5u) ? (5u + (uint32_t)b[3] + ((uint32_t)b[4] << 8)) : 0u;\n"
        "        case 0x03u: return (have >= 4u) ? (4u + (uint32_t)b[3]) : 0u;\n"
        "        case 0x04u: return (have >= 3u) ? (3u + (uint32_t)b[2]) : 0u;\n"
        "        case 0x05u: return (have >= 5u) ? (5u + ((uint32_t)b[3] | (((uint32_t)b[4] & 0x3Fu) << 8))) : 0u;\n"
        "        default:    return 1u;\n"
        "    }\n"
        "}\n"
        "static void bt_shim_h2c_packet(uint8_t *pkt, uint32_t len) {\n"
        "    if (len < 4u || pkt[0] != 0x01u) return;\n"
        "    const uint16_t op = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);\n"
        "    const uint8_t plen = pkt[3];\n"
        "    if (op == 0x0c1cu && plen == 4u && len == 8u) {\n"
        "        const uint16_t iv  = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);\n"
        "        const uint16_t win = (uint16_t)pkt[6] | ((uint16_t)pkt[7] << 8);\n"
        "        if (iv > 0x0100u || win < 0x0024u) {\n"
        "            pkt[4] = 0x00u; pkt[5] = 0x01u; /* 0x0100 = 160 ms */\n"
        "            pkt[6] = 0x24u; pkt[7] = 0x00u; /* 0x0024 = 22.5 ms (14% duty, 16x capture) */\n"
        "            kprintf(\"[tb375fc-bt] shim 0x0c1c Write_Page_Scan_Activity: 0x%04x/0x%04x -> 0x0100/0x0024\\n\", iv, win);\n"
        "        } else {\n"
        "            kprintf(\"[tb375fc-bt] h2c 0x0c1c Write_Page_Scan_Activity: 0x%04x/0x%04x (kept)\\n\", iv, win);\n"
        "        }\n"
        "    } else if (op == 0x0c47u && plen == 1u && len == 5u) {\n"
        "        const uint8_t oldType = pkt[4];\n"
        "        if (oldType == 0x00u) {\n"
        "            pkt[4] = 0x01u;\n"
        "            kprintf(\"[tb375fc-bt] shim 0x0c47 Write_Page_Scan_Type: 0 -> 1 (Interlaced)\\n\");\n"
        "        } else {\n"
        "            kprintf(\"[tb375fc-bt] h2c 0x0c47 Write_Page_Scan_Type: %u\\n\", oldType);\n"
        "        }\n"
        "    } else if (op == 0x0c1au && plen == 1u && len == 5u) {\n"
        "        kprintf(\"[tb375fc-bt] h2c 0x0c1a Write_Scan_Enable: 0x%02x (inq=%u page=%u)\\n\",\n"
        "                pkt[4], pkt[4] & 1u, (pkt[4] >> 1) & 1u);\n"
        "    } else if (op == 0x0c01u && plen == 8u && len == 12u) {\n"
        "        kprintf(\"[tb375fc-bt] h2c 0x0c01 Set_Event_Mask: %02x%02x%02x%02x%02x%02x%02x%02x\\n\",\n"
        "                pkt[11], pkt[10], pkt[9], pkt[8], pkt[7], pkt[6], pkt[5], pkt[4]);\n"
        "    } else if (op == 0x0c05u && len >= 5u) {\n"
        "        kprintf(\"[tb375fc-bt] h2c 0x0c05 Set_Event_Filter: type=%u cond=%u plen=%u\\n\",\n"
        "                pkt[4], (plen >= 2u) ? pkt[5] : 0u, plen);\n"
        "    } else if (op == 0x0c18u && plen == 2u && len == 6u) {\n"
        "        const uint16_t to = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);\n"
        "        kprintf(\"[tb375fc-bt] h2c 0x0c18 Write_Page_Timeout: 0x%04x (%ums)\\n\", to, ((uint32_t)to * 5u) / 8u);\n"
        "    } else if ((op == 0x0405u || op == 0x0409u || op == 0x040au) && plen >= 6u && len >= 10u) {\n"
        "        kprintf(\"[tb375fc-bt] h2c 0x%04x addr=%02x:%02x:%02x:%02x:%02x:%02x\\n\",\n"
        "                op, pkt[9], pkt[8], pkt[7], pkt[6], pkt[5], pkt[4]);\n"
        "    }\n"
        "}\n"
        "static void bt_peek_c2h_packet(const uint8_t *pkt, uint32_t len) {\n"
        "    if (len < 3u || pkt[0] != 0x04u) return;\n"
        "    const uint8_t evt = pkt[1];\n"
        "    if (evt == 0x04u && len >= 13u) {\n"
        "        kprintf(\"[tb375fc-bt] c2h conn_req addr=%02x:%02x:%02x:%02x:%02x:%02x cod=%02x%02x%02x type=%u\\n\",\n"
        "                pkt[8], pkt[7], pkt[6], pkt[5], pkt[4], pkt[3], pkt[11], pkt[10], pkt[9], pkt[12]);\n"
        "    } else if (evt == 0x03u && len >= 14u) {\n"
        "        const uint16_t h = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);\n"
        "        kprintf(\"[tb375fc-bt] c2h conn_complete st=0x%02x h=0x%04x addr=%02x:%02x:%02x:%02x:%02x:%02x type=%u\\n\",\n"
        "                pkt[3], h, pkt[11], pkt[10], pkt[9], pkt[8], pkt[7], pkt[6], pkt[12]);\n"
        "    } else if (evt == 0x05u && len >= 7u) {\n"
        "        const uint16_t h = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);\n"
        "        kprintf(\"[tb375fc-bt] c2h disconn st=0x%02x h=0x%04x reason=0x%02x\\n\", pkt[3], h, pkt[6]);\n"
        "    } else if (evt == 0x0eu && len >= 7u) {\n"
        "        const uint16_t op = (uint16_t)pkt[4] | ((uint16_t)pkt[5] << 8);\n"
        "        if (op == 0x0c1cu || op == 0x0c47u || op == 0x0c1au || op == 0x0c18u || op == 0x0c05u || op == 0x0c01u) {\n"
        "            kprintf(\"[tb375fc-bt] c2h cmd_complete op=0x%04x st=0x%02x\\n\", op, pkt[6]);\n"
        "        }\n"
        "    }\n"
        "}\n"
        "struct BtH4Framer {\n"
        "    uint8_t  buf[2048];\n"
        "    uint32_t len;\n"
        "    void reset() { len = 0u; }\n"
        "    template <typename EmitFn>\n"
        "    void feed(const uint8_t *in, uint32_t n, EmitFn emit) {\n"
        "        for (uint32_t i = 0u; i < n; ++i) {\n"
        "            if (len < sizeof(buf)) buf[len++] = in[i];\n"
        "            else { emit(buf, len); len = 0u; buf[len++] = in[i]; }\n"
        "            const uint32_t want = bt_h4_expected_len(buf, len);\n"
        "            if (want > 0u && want <= sizeof(buf)) {\n"
        "                if (len >= want) { emit(buf, want); len = 0u; }\n"
        "            } else if (want > sizeof(buf)) {\n"
        "                emit(buf, len); len = 0u;\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "};\n\n"
        "/* =========================================================================\n"
        " * Worker Thread: Boots MT6897 BT + Pumps H4 Bytes Between BEIF and UART.SK\n"
        " * ========================================================================= */",
        "Tb375fcBluetooth add v19 H4 HCI Page Scan shim and event diagnostics",
    )
    fixed_bt = replace_exact(
        fixed_bt,
        "    uint8_t rx_buf[2048];\n"
        "    uint8_t tx_buf[2048];\n"
        "    uint64_t next_stat = now_ns() + 10000000000ULL;\n"
        "\n"
        "    for (;;) {\n"
        "        uint32_t req = __atomic_exchange_n(&g_bt.power_req, 0u, __ATOMIC_ACQ_REL);\n"
        "        if (req == 1U) {\n"
        "            int rc = bt_hw_power_on();\n"
        "            qbt_transport_power_result(true, rc < 0 ? -rc : rc, g_bt.fw_label, 3200000U);\n"
        "        } else if (req == 2U) {\n"
        "            bt_hw_power_off();\n"
        "            qbt_transport_power_result(false, 0, g_bt.fw_label, 3200000U);\n"
        "        }\n"
        "\n"
        "        bool busy = false;\n"
        "        if (g_bt.powered && g_bt.beif_ready) {\n"
        "            /* 1. Host (bluetoothd UART.SK) -> Controller (MT6897 BEIF H2C) */\n"
        "            if (qbt_transport_tx_pending() > 0) {\n"
        "                uint32_t n = qbt_transport_tx_take(tx_buf, sizeof(tx_buf));\n"
        "                if (n > 0) {\n"
        "                    (void)beif_send(tx_buf, n);\n"
        "                    busy = true;\n"
        "                }\n"
        "            }\n"
        "\n"
        "            /* 2. Controller (MT6897 BEIF C2H) -> Host (bluetoothd UART.SK) */\n"
        "            uint32_t rn = beif_recv(rx_buf, sizeof(rx_buf));\n"
        "            if (rn > 0) {\n"
        "                /* Deliver full chunk to UART.SK FIFO (retry briefly if FIFO is momentarily full) */\n"
        "                uint32_t off = 0;\n"
        "                for (int tries = 0; off < rn && tries < 50; ++tries) {\n"
        "                    uint32_t accepted = qbt_transport_receive(rx_buf + off, rn - off);\n"
        "                    off += accepted;\n"
        "                    if (off < rn) IOSleep(1);\n"
        "                }\n"
        "                busy = true;\n"
        "            }\n"
        "        }",
        "    uint8_t rx_buf[2048];\n"
        "    uint8_t tx_buf[2048];\n"
        "    static BtH4Framer h2c_framer = {};\n"
        "    static BtH4Framer c2h_framer = {};\n"
        "    h2c_framer.reset();\n"
        "    c2h_framer.reset();\n"
        "    bool prev_active = false;\n"
        "    uint64_t next_stat = now_ns() + 10000000000ULL;\n"
        "\n"
        "    for (;;) {\n"
        "        uint32_t req = __atomic_exchange_n(&g_bt.power_req, 0u, __ATOMIC_ACQ_REL);\n"
        "        if (req == 1U) {\n"
        "            h2c_framer.reset(); c2h_framer.reset();\n"
        "            int rc = bt_hw_power_on();\n"
        "            qbt_transport_power_result(true, rc < 0 ? -rc : rc, g_bt.fw_label, 3200000U);\n"
        "        } else if (req == 2U) {\n"
        "            h2c_framer.reset(); c2h_framer.reset();\n"
        "            bt_hw_power_off();\n"
        "            qbt_transport_power_result(false, 0, g_bt.fw_label, 3200000U);\n"
        "        }\n"
        "        const bool cur_active = (qbt_transport_active() != 0);\n"
        "        if (cur_active != prev_active) {\n"
        "            h2c_framer.reset(); c2h_framer.reset();\n"
        "            prev_active = cur_active;\n"
        "        }\n"
        "\n"
        "        bool busy = false;\n"
        "        if (g_bt.powered && g_bt.beif_ready) {\n"
        "            /* 1. Host (bluetoothd UART.SK) -> H4 Shim -> Controller (MT6897 BEIF H2C) */\n"
        "            if (qbt_transport_tx_pending() > 0) {\n"
        "                uint32_t n = qbt_transport_tx_take(tx_buf, sizeof(tx_buf));\n"
        "                if (n > 0) {\n"
        "                    h2c_framer.feed(tx_buf, n, [](uint8_t *pkt, uint32_t plen) {\n"
        "                        bt_shim_h2c_packet(pkt, plen);\n"
        "                        (void)beif_send(pkt, plen);\n"
        "                    });\n"
        "                    busy = true;\n"
        "                }\n"
        "            }\n"
        "\n"
        "            /* 2. Controller (MT6897 BEIF C2H) -> Event Diag Peek -> Host (bluetoothd UART.SK) */\n"
        "            uint32_t rn = beif_recv(rx_buf, sizeof(rx_buf));\n"
        "            if (rn > 0) {\n"
        "                c2h_framer.feed(rx_buf, rn, [](uint8_t *pkt, uint32_t plen) {\n"
        "                    bt_peek_c2h_packet(pkt, plen);\n"
        "                });\n"
        "                /* Deliver full raw chunk unchanged to UART.SK FIFO */\n"
        "                uint32_t off = 0;\n"
        "                for (int tries = 0; off < rn && tries < 50; ++tries) {\n"
        "                    uint32_t accepted = qbt_transport_receive(rx_buf + off, rn - off);\n"
        "                    off += accepted;\n"
        "                    if (off < rn) IOSleep(1);\n"
        "                }\n"
        "                busy = true;\n"
        "            }\n"
        "        }",
        "Tb375fcBluetooth wire H4 shim and C2H event peek in bt_worker",
    )
    fixed_bt = replace_exact(
        fixed_bt,
        "static uint32_t beif_recv(uint8_t *out, uint32_t max_len) {\n"
        "    if (!g_bt.beif_ready || !out || max_len == 0U) return 0U;\n"
        "    beif_ack_sw_irq();",
        "static uint32_t beif_recv(uint8_t *out, uint32_t max_len) {\n"
        "    if (!g_bt.beif_ready || !out || max_len == 0U) return 0U;\n"
        "    /* v20i: Always ensure ConnSys BGF driver-own before touching BEIF MMIO/ACK registers! */\n"
        "    if (!bgf_ensure_drv_own()) return 0U;\n"
        "    beif_ack_sw_irq();",
        "Tb375fcBluetooth v20i ensure bgf_ensure_drv_own in beif_recv",
    )
    fixed_bt = replace_exact(
        fixed_bt,
        "void tb375fc_bluetooth_probe(void);\n}",
        "void tb375fc_bluetooth_probe(void);\n"
        "extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));\n}",
        "Tb375fcBluetooth v20as declare weak gTb375fcDisplayOff",
    )
    fixed_bt = replace_exact(
        fixed_bt,
        "    bool prev_active = false;\n"
        "    uint64_t next_stat = now_ns() + 10000000000ULL;",
        "    bool prev_active = false;\n"
        "    uint64_t last_activity_ns = now_ns();\n"
        "    uint64_t next_stat = now_ns() + 10000000000ULL;",
        "Tb375fcBluetooth v20as track last_activity_ns in bt_worker",
    )
    fixed_bt = replace_exact(
        fixed_bt,
        "        uint64_t t = now_ns();\n"
        "        if (t >= next_stat) {\n"
        "            kprintf(\"[tb375fc-bt] stat: pwr=%u active=%u tx=%lluB(%u) rx=%lluB(%u) act=[%u,%u,%u,%u]\\n\",\n"
        "                    g_bt.powered ? 1U : 0U, qbt_transport_active() ? 1U : 0U,\n"
        "                    g_bt.tx_bytes, g_bt.tx_pkts, g_bt.rx_bytes, g_bt.rx_pkts,\n"
        "                    qbt_transport_activity[0], qbt_transport_activity[1],\n"
        "                    qbt_transport_activity[2], qbt_transport_activity[3]);\n"
        "            next_stat = t + 10000000000ULL;\n"
        "        }\n"
        "\n"
        "        if (busy) {\n"
        "            thread_yield_to_preemption();\n"
        "        } else {\n"
        "            bt_wait_ms(qbt_transport_active() ? 2U : 10U);\n"
        "        }",
        "        uint64_t t = now_ns();\n"
        "        if (busy || req != 0U) last_activity_ns = t;\n"
        "        const bool dispOff = (&gTb375fcDisplayOff != nullptr &&\n"
        "                              __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "        if (t >= next_stat) {\n"
        "            if (!dispOff) {\n"
        "                kprintf(\"[tb375fc-bt] stat: pwr=%u active=%u tx=%lluB(%u) rx=%lluB(%u) act=[%u,%u,%u,%u]\\n\",\n"
        "                        g_bt.powered ? 1U : 0U, qbt_transport_active() ? 1U : 0U,\n"
        "                        g_bt.tx_bytes, g_bt.tx_pkts, g_bt.rx_bytes, g_bt.rx_pkts,\n"
        "                        qbt_transport_activity[0], qbt_transport_activity[1],\n"
        "                        qbt_transport_activity[2], qbt_transport_activity[3]);\n"
        "            }\n"
        "            next_stat = t + (dispOff ? 60000000000ULL : 10000000000ULL);\n"
        "        }\n"
        "\n"
        "        if (busy) {\n"
        "            thread_yield_to_preemption();\n"
        "        } else {\n"
        "            uint32_t wait_ms;\n"
        "            if (qbt_transport_active() != 0 && t <= last_activity_ns + 500000000ULL) {\n"
        "                wait_ms = 2U;\n"
        "            } else {\n"
        "                wait_ms = dispOff ? 60U : 15U;\n"
        "            }\n"
        "            bt_wait_ms(wait_ms);\n"
        "        }",
        "Tb375fcBluetooth v20as adaptive idle backoff (2ms active <500ms, 15ms screen-ON idle, 60ms screen-OFF)",
    )
    bt_src = KDRV_DIR / "Tb375fcBluetooth.cpp"
    bt_src.write_text(fixed_bt)
    bt_o = KDRV_DIR / "Tb375fcBluetooth.o"
    bt_cmd, bt_cwd = bt_mod.build_compile_cmd(
        s4.OBJ_DIR / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json",
        bt_src,
        bt_o,
        [
            f"-I{bt_m8_dir / 'qca-ref/include'}",
            "-Wno-unused-parameter",
            "-Wno-unused-function",
            "-Wno-deprecated-declarations",
            "-Wno-sign-conversion",
        ],
    )
    subprocess.run(bt_cmd, cwd=bt_cwd, check=True)
    s4.KERNEL_TARGET.check_object(bt_o.read_bytes(), bt_o.name)
    bt_arc = KDRV_DIR / "libTb375fcBluetooth.nativemali.a"
    bt_arc.unlink(missing_ok=True)
    subprocess.run([
        str(LLVM_BIN / "llvm-ar"), "rcs", str(bt_arc),
        str(bt_m8_dir / "qbt_transport.o"),
        str(bt_o),
    ], check=True)
    oh_b = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(bt_arc)], text=True)
    assert "__mod_init_func" not in oh_b, "BT archive must have 0 __mod_init_func sections!"
    print(f"[1f/4] Compiled fixed {bt_arc.name} ({bt_arc.stat().st_size:,} B, H4 Page Scan shim 0x0100/0x0024 + Interlaced)", flush=True)

    # 1g. v20h Lock-Screen Standby Auto-Reboot Fix (XNU IOPMrootDomain.cpp, isolated inside gpu-native-mali/kdriver/):
    #     On battery (USB unplugged, ExternalConnected=false), powerd invokes IOPMrootDomain::privateSleepSystem()
    #     when the screen locks. Stock XNU has gSleepDisabledFlag=0 and gSwdPanic=1, so it tears down IOKit
    #     drivers, enters stubbed IOPlatformExpert::sleepKernel(), and triggers Sleep/Wake Watchdog PANIC -> reboot!
    #     Setting gSleepDisabledFlag=1 (immune to DT sleep-disabled=0 unless tb_allow_sys_sleep=1) and gSwdPanic=0
    #     keeps Display Lock + Backlight OFF + safe GPU 265MHz / DRAM 3094 / CPU WFI standby 100% functional on
    #     both USB and battery with ZERO sleep-transition watchdog panics or auto-reboots!
    orig_iopm = (WORKSPACE / "UniXNU/out/feeds/xnu-3199e8bc/iokit/Kernel/IOPMrootDomain.cpp").read_text()
    fixed_iopm = replace_exact(
        orig_iopm,
        "static uint32_t         gSleepDisabledFlag = 0;\n"
        "static uint32_t         gSwdPanic = 1;",
        "static uint32_t         gSleepDisabledFlag = 1;\n"
        "static uint32_t         gSwdPanic = 0;",
        "IOPMrootDomain v20h default gSleepDisabledFlag=1 and gSwdPanic=0",
    )
    fixed_iopm = replace_exact(
        fixed_iopm,
        "\t// read swd_panic boot-arg\n"
        "\tPE_parse_boot_argn(\"swd_panic\", &gSwdPanic, sizeof(gSwdPanic));",
        "\t// read swd_panic boot-arg (v20h defaults to 0 for safe battery display-off standby)\n"
        "\tPE_parse_boot_argn(\"swd_panic\", &gSwdPanic, sizeof(gSwdPanic));\n"
        "\tkprintf(\"[TB375FC-PM] IOPMrootDomain: gSleepDisabledFlag=%u gSwdPanic=%u (safe display-off standby)\\n\",\n"
        "\t        gSleepDisabledFlag, gSwdPanic);",
        "IOPMrootDomain v20h boot log for safe standby",
    )
    fixed_iopm = replace_exact(
        fixed_iopm,
        "\t\t\tif (PE_get_default(\"sleep-disabled\", &gSleepDisabledFlag, sizeof(gSleepDisabledFlag))) {\n"
        "\t\t\t\tDLOG(\"Setting gSleepDisabledFlag to %u from device tree\\n\", gSleepDisabledFlag);\n"
        "\t\t\t\tif (test_sleep_in_vm && gSleepDisabledFlag) {\n"
        "\t\t\t\t\tDLOG(\"Clearing gSleepDisabledFlag due to test_sleep_in_vm boot-arg\\n\");\n"
        "\t\t\t\t\tgSleepDisabledFlag = 0;\n"
        "\t\t\t\t}\n"
        "\t\t\t}",
        "\t\t\tuint32_t allowSysSleep = 0;\n"
        "\t\t\tPE_parse_boot_argn(\"tb_allow_sys_sleep\", &allowSysSleep, sizeof(allowSysSleep));\n"
        "\t\t\tif (allowSysSleep) {\n"
        "\t\t\t\tgSleepDisabledFlag = 0;\n"
        "\t\t\t} else {\n"
        "\t\t\t\tgSleepDisabledFlag = 1;\n"
        "\t\t\t}\n"
        "\t\t\tkprintf(\"[TB375FC-PM] IOPMrootDomain boot-complete: gSleepDisabledFlag=%u gSwdPanic=%u\\n\",\n"
        "\t\t\t        gSleepDisabledFlag, gSwdPanic);",
        "IOPMrootDomain v20h keep gSleepDisabledFlag=1 after boot-complete",
    )
    fixed_iopm = replace_exact(
        fixed_iopm,
        "\treturn super::changePowerStateWithOverrideTo(ordinal, tag);\n"
        "}\n"
        "\n"
        "IOReturn\n"
        "IOPMrootDomain::changePowerStateWithTagTo(\n"
        "\tIOPMPowerStateIndex ordinal, IOPMRequestTag reason )\n"
        "{\n"
        "\tuint32_t tag = nextRequestTag(reason);\n"
        "\tDLOG(\"%s(%s, %x)\\n\", __FUNCTION__, getPowerStateString((uint32_t) ordinal), tag);\n"
        "\n"
        "\tif ((ordinal != ON_STATE) && (ordinal != AOT_STATE) && (ordinal != SLEEP_STATE)) {\n"
        "\t\treturn kIOReturnUnsupported;\n"
        "\t}\n"
        "\n"
        "\treturn super::changePowerStateWithTagTo(ordinal, tag);\n"
        "}\n"
        "\n"
        "IOReturn\n"
        "IOPMrootDomain::changePowerStateWithTagToPriv(\n"
        "\tIOPMPowerStateIndex ordinal, IOPMRequestTag reason )\n"
        "{\n"
        "\tuint32_t tag = nextRequestTag(reason);\n"
        "\tDLOG(\"%s(%s, %x)\\n\", __FUNCTION__, getPowerStateString((uint32_t) ordinal), tag);\n"
        "\n"
        "\tif ((ordinal != ON_STATE) && (ordinal != AOT_STATE) && (ordinal != SLEEP_STATE)) {\n"
        "\t\treturn kIOReturnUnsupported;\n"
        "\t}\n"
        "\n"
        "\treturn super::changePowerStateWithTagToPriv(ordinal, tag);\n"
        "}",
        "\tif (gSleepDisabledFlag && ordinal == SLEEP_STATE) {\n"
        "\t\tstatic uint32_t sBlkOvr = 0;\n"
        "\t\tif (++sBlkOvr <= 16 || (sBlkOvr % 32) == 0)\n"
        "\t\t\tkprintf(\"[TB375FC-PM] blocked Override->SLEEP_STATE #%u reason=0x%x\\n\", sBlkOvr, (unsigned)reason);\n"
        "\t\treturn kIOReturnNotPermitted;\n"
        "\t}\n"
        "\treturn super::changePowerStateWithOverrideTo(ordinal, tag);\n"
        "}\n"
        "\n"
        "IOReturn\n"
        "IOPMrootDomain::changePowerStateWithTagTo(\n"
        "\tIOPMPowerStateIndex ordinal, IOPMRequestTag reason )\n"
        "{\n"
        "\tuint32_t tag = nextRequestTag(reason);\n"
        "\tDLOG(\"%s(%s, %x)\\n\", __FUNCTION__, getPowerStateString((uint32_t) ordinal), tag);\n"
        "\n"
        "\tif ((ordinal != ON_STATE) && (ordinal != AOT_STATE) && (ordinal != SLEEP_STATE)) {\n"
        "\t\treturn kIOReturnUnsupported;\n"
        "\t}\n"
        "\tif (gSleepDisabledFlag && ordinal == SLEEP_STATE) {\n"
        "\t\tstatic uint32_t sBlkTag = 0;\n"
        "\t\tif (++sBlkTag <= 16 || (sBlkTag % 32) == 0)\n"
        "\t\t\tkprintf(\"[TB375FC-PM] blocked Tag->SLEEP_STATE #%u reason=0x%x\\n\", sBlkTag, (unsigned)reason);\n"
        "\t\treturn kIOReturnNotPermitted;\n"
        "\t}\n"
        "\n"
        "\treturn super::changePowerStateWithTagTo(ordinal, tag);\n"
        "}\n"
        "\n"
        "IOReturn\n"
        "IOPMrootDomain::changePowerStateWithTagToPriv(\n"
        "\tIOPMPowerStateIndex ordinal, IOPMRequestTag reason )\n"
        "{\n"
        "\tuint32_t tag = nextRequestTag(reason);\n"
        "\tDLOG(\"%s(%s, %x)\\n\", __FUNCTION__, getPowerStateString((uint32_t) ordinal), tag);\n"
        "\n"
        "\tif ((ordinal != ON_STATE) && (ordinal != AOT_STATE) && (ordinal != SLEEP_STATE)) {\n"
        "\t\treturn kIOReturnUnsupported;\n"
        "\t}\n"
        "\tif (gSleepDisabledFlag && ordinal == SLEEP_STATE) {\n"
        "\t\tstatic uint32_t sBlkPriv = 0;\n"
        "\t\tif (++sBlkPriv <= 16 || (sBlkPriv % 32) == 0)\n"
        "\t\t\tkprintf(\"[TB375FC-PM] blocked Priv->SLEEP_STATE #%u reason=0x%x\\n\", sBlkPriv, (unsigned)reason);\n"
        "\t\treturn kIOReturnNotPermitted;\n"
        "\t}\n"
        "\n"
        "\treturn super::changePowerStateWithTagToPriv(ordinal, tag);\n"
        "}",
        "IOPMrootDomain v20i seal Override/Tag/Priv SLEEP_STATE bypasses when gSleepDisabledFlag=1",
    )
    fixed_iopm = replace_exact(
        fixed_iopm,
        "\t\tgetPlatform()->sleepKernel();",
        "\t\tif (gSleepDisabledFlag) {\n"
        "\t\t\tkprintf(\"[TB375FC-PM] GUARD: blocked getPlatform()->sleepKernel()!\\n\");\n"
        "\t\t} else {\n"
        "\t\t\tgetPlatform()->sleepKernel();\n"
        "\t\t}",
        "IOPMrootDomain v20i final belt-and-suspenders guard before sleepKernel()",
    )
    iopm_src = KDRV_DIR / "IOPMrootDomain.cpp"
    iopm_src.write_text(fixed_iopm)
    iopm_obj = KDRV_DIR / "IOPMrootDomain.cpo"
    iopm_rec = m2c.load_compile_record("iokit/DEVELOPMENT/IOPMrootDomain.cpo.json")
    m2c.compile_from_record(iopm_rec, iopm_src, iopm_obj, prepend_flags=["-I", str(k_mod.VA47_INC_DIR)])
    print(f"[1g/4] Compiled fixed {iopm_obj.name} ({iopm_obj.stat().st_size:,} B, all SLEEP_STATE paths sealed)", flush=True)

    # 1h. v20i Isolated Tb375fcBacklight.cpp (inside gpu-native-mali/kdriver/):
    #     - Clear gTb375fcDisplayOff=0 (writePwmDuty) BEFORE calling tb375fc_mali_note_ui_activity()
    #       so wake never fights SLEEP (0x entering SLEEP thrash!).
    #     - Extend gWakeGuardUntilNs 800ms -> 1500ms so delayed CoreBrightness brightness-nits=0 after
    #       long lock-screen wake never blanks the display back out.
    bl_m7_dir = M2D / "backlight-m7"
    bl_mod = load_module("m7_bl_builder", M2D / "build_m7_backlight.py")
    orig_bl = (bl_m7_dir / "Tb375fcBacklight.cpp").read_text()
    fixed_bl = replace_exact(
        orig_bl,
        "    __atomic_store_n(&gWakeGuardUntilNs, nowNs + 800000000ULL, __ATOMIC_RELEASE);\n"
        "    __atomic_store_n(&gZeroSetNs, 0ULL, __ATOMIC_RELEASE);\n"
        "    writePwmDuty(restore);\n"
        "    if (gBacklightSvc) gBacklightSvc->publishParametersPublic(restore);\n"
        "    tb375fc_mali_note_ui_activity();",
        "    __atomic_store_n(&gWakeGuardUntilNs, nowNs + 1500000000ULL, __ATOMIC_RELEASE);\n"
        "    __atomic_store_n(&gZeroSetNs, 0ULL, __ATOMIC_RELEASE);\n"
        "    writePwmDuty(restore);\n"
        "    if (gBacklightSvc) gBacklightSvc->publishParametersPublic(restore);\n"
        "    tb375fc_mali_note_ui_activity();",
        "Tb375fcBacklight v20i extend on_frame_presented wake guard to 1500ms",
    )
    fixed_bl = replace_exact(
        fixed_bl,
        "    if (on) {\n"
        "        tb375fc_mali_note_ui_activity();\n"
        "        uint32_t cur = __atomic_load_n(&gLastDuty, __ATOMIC_ACQUIRE);\n"
        "        if (cur == 0u) {\n"
        "            uint32_t restore = (gLastNonZeroDuty > 0u && gLastNonZeroDuty <= gPeriod) ? gLastNonZeroDuty : kDefaultDuty;\n"
        "            __atomic_store_n(&gWakeGuardUntilNs, nowNs + 800000000ULL, __ATOMIC_RELEASE);\n"
        "            __atomic_store_n(&gZeroSetNs, 0ULL, __ATOMIC_RELEASE);\n"
        "            writePwmDuty(restore);\n"
        "            if (gBacklightSvc) gBacklightSvc->publishParametersPublic(restore);\n"
        "            IOLog(\"Tb375fcBacklight: display_power(1) RESTORED duty 0->%u/%u (en=0x%x con1=0x%x r80=0x%x)\\n\",\n"
        "                  restore, gPeriod, pwmRd(0x00u), pwmRd(gCon1Off), pwmRd(0x80u));\n"
        "        } else {\n"
        "            IOLog(\"Tb375fcBacklight: display_power(1) already on duty=%u/%u\\n\", cur, gPeriod);\n"
        "        }\n"
        "    }",
        "    if (on) {\n"
        "        uint32_t cur = __atomic_load_n(&gLastDuty, __ATOMIC_ACQUIRE);\n"
        "        if (cur == 0u) {\n"
        "            uint32_t restore = (gLastNonZeroDuty > 0u && gLastNonZeroDuty <= gPeriod) ? gLastNonZeroDuty : kDefaultDuty;\n"
        "            __atomic_store_n(&gWakeGuardUntilNs, nowNs + 1500000000ULL, __ATOMIC_RELEASE);\n"
        "            __atomic_store_n(&gZeroSetNs, 0ULL, __ATOMIC_RELEASE);\n"
        "            writePwmDuty(restore);\n"
        "            if (gBacklightSvc) gBacklightSvc->publishParametersPublic(restore);\n"
        "            IOLog(\"Tb375fcBacklight: display_power(1) RESTORED duty 0->%u/%u (en=0x%x con1=0x%x r80=0x%x)\\n\",\n"
        "                  restore, gPeriod, pwmRd(0x00u), pwmRd(gCon1Off), pwmRd(0x80u));\n"
        "        } else {\n"
        "            __atomic_store_n(&gWakeGuardUntilNs, nowNs + 1500000000ULL, __ATOMIC_RELEASE);\n"
        "            IOLog(\"Tb375fcBacklight: display_power(1) already on duty=%u/%u\\n\", cur, gPeriod);\n"
        "        }\n"
        "        /* Clear gTb375fcDisplayOff BEFORE waking Mali so SLEEP->BURST is a single clean transition! */\n"
        "        tb375fc_mali_note_ui_activity();\n"
        "    }",
        "Tb375fcBacklight v20i writePwmDuty before note_ui_activity + 1500ms wake guard",
    )
    # v20as: Probe dual @0x36 LCD backlight ICs (i2c13 & i2c3) once at start(), add safe opt-in
    # bl-i2c-off (default 0 until live register dump confirms IC layout), and call weak
    # tb375fc_display_standby_notify(bool off) on duty==0 / duty>0 transitions!
    fixed_bl = replace_exact(
        fixed_bl,
        "extern \"C\" {\n"
        "volatile uint32_t gTb375fcDisplayOff = 0u;\n"
        "void tb375fc_mali_note_ui_activity(void);\n"
        "void tb375fc_mali_note_display_power(bool on) __attribute__((weak));\n"
        "}",
        "extern \"C\" {\n"
        "volatile uint32_t gTb375fcDisplayOff = 0u;\n"
        "void tb375fc_mali_note_ui_activity(void);\n"
        "void tb375fc_mali_note_display_power(bool on) __attribute__((weak));\n"
        "void tb375fc_display_standby_notify(bool off) __attribute__((weak));\n"
        "}\n"
        "static uint32_t gBlI2cOffEn = 0u;\n"
        "static uint32_t gBlI2cRegArg = 0xFFu;\n"
        "static uint32_t gBlI2cMaskArg = 0x00u;\n"
        "static IOLock *gBlI2cLock = nullptr;\n"
        "struct BlI2cBusState {\n"
        "    const char *tag;\n"
        "    IOMemoryMap *map;\n"
        "    volatile uint8_t *va;\n"
        "    bool probedOk;\n"
        "    uint8_t regs[32];\n"
        "    uint8_t ctrlReg;\n"
        "    uint8_t ctrlMask;\n"
        "    uint8_t savedVal;\n"
        "    bool isOff;\n"
        "};\n"
        "static BlI2cBusState gBlI2cBus[2] = {};",
        "Tb375fcBacklight v20as declare weak tb375fc_display_standby_notify + bl-i2c-off state",
    )
    fixed_bl = replace_exact(
        fixed_bl,
        "static void probeI2cBacklightBus(const char *tag, uint64_t phys) {\n"
        "    IODeviceMemory *mem = IODeviceMemory::withRange(phys, 0x1000ULL);\n"
        "    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;\n"
        "    OSSafeReleaseNULL(mem);\n"
        "    if (!map) {\n"
        "        IOLog(\"Tb375fcBacklight: %s map failed\\n\", tag);\n"
        "        return;\n"
        "    }\n"
        "    volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());\n"
        "    uint8_t regs[16] = {};\n"
        "    int ok = 0, firstRc = 0;\n"
        "    for (uint8_t r = 0; r < 16u; ++r) {\n"
        "        int rc = mtkI2cReadReg(va, kBlI2cSlave, r, &regs[r]);\n"
        "        if (rc == 0) {\n"
        "            ok++;\n"
        "        } else if (r == 0) {\n"
        "            firstRc = rc;\n"
        "            break;\n"
        "        }\n"
        "    }\n"
        "    if (ok > 0) {\n"
        "        IOLog(\"Tb375fcBacklight: %s@0x%02x ok=%d regs[0..15]=%02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x\\n\",\n"
        "              tag, kBlI2cSlave, ok,\n"
        "              regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7],\n"
        "              regs[8], regs[9], regs[10], regs[11], regs[12], regs[13], regs[14], regs[15]);\n"
        "    } else {\n"
        "        IOLog(\"Tb375fcBacklight: %s@0x%02x probe rc=%d (no ack/timeout)\\n\", tag, kBlI2cSlave, firstRc);\n"
        "    }\n"
        "    map->release();\n"
        "}",
        "static int mtkI2cWriteReg(volatile uint8_t *base, uint8_t slave7, uint8_t reg, uint8_t val) {\n"
        "    if (!base) return -3;\n"
        "    i2cWr16(base, 0x08u, 0u);\n"
        "    i2cWr16(base, 0x0Cu, 0x01FFu);\n"
        "    i2cWr16(base, 0x38u, 0x0001u);\n"
        "    i2cWr16(base, 0x10u, 0x0028u); // ACKERR_DET | CLK_EXT_EN\n"
        "    i2cWr16(base, 0x94u, (uint16_t)(slave7 << 1));\n"
        "    i2cWr16(base, 0x14u, 2u);\n"
        "    i2cWr16(base, 0x44u, 0u);\n"
        "    i2cWr16(base, 0x18u, 1u);\n"
        "    i2cWr8(base, 0x00u, reg);\n"
        "    i2cWr8(base, 0x00u, val);\n"
        "    i2cWr16(base, 0x24u, 0x0001u);\n"
        "    for (int i = 0; i < 400; ++i) {\n"
        "        uint16_t st = i2cRd16(base, 0x0Cu);\n"
        "        if (st & 0x000Fu) {\n"
        "            i2cWr16(base, 0x0Cu, 0x01FFu);\n"
        "            return (st & 0x000Eu) ? -1 : 0;\n"
        "        }\n"
        "        IODelay(10);\n"
        "    }\n"
        "    i2cWr16(base, 0x0Cu, 0x01FFu);\n"
        "    return -2;\n"
        "}\n"
        "static void probeI2cBacklightBus(const char *tag, uint64_t phys, int slotIdx = -1) {\n"
        "    IODeviceMemory *mem = IODeviceMemory::withRange(phys, 0x1000ULL);\n"
        "    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;\n"
        "    OSSafeReleaseNULL(mem);\n"
        "    if (!map) {\n"
        "        IOLog(\"Tb375fcBacklight: %s map failed\\n\", tag);\n"
        "        return;\n"
        "    }\n"
        "    volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());\n"
        "    uint8_t regs[32] = {};\n"
        "    int ok = 0, firstRc = 0;\n"
        "    for (uint8_t r = 0; r < 32u; ++r) {\n"
        "        int rc = mtkI2cReadReg(va, kBlI2cSlave, r, &regs[r]);\n"
        "        if (rc == 0) {\n"
        "            ok++;\n"
        "        } else if (r == 0) {\n"
        "            firstRc = rc;\n"
        "            break;\n"
        "        }\n"
        "    }\n"
        "    if (ok > 0) {\n"
        "        IOLog(\"Tb375fcBacklight: %s@0x%02x ok=%d regs[0..15]=%02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x\\n\",\n"
        "              tag, kBlI2cSlave, ok,\n"
        "              regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7],\n"
        "              regs[8], regs[9], regs[10], regs[11], regs[12], regs[13], regs[14], regs[15]);\n"
        "        IOLog(\"Tb375fcBacklight: %s@0x%02x regs[16..31]=%02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x\\n\",\n"
        "              tag, kBlI2cSlave,\n"
        "              regs[16], regs[17], regs[18], regs[19], regs[20], regs[21], regs[22], regs[23],\n"
        "              regs[24], regs[25], regs[26], regs[27], regs[28], regs[29], regs[30], regs[31]);\n"
        "        if (gBlI2cOffEn != 0u && slotIdx >= 0 && slotIdx < 2 && ok >= 4) {\n"
        "            BlI2cBusState &bs = gBlI2cBus[slotIdx];\n"
        "            bs.tag = tag;\n"
        "            bs.map = map;\n"
        "            bs.va  = va;\n"
        "            memcpy(bs.regs, regs, sizeof(regs));\n"
        "            if (gBlI2cRegArg < 32u && gBlI2cMaskArg != 0u) {\n"
        "                bs.ctrlReg  = (uint8_t)gBlI2cRegArg;\n"
        "                bs.ctrlMask = (uint8_t)gBlI2cMaskArg;\n"
        "            } else if ((regs[0] == 0x18u || regs[0] == 0x19u) && (regs[2] & 0x01u)) {\n"
        "                bs.ctrlReg = 0x02u; bs.ctrlMask = 0x01u; /* KTD3136/KTD3137 enable bit */\n"
        "            } else if ((regs[0x01u] & 0x01u) && regs[0x00u] == 0x00u) {\n"
        "                bs.ctrlReg = 0x01u; bs.ctrlMask = 0x01u;\n"
        "            } else {\n"
        "                bs.ctrlReg = 0xFFu; bs.ctrlMask = 0x00u;\n"
        "            }\n"
        "            if (bs.ctrlReg < 32u && bs.ctrlMask != 0u) {\n"
        "                bs.savedVal = regs[bs.ctrlReg];\n"
        "                bs.probedOk = true;\n"
        "                IOLog(\"Tb375fcBacklight: [bl-i2c-off] armed %s reg=0x%02x mask=0x%02x saved=0x%02x\\n\",\n"
        "                      tag, bs.ctrlReg, bs.ctrlMask, bs.savedVal);\n"
        "                return; /* keep map retained for opt-in bl-i2c-off=1 */\n"
        "            }\n"
        "        }\n"
        "    } else {\n"
        "        IOLog(\"Tb375fcBacklight: %s@0x%02x probe rc=%d (no ack/timeout)\\n\", tag, kBlI2cSlave, firstRc);\n"
        "    }\n"
        "    map->release();\n"
        "}\n"
        "static void blI2cSetPower(bool on) {\n"
        "    if (gBlI2cOffEn == 0u || !gBlI2cLock) return;\n"
        "    IOLockLock(gBlI2cLock);\n"
        "    for (int i = 0; i < 2; ++i) {\n"
        "        BlI2cBusState &bs = gBlI2cBus[i];\n"
        "        if (!bs.probedOk || !bs.va) continue;\n"
        "        if (!on && !bs.isOff) {\n"
        "            uint8_t offVal = (uint8_t)(bs.savedVal & ~bs.ctrlMask);\n"
        "            int rc = mtkI2cWriteReg(bs.va, kBlI2cSlave, bs.ctrlReg, offVal);\n"
        "            bs.isOff = true;\n"
        "            IOLog(\"Tb375fcBacklight: [bl-i2c-off] %s reg[0x%02x] 0x%02x->0x%02x rc=%d\\n\",\n"
        "                  bs.tag, bs.ctrlReg, bs.savedVal, offVal, rc);\n"
        "        } else if (on && bs.isOff) {\n"
        "            int rc = mtkI2cWriteReg(bs.va, kBlI2cSlave, bs.ctrlReg, bs.savedVal);\n"
        "            bs.isOff = false;\n"
        "            IOLog(\"Tb375fcBacklight: [bl-i2c-off] %s reg[0x%02x] restore 0x%02x rc=%d\\n\",\n"
        "                  bs.tag, bs.ctrlReg, bs.savedVal, rc);\n"
        "        }\n"
        "    }\n"
        "    IOLockUnlock(gBlI2cLock);\n"
        "}",
        "Tb375fcBacklight v20as probe @0x36 dual BL ICs + opt-in bl-i2c-off support",
    )
    fixed_bl = replace_exact(
        fixed_bl,
        "    if (wasOff != ((duty == 0u) ? 1u : 0u) && tb375fc_mali_note_display_power) {\n"
        "        tb375fc_mali_note_display_power(duty != 0u);\n"
        "    }",
        "    if (wasOff != ((duty == 0u) ? 1u : 0u)) {\n"
        "        const bool nowOff = (duty == 0u);\n"
        "        if (gBlI2cOffEn != 0u) blI2cSetPower(!nowOff);\n"
        "        if (tb375fc_mali_note_display_power) tb375fc_mali_note_display_power(!nowOff);\n"
        "        if (tb375fc_display_standby_notify) tb375fc_display_standby_notify(nowOff);\n"
        "    }",
        "Tb375fcBacklight v20as notify display standby and opt-in bl-i2c-off on duty 0<->nonzero",
    )
    fixed_bl = replace_exact(
        fixed_bl,
        "        publishCalibration();\n"
        "        publishParameters(initialDuty);\n"
        "        registerService();",
        "        if (!gBlI2cLock) gBlI2cLock = IOLockAlloc();\n"
        "        PE_parse_boot_argn(\"bl-i2c-off\", &gBlI2cOffEn, sizeof(gBlI2cOffEn));\n"
        "        PE_parse_boot_argn(\"bl-i2c-reg\", &gBlI2cRegArg, sizeof(gBlI2cRegArg));\n"
        "        PE_parse_boot_argn(\"bl-i2c-mask\", &gBlI2cMaskArg, sizeof(gBlI2cMaskArg));\n"
        "        probeI2cBacklightBus(\"i2c13-bl\", kI2c13BlPhys, 0);\n"
        "        probeI2cBacklightBus(\"i2c3-bl\",  kI2c3BlPhys,  1);\n"
        "        publishCalibration();\n"
        "        publishParameters(initialDuty);\n"
        "        registerService();",
        "Tb375fcBacklight v20as probe i2c13-bl and i2c3-bl @0x36 once at start()",
    )
    bl_src = KDRV_DIR / "Tb375fcBacklight.cpp"
    bl_src.write_text(fixed_bl)
    bl_obj = KDRV_DIR / "Tb375fcBacklight.o"
    bl_cmd = bl_mod.build_compile_cmd(s4, bl_src, bl_obj, [])
    res = subprocess.run(bl_cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for isolated Tb375fcBacklight.cpp:\n{res.stderr}\n{res.stdout}")
    bl_late, _ = s4.make_late_object(bl_obj, "Tb375fcBacklight.cpp")
    bl_arc = KDRV_DIR / "libTb375fcBacklight.nativemali.a"
    bl_arc.unlink(missing_ok=True)
    subprocess.run([
        str(LLVM_BIN / "llvm-ar"), "rcs", str(bl_arc),
        str(bl_late),
        str(bl_m7_dir / "Tb375fcBacklightProbe.o"),
    ], check=True)
    oh_bl = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(bl_arc)], text=True)
    assert "__mod_init_func" not in oh_bl, "Backlight archive must have 0 __mod_init_func sections!"
    print(f"[1h/4] Compiled fixed {bl_arc.name} ({bl_arc.stat().st_size:,} B, 1500ms wake guard + clean SLEEP->BURST)", flush=True)

    # 1i. v20i Isolated Tb375fcButtonsProbe.cpp (inside gpu-native-mali/kdriver/):
    #     - On physical OR synthetic PWRKEY press while gTb375fcDisplayOff!=0, immediately call
    #       tb375fc_backlight_display_power(true) + tb375fc_display_kick_vsync() so long lock-screen
    #       wakes the display & Mali cleanly on the very first press!
    #     - Also log MT6363 power-off/reset status regs 0x0020..0x002F at boot for reset forensics.
    touch_m4_dir = M2D / "touch-m4"
    orig_btn = (touch_m4_dir / "src/Tb375fcButtonsProbe.cpp").read_text()
    fixed_btn = replace_exact(
        orig_btn,
        "extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));",
        "extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));\n"
        "extern void tb375fc_backlight_display_power(bool on) __attribute__((weak));\n"
        "extern void tb375fc_display_kick_vsync(void) __attribute__((weak));",
        "Tb375fcButtonsProbe v20i weak decls for backlight wake + display kick",
    )
    fixed_btn = replace_exact(
        fixed_btn,
        "static uint32_t gRotationEnabled;",
        "static uint32_t gRotationEnabled = 1u; /* v20i: default ON (Vol+ + Vol- 650ms rotates; override rotation-hid=0) */\n"
        "static volatile uint32_t gDesiredOrient = 3u; /* 3=LandscapeLeft, 1=Portrait */\n"
        "static volatile uint32_t gOrientSeq = 0u;\n"
        "extern \"C\" uint32_t tb375fc_get_orient_state(void) {\n"
        "    uint32_t seq = __atomic_load_n(&gOrientSeq, __ATOMIC_ACQUIRE);\n"
        "    uint32_t ori = __atomic_load_n(&gDesiredOrient, __ATOMIC_ACQUIRE);\n"
        "    return ((seq & 0xFFFFFFu) << 8) | (ori & 0xFFu);\n"
        "}",
        "Tb375fcButtonsProbe v20j export live orientation state to backboardd BKOrientationManager",
    )
    fixed_btn = replace_exact(
        fixed_btn,
        "        if (rotation_ready) {\n"
        "            const bool chord = cand_mask == volume_mask;\n"
        "            const bool usb_toggle = __atomic_exchange_n(&gRotationToggle, 0u, __ATOMIC_RELAXED) != 0u;\n"
        "            bool chord_toggle = false;\n"
        "            if (chord && !suppress_volume) {\n"
        "                chord_toggle = ++chord_ticks == chord_hold_ticks;\n"
        "                suppress_volume = chord_toggle;\n"
        "            } else if (!chord) {\n"
        "                chord_ticks = 0u;\n"
        "                if ((cand_mask & volume_mask) == 0u || (cand_mask & BTN_MASK_POWER) != 0u) {\n"
        "                    suppress_volume = false;\n"
        "                }\n"
        "            }\n"
        "            if (chord || suppress_volume) button_mask &= ~volume_mask;\n"
        "            if (chord_toggle || usb_toggle) {\n"
        "                const bool next_landscape = !landscape;\n"
        "                IOReturn rc = tb375fc_rotation_hid_send(next_landscape);\n"
        "                if (rc == kIOReturnSuccess) landscape = next_landscape;\n"
        "                IOLog(\"Tb375fcRotation: requested orientation=%s source=%s HID rc=0x%x\\n\",\n"
        "                      next_landscape ? \"landscape-left\" : \"portrait\",\n"
        "                      chord_toggle ? \"volume\" : \"usb-cdc\", rc);\n"
        "            }\n"
        "        }",
        "        if (gRotationEnabled) {\n"
        "            const bool chord = cand_mask == volume_mask;\n"
        "            const bool usb_toggle = __atomic_exchange_n(&gRotationToggle, 0u, __ATOMIC_RELAXED) != 0u;\n"
        "            bool chord_toggle = false;\n"
        "            if (chord && !suppress_volume) {\n"
        "                chord_toggle = ++chord_ticks == chord_hold_ticks;\n"
        "                suppress_volume = chord_toggle;\n"
        "            } else if (!chord) {\n"
        "                chord_ticks = 0u;\n"
        "                if ((cand_mask & volume_mask) == 0u || (cand_mask & BTN_MASK_POWER) != 0u) {\n"
        "                    suppress_volume = false;\n"
        "                }\n"
        "            }\n"
        "            if (chord || suppress_volume) button_mask &= ~volume_mask;\n"
        "            if (chord_toggle || usb_toggle) {\n"
        "                const bool next_landscape = !landscape;\n"
        "                landscape = next_landscape;\n"
        "                const uint32_t next_ori = next_landscape ? 3u : 1u;\n"
        "                __atomic_store_n(&gDesiredOrient, next_ori, __ATOMIC_RELEASE);\n"
        "                const uint32_t seq = __atomic_add_fetch(&gOrientSeq, 1u, __ATOMIC_ACQ_REL);\n"
        "                IOReturn rc = rotation_ready ? tb375fc_rotation_hid_send(next_landscape) : kIOReturnNotReady;\n"
        "                IOLog(\"Tb375fcRotation: requested orientation=%s (orient=%u seq=%u) source=%s HID rc=0x%x\\n\",\n"
        "                      next_landscape ? \"landscape-left\" : \"portrait\",\n"
        "                      next_ori, seq, chord_toggle ? \"volume\" : \"usb-cdc\", rc);\n"
        "            }\n"
        "        }",
        "Tb375fcButtonsProbe v20j update live BKOrientationManager target on Vol+/Vol- chord or CDC ROTATE",
    )
    fixed_btn = replace_exact(
        fixed_btn,
        "        IOLog(\"Tb375fcButtons: MT6363[0c..1f]=%02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x\\n\",\n"
        "              pm[0], pm[1], pm[2], pm[3], pm[4], pm[5], pm[6], pm[7],\n"
        "              pm[8], pm[9], pm[10], pm[11], pm[12], pm[13], pm[14], pm[15],\n"
        "              pm[16], pm[17], pm[18], pm[19]);",
        "        IOLog(\"Tb375fcButtons: MT6363[0c..1f]=%02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x\\n\",\n"
        "              pm[0], pm[1], pm[2], pm[3], pm[4], pm[5], pm[6], pm[7],\n"
        "              pm[8], pm[9], pm[10], pm[11], pm[12], pm[13], pm[14], pm[15],\n"
        "              pm[16], pm[17], pm[18], pm[19]);\n"
        "        uint8_t pm2[16] = {};\n"
        "        for (uint16_t r = 0; r < 16u; ++r) {\n"
        "            (void)pmifRead8(MT6363_SID, (uint16_t)(0x0020u + r), &pm2[r]);\n"
        "        }\n"
        "        IOLog(\"Tb375fcButtons: MT6363[20..2f]=%02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x | %02x %02x %02x %02x\\n\",\n"
        "              pm2[0], pm2[1], pm2[2], pm2[3], pm2[4], pm2[5], pm2[6], pm2[7],\n"
        "              pm2[8], pm2[9], pm2[10], pm2[11], pm2[12], pm2[13], pm2[14], pm2[15]);",
        "Tb375fcButtonsProbe v20i log MT6363 reset-cause regs 0x20..0x2f",
    )
    fixed_btn = replace_exact(
        fixed_btn,
        "        if (__atomic_exchange_n(&gButtonsPwrKeyReq, 0u, __ATOMIC_ACQ_REL) != 0u) {\n"
        "            IOLog(\"Tb375fcButtons[synth]: PWRKEY 80ms pulse (disp_off=%u)\\n\", (unsigned)btn_disp_off);\n"
        "            (void)tb375fc_buttons_hid_send_mask(BTN_MASK_POWER);\n"
        "            IOSleep(80);\n"
        "            (void)tb375fc_buttons_hid_send_mask(prev_mask);\n"
        "        }",
        "        if (__atomic_exchange_n(&gButtonsPwrKeyReq, 0u, __ATOMIC_ACQ_REL) != 0u) {\n"
        "            IOLog(\"Tb375fcButtons[synth]: PWRKEY 80ms pulse (disp_off=%u)\\n\", (unsigned)btn_disp_off);\n"
        "            if (btn_disp_off) {\n"
        "                if (&tb375fc_backlight_display_power) tb375fc_backlight_display_power(true);\n"
        "                if (&tb375fc_display_kick_vsync) tb375fc_display_kick_vsync();\n"
        "            }\n"
        "            (void)tb375fc_buttons_hid_send_mask(BTN_MASK_POWER);\n"
        "            IOSleep(80);\n"
        "            (void)tb375fc_buttons_hid_send_mask(prev_mask);\n"
        "        }",
        "Tb375fcButtonsProbe v20i instant direct wake on synthetic PWRKEY while disp_off=1",
    )
    fixed_btn = replace_exact(
        fixed_btn,
        "        if (button_mask != prev_mask) {\n"
        "            uint8_t old_mask = prev_mask;\n"
        "            prev_mask = button_mask;\n"
        "            IOReturn rc = tb375fc_buttons_hid_send_mask(prev_mask);",
        "        if (button_mask != prev_mask) {\n"
        "            uint8_t old_mask = prev_mask;\n"
        "            prev_mask = button_mask;\n"
        "            if (btn_disp_off && ((prev_mask & BTN_MASK_POWER) != 0u) && ((old_mask & BTN_MASK_POWER) == 0u)) {\n"
        "                IOLog(\"Tb375fcButtons: physical PWRKEY wake while disp_off=1 -> direct backlight+vsync wake\\n\");\n"
        "                if (&tb375fc_backlight_display_power) tb375fc_backlight_display_power(true);\n"
        "                if (&tb375fc_display_kick_vsync) tb375fc_display_kick_vsync();\n"
        "            }\n"
        "            IOReturn rc = tb375fc_buttons_hid_send_mask(prev_mask);",
        "Tb375fcButtonsProbe v20i instant direct wake on physical PWRKEY while disp_off=1",
    )
    fixed_btn = replace_exact(
        fixed_btn,
        "        IOSleep((btn_disp_off && prev_mask == 0u && cand_mask == 0u) ? 30u : gButtonsPollMs);",
        "        IOSleep((btn_disp_off && prev_mask == 0u && cand_mask == 0u) ? 60u : gButtonsPollMs);",
        "Tb375fcButtonsProbe v20as relax screen-off idle poll 30ms -> 60ms",
    )
    btn_src = KDRV_DIR / "Tb375fcButtonsProbe.cpp"
    btn_src.write_text(fixed_btn)
    btn_obj = KDRV_DIR / "Tb375fcButtonsProbe.o"
    cpp_rec = s4.load_compile_record("iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    s4.compile_obj(cpp_rec, btn_src, btn_obj, [f"-I{touch_m4_dir / 'src'}"])
    # v20m: Isolated Tb375fcTouchProbe.cpp auto-recovery on consecutive NT36532 csum errors (frc == -74):
    # if 5 consecutive SPI reads fail with EBADMSG (-74), automatically re-download kNvtFwTm so
    # an occasional cold-boot NT36532 SRAM glitch self-heals within ~10s without needing a reboot!
    orig_tp = (touch_m4_dir / "src/Tb375fcTouchProbe.cpp").read_text()
    fixed_tp = replace_exact(
        orig_tp,
        "    uint32_t csum_err_counter = 0;\n",
        "    uint32_t csum_err_counter = 0;\n"
        "    uint32_t csum_consec_fails = 0;\n",
        "Tb375fcTouchProbe v20m add csum_consec_fails counter",
    )
    fixed_tp = replace_exact(
        fixed_tp,
        "            if (frc == -74) {\n"
        "                ++csum_err_counter;\n"
        "                IODelay(200);\n"
        "                frc = nvt_read_frame(&bus, rot, &frame);\n"
        "                if (frc == -74) ++csum_err_counter;\n"
        "            }\n"
        "            if (frc == 0) {",
        "            if (frc == -74) {\n"
        "                ++csum_err_counter;\n"
        "                IODelay(200);\n"
        "                frc = nvt_read_frame(&bus, rot, &frame);\n"
        "                if (frc == -74) ++csum_err_counter;\n"
        "            }\n"
        "            if (frc == -74) {\n"
        "                if (++csum_consec_fails >= 5u) {\n"
        "                    IOLog(\"Tb375fcTouch: %u consecutive csum errors (-74) — auto-reloading NT36532 FW!\\n\",\n"
        "                          csum_consec_fails);\n"
        "                    csum_consec_fails = 0u;\n"
        "                    if (hid_ok && active_mask != 0u) (void)tb375fc_touch_hid_release_all();\n"
        "                    if (stylus_ok && stylus_in_range) (void)tb375fc_stylus_hid_release();\n"
        "                    active_mask = 0u; stylus_in_range = false; stylus_tip_down = false;\n"
        "                    int rdl = nvt_download_firmware(&bus, &cid, kNvtFwTm, kNvtFwTmLen, &fw_info);\n"
        "                    IOLog(\"Tb375fcTouch: csum auto-reload rc=%d fw_ver=0x%02x PID=0x%04x\\n\",\n"
        "                          rdl, (unsigned)fw_info.fw_ver, (unsigned)fw_info.pid);\n"
        "                    if (rdl == 0) configureNvtLandscapeEdgeMode(&bus, \"csum\");\n"
        "                    if (eint_ok) mmio_write32(nullptr, gEintN.va, MTK_EINT_ACK, MT6897_EINT9_BIT);\n"
        "                }\n"
        "            } else if (frc == 0) {\n"
        "                csum_consec_fails = 0u;\n"
        "            }\n"
        "            if (frc == 0) {",
        "Tb375fcTouchProbe v20m auto-reload NT36532 FW on 5 consecutive frc==-74 csum errors",
    )
    fixed_tp = replace_exact(
        fixed_tp,
        "#include \"nvt_fw_tm_embedded.h\"\n",
        "#include \"nvt_fw_tm_embedded.h\"\n"
        "extern \"C\" {\n"
        "kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);\n"
        "int sysctl_thread_bind_cpuid(int cpuid);\n"
        "int cpu_number(void);\n"
        "}\n",
        "Tb375fcTouchProbe v20al extern C decls outside anon namespace",
    )
    fixed_tp = replace_exact(
        fixed_tp,
        "static void touchWorkerBody(void) {\n"
        "    IOLog(\"Tb375fcTouch: worker started stage=%u rot=%u manual_cs=%u clk26m=%u\\n\",",
        "static int gTouchSleepEvt = 0;\n"
        "static inline void touchSleepCriticalUs(uint32_t us) {\n"
        "    assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&gTouchSleepEvt),\n"
        "                                    THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL,\n"
        "                                    us, 0u, kMicrosecondScale);\n"
        "    thread_block(THREAD_CONTINUE_NULL);\n"
        "}\n"
        "static void touchWorkerBody(void) {\n"
        "    {\n"
        "        int32_t imp = 60;\n"
        "        (void)thread_policy_set(current_thread(), 3u, &imp, 1u);\n"
        "        int c0 = cpu_number();\n"
        "        int brc = sysctl_thread_bind_cpuid(2);\n"
        "        IOLog(\"Tb375fcTouch: [ecore] worker cpu %d->2(now=%d) rc=%d\\n\", c0, cpu_number(), brc);\n"
        "    }\n"
        "    IOLog(\"Tb375fcTouch: worker started stage=%u rot=%u manual_cs=%u clk26m=%u\\n\",",
        "Tb375fcTouchProbe v20as E-core cpu=2 bind + imp=60 + zero-leeway sleep helper",
    )
    fixed_tp = replace_exact(
        fixed_tp,
        "        const uint64_t esd_interval_ms = disp_off ? 15000u : 2000u;\n"
        "        bool idle_esd_poll = !active && (loop_ms >= last_spi_ms) && ((loop_ms - last_spi_ms) >= esd_interval_ms);",
        "        const uint64_t esd_interval_ms = 2000u;\n"
        "        bool idle_esd_poll = !disp_off && !active && (loop_ms >= last_spi_ms) && ((loop_ms - last_spi_ms) >= esd_interval_ms);",
        "Tb375fcTouchProbe v20as skip 15s SPI ESD read while screen is off",
    )
    fixed_tp = replace_exact(
        fixed_tp,
        "        uint32_t sleep_ms = (active_mask != 0u || stylus_in_range || irq) ? 1u : (disp_off ? 50u : 6u);\n"
        "        IOSleep(sleep_ms);",
        "        if (active_mask != 0u || stylus_in_range || irq) {\n"
        "            touchSleepCriticalUs(1000u); /* v20al: exact 1.0ms non-coalesced active touch */\n"
        "        } else if (disp_off) {\n"
        "            IOSleep(150u); /* v20as: relax screen-off poll 50ms -> 150ms */\n"
        "        } else {\n"
        "            touchSleepCriticalUs(2500u); /* v20al: 2.5ms non-coalesced idle (vs 7-10ms coalesced IOSleep(6)) */\n"
        "        }",
        "Tb375fcTouchProbe v20as E-core touch polling + 150ms screen-off standby",
    )
    tp_src = KDRV_DIR / "Tb375fcTouchProbe.cpp"
    tp_src.write_text(fixed_tp)
    tp_obj = KDRV_DIR / "Tb375fcTouchProbe.o"
    s4.compile_obj(cpp_rec, tp_src, tp_obj, [f"-I{touch_m4_dir / 'src'}"])
    touch_objs_dir = touch_m4_dir / "objs"
    touch_arc = KDRV_DIR / "libTb375fcTouch.nativemali.a"
    touch_arc.unlink(missing_ok=True)
    subprocess.run([
        str(LLVM_BIN / "llvm-ar"), "rcs", str(touch_arc),
        str(touch_objs_dir / "Mt6897Spi.o"),
        str(touch_objs_dir / "Nvt36532Protocol.o"),
        str(touch_objs_dir / "Tb375fcTouchHid.pac.late.o"),
        str(touch_objs_dir / "Tb375fcStylusHid.pac.late.o"),
        str(tp_obj),
        str(touch_objs_dir / "Tb375fcButtonsHid.pac.late.o"),
        str(btn_obj),
        str(touch_objs_dir / "touch-24A446-bindings.o"),
        str(touch_objs_dir / "touch-24A446-abs.o"),
    ], check=True)
    oh_t = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(touch_arc)], text=True)
    assert "__mod_init_func" not in oh_t, "Touch/Buttons archive must have 0 __mod_init_func sections!"
    print(f"[1i/4] Compiled fixed {touch_arc.name} ({touch_arc.stat().st_size:,} B, PWRKEY wake + NT36532 csum auto-reload)", flush=True)

    # 1j. v20ah (Phase 3D): Isolated ipc_kobject.c allowing self-task mach_vm_protect
    #     (msgh_id=4806 / idx=310) strictly for com.apple.WebKit.GPU so Safari MSE arms
    #     [mali-vt-hw] hardware VDEC instead of failing with Sandbox deny syscall-mig 310!
    orig_ipck = (M2D / "xnu-src/osfmk/kern/ipc_kobject.c").read_text()
    fixed_ipck = replace_exact(
        orig_ipck,
        "\t\tbool m5_gpu_mig_allow =\n"
        "\t\t    (request_msgh_id >= 2800 && request_msgh_id <= 2890) ||\n"
        "\t\t    request_msgh_id == 3612 ||\n"
        "\t\t    request_msgh_id == 4808 || request_msgh_id == 3809 ||\n"
        "\t\t    request_msgh_id == 4815 || request_msgh_id == 4816 ||\n"
        "\t\t    idx == 115 || idx == 254 || idx == 312 || idx == 319;",
        "\t\tbool m5_gpu_mig_allow =\n"
        "\t\t    (request_msgh_id >= 2800 && request_msgh_id <= 2890) ||\n"
        "\t\t    request_msgh_id == 3612 ||\n"
        "\t\t    request_msgh_id == 4808 || request_msgh_id == 3809 ||\n"
        "\t\t    request_msgh_id == 4815 || request_msgh_id == 4816 ||\n"
        "\t\t    idx == 115 || idx == 254 || idx == 312 || idx == 319 ||\n"
        "\t\t    ((request_msgh_id == 4806 || idx == 310) && curproc != NULL &&\n"
        "\t\t     strnstr(proc_name_address(curproc), \"WebKit\", 16) != NULL);",
        "ipc_kobject.c v20ah allow mach_vm_protect (4806/idx=310) for WebKit.GPU HW VDEC",
    )
    ipck_src = KDRV_DIR / "ipc_kobject.c"
    ipck_src.write_text(fixed_ipck)
    ipck_obj = KDRV_DIR / "ipc_kobject.o"
    ipck_cmd = json.loads((M2D / "xnu-objs/ipc_kobject.command.json").read_text())
    orig_ipck_c = str(M2D / "xnu-src/osfmk/kern/ipc_kobject.c")
    orig_ipck_o = str(M2D / "xnu-objs/ipc_kobject.o")
    ipck_cmd = [
        str(ipck_src) if tok == orig_ipck_c
        else str(ipck_obj) if tok == orig_ipck_o
        else tok
        for tok in ipck_cmd
    ]
    res = subprocess.run(ipck_cmd, cwd=s4.OBJ_DIR / "osfmk/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for isolated ipc_kobject.c:\n{res.stderr}\n{res.stdout}")
    print(f"[1j/4] Compiled fixed {ipck_obj.name} ({ipck_obj.stat().st_size:,} B, WebKit.GPU MIG 310/4806 allow)", flush=True)

    # 1k. v20ah (Phase 4C): Isolated faster libTb375fcIpadosStorage.nativemali.a
    #     - Keeps static bounce[16] (0 extra __DATA bytes so prelink layout fits cleanly!), and upgrades
    #       dynamically at native_ufs_store_open() to a 256 KiB (64-block) physically contiguous DMA buffer
    #       via IOBufferMemoryDescriptor::inTaskWithPhysicalMask (with seamless 64 KiB fallback!).
    #     - Replaces byte-by-byte zero/copy loops with __builtin_memset / __builtin_memcpy.
    #     - Replaces unbounded 100% CPU MMIO spin in post-init submit_utrd() with 120us fast spin
    #       followed by 40us kernel sleep (delay_for_interval) so large UFS I/O stops heating CPU
    #       or starving SpringBoard/app launch!
    #     - Keeps hard-locked iPadOS 27 safe write zone [16,350,000 .. 33,128,000) 100% untouched.
    ufs_iso_dir = KDRV_DIR / "ufs-iso"
    ufs_iso_dir.mkdir(exist_ok=True)
    stor_dir = M2D / "storage-build"
    drv_dir = M2D / "drivers"
    orig_ut_h = (drv_dir / "Tb375fcUfsTransport.h").read_text()
    fixed_ut_h = replace_exact(
        orig_ut_h,
        "int tb375fc_ufs_sync_cache(void);",
        "int tb375fc_ufs_sync_cache(void);\n"
        "uint32_t tb375fc_ufs_upgrade_bounce(void *va, uint64_t pa, uint32_t max_blocks);",
        "Tb375fcUfsTransport.h declare tb375fc_ufs_upgrade_bounce",
    )
    (ufs_iso_dir / "Tb375fcUfsTransport.h").write_text(fixed_ut_h)
    orig_ut_c = (drv_dir / "Tb375fcUfsTransport.c").read_text()
    fixed_ut_c = replace_exact(
        orig_ut_c,
        "extern uintptr_t ml_io_map(uintptr_t pa, uintptr_t size);\n"
        "extern uint64_t kvtophys(uintptr_t va);",
        "extern uintptr_t ml_io_map(uintptr_t pa, uintptr_t size);\n"
        "extern uint64_t kvtophys(uintptr_t va);\n"
        "extern void delay_for_interval(uint32_t interval, uint32_t scale_factor);\n"
        "extern volatile uint32_t armcpu_boot_done;",
        "Tb375fcUfsTransport.c declare delay_for_interval + armcpu_boot_done",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "static uint8_t bounce[BLOCK * TB375FC_UFS_MAX_BLOCKS] ALIGN_DMA;\n"
        "static uint32_t bounce_xfer_bytes = BLOCK;",
        "static uint8_t bounce[BLOCK * TB375FC_UFS_MAX_BLOCKS] ALIGN_DMA;\n"
        "static uint8_t *active_bounce = bounce;\n"
        "static uint64_t active_bounce_pa = 0;\n"
        "static uint32_t active_max_blocks = TB375FC_UFS_MAX_BLOCKS;\n"
        "static uint32_t bounce_xfer_bytes = BLOCK;",
        "Tb375fcUfsTransport.c add active_bounce dynamic upgrade pointers",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    if (lun != write_win_lun || !count || count > TB375FC_UFS_MAX_BLOCKS) return 0;",
        "    if (lun != write_win_lun || !count || count > active_max_blocks) return 0;",
        "Tb375fcUfsTransport.c write_range_allowed uses active_max_blocks",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "static void zero(void *p, size_t n)\n"
        "{\n"
        "    uint8_t *b = (uint8_t *)p;\n"
        "    while (n--) *b++ = 0;\n"
        "}",
        "static void zero(void *p, size_t n)\n"
        "{\n"
        "    __builtin_memset(p, 0, n);\n"
        "}",
        "Tb375fcUfsTransport.c fast memset zero()",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "static int wait_bits(unsigned r, uint32_t mask, uint32_t want, uint64_t deadline)\n"
        "{\n"
        "    do {\n"
        "        if ((rd(r) & mask) == want) return 1;\n"
        "    } while (ticks() < deadline);\n"
        "    return 0;\n"
        "}",
        "static int wait_bits(unsigned r, uint32_t mask, uint32_t want, uint64_t deadline)\n"
        "{\n"
        "    do {\n"
        "        if ((rd(r) & mask) == want) return 1;\n"
        "        __asm__ volatile(\"yield\" ::: \"memory\");\n"
        "    } while (ticks() < deadline);\n"
        "    return 0;\n"
        "}\n\n"
        "static int wait_dbr_done(uint64_t deadline)\n"
        "{\n"
        "    uint64_t fast_until = ticks() + (frequency * 120ULL) / 1000000ULL;\n"
        "    if (fast_until > deadline) fast_until = deadline;\n"
        "    do {\n"
        "        if ((rd(DBR) & 1u) == 0u) return 1;\n"
        "        __asm__ volatile(\"yield\" ::: \"memory\");\n"
        "    } while (ticks() < fast_until);\n"
        "    while (ticks() < deadline) {\n"
        "        if ((rd(DBR) & 1u) == 0u) return 1;\n"
        "        if (__atomic_load_n(&enabled, __ATOMIC_RELAXED) && __atomic_load_n(&armcpu_boot_done, __ATOMIC_ACQUIRE)) {\n"
        "            delay_for_interval(40u, 1000u);\n"
        "        } else {\n"
        "            __asm__ volatile(\"yield\" ::: \"memory\");\n"
        "        }\n"
        "    }\n"
        "    return (rd(DBR) & 1u) == 0u;\n"
        "}",
        "Tb375fcUfsTransport.c v20ak 120us fast spin + armcpu_boot_done-gated 40us sleep wait_dbr_done",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    if (prdt_entries) cache_dma(bounce, bounce_xfer_bytes);\n\n"
        "    wr(DBR, 1u);\n"
        "    uint64_t deadline = ticks() + timeout_ticks;\n"
        "    if (!wait_bits(DBR, 1u, 0u, deadline)) {",
        "    if (prdt_entries) cache_dma(active_bounce, bounce_xfer_bytes);\n\n"
        "    wr(DBR, 1u);\n"
        "    uint64_t deadline = ticks() + timeout_ticks;\n"
        "    if (!wait_dbr_done(deadline)) {",
        "Tb375fcUfsTransport.c use active_bounce + wait_dbr_done in submit_utrd pre",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    if (prdt_entries) cache_dma(bounce, bounce_xfer_bytes);",
        "    if (prdt_entries) cache_dma(active_bounce, bounce_xfer_bytes);",
        "Tb375fcUfsTransport.c use active_bounce in submit_utrd post",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    if (!dma_extent(list, sizeof(list), &list_pa) ||\n"
        "        !dma_extent(command, sizeof(command), &command_pa) ||\n"
        "        !dma_extent(bounce, sizeof(bounce), &bounce_pa)) {",
        "    if (!dma_extent(list, sizeof(list), &list_pa) ||\n"
        "        !dma_extent(command, sizeof(command), &command_pa) ||\n"
        "        !dma_extent(bounce, sizeof(bounce), &bounce_pa)) {",
        "Tb375fcUfsTransport.c keep static bounce_pa check",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    __atomic_store_n(&error_code, 0u, __ATOMIC_RELAXED);\n"
        "    __atomic_store_n(&enabled, 1u, __ATOMIC_RELEASE);",
        "    active_bounce = bounce;\n"
        "    active_bounce_pa = bounce_pa;\n"
        "    active_max_blocks = TB375FC_UFS_MAX_BLOCKS;\n"
        "    __atomic_store_n(&error_code, 0u, __ATOMIC_RELAXED);\n"
        "    __atomic_store_n(&enabled, 1u, __ATOMIC_RELEASE);",
        "Tb375fcUfsTransport.c init active_bounce defaults",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    if (!count || count > TB375FC_UFS_MAX_BLOCKS) return fail(TB375FC_UFS_POLICY);",
        "    if (!count || count > active_max_blocks) return fail(TB375FC_UFS_POLICY);",
        "Tb375fcUfsTransport.c transfer_read_blocks uses active_max_blocks",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "        prdt[0] = (uint32_t)bounce_pa;\n"
        "        prdt[1] = (uint32_t)(bounce_pa >> 32);",
        "        prdt[0] = (uint32_t)active_bounce_pa;\n"
        "        prdt[1] = (uint32_t)(active_bounce_pa >> 32);",
        "Tb375fcUfsTransport.c PRDT uses active_bounce_pa (read + write)",
        expected=2,
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    if (!out || !count || count > TB375FC_UFS_MAX_BLOCKS) return -(int)TB375FC_UFS_POLICY;",
        "    if (!out || !count || count > active_max_blocks) return -(int)TB375FC_UFS_POLICY;",
        "Tb375fcUfsTransport.c read_lun_blocks uses active_max_blocks",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    if (!result) {\n"
        "        uint8_t *p = (uint8_t *)out;\n"
        "        uint32_t nbytes = count * BLOCK;\n"
        "        for (uint32_t i = 0; i < nbytes; i++) p[i] = bounce[i];\n"
        "    }",
        "    if (!result) {\n"
        "        __builtin_memcpy(out, active_bounce, (size_t)count * BLOCK);\n"
        "    }",
        "Tb375fcUfsTransport.c fast memcpy on read",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    const uint8_t *p = (const uint8_t *)in;\n"
        "    uint32_t nbytes = count * BLOCK;\n"
        "    for (uint32_t i = 0; i < nbytes; i++) bounce[i] = p[i];",
        "    __builtin_memcpy(active_bounce, in, (size_t)count * BLOCK);",
        "Tb375fcUfsTransport.c fast memcpy on write",
    )
    fixed_ut_c = replace_exact(
        fixed_ut_c,
        "    int result = transfer_sync_cache(LUN, ticks() + frequency * 2ULL);\n"
        "    unlock(&io_lock);\n"
        "    return result;\n"
        "}",
        "    int result = transfer_sync_cache(LUN, ticks() + frequency * 2ULL);\n"
        "    unlock(&io_lock);\n"
        "    return result;\n"
        "}\n\n"
        "uint32_t tb375fc_ufs_upgrade_bounce(void *va, uint64_t pa, uint32_t max_blocks)\n"
        "{\n"
        "    if (!__atomic_load_n(&enabled, __ATOMIC_ACQUIRE)) return active_max_blocks;\n"
        "    if (!va || !pa || (pa & (BLOCK - 1u)) != 0u || max_blocks < TB375FC_UFS_MAX_BLOCKS || max_blocks > 64u) {\n"
        "        return active_max_blocks;\n"
        "    }\n"
        "    if (!(rd(CAP) & (1u << 24)) && ((pa + (uint64_t)max_blocks * BLOCK - 1ULL) >> 32)) {\n"
        "        return active_max_blocks;\n"
        "    }\n"
        "    uint64_t limit = ticks() + frequency;\n"
        "    while (!try_lock(&io_lock)) if (ticks() > limit) return active_max_blocks;\n"
        "    active_bounce = (uint8_t *)va;\n"
        "    active_bounce_pa = pa;\n"
        "    active_max_blocks = max_blocks;\n"
        "    unlock(&io_lock);\n"
        "    return active_max_blocks;\n"
        "}",
        "Tb375fcUfsTransport.c implement tb375fc_ufs_upgrade_bounce",
    )
    ut_src = ufs_iso_dir / "Tb375fcUfsTransport.c"
    ut_src.write_text(fixed_ut_c)
    ut_obj = ufs_iso_dir / "Tb375fcUfsTransport.o"
    ut_cmd = json.loads((stor_dir / "Tb375fcUfsTransport.command.json").read_text())
    ut_cmd = [
        str(ut_src) if tok == str(drv_dir / "Tb375fcUfsTransport.c")
        else str(ut_obj) if tok == str(stor_dir / "Tb375fcUfsTransport.o")
        else tok
        for tok in ut_cmd
    ]
    ut_cmd.insert(1, f"-I{ufs_iso_dir}")
    res = subprocess.run(ut_cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for isolated Tb375fcUfsTransport.c:\n{res.stderr}\n{res.stdout}")
    s4.KERNEL_TARGET.check_object(ut_obj.read_bytes(), ut_obj.name)
    ut_dis = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-d", str(ut_obj)], text=True)
    assert "_tb375fc_ufs_set_write_window" in ut_dis and "_tb375fc_ufs_write_blocks" in ut_dis

    orig_ps = (drv_dir / "Tb375fcPersistStore.cpp").read_text()
    fixed_ps = replace_exact(
        orig_ps,
        "#include <IOKit/IOLib.h>",
        "#include <IOKit/IOLib.h>\n#include <IOKit/IOBufferMemoryDescriptor.h>",
        "Tb375fcPersistStore.cpp include IOBufferMemoryDescriptor.h",
    )
    fixed_ps = replace_exact(
        fixed_ps,
        "static bool     g_opened = false;",
        "static bool     g_opened = false;\n"
        "static uint32_t g_max_chunk = TB375FC_UFS_MAX_BLOCKS;\n"
        "static IOBufferMemoryDescriptor *g_dyn_bounce = nullptr;",
        "Tb375fcPersistStore.cpp add g_max_chunk + g_dyn_bounce",
    )
    fixed_ps = replace_exact(
        fixed_ps,
        "    g_mode = mode;\n"
        "    g_first_lba = chosen_first;\n"
        "    g_win_blocks = (uint32_t)window_blocks;\n"
        "    g_opened = true;\n"
        "    if (first_lba_out) *first_lba_out = chosen_first;\n"
        "    IOLog(\"Tb375fcPersistStore(iPadOS27): OPEN mode=%u (%s) lba=[%u..%u] blocks=%u gpt=0 hdr='%s' sample_nz=(%u,%u,%u,%u,%u)\\n\",",
        "    if (!g_dyn_bounce) {\n"
        "        IOBufferMemoryDescriptor *bdesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(\n"
        "            kernel_task,\n"
        "            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),\n"
        "            64u * 4096u, 0x0000FFFFFFFFF000ULL);\n"
        "        if (bdesc && bdesc->prepare() == kIOReturnSuccess) {\n"
        "            IOByteCount segLen = 0;\n"
        "            uint64_t bpa = static_cast<uint64_t>(bdesc->getPhysicalSegment(0, &segLen));\n"
        "            void *bva = bdesc->getBytesNoCopy();\n"
        "            if (bva && bpa && segLen >= 64u * 4096u && tb375fc_ufs_upgrade_bounce(bva, bpa, 64u) == 64u) {\n"
        "                g_dyn_bounce = bdesc;\n"
        "                g_max_chunk = 64u;\n"
        "                bdesc = nullptr;\n"
        "            }\n"
        "        }\n"
        "        if (bdesc) { bdesc->complete(); bdesc->release(); }\n"
        "    }\n"
        "    g_mode = mode;\n"
        "    g_first_lba = chosen_first;\n"
        "    g_win_blocks = (uint32_t)window_blocks;\n"
        "    g_opened = true;\n"
        "    if (first_lba_out) *first_lba_out = chosen_first;\n"
        "    IOLog(\"Tb375fcPersistStore(iPadOS27): OPEN mode=%u (%s) lba=[%u..%u] blocks=%u chunk=%ublk gpt=0 hdr='%s' sample_nz=(%u,%u,%u,%u,%u)\\n\",",
        "Tb375fcPersistStore.cpp dynamically upgrade UFS DMA bounce to 256KiB (64 blocks)",
    )
    fixed_ps = replace_exact(
        fixed_ps,
        "          chosen_first, (uint32_t)(end_lba_excl - 1ULL), g_win_blocks, hdr_sig,",
        "          chosen_first, (uint32_t)(end_lba_excl - 1ULL), g_win_blocks, g_max_chunk, hdr_sig,",
        "Tb375fcPersistStore.cpp log g_max_chunk in OPEN",
    )
    fixed_ps = replace_exact(
        fixed_ps,
        "        uint32_t chunk = (count > TB375FC_UFS_MAX_BLOCKS) ? TB375FC_UFS_MAX_BLOCKS : count;",
        "        uint32_t chunk = (count > g_max_chunk) ? g_max_chunk : count;",
        "Tb375fcPersistStore.cpp read uses g_max_chunk",
    )
    fixed_ps = replace_exact(
        fixed_ps,
        "        uint32_t chunk = (rem > TB375FC_UFS_MAX_BLOCKS) ? TB375FC_UFS_MAX_BLOCKS : rem;",
        "        uint32_t chunk = (rem > g_max_chunk) ? g_max_chunk : rem;",
        "Tb375fcPersistStore.cpp write uses g_max_chunk",
    )
    ps_src = ufs_iso_dir / "Tb375fcPersistStore.cpp"
    ps_src.write_text(fixed_ps)
    ps_obj = ufs_iso_dir / "Tb375fcPersistStore.o"
    ps_cmd = json.loads((stor_dir / "Tb375fcPersistStore.command.json").read_text())
    ps_cmd = [
        str(ps_src) if tok == str(drv_dir / "Tb375fcPersistStore.cpp")
        else str(ps_obj) if tok == str(stor_dir / "Tb375fcPersistStore.o")
        else tok
        for tok in ps_cmd
    ]
    ps_cmd.insert(1, f"-I{ufs_iso_dir}")
    res = subprocess.run(ps_cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for isolated Tb375fcPersistStore.cpp:\n{res.stderr}\n{res.stdout}")
    s4.KERNEL_TARGET.check_object(ps_obj.read_bytes(), ps_obj.name)

    stor_arc = KDRV_DIR / "libTb375fcIpadosStorage.nativemali.a"
    stor_arc.unlink(missing_ok=True)
    subprocess.run([
        str(LLVM_BIN / "llvm-ar"), "rcs", str(stor_arc),
        str(stor_dir / "Tb375fcUfs.repaired.late.o"),
        str(stor_dir / "NativeRamBlock.repaired.late.o"),
        str(stor_dir / "storage-24A446-bindings.o"),
        str(stor_dir / "storage-24A446-abs.o"),
        str(ut_obj),
        str(ps_obj),
        str(stor_dir / "IpadosRootKey.o"),
        str(stor_dir / "SourceRootPolicies.o"),
        str(stor_dir / "SourceRootBinding.o"),
        str(stor_dir / "verified_root.o"),
        str(stor_dir / "xnu_crypto.o"),
        str(stor_dir / "MlStaticMfreeWeak.o"),
    ], check=True)
    oh_st = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(stor_arc)], text=True)
    assert "__mod_init_func" not in oh_st, "Storage archive must have 0 __mod_init_func sections!"
    print(f"[1k/4] Compiled fixed {stor_arc.name} ({stor_arc.stat().st_size:,} B, dyn 256KiB DMA bounce + memcpy + armcpu_boot_done-gated sleep-wait)", flush=True)

    # 1l. v20ak (Issue #4): Isolated libArmCpu.nativemali.a eliminating early-boot
    #     "ArmCpu: unexpected architectural IRQ 2 @ArmCpu.cpp:834":
    #       (a) Export armcpu_boot_done = 1 right after armcpu_sgi_selfprobe() finishes
    #           (gates UFS wait_dbr_done sleep so early-boot UFS never arms timer PPI 27).
    #       (b) In armcpu_sgi_selfprobe(): mask virtual timer PPI 27 via CNTV_CTL_EL0.IMASK,
    #           wait for HPPIR1 != 27, raise poll 400 -> 2000, guard EOIR < 1020, drain any
    #           leftover INTID < 16 + clear GICR_ICPENDR0 (0xffffU) on boot CPU, restore
    #           CNTV_CTL_EL0 then DAIF.
    #       (c) In ArmCpu::interrupt(): for any stray unused SGI (intid < 16, != gIpiSgiId),
    #           count it, disable that bit in local GICR_ICENABLER0 (0x180), and EOI cleanly
    #           instead of panicking!
    orig_armcpu = (M2D / "drivers/armcpu/ArmCpu.cpp").read_text()
    fixed_armcpu = replace_exact(
        orig_armcpu,
        "volatile uint32_t armcpu_registered = 0;\n"
        "volatile uint32_t armcpu_gic_ready = 0;",
        "volatile uint32_t armcpu_registered = 0;\n"
        "volatile uint32_t armcpu_gic_ready = 0;\n"
        "volatile uint32_t armcpu_boot_done = 0;\n"
        "volatile uint64_t armcpu_sgi_unhandled = 0;\n"
        "volatile uint32_t armcpu_sgi_unhandled_id = 0;",
        "ArmCpu.cpp export armcpu_boot_done + armcpu_sgi_unhandled counters",
    )
    fixed_armcpu = replace_exact(
        fixed_armcpu,
        "    armcpu_sgi_selfprobe (sgi_probe);\n"
        "    if (sgi_probe[1] != 0) {\n"
        "      gIpiSgiId = static_cast<uint32_t> (__builtin_ctzll (sgi_probe[1]));\n"
        "    }",
        "    armcpu_sgi_selfprobe (sgi_probe);\n"
        "    if (sgi_probe[1] != 0) {\n"
        "      gIpiSgiId = static_cast<uint32_t> (__builtin_ctzll (sgi_probe[1]));\n"
        "    }\n"
        "    __atomic_store_n (&armcpu_boot_done, 1U, __ATOMIC_RELEASE);",
        "ArmCpu.cpp publish armcpu_boot_done after armcpu_sgi_selfprobe",
    )
    fixed_armcpu = replace_exact(
        fixed_armcpu,
        "extern \"C\" void armcpu_sgi_selfprobe (uint64_t *out)\n"
        "{\n"
        "  uint64_t mpidr, daif, v;\n"
        "  __asm__ volatile (\"mrs %0, mpidr_el1\" : \"=r\" (mpidr));\n"
        "  __asm__ volatile (\"mrs %0, daif\\n msr daifset, #2\\n isb\" : \"=r\" (daif) :: \"memory\");\n"
        "  for (unsigned i = 0; i < 10; i++) { out[i] = 0; }\n"
        "  out[0] = mpidr;\n"
        "  __asm__ volatile (\"mrs %0, icc_pmr_el1\" : \"=r\" (v)); out[3] = v;\n"
        "  __asm__ volatile (\"mrs %0, icc_igrpen1_el1\" : \"=r\" (v)); out[4] = v;\n"
        "  __asm__ volatile (\"mrs %0, icc_sre_el1\" : \"=r\" (v)); out[5] = v;\n"
        "  __asm__ volatile (\"mrs %0, icc_ctlr_el1\" : \"=r\" (v)); out[6] = v;\n"
        "  __asm__ volatile (\"mrs %0, icc_rpr_el1\" : \"=r\" (v)); out[7] = v;\n"
        "  if ((mpidr & 0xff) < 16) {\n"
        "    const uint64_t base = ((mpidr & 0xff00000000ULL) << 16) | ((mpidr & 0xff0000) << 16) | ((mpidr & 0xff00) << 8) | (1ULL << (mpidr & 0xff));\n"
        "    for (uint64_t intid = 0; intid < 16; intid++) {\n"
        "      const uint64_t sgi = base | (intid << 24);\n"
        "      uint64_t h = 1023, ta, tb;\n"
        "      __asm__ volatile (\"dsb ishst\\n isb\\n mrs %0, cntvct_el0\\n isb\" : \"=r\" (ta) :: \"memory\");\n"
        "      __asm__ volatile (\"msr icc_sgi1r_el1, %1\\n isb\\n mrs %0, cntvct_el0\" : \"=r\" (tb) : \"r\" (sgi) : \"memory\");\n"
        "      if (intid == 0) { out[8] = tb - ta; }\n"
        "      for (unsigned polls = 0; polls < 400; polls++) {\n"
        "        __asm__ volatile (\"mrs %0, icc_hppir1_el1\" : \"=r\" (h));\n"
        "        if ((h & 0xffffff) == intid) { break; }\n"
        "        __asm__ volatile (\"isb\" ::: \"memory\");\n"
        "      }\n"
        "      if ((h & 0xffffff) == intid) {\n"
        "        out[1] |= 1ULL << intid;\n"
        "        __asm__ volatile (\"mrs %0, icc_iar1_el1\" : \"=r\" (v));\n"
        "        __asm__ volatile (\"msr icc_eoir1_el1, %0\\n isb\" :: \"r\" (v) : \"memory\");\n"
        "      }\n"
        "      // Do NOT touch Group 0 registers (icc_sgi0r_el1 / icc_hppir0_el1): on MediaTek TF-A\n"
        "      // with SCR_EL3.FIQ=1, Group 0 sysreg accesses from NS-EL1 trap to EL3 and reset the SoC.\n"
        "    }\n"
        "  }\n"
        "  {\n"
        "    uint64_t ta, tb;\n"
        "    __asm__ volatile (\"isb\\n mrs %0, cntvct_el0\\n isb\\n mrs %2, icc_pmr_el1\\n isb\\n mrs %1, cntvct_el0\" : \"=r\" (ta), \"=r\" (tb), \"=r\" (v) :: \"memory\");\n"
        "    out[9] = tb - ta;\n"
        "  }\n"
        "  __asm__ volatile (\"msr daif, %0\\n isb\" :: \"r\" (daif) : \"memory\");\n"
        "}",
        "extern \"C\" void armcpu_sgi_selfprobe (uint64_t *out)\n"
        "{\n"
        "  uint64_t mpidr, daif, v, cntv_ctl = 0;\n"
        "  __asm__ volatile (\"mrs %0, mpidr_el1\" : \"=r\" (mpidr));\n"
        "  __asm__ volatile (\"mrs %0, daif\\n msr daifset, #2\\n isb\" : \"=r\" (daif) :: \"memory\");\n"
        "  __asm__ volatile (\"mrs %0, cntv_ctl_el0\" : \"=r\" (cntv_ctl));\n"
        "  __asm__ volatile (\"msr cntv_ctl_el0, %0\\n isb\" :: \"r\" (cntv_ctl | 2ULL) : \"memory\");\n"
        "  for (unsigned polls = 0; polls < 64; polls++) {\n"
        "    uint64_t h0 = 1023;\n"
        "    __asm__ volatile (\"mrs %0, icc_hppir1_el1\" : \"=r\" (h0));\n"
        "    if ((h0 & 0xffffff) != 27) { break; }\n"
        "    __asm__ volatile (\"isb\" ::: \"memory\");\n"
        "  }\n"
        "  for (unsigned i = 0; i < 10; i++) { out[i] = 0; }\n"
        "  out[0] = mpidr;\n"
        "  __asm__ volatile (\"mrs %0, icc_pmr_el1\" : \"=r\" (v)); out[3] = v;\n"
        "  __asm__ volatile (\"mrs %0, icc_igrpen1_el1\" : \"=r\" (v)); out[4] = v;\n"
        "  __asm__ volatile (\"mrs %0, icc_sre_el1\" : \"=r\" (v)); out[5] = v;\n"
        "  __asm__ volatile (\"mrs %0, icc_ctlr_el1\" : \"=r\" (v)); out[6] = v;\n"
        "  __asm__ volatile (\"mrs %0, icc_rpr_el1\" : \"=r\" (v)); out[7] = v;\n"
        "  if ((mpidr & 0xff) < 16) {\n"
        "    const uint64_t base = ((mpidr & 0xff00000000ULL) << 16) | ((mpidr & 0xff0000) << 16) | ((mpidr & 0xff00) << 8) | (1ULL << (mpidr & 0xff));\n"
        "    for (uint64_t intid = 0; intid < 16; intid++) {\n"
        "      const uint64_t sgi = base | (intid << 24);\n"
        "      uint64_t h = 1023, ta, tb;\n"
        "      __asm__ volatile (\"dsb ishst\\n isb\\n mrs %0, cntvct_el0\\n isb\" : \"=r\" (ta) :: \"memory\");\n"
        "      __asm__ volatile (\"msr icc_sgi1r_el1, %1\\n isb\\n mrs %0, cntvct_el0\" : \"=r\" (tb) : \"r\" (sgi) : \"memory\");\n"
        "      if (intid == 0) { out[8] = tb - ta; }\n"
        "      for (unsigned polls = 0; polls < 2000; polls++) {\n"
        "        __asm__ volatile (\"mrs %0, icc_hppir1_el1\" : \"=r\" (h));\n"
        "        if ((h & 0xffffff) == intid) { break; }\n"
        "        __asm__ volatile (\"isb\" ::: \"memory\");\n"
        "      }\n"
        "      if ((h & 0xffffff) == intid) {\n"
        "        out[1] |= 1ULL << intid;\n"
        "        __asm__ volatile (\"mrs %0, icc_iar1_el1\" : \"=r\" (v));\n"
        "        if ((v & 0xffffff) < 1020) {\n"
        "          __asm__ volatile (\"msr icc_eoir1_el1, %0\\n isb\" :: \"r\" (v) : \"memory\");\n"
        "        }\n"
        "      }\n"
        "      // Do NOT touch Group 0 registers (icc_sgi0r_el1 / icc_hppir0_el1): on MediaTek TF-A\n"
        "      // with SCR_EL3.FIQ=1, Group 0 sysreg accesses from NS-EL1 trap to EL3 and reset the SoC.\n"
        "    }\n"
        "    for (unsigned drain = 0; drain < 64; drain++) {\n"
        "      uint64_t h = 1023;\n"
        "      __asm__ volatile (\"mrs %0, icc_hppir1_el1\" : \"=r\" (h));\n"
        "      if ((h & 0xffffff) >= 16) { break; }\n"
        "      __asm__ volatile (\"mrs %0, icc_iar1_el1\" : \"=r\" (v));\n"
        "      if ((v & 0xffffff) < 1020) {\n"
        "        __asm__ volatile (\"msr icc_eoir1_el1, %0\\n isb\" :: \"r\" (v) : \"memory\");\n"
        "      }\n"
        "    }\n"
        "    if (gCoreRedist[0] != 0 && (mpidr & 0xff00ffffffULL) == gCoreAff[0]) {\n"
        "      write32 (gCoreRedist[0] + 0x10000, 0x280, 0xffffU);\n"
        "      __asm__ volatile (\"dsb sy\\n isb\" ::: \"memory\");\n"
        "    }\n"
        "  }\n"
        "  {\n"
        "    uint64_t ta, tb;\n"
        "    __asm__ volatile (\"isb\\n mrs %0, cntvct_el0\\n isb\\n mrs %2, icc_pmr_el1\\n isb\\n mrs %1, cntvct_el0\" : \"=r\" (ta), \"=r\" (tb), \"=r\" (v) :: \"memory\");\n"
        "    out[9] = tb - ta;\n"
        "  }\n"
        "  __asm__ volatile (\"msr cntv_ctl_el0, %0\\n isb\" :: \"r\" (cntv_ctl) : \"memory\");\n"
        "  __asm__ volatile (\"msr daif, %0\\n isb\" :: \"r\" (daif) : \"memory\");\n"
        "}",
        "ArmCpu.cpp v20ak harden armcpu_sgi_selfprobe against timer PPI 27 & stray SGIs",
    )
    fixed_armcpu = replace_exact(
        fixed_armcpu,
        "      } else if (intid >= 32 && gDist != 0) {\n"
        "        armcpu_spi_unhandled = armcpu_spi_unhandled + 1;\n"
        "        armcpu_spi_unhandled_id = intid;\n"
        "        write32 (gDist, 0x180 + (intid / 32) * 4, 1U << (intid % 32));\n"
        "      } else {\n"
        "        panic (\"ArmCpu: unexpected architectural IRQ %llu\", id);\n"
        "      }",
        "      } else if (intid >= 32 && gDist != 0) {\n"
        "        armcpu_spi_unhandled = armcpu_spi_unhandled + 1;\n"
        "        armcpu_spi_unhandled_id = intid;\n"
        "        write32 (gDist, 0x180 + (intid / 32) * 4, 1U << (intid % 32));\n"
        "      } else if (intid < 16) {\n"
        "        armcpu_sgi_unhandled = armcpu_sgi_unhandled + 1;\n"
        "        armcpu_sgi_unhandled_id = intid;\n"
        "        if (gCoreRedist[logicalId & 7] != 0) {\n"
        "          write32 (gCoreRedist[logicalId & 7] + 0x10000, 0x180, 1U << intid);\n"
        "          __asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
        "        }\n"
        "      } else {\n"
        "        panic (\"ArmCpu: unexpected architectural IRQ %llu\", id);\n"
        "      }",
        "ArmCpu.cpp v20ak quench stray unused SGIs (<16) without panicking",
    )
    fixed_armcpu = replace_exact(
        fixed_armcpu,
        "  for (;;) {\n"
        "    IOSleep (1000);\n"
        "    ++secs;",
        "  for (;;) {\n"
        "    IOSleep (5000);\n"
        "    secs += 5u;",
        "ArmCpu.cpp v20as relax psciIdleInitThread 1Hz -> 5000ms preserving 30s/60s stat cadence",
    )
    armcpu_src = KDRV_DIR / "ArmCpu.cpp"
    armcpu_src.write_text(fixed_armcpu)
    armcpu_obj = KDRV_DIR / "ArmCpu.o"
    armcpu_cmd = json.loads((M2D.parent / "m2c-base/drivers/armcpu/ArmCpu.command.json").read_text())
    armcpu_cmd = [
        str(armcpu_src) if tok.endswith("/ArmCpu.cpp")
        else str(armcpu_obj) if tok.endswith("/ArmCpu.o")
        else tok
        for tok in armcpu_cmd
    ]
    res = subprocess.run(armcpu_cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for isolated ArmCpu.cpp:\n{res.stderr}\n{res.stdout}")
    s4.KERNEL_TARGET.check_object(armcpu_obj.read_bytes(), armcpu_obj.name)
    armcpu_arc = KDRV_DIR / "libArmCpu.nativemali.a"
    armcpu_arc.unlink(missing_ok=True)
    subprocess.run([str(LLVM_BIN / "llvm-ar"), "rcs", str(armcpu_arc), str(armcpu_obj)], check=True)
    oh_ac = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(armcpu_arc)], text=True)
    assert "__mod_init_func" in oh_ac, "ArmCpu archive must keep __mod_init_func intact!"
    print(f"[1l/4] Compiled fixed {armcpu_arc.name} ({armcpu_arc.stat().st_size:,} B, armcpu_boot_done + timer-masked SGI probe + stray SGI quench)", flush=True)

    # 2. Archive isolated libTb375fcMali.nativemali.a reusing read-only AGX/glue objects
    out_arc = KDRV_DIR / "libTb375fcMali.nativemali.a"
    out_arc.unlink(missing_ok=True)
    subprocess.run([
        str(LLVM_BIN / "llvm-ar"), "rcs", str(out_arc),
        str(drv_late),
        str(vdec_obj),
        str(M5_KDRV / "Tb375fcAgxAccel.pac.late.o"),
        str(M5_KDRV / "agx-24A446-bindings.o"),
        str(M5_KDRV / "agx-24A446-abs.o"),
        str(M5_KDRV / "Tb375fcMaliProbeGlue.o"),
    ], check=True)
    oh = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(out_arc)], text=True)
    assert "__mod_init_func" not in oh, "Archive must have 0 __mod_init_func sections!"
    print(f"[2/4] Archived {out_arc.name} ({out_arc.stat().st_size:,} B)", flush=True)

    # 1m. v20am: Isolated ABI-safe XNU heterogeneous P/E core placement steering (sched_prim.o)!
    #     Fixes 3 major scheduling holes in the base Run 32 patch WITHOUT changing struct thread/processor ABI:
    #     (1) Raise P-core threshold from >BASEPRI_UTILITY(20) to >=BASEPRI_USER_INITIATED(37) so
    #         BASEPRI_DEFAULT(31) background daemons (cloudd/geod/gamed/ReportCrash/Spotlight) stay on
    #         A510 E-cores (cpu0..3) instead of slamming Prime cpu7 and causing tl=17 thermal trips!
    #     (2) Spread P-core load: USER_INTERACTIVE/FOREGROUND(>=47) -> Prime cpu7 then Big cpu6..4;
    #         USER_INITIATED(37..46) -> Big cpu6..4 first, keeping Prime cpu7 cool and ready for UI/WS!
    #     (3) Fix active preemption & RUNNING/DISPATCHING E-core hints so foreground UI/WS threads
    #         preempt lower-priority threads on P-cores (cpu4..7) instead of landing on 1.8 GHz E-cores!
    sched_iso_dir = KDRV_DIR / "sched-iso"
    sched_iso_dir.mkdir(parents=True, exist_ok=True)
    orig_sp = (M2D / "xnu-src/osfmk/kern/sched_prim.c").read_text()
    fixed_sp = replace_exact(
        orig_sp,
        "\t\t\t\t\tbool tb_want_p = (thread->sched_pri > BASEPRI_UTILITY) || (thread->base_pri > BASEPRI_UTILITY);\n"
        "\t\t\t\t\tbool tb_hint_mismatch = (tb_want_p && processor->cpu_id < 4 && (idle_map & 0xF0ULL) != 0ULL) ||\n"
        "\t\t\t\t\t                        (!tb_want_p && processor->cpu_id >= 4 && (idle_map & 0x0FULL) != 0ULL);",
        "\t\t\t\t\t/* v20am MT6897 P/E hint steering: >= BASEPRI_USER_INITIATED(37) -> P-cores (4..7),\n"
        "\t\t\t\t\t * <= BASEPRI_DEFAULT(31) background/daemons -> E-cores (0..3)! */\n"
        "\t\t\t\t\tbool tb_want_p = (thread->sched_pri >= BASEPRI_USER_INITIATED) || (thread->base_pri >= BASEPRI_USER_INITIATED);\n"
        "\t\t\t\t\tbool tb_hint_mismatch = (tb_want_p && processor->cpu_id < 4 && (idle_map & 0xF0ULL) != 0ULL) ||\n"
        "\t\t\t\t\t                        (!tb_want_p && processor->cpu_id >= 4 && (idle_map & 0x0FULL) != 0ULL);",
        "sched_prim.c v20am idle hint threshold >= BASEPRI_USER_INITIATED",
    )
    fixed_sp = replace_exact(
        fixed_sp,
        "\t\t\t\t\t/* v20am MT6897 P/E hint steering: >= BASEPRI_USER_INITIATED(37) -> P-cores (4..7),\n"
        "\t\t\t\t\t * <= BASEPRI_DEFAULT(31) background/daemons -> E-cores (0..3)! */\n"
        "\t\t\t\t\tbool tb_want_p = (thread->sched_pri >= BASEPRI_USER_INITIATED) || (thread->base_pri >= BASEPRI_USER_INITIATED);\n"
        "\t\t\t\t\tbool tb_hint_mismatch = (tb_want_p && processor->cpu_id < 4 && (idle_map & 0xF0ULL) != 0ULL) ||\n"
        "\t\t\t\t\t                        (!tb_want_p && processor->cpu_id >= 4 && (idle_map & 0x0FULL) != 0ULL);\n"
        "\t\t\t\t\tif (!tb_hint_mismatch && !(bit_test(processor->processor_set->perfcontrol_cpu_migration_bitmask, processor->cpu_id) && non_avoided_idle_map != 0)) {\n"
        "\t\t\t\t\t\treturn processor;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t}\n"
        "\t\t\t\tprocessor = PROCESSOR_NULL;\n"
        "\t\t\t\tbreak;\n"
        "\t\t\tcase PROCESSOR_RUNNING:\n"
        "\t\t\tcase PROCESSOR_DISPATCHING:\n"
        "\t\t\t\t/*\n"
        "\t\t\t\t * Hint is for an active CPU. This fast-path allows\n"
        "\t\t\t\t * realtime threads to preempt non-realtime threads\n"
        "\t\t\t\t * to regain their previous executing processor.\n"
        "\t\t\t\t */\n"
        "\t\t\t\tif (thread->sched_pri >= BASEPRI_RTQUEUES) {\n"
        "\t\t\t\t\tif (processor_is_fast_track_candidate_for_realtime_thread(pset, processor)) {\n"
        "\t\t\t\t\t\treturn processor;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t\tprocessor = PROCESSOR_NULL;\n"
        "\t\t\t\t}\n"
        "\n"
        "\t\t\t\t/* Otherwise, use hint as part of search below */\n"
        "\t\t\t\tbreak;",
        "\t\t\t\t\t/* v20am MT6897 P/E hint steering: >= BASEPRI_USER_INITIATED(37) -> P-cores (4..7),\n"
        "\t\t\t\t\t * <= BASEPRI_DEFAULT(31) background/daemons -> E-cores (0..3)! */\n"
        "\t\t\t\t\tbool tb_want_p = (thread->sched_pri >= BASEPRI_USER_INITIATED) || (thread->base_pri >= BASEPRI_USER_INITIATED);\n"
        "\t\t\t\t\tbool tb_hint_mismatch = (tb_want_p && processor->cpu_id < 4 && (idle_map & 0xF0ULL) != 0ULL) ||\n"
        "\t\t\t\t\t                        (!tb_want_p && processor->cpu_id >= 4 && (idle_map & 0x0FULL) != 0ULL);\n"
        "\t\t\t\t\tif (!tb_hint_mismatch && !(bit_test(processor->processor_set->perfcontrol_cpu_migration_bitmask, processor->cpu_id) && non_avoided_idle_map != 0)) {\n"
        "\t\t\t\t\t\treturn processor;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t}\n"
        "\t\t\t\tprocessor = PROCESSOR_NULL;\n"
        "\t\t\t\tbreak;\n"
        "\t\t\tcase PROCESSOR_RUNNING:\n"
        "\t\t\tcase PROCESSOR_DISPATCHING:\n"
        "\t\t\t\t/*\n"
        "\t\t\t\t * Hint is for an active CPU. This fast-path allows\n"
        "\t\t\t\t * realtime threads to preempt non-realtime threads\n"
        "\t\t\t\t * to regain their previous executing processor.\n"
        "\t\t\t\t */\n"
        "\t\t\t\tif (thread->sched_pri >= BASEPRI_RTQUEUES) {\n"
        "\t\t\t\t\tif (processor_is_fast_track_candidate_for_realtime_thread(pset, processor)) {\n"
        "\t\t\t\t\t\treturn processor;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t\tprocessor = PROCESSOR_NULL;\n"
        "\t\t\t\t}\n"
        "\n"
        "\t\t\t\t/* v20am: Do not anchor foreground/UI threads (>=37) to an E-core (0..3) hint! */\n"
        "\t\t\t\tif (processor != PROCESSOR_NULL && processor->cpu_id < 4 &&\n"
        "\t\t\t\t    (thread->sched_pri >= BASEPRI_USER_INITIATED || thread->base_pri >= BASEPRI_USER_INITIATED)) {\n"
        "\t\t\t\t\tprocessor = PROCESSOR_NULL;\n"
        "\t\t\t\t}\n"
        "\t\t\t\t/* Otherwise, use hint as part of search below */\n"
        "\t\t\t\tbreak;",
        "sched_prim.c v20am discard E-core active hint for foreground/UI threads",
    )
    fixed_sp = replace_exact(
        fixed_sp,
        "\t\tif (idle_map != 0ULL) {\n"
        "\t\t\tbool tb_want_p = (thread->sched_pri > BASEPRI_UTILITY) || (thread->base_pri > BASEPRI_UTILITY);\n"
        "\t\t\tuint64_t p_idle = idle_map & 0xF0ULL;\n"
        "\t\t\tuint64_t e_idle = idle_map & 0x0FULL;\n"
        "\t\t\tif (tb_want_p && p_idle != 0ULL) {\n"
        "\t\t\t\tcpuid = 63 - __builtin_clzll(p_idle);\n"
        "\t\t\t} else if (!tb_want_p && e_idle != 0ULL) {\n"
        "\t\t\t\tcpuid = lsb_first(e_idle);\n"
        "\t\t\t} else if (p_idle != 0ULL) {\n"
        "\t\t\t\tcpuid = 63 - __builtin_clzll(p_idle);\n"
        "\t\t\t} else {\n"
        "\t\t\t\tcpuid = lsb_first(idle_map);\n"
        "\t\t\t}\n"
        "\t\t\tif (cpuid >= 0) {\n"
        "\t\t\t\tprocessor = processor_array[cpuid];\n"
        "\t\t\t\treturn processor;\n"
        "\t\t\t}\n"
        "\t\t}",
        "\t\t/* v20ar MT6897 3-tier heterogeneous idle selection (E=0..3, Big=4..6, Prime=7):\n"
        "\t\t *   - >= BASEPRI_FOREGROUND(47): Prime cpu7 -> Big cpu6..4 -> E\n"
        "\t\t *   - BASEPRI_DEFAULT(31..46) incl. Safari WebKit/mediaplaybackd/UI: Big cpu6..4 -> Prime cpu7 -> E\n"
        "\t\t *   - <= BASEPRI_UTILITY(20) true background/utility daemons: E cpu0..3 -> Big cpu4..6 -> Prime cpu7 */\n"
        "\t\tif (idle_map != 0ULL) {\n"
        "\t\t\tbool tb_want_p     = (thread->sched_pri > BASEPRI_UTILITY)    || (thread->base_pri > BASEPRI_UTILITY);\n"
        "\t\t\tbool tb_want_prime = (thread->sched_pri >= BASEPRI_FOREGROUND) || (thread->base_pri >= BASEPRI_FOREGROUND);\n"
        "\t\t\tuint64_t p_idle    = idle_map & 0xF0ULL;\n"
        "\t\t\tuint64_t big_idle  = idle_map & 0x70ULL;\n"
        "\t\t\tuint64_t e_idle    = idle_map & 0x0FULL;\n"
        "\t\t\tif (tb_want_prime && p_idle != 0ULL) {\n"
        "\t\t\t\tcpuid = 63 - __builtin_clzll(p_idle);\n"
        "\t\t\t} else if (tb_want_p && big_idle != 0ULL) {\n"
        "\t\t\t\tcpuid = 63 - __builtin_clzll(big_idle);\n"
        "\t\t\t} else if (tb_want_p && p_idle != 0ULL) {\n"
        "\t\t\t\tcpuid = 63 - __builtin_clzll(p_idle);\n"
        "\t\t\t} else if (!tb_want_p && e_idle != 0ULL) {\n"
        "\t\t\t\tcpuid = lsb_first(e_idle);\n"
        "\t\t\t} else if (!tb_want_p && big_idle != 0ULL) {\n"
        "\t\t\t\tcpuid = lsb_first(big_idle);\n"
        "\t\t\t} else if (p_idle != 0ULL) {\n"
        "\t\t\t\tcpuid = 63 - __builtin_clzll(p_idle);\n"
        "\t\t\t} else {\n"
        "\t\t\t\tcpuid = lsb_first(idle_map);\n"
        "\t\t\t}\n"
        "\t\t\tif (cpuid >= 0) {\n"
        "\t\t\t\tprocessor = processor_array[cpuid];\n"
        "\t\t\t\treturn processor;\n"
        "\t\t\t}\n"
        "\t\t}",
        "sched_prim.c v20ar 3-tier E/Big/Prime idle cluster selection (Default/Safari -> Big, Utility/BG -> E)",
    )
    fixed_sp = replace_exact(
        fixed_sp,
        "\t\tactive_map = bit_ror64(active_map, (pset->last_chosen + 1));\n"
        "\t\tfor (int rotid = lsb_first(active_map); rotid >= 0; rotid = lsb_next(active_map, rotid)) {\n"
        "\t\t\tcpuid = ((rotid + pset->last_chosen + 1) & 63);\n"
        "\t\t\tprocessor = processor_array[cpuid];\n"
        "\n"
        "\t\t\tinteger_t cpri = processor->current_pri;\n"
        "\t\t\tif (cpri < lowest_priority) {\n"
        "\t\t\t\tlowest_priority = cpri;\n"
        "\t\t\t\tlp_processor = processor;\n"
        "\t\t\t}\n"
        "\n"
        "\t\t\tinteger_t ccount = SCHED(processor_runq_count)(processor);\n"
        "\t\t\tif (ccount < lowest_count) {\n"
        "\t\t\t\tlowest_count = ccount;\n"
        "\t\t\t\tlc_processor = processor;\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\n"
        "\t\t/*\n"
        "\t\t * We prefer preempting a lower priority active processor over directly\n"
        "\t\t * waking up an idle secondary.\n"
        "\t\t * The preempted thread will then find the idle secondary.\n"
        "\t\t */\n"
        "\t\tif (thread->sched_pri > lowest_priority) {\n"
        "\t\t\tpset->last_chosen = lp_processor->cpu_id;\n"
        "\t\t\treturn lp_processor;\n"
        "\t\t}",
        "\t\tinteger_t p_lowest_priority = MAXPRI + 1;\n"
        "\t\tinteger_t e_lowest_priority = MAXPRI + 1;\n"
        "\t\tprocessor_t p_lp_processor = PROCESSOR_NULL;\n"
        "\t\tprocessor_t e_lp_processor = PROCESSOR_NULL;\n"
        "\t\tactive_map = bit_ror64(active_map, (pset->last_chosen + 1));\n"
        "\t\tfor (int rotid = lsb_first(active_map); rotid >= 0; rotid = lsb_next(active_map, rotid)) {\n"
        "\t\t\tcpuid = ((rotid + pset->last_chosen + 1) & 63);\n"
        "\t\t\tprocessor = processor_array[cpuid];\n"
        "\n"
        "\t\t\tinteger_t cpri = processor->current_pri;\n"
        "\t\t\tif (cpri < lowest_priority) {\n"
        "\t\t\t\tlowest_priority = cpri;\n"
        "\t\t\t\tlp_processor = processor;\n"
        "\t\t\t}\n"
        "\t\t\tif (cpuid >= 4 && cpri < p_lowest_priority) {\n"
        "\t\t\t\tp_lowest_priority = cpri;\n"
        "\t\t\t\tp_lp_processor = processor;\n"
        "\t\t\t} else if (cpuid < 4 && cpri < e_lowest_priority) {\n"
        "\t\t\t\te_lowest_priority = cpri;\n"
        "\t\t\t\te_lp_processor = processor;\n"
        "\t\t\t}\n"
        "\n"
        "\t\t\tinteger_t ccount = SCHED(processor_runq_count)(processor);\n"
        "\t\t\tif (ccount < lowest_count) {\n"
        "\t\t\t\tlowest_count = ccount;\n"
        "\t\t\t\tlc_processor = processor;\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\n"
        "\t\t/* v20am: Prefer cluster-matched preemption so UI/WS (>=37) preempts lower-pri work on\n"
        "\t\t * P-cores (4..7) instead of landing on E-cores (0..3), and background (<=31) stays on E-cores! */\n"
        "\t\tbool tb_preempt_want_p = (thread->sched_pri >= BASEPRI_USER_INITIATED) || (thread->base_pri >= BASEPRI_USER_INITIATED);\n"
        "\t\tif (tb_preempt_want_p && p_lp_processor != PROCESSOR_NULL && thread->sched_pri > p_lowest_priority) {\n"
        "\t\t\tpset->last_chosen = p_lp_processor->cpu_id;\n"
        "\t\t\treturn p_lp_processor;\n"
        "\t\t}\n"
        "\t\tif (!tb_preempt_want_p && e_lp_processor != PROCESSOR_NULL && thread->sched_pri > e_lowest_priority) {\n"
        "\t\t\tpset->last_chosen = e_lp_processor->cpu_id;\n"
        "\t\t\treturn e_lp_processor;\n"
        "\t\t}\n"
        "\t\tif (thread->sched_pri > lowest_priority) {\n"
        "\t\t\tpset->last_chosen = lp_processor->cpu_id;\n"
        "\t\t\treturn lp_processor;\n"
        "\t\t}",
        "sched_prim.c v20am cluster-aware P/E preemption selection",
    )
    sp_iso_src = sched_iso_dir / "sched_prim.c"
    sp_iso_src.write_text(fixed_sp)
    sp_iso_obj = sched_iso_dir / "sched_prim.o"
    sp_rec = m2c.load_compile_record("osfmk/DEVELOPMENT/sched_prim.o.json")
    m2c.compile_from_record(sp_rec, sp_iso_src, sp_iso_obj, prepend_flags=["-I", str(k_mod.VA47_INC_DIR)])
    print(f"[1m/4] Compiled isolated v20am {sp_iso_obj.name} ({sp_iso_obj.stat().st_size:,} B, 3-tier E/Big/Prime steering)", flush=True)

    # 1n. v20as: Isolated libTb375fcAudio.nativemali.a (kdriver/audio-iso/Tb375fcAudio.cpp):
    #     - Power down all 4x AW883xx SmartPAs (SYSCTRL 0x04 HMUTE|AMPPD|PWDN) when idle >= 2s
    #       or immediately when gTb375fcDisplayOff != 0 and out_running == 0 (boot-arg audio-idle-pd=1 default).
    #     - Wake amps cleanly (clear PWDN -> 1ms -> clear AMPPD -> 1ms -> clear HMUTE) at StartOutput!
    #     - Relax idle audioWorker sleep from 15ms (67Hz) to event-driven 150ms woken immediately by
    #       sheng_audio_request(), and skip pumping zeros into DL2 SRAM while amps are powered down!
    audio_m9_dir = M2D / "audio-m9"
    aud_mod = load_module("m9_audio_builder", audio_m9_dir / "build_m9_audio.py")
    audio_iso_dir = KDRV_DIR / "audio-iso"
    audio_iso_dir.mkdir(parents=True, exist_ok=True)
    orig_aud = (audio_m9_dir / "Tb375fcAudio.cpp").read_text()
    fixed_aud = replace_exact(
        orig_aud,
        "int sheng_audio_request(uint32_t selector);\n}",
        "int sheng_audio_request(uint32_t selector);\n"
        "extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));\n}",
        "Tb375fcAudio v20as declare weak gTb375fcDisplayOff",
    )
    fixed_aud = replace_exact(
        fixed_aud,
        "    uint32_t interval_peak;\n"
        "    bool     dl2_active;\n"
        "};",
        "    uint32_t interval_peak;\n"
        "    bool     dl2_active;\n"
        "    bool     amps_pd;\n"
        "    uint32_t idle_pd_en;\n"
        "    uint32_t wake_flag;\n"
        "};",
        "Tb375fcAudio v20as add amps_pd, idle_pd_en, wake_flag to AudioState",
    )
    fixed_aud = replace_exact(
        fixed_aud,
        "/* =========================================================================\n"
        " * ShengAudio Shared Memory & Real-Time Consumer Thread\n"
        " * ========================================================================= */",
        "static void aw883xxSetIdlePowerDown(bool down) {\n"
        "    if (down == gAud.amps_pd) return;\n"
        "    if (down) {\n"
        "        for (int i = 0; i < 4; ++i) {\n"
        "            if (!gAud.amp_ok[i]) continue;\n"
        "            (void)awUpd16(kAmpAddrs[i], 0x04U, (1U << 8) | (1U << 1) | (1U << 0),\n"
        "                          (1U << 8) | (1U << 1) | (1U << 0));\n"
        "        }\n"
        "        gAud.amps_pd = true;\n"
        "        if (gSram.va) {\n"
        "            volatile uint32_t *sram32 = reinterpret_cast<volatile uint32_t *>(gSram.va);\n"
        "            for (uint32_t i = 0; i < DL2_RING_BYTES / 4U; ++i) sram32[i] = 0U;\n"
        "            __asm__ volatile(\"dsb st\" ::: \"memory\");\n"
        "        }\n"
        "        kprintf(\"[tb375fc-audio] amps -> IDLE_PD\\n\");\n"
        "    } else {\n"
        "        for (int i = 0; i < 4; ++i) {\n"
        "            if (!gAud.amp_ok[i]) continue;\n"
        "            (void)awUpd16(kAmpAddrs[i], 0x04U, (1U << 0), 0U);\n"
        "        }\n"
        "        IOSleep(1);\n"
        "        for (int i = 0; i < 4; ++i) {\n"
        "            if (!gAud.amp_ok[i]) continue;\n"
        "            (void)awUpd16(kAmpAddrs[i], 0x04U, (1U << 1), 0U);\n"
        "        }\n"
        "        IOSleep(1);\n"
        "        for (int i = 0; i < 4; ++i) {\n"
        "            if (!gAud.amp_ok[i]) continue;\n"
        "            (void)awUpd16(kAmpAddrs[i], 0x04U, (1U << 8), 0U);\n"
        "        }\n"
        "        gAud.amps_pd = false;\n"
        "        kprintf(\"[tb375fc-audio] amps -> ACTIVE\\n\");\n"
        "    }\n"
        "}\n"
        "static void audioWaitIdleMs(uint32_t ms) {\n"
        "    if (__atomic_exchange_n(&gAud.wake_flag, 0U, __ATOMIC_ACQ_REL) != 0U) return;\n"
        "    uint64_t deadline = 0ULL;\n"
        "    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);\n"
        "    assert_wait_deadline(reinterpret_cast<event_t>(&gAud.wake_flag), THREAD_UNINT, deadline);\n"
        "    if (__atomic_exchange_n(&gAud.wake_flag, 0U, __ATOMIC_ACQ_REL) != 0U) {\n"
        "        clear_wait(current_thread(), THREAD_AWAKENED);\n"
        "    } else {\n"
        "        thread_block(THREAD_CONTINUE_NULL);\n"
        "    }\n"
        "}\n\n"
        "/* =========================================================================\n"
        " * ShengAudio Shared Memory & Real-Time Consumer Thread\n"
        " * ========================================================================= */",
        "Tb375fcAudio v20as add aw883xxSetIdlePowerDown and event-driven audioWaitIdleMs",
    )
    fixed_aud = replace_exact(
        fixed_aud,
        "    uint64_t next_stat = nowNs() + 10000000000ULL;\n"
        "    uint64_t start_out_ns = 0ULL;",
        "    uint32_t pdArg = 1U;\n"
        "    PE_parse_boot_argn(\"audio-idle-pd\", &pdArg, sizeof(pdArg));\n"
        "    gAud.idle_pd_en = (pdArg != 0U) ? 1U : 0U;\n"
        "    gAud.amps_pd = false;\n"
        "    uint64_t idle_since_ns = nowNs();\n"
        "    uint64_t next_stat = nowNs() + 10000000000ULL;\n"
        "    uint64_t start_out_ns = 0ULL;",
        "Tb375fcAudio v20as parse audio-idle-pd boot-arg and track idle_since_ns",
    )
    fixed_aud = replace_exact(
        fixed_aud,
        "        uint32_t oreq = __atomic_exchange_n(&gAud.out_req, 0U, __ATOMIC_ACQ_REL);\n"
        "        if (oreq == 1U) {\n"
        "            uint64_t now_ticks = 0;",
        "        uint32_t oreq = __atomic_exchange_n(&gAud.out_req, 0U, __ATOMIC_ACQ_REL);\n"
        "        if (oreq == 1U) {\n"
        "            if (gAud.amps_pd) aw883xxSetIdlePowerDown(false);\n"
        "            idle_since_ns = 0ULL;\n"
        "            uint64_t now_ticks = 0;",
        "Tb375fcAudio v20as wake 4x AW883xx amps cleanly before StartOutput",
    )
    fixed_aud = replace_exact(
        fixed_aud,
        "        } else if (oreq == 2U) {\n"
        "            gAud.out_running = 0U;",
        "        } else if (oreq == 2U) {\n"
        "            gAud.out_running = 0U;\n"
        "            idle_since_ns = nowNs();",
        "Tb375fcAudio v20as record idle_since_ns on StopOutput",
    )
    fixed_aud = replace_exact(
        fixed_aud,
        "        pumpDl2FromRing();\n"
        "\n"
        "        uint64_t t = nowNs();\n"
        "        if (t >= next_stat) {\n"
        "            uint32_t cur_pk = gAud.interval_peak;\n"
        "            gAud.interval_peak = 0U;\n"
        "            kprintf(\"[tb375fc-audio] stat: amps=%u run=%u loads=%u wr=%u frames=%llu peak=%u cur=%u vol=%u clk=%u(rc=%d) dl2=0x%08x ah=%d..%d sk=%d..%d tc=%d/%d\\n\",\n"
        "                    gAud.amp_count, gAud.out_running,\n"
        "                    gAud.diag->loads, gAud.diag->writes, gAud.ctrl->out_frames,\n"
        "                    gAud.diag->mix_peak, cur_pk, gAud.diag->volume_milli,\n"
        "                    gAud.diag->host_clock, gAud.diag->host_clock_result,\n"
        "                    r32(gAfe.va, AFE_DL2_CUR),\n"
        "                    gAud.diag->ahead_min, gAud.diag->ahead_max,\n"
        "                    gAud.diag->skew_min, gAud.diag->skew_max,\n"
        "                    gAud.diag->io_tc, gAud.diag->io_pri);\n"
        "            next_stat = t + 10000000000ULL;\n"
        "        }\n"
        "        IOSleep(gAud.out_running ? 2U : 15U);",
        "        uint64_t t = nowNs();\n"
        "        const bool dispOff = (&gTb375fcDisplayOff != nullptr &&\n"
        "                              __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "        if (gAud.out_running == 0U) {\n"
        "            if (idle_since_ns == 0ULL) idle_since_ns = t;\n"
        "            if (gAud.idle_pd_en && !gAud.amps_pd &&\n"
        "                (dispOff || (t >= idle_since_ns + 2000000000ULL))) {\n"
        "                aw883xxSetIdlePowerDown(true);\n"
        "            }\n"
        "        }\n"
        "        if (gAud.out_running != 0U || !gAud.amps_pd) {\n"
        "            pumpDl2FromRing();\n"
        "        }\n"
        "        if (t >= next_stat) {\n"
        "            uint32_t cur_pk = gAud.interval_peak;\n"
        "            gAud.interval_peak = 0U;\n"
        "            if (!dispOff || gAud.out_running != 0U) {\n"
        "                kprintf(\"[tb375fc-audio] stat: amps=%u(pd=%u) run=%u loads=%u wr=%u frames=%llu peak=%u cur=%u vol=%u clk=%u(rc=%d) dl2=0x%08x ah=%d..%d sk=%d..%d tc=%d/%d\\n\",\n"
        "                        gAud.amp_count, gAud.amps_pd ? 1U : 0U, gAud.out_running,\n"
        "                        gAud.diag->loads, gAud.diag->writes, gAud.ctrl->out_frames,\n"
        "                        gAud.diag->mix_peak, cur_pk, gAud.diag->volume_milli,\n"
        "                        gAud.diag->host_clock, gAud.diag->host_clock_result,\n"
        "                        r32(gAfe.va, AFE_DL2_CUR),\n"
        "                        gAud.diag->ahead_min, gAud.diag->ahead_max,\n"
        "                        gAud.diag->skew_min, gAud.diag->skew_max,\n"
        "                        gAud.diag->io_tc, gAud.diag->io_pri);\n"
        "            }\n"
        "            next_stat = t + ((dispOff && gAud.out_running == 0U) ? 60000000000ULL : 10000000000ULL);\n"
        "        }\n"
        "        if (gAud.out_running != 0U) {\n"
        "            IOSleep(2U);\n"
        "        } else {\n"
        "            audioWaitIdleMs(150U);\n"
        "        }",
        "Tb375fcAudio v20as idle amp power-down + skip DL2 zero-pump + event-driven 150ms idle sleep",
    )
    fixed_aud = replace_exact(
        fixed_aud,
        "    if (selector == ShengAudioStartOutput) {\n"
        "        __atomic_store_n(&gAud.out_req, 1U, __ATOMIC_RELEASE);\n"
        "        return 0;\n"
        "    }\n"
        "    if (selector == ShengAudioStopOutput) {\n"
        "        __atomic_store_n(&gAud.out_req, 2U, __ATOMIC_RELEASE);\n"
        "        return 0;\n"
        "    }",
        "    if (selector == ShengAudioStartOutput) {\n"
        "        __atomic_store_n(&gAud.out_req, 1U, __ATOMIC_RELEASE);\n"
        "        __atomic_store_n(&gAud.wake_flag, 1U, __ATOMIC_RELEASE);\n"
        "        thread_wakeup(reinterpret_cast<event_t>(&gAud.wake_flag));\n"
        "        return 0;\n"
        "    }\n"
        "    if (selector == ShengAudioStopOutput) {\n"
        "        __atomic_store_n(&gAud.out_req, 2U, __ATOMIC_RELEASE);\n"
        "        __atomic_store_n(&gAud.wake_flag, 1U, __ATOMIC_RELEASE);\n"
        "        thread_wakeup(reinterpret_cast<event_t>(&gAud.wake_flag));\n"
        "        return 0;\n"
        "    }",
        "Tb375fcAudio v20as immediate thread_wakeup from sheng_audio_request",
    )
    aud_src = audio_iso_dir / "Tb375fcAudio.cpp"
    aud_src.write_text(fixed_aud)
    aud_o = audio_iso_dir / "Tb375fcAudio.o"
    aud_cmd, aud_cwd = aud_mod.build_compile_cmd(s4, aud_src, aud_o)
    res = subprocess.run(aud_cmd, cwd=aud_cwd, capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for isolated Tb375fcAudio.cpp:\n{res.stderr}\n{res.stdout}")
    s4.KERNEL_TARGET.check_object(aud_o.read_bytes(), aud_o.name)
    audio_arc = KDRV_DIR / "libTb375fcAudio.nativemali.a"
    audio_arc.unlink(missing_ok=True)
    subprocess.run([
        str(LLVM_BIN / "llvm-ar"), "rcs", str(audio_arc),
        str(audio_m9_dir / "ShengAudioService.late.o"),
        str(aud_o),
        str(audio_m9_dir / "Tb375fcAudioProbeGlue.o"),
    ], check=True)
    oh_aud = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(audio_arc)], text=True)
    assert "__mod_init_func" not in oh_aud, "Audio archive must have 0 __mod_init_func sections!"
    print(f"[1n/4] Compiled isolated v20as {audio_arc.name} ({audio_arc.stat().st_size:,} B, 4x AW883xx IDLE_PD + event-driven 150ms idle)", flush=True)

    # 1o. v20as: Isolated Tb375fcPower.o (kdriver/power-iso/Tb375fcPower.cpp):
    #     Record each 10s battery sample into a 64-entry ring buffer and export
    #     tb375fc_power_dump_history() (triggered via @@TB375FC_PWR:LOG@@) with live mW calculation!
    pwr_base_dir = BRINGUP / "m2c-base/drivers/power"
    pwr_iso_dir = KDRV_DIR / "power-iso"
    pwr_iso_dir.mkdir(parents=True, exist_ok=True)
    orig_pwr = (pwr_base_dir / "Tb375fcPower.cpp").read_text()
    fixed_pwr = replace_exact(
        orig_pwr,
        "extern void clock_get_calendar_microtime(clock_sec_t *secs, clock_usec_t *microsecs);\n}",
        "extern void clock_get_calendar_microtime(clock_sec_t *secs, clock_usec_t *microsecs);\n"
        "extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak));\n"
        "void tb375fc_power_dump_history(void);\n}",
        "Tb375fcPower v20as declare weak gTb375fcDisplayOff and tb375fc_power_dump_history",
    )
    fixed_pwr = replace_exact(
        fixed_pwr,
        "static AppleSmartBattery *g_battery = nullptr;\n",
        "static AppleSmartBattery *g_battery = nullptr;\n"
        "struct Tb375fcPwrSample {\n"
        "    uint32_t uptime_s;\n"
        "    uint8_t  pwr;\n"
        "    uint8_t  soc;\n"
        "    uint8_t  disp_off;\n"
        "    uint8_t  pad;\n"
        "    uint16_t vbat_mv;\n"
        "    int16_t  ibat_ma;\n"
        "    uint16_t temp_dk;\n"
        "};\n"
        "static constexpr uint32_t kPwrHistCap = 64U;\n"
        "static Tb375fcPwrSample g_pwr_hist[kPwrHistCap] = {};\n"
        "static volatile uint32_t g_pwr_hist_head = 0U;\n"
        "static volatile uint32_t g_pwr_hist_count = 0U;\n"
        "extern \"C\" void tb375fc_power_dump_history(void) {\n"
        "    const uint32_t head = __atomic_load_n(&g_pwr_hist_head, __ATOMIC_ACQUIRE);\n"
        "    const uint32_t cnt  = __atomic_load_n(&g_pwr_hist_count, __ATOMIC_ACQUIRE);\n"
        "    const uint32_t n    = (cnt > kPwrHistCap) ? kPwrHistCap : cnt;\n"
        "    kprintf(\"[tb375fc-pwr-hist] BEGIN count=%u total=%u\\n\", n, head);\n"
        "    for (uint32_t i = 0; i < n; ++i) {\n"
        "        const uint32_t slot = (head - n + i) & (kPwrHistCap - 1U);\n"
        "        const Tb375fcPwrSample s = g_pwr_hist[slot];\n"
        "        const int32_t mw = (static_cast<int32_t>(s.vbat_mv) * static_cast<int32_t>(s.ibat_ma)) / 1000;\n"
        "        kprintf(\"[tb375fc-pwr-hist] #%02u t=%us pwr=%u disp_off=%u soc=%u%% vbat=%umV ibat=%dmA p=%dmW temp=%udK\\n\",\n"
        "                i, s.uptime_s, (unsigned)s.pwr, (unsigned)s.disp_off, (unsigned)s.soc,\n"
        "                (unsigned)s.vbat_mv, (int)s.ibat_ma, (int)mw, (unsigned)s.temp_dk);\n"
        "    }\n"
        "    kprintf(\"[tb375fc-pwr-hist] END\\n\");\n"
        "}\n",
        "Tb375fcPower v20as add 64-entry battery history ring buffer and tb375fc_power_dump_history",
    )
    fixed_pwr = replace_exact(
        fixed_pwr,
        "        bool is_charging = ext && ((chg_st == 4U) || (chg_st == 3U) || (ibat > 10)) && (soc < 100U);\n"
        "        tb375fc_ensure_battery_service(soc, vbat, ibat, temp_dk, cycles, ext, is_charging, aicr_ma);",
        "        bool is_charging = ext && ((chg_st == 4U) || (chg_st == 3U) || (ibat > 10)) && (soc < 100U);\n"
        "        {\n"
        "            uint64_t up_t = 0, up_ns = 0;\n"
        "            clock_get_uptime(&up_t);\n"
        "            absolutetime_to_nanoseconds(up_t, &up_ns);\n"
        "            const uint8_t d_off = (&gTb375fcDisplayOff != nullptr &&\n"
        "                                   __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u) ? 1U : 0U;\n"
        "            const uint32_t h = g_pwr_hist_head;\n"
        "            const uint32_t idx = h & (kPwrHistCap - 1U);\n"
        "            g_pwr_hist[idx].uptime_s = static_cast<uint32_t>(up_ns / 1000000000ULL);\n"
        "            g_pwr_hist[idx].pwr      = ext ? 1U : 0U;\n"
        "            g_pwr_hist[idx].soc      = static_cast<uint8_t>(soc > 100U ? 100U : soc);\n"
        "            g_pwr_hist[idx].disp_off = d_off;\n"
        "            g_pwr_hist[idx].pad      = 0U;\n"
        "            g_pwr_hist[idx].vbat_mv  = vbat;\n"
        "            g_pwr_hist[idx].ibat_ma  = ibat;\n"
        "            g_pwr_hist[idx].temp_dk  = static_cast<uint16_t>(temp_dk);\n"
        "            __atomic_store_n(&g_pwr_hist_head, h + 1U, __ATOMIC_RELEASE);\n"
        "            if (g_pwr_hist_count < kPwrHistCap) {\n"
        "                __atomic_store_n(&g_pwr_hist_count, g_pwr_hist_count + 1U, __ATOMIC_RELEASE);\n"
        "            }\n"
        "        }\n"
        "        tb375fc_ensure_battery_service(soc, vbat, ibat, temp_dk, cycles, ext, is_charging, aicr_ma);",
        "Tb375fcPower v20as record every 10s sample into 64-entry battery ring buffer",
    )
    pwr_iso_src = pwr_iso_dir / "Tb375fcPower.cpp"
    pwr_iso_src.write_text(fixed_pwr)
    pwr_iso_obj = pwr_iso_dir / "Tb375fcPower.o"
    pwr_cmd = json.loads((pwr_base_dir / "Tb375fcPower.command.json").read_text())
    pwr_cmd = [
        str(pwr_iso_src) if tok.endswith("/Tb375fcPower.cpp")
        else str(pwr_iso_obj) if tok.endswith("/Tb375fcPower.o")
        else tok
        for tok in pwr_cmd
    ]
    res = subprocess.run(pwr_cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for isolated Tb375fcPower.cpp:\n{res.stderr}\n{res.stdout}")
    print(f"[1o/4] Compiled isolated v20as {pwr_iso_obj.name} ({pwr_iso_obj.stat().st_size:,} B, 64-entry battery history + @@TB375FC_PWR:LOG@@)", flush=True)

    # 1p. v20as: Isolated subr_log.o (kdriver/cdc-iso/):
    #     - Adaptive CDC poll backoff: 1ms when RX/TX active (<200ms) or first 15s of boot,
    #       15ms when screen-ON idle, 60ms when gTb375fcDisplayOff != 0 or USB !configured,
    #       with 1s wall-time TOPRGU WDT petting!
    #     - Add @@TB375FC_PWR:LOG@@ (calls weak tb375fc_power_dump_history()) and
    #       @@TB375FC_DSI:SLEEP1@@ / @@TB375FC_DSI:SLEEP0@@ (calls weak tb375fc_dsi_set_sleep_mode()).
    cdc_iso_dir = KDRV_DIR / "cdc-iso"
    cdc_iso_dir.mkdir(parents=True, exist_ok=True)
    for cdc_f in (M2D / "usb-cdc").iterdir():
        if cdc_f.is_file():
            shutil.copy2(cdc_f, cdc_iso_dir / cdc_f.name)
    orig_cdc_inc = (M2D / "usb-cdc/tb375fc-cdc-xnu.inc").read_text()
    fixed_cdc_inc = replace_exact(
        orig_cdc_inc,
        "static volatile uint32_t tb375fc_dsi_req;\n"
        "static size_t tb375fc_dsi_match_idx;\n"
        "static const char tb375fc_dsi_prefix[] = \"@@TB375FC_DSI:\";\n"
        "static uint8_t tb375fc_dsi_capturing;\n"
        "static char tb375fc_dsi_argbuf[16];\n"
        "static size_t tb375fc_dsi_arglen;\n"
        "static const char tb375fc_fb_magic[20] = \"@@TB375FC_FASTBOOT@@\";",
        "static volatile uint32_t tb375fc_dsi_req;\n"
        "static volatile uint32_t tb375fc_dsi_sleep_req;\n"
        "static size_t tb375fc_dsi_match_idx;\n"
        "static const char tb375fc_dsi_prefix[] = \"@@TB375FC_DSI:\";\n"
        "static uint8_t tb375fc_dsi_capturing;\n"
        "static char tb375fc_dsi_argbuf[16];\n"
        "static size_t tb375fc_dsi_arglen;\n"
        "static volatile uint32_t tb375fc_pwr_log_req;\n"
        "static size_t tb375fc_pwrlog_match_idx;\n"
        "static const char tb375fc_pwrlog_magic[] = \"@@TB375FC_PWR:LOG@@\";\n"
        "static volatile uint32_t tb375fc_cdc_rx_seq;\n"
        "static const char tb375fc_fb_magic[20] = \"@@TB375FC_FASTBOOT@@\";\n"
        "extern volatile uint32_t gTb375fcDisplayOff __attribute__((weak_import));",
        "tb375fc-cdc-xnu.inc v20as add PWR:LOG, DSI:SLEEP1/0, rx_seq, and weak gTb375fcDisplayOff",
    )
    fixed_cdc_inc = replace_exact(
        fixed_cdc_inc,
        "    uint32_t h = __atomic_load_n(&tb375fc_cdc_rx_head, __ATOMIC_RELAXED);\n"
        "    uint32_t t = __atomic_load_n(&tb375fc_cdc_rx_tail, __ATOMIC_ACQUIRE);",
        "    if (length > 0u) {\n"
        "        __atomic_add_fetch(&tb375fc_cdc_rx_seq, 1u, __ATOMIC_RELEASE);\n"
        "    }\n"
        "    uint32_t h = __atomic_load_n(&tb375fc_cdc_rx_head, __ATOMIC_RELAXED);\n"
        "    uint32_t t = __atomic_load_n(&tb375fc_cdc_rx_tail, __ATOMIC_ACQUIRE);",
        "tb375fc-cdc-xnu.inc v20as bump rx_seq on every CDC RX chunk",
    )
    fixed_cdc_inc = replace_exact(
        fixed_cdc_inc,
        "        if (tb375fc_dsi_capturing) {\n"
        "            if (b == '@' && tb375fc_dsi_arglen > 0u && tb375fc_dsi_argbuf[tb375fc_dsi_arglen - 1u] == '@') {\n"
        "                if (tb375fc_dsi_arglen >= 2u) {\n"
        "                    __atomic_store_n(&tb375fc_dsi_req, (uint32_t)(uint8_t)tb375fc_dsi_argbuf[0], __ATOMIC_RELEASE);\n"
        "                }\n"
        "                tb375fc_dsi_capturing = 0u;\n"
        "                tb375fc_dsi_arglen = 0u;\n"
        "            } else if (tb375fc_dsi_arglen + 1u < sizeof(tb375fc_dsi_argbuf) &&\n"
        "                       ((b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || b == '@')) {\n"
        "                tb375fc_dsi_argbuf[tb375fc_dsi_arglen++] = (char)b;\n"
        "            } else {\n"
        "                tb375fc_dsi_capturing = 0u;\n"
        "                tb375fc_dsi_arglen = 0u;\n"
        "            }\n"
        "        } else if (b == (uint8_t)tb375fc_dsi_prefix[tb375fc_dsi_match_idx]) {\n"
        "            if (++tb375fc_dsi_match_idx == sizeof(tb375fc_dsi_prefix) - 1u) {\n"
        "                tb375fc_dsi_match_idx = 0u;\n"
        "                tb375fc_dsi_capturing = 1u;\n"
        "                tb375fc_dsi_arglen = 0u;\n"
        "            }\n"
        "        } else {\n"
        "            tb375fc_dsi_match_idx = (b == '@') ? 1u : 0u;\n"
        "        }",
        "        if (tb375fc_dsi_capturing) {\n"
        "            if (b == '@' && tb375fc_dsi_arglen > 0u && tb375fc_dsi_argbuf[tb375fc_dsi_arglen - 1u] == '@') {\n"
        "                if (tb375fc_dsi_arglen == 7u && memcmp(tb375fc_dsi_argbuf, \"SLEEP1\", 6u) == 0) {\n"
        "                    __atomic_store_n(&tb375fc_dsi_sleep_req, 2u, __ATOMIC_RELEASE);\n"
        "                } else if (tb375fc_dsi_arglen == 7u && memcmp(tb375fc_dsi_argbuf, \"SLEEP0\", 6u) == 0) {\n"
        "                    __atomic_store_n(&tb375fc_dsi_sleep_req, 1u, __ATOMIC_RELEASE);\n"
        "                } else if (tb375fc_dsi_arglen >= 2u) {\n"
        "                    __atomic_store_n(&tb375fc_dsi_req, (uint32_t)(uint8_t)tb375fc_dsi_argbuf[0], __ATOMIC_RELEASE);\n"
        "                }\n"
        "                tb375fc_dsi_capturing = 0u;\n"
        "                tb375fc_dsi_arglen = 0u;\n"
        "            } else if (tb375fc_dsi_arglen + 1u < sizeof(tb375fc_dsi_argbuf) &&\n"
        "                       ((b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || b == '@')) {\n"
        "                tb375fc_dsi_argbuf[tb375fc_dsi_arglen++] = (char)b;\n"
        "            } else {\n"
        "                tb375fc_dsi_capturing = 0u;\n"
        "                tb375fc_dsi_arglen = 0u;\n"
        "            }\n"
        "        } else if (b == (uint8_t)tb375fc_dsi_prefix[tb375fc_dsi_match_idx]) {\n"
        "            if (++tb375fc_dsi_match_idx == sizeof(tb375fc_dsi_prefix) - 1u) {\n"
        "                tb375fc_dsi_match_idx = 0u;\n"
        "                tb375fc_dsi_capturing = 1u;\n"
        "                tb375fc_dsi_arglen = 0u;\n"
        "            }\n"
        "        } else if (b == '@') {\n"
        "            tb375fc_dsi_match_idx = (tb375fc_dsi_match_idx >= 1u &&\n"
        "                tb375fc_dsi_prefix[tb375fc_dsi_match_idx - 1u] == '@') ? 2u : 1u;\n"
        "        } else {\n"
        "            tb375fc_dsi_match_idx = 0u;\n"
        "        }\n"
        "        if (b == (uint8_t)tb375fc_pwrlog_magic[tb375fc_pwrlog_match_idx]) {\n"
        "            if (++tb375fc_pwrlog_match_idx == sizeof(tb375fc_pwrlog_magic) - 1u) {\n"
        "                tb375fc_pwrlog_match_idx = 0u;\n"
        "                __atomic_store_n(&tb375fc_pwr_log_req, 1u, __ATOMIC_RELEASE);\n"
        "            }\n"
        "        } else if (b == '@') {\n"
        "            tb375fc_pwrlog_match_idx = (tb375fc_pwrlog_match_idx >= 1u &&\n"
        "                tb375fc_pwrlog_magic[tb375fc_pwrlog_match_idx - 1u] == '@') ? 2u : 1u;\n"
        "        } else {\n"
        "            tb375fc_pwrlog_match_idx = 0u;\n"
        "        }",
        "tb375fc-cdc-xnu.inc v20as parse @@TB375FC_DSI:SLEEP1/0@@ and @@TB375FC_PWR:LOG@@",
    )
    fixed_cdc_inc = replace_exact(
        fixed_cdc_inc,
        "    uint32_t loops = 0;\n"
        "    tb375fc_qr_refresh(1);\n"
        "    for (;;) {\n"
        "        if ((loops++ & 0xfu) == 0u) {\n"
        "            tb375fc_wdt_pet();\n"
        "        }\n"
        "        if ((loops % 700u) == 0u) {\n"
        "            tb375fc_qr_refresh(0);\n"
        "        }\n"
        "        tb375fc_cdc_poll_locked_step();\n"
        "        if (__atomic_load_n(&tb375fc_fastboot_req, __ATOMIC_ACQUIRE)) {\n"
        "            tb375fc_do_reboot_bootloader();\n"
        "        }\n"
        "        if (__atomic_exchange_n(&tb375fc_snap_req, 0u, __ATOMIC_ACQ_REL)) {\n"
        "            tb375fc_do_fb_snap();\n"
        "        }\n"
        "        uint32_t dsi_cmd = __atomic_exchange_n(&tb375fc_dsi_req, 0u, __ATOMIC_ACQ_REL);\n"
        "        if (dsi_cmd) {\n"
        "            extern void tb375fc_dsi_control(uint32_t cmd) __attribute__((weak_import));\n"
        "            if (&tb375fc_dsi_control) {\n"
        "                tb375fc_dsi_control(dsi_cmd);\n"
        "            }\n"
        "        }\n"
        "        {\n"
        "            uint32_t t = __atomic_load_n(&tb375fc_cdc_rx_tail, __ATOMIC_RELAXED);\n"
        "            uint32_t h = __atomic_load_n(&tb375fc_cdc_rx_head, __ATOMIC_ACQUIRE);\n"
        "            for (unsigned n = 0; n < 64u && t != h; ++n) {\n"
        "                char ch = (char)tb375fc_cdc_rx_buf[t & (sizeof(tb375fc_cdc_rx_buf) - 1u)];\n"
        "                if (!tb375fc_km_try_cinput(ch)) {\n"
        "                    break;\n"
        "                }\n"
        "                ++t;\n"
        "            }\n"
        "            __atomic_store_n(&tb375fc_cdc_rx_tail, t, __ATOMIC_RELEASE);\n"
        "        }\n"
        "        delay_for_interval(1, NSEC_PER_MSEC);\n"
        "    }",
        "    uint64_t last_act_ns = 0ULL;\n"
        "    uint64_t last_wdt_ns = 0ULL;\n"
        "    uint32_t prev_rx_seq = 0u;\n"
        "    uint64_t prev_tx_cur = 0ULL;\n"
        "    tb375fc_qr_refresh(1);\n"
        "    tb375fc_wdt_pet();\n"
        "    for (;;) {\n"
        "        uint64_t now_t = 0ULL, now_ns = 0ULL;\n"
        "        clock_get_uptime(&now_t);\n"
        "        absolutetime_to_nanoseconds(now_t, &now_ns);\n"
        "        if (last_wdt_ns == 0ULL || now_ns >= last_wdt_ns + 1000000000ULL) {\n"
        "            tb375fc_wdt_pet();\n"
        "            last_wdt_ns = now_ns;\n"
        "        }\n"
        "        tb375fc_cdc_poll_locked_step();\n"
        "        if (__atomic_load_n(&tb375fc_fastboot_req, __ATOMIC_ACQUIRE)) {\n"
        "            tb375fc_do_reboot_bootloader();\n"
        "        }\n"
        "        if (__atomic_exchange_n(&tb375fc_snap_req, 0u, __ATOMIC_ACQ_REL)) {\n"
        "            last_act_ns = now_ns;\n"
        "            tb375fc_do_fb_snap();\n"
        "        }\n"
        "        if (__atomic_exchange_n(&tb375fc_pwr_log_req, 0u, __ATOMIC_ACQ_REL)) {\n"
        "            last_act_ns = now_ns;\n"
        "            extern void tb375fc_power_dump_history(void) __attribute__((weak_import));\n"
        "            if (&tb375fc_power_dump_history) {\n"
        "                tb375fc_power_dump_history();\n"
        "            }\n"
        "        }\n"
        "        uint32_t dsi_slp = __atomic_exchange_n(&tb375fc_dsi_sleep_req, 0u, __ATOMIC_ACQ_REL);\n"
        "        if (dsi_slp) {\n"
        "            last_act_ns = now_ns;\n"
        "            extern void tb375fc_dsi_set_sleep_mode(uint32_t on) __attribute__((weak_import));\n"
        "            if (&tb375fc_dsi_set_sleep_mode) {\n"
        "                tb375fc_dsi_set_sleep_mode(dsi_slp == 2u ? 1u : 0u);\n"
        "            }\n"
        "        }\n"
        "        uint32_t dsi_cmd = __atomic_exchange_n(&tb375fc_dsi_req, 0u, __ATOMIC_ACQ_REL);\n"
        "        if (dsi_cmd) {\n"
        "            last_act_ns = now_ns;\n"
        "            extern void tb375fc_dsi_control(uint32_t cmd) __attribute__((weak_import));\n"
        "            if (&tb375fc_dsi_control) {\n"
        "                tb375fc_dsi_control(dsi_cmd);\n"
        "            }\n"
        "        }\n"
        "        {\n"
        "            uint32_t t = __atomic_load_n(&tb375fc_cdc_rx_tail, __ATOMIC_RELAXED);\n"
        "            uint32_t h = __atomic_load_n(&tb375fc_cdc_rx_head, __ATOMIC_ACQUIRE);\n"
        "            for (unsigned n = 0; n < 64u && t != h; ++n) {\n"
        "                char ch = (char)tb375fc_cdc_rx_buf[t & (sizeof(tb375fc_cdc_rx_buf) - 1u)];\n"
        "                if (!tb375fc_km_try_cinput(ch)) {\n"
        "                    break;\n"
        "                }\n"
        "                ++t;\n"
        "            }\n"
        "            __atomic_store_n(&tb375fc_cdc_rx_tail, t, __ATOMIC_RELEASE);\n"
        "        }\n"
        "        const uint32_t cur_rx_seq = __atomic_load_n(&tb375fc_cdc_rx_seq, __ATOMIC_ACQUIRE);\n"
        "        const uint64_t cur_tx_cur = tb375fc_cdc_board.service.tx.cursor;\n"
        "        const int can_tx = cdc_can_send(&tb375fc_cdc_board.service.control.protocol.acm);\n"
        "        const int tx_busy = (cur_tx_cur != prev_tx_cur) ||\n"
        "                            (tb375fc_cdc_board.service.tx.pending != 0u) ||\n"
        "                            (can_tx && cur_tx_cur < tb375fc_cdc_klog.written);\n"
        "        if (cur_rx_seq != prev_rx_seq || tx_busy) {\n"
        "            prev_rx_seq = cur_rx_seq;\n"
        "            prev_tx_cur = cur_tx_cur;\n"
        "            last_act_ns = now_ns;\n"
        "        }\n"
        "        const int disp_off = (&gTb375fcDisplayOff != NULL &&\n"
        "                              __atomic_load_n(&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);\n"
        "        const int usb_cfg = (tb375fc_cdc_board.configured != 0u);\n"
        "        uint32_t sleep_ms;\n"
        "        if (now_ns < 15000000000ULL || (last_act_ns != 0ULL && now_ns <= last_act_ns + 200000000ULL)) {\n"
        "            sleep_ms = 1u;\n"
        "        } else if (disp_off || !usb_cfg) {\n"
        "            sleep_ms = 60u;\n"
        "        } else {\n"
        "            sleep_ms = 15u;\n"
        "        }\n"
        "        delay_for_interval(sleep_ms, NSEC_PER_MSEC);\n"
        "    }",
        "tb375fc-cdc-xnu.inc v20as adaptive 1/15/60ms poll backoff + 1s wall-time WDT pet + PWR:LOG/DSI:SLEEP dispatch",
    )
    (cdc_iso_dir / "tb375fc-cdc-xnu.inc").write_text(fixed_cdc_inc)
    cdc_subr_src = cdc_iso_dir / "subr_log.c"
    shutil.copy2(M2D / "xnu-src/bsd/kern/subr_log.c", cdc_subr_src)
    cdc_subr_obj = cdc_iso_dir / "subr_log.o"
    subr_rec = m2c.load_compile_record("bsd/DEVELOPMENT/subr_log.o.json")
    m2c.compile_from_record(subr_rec, cdc_subr_src, cdc_subr_obj, prepend_flags=["-I", str(cdc_iso_dir)])
    print(f"[1p/4] Compiled isolated v20as {cdc_subr_obj.name} ({cdc_subr_obj.stat().st_size:,} B, adaptive 1/15/60ms CDC + PWR:LOG + DSI:SLEEP1/0)", flush=True)

    # 3. Link isolated native kernel using recorded m2d link command (swapping mali/audio archives + IOBMD + kern_exec + IOPMrootDomain + sched_prim + subr_log + Tb375fcPower + output)
    base_fl = (M2D / "link.filelist").read_text().splitlines()
    old_iobmd_line = str(M2D / "xnu-objs/IOBufferMemoryDescriptor.cpo")
    old_kexec_line = str(M2D / "xnu-objs/kern_exec.o")
    old_ipck_line = str(M2D / "xnu-objs/ipc_kobject.o")
    old_sp_line = str(M2D / "xnu-objs/sched_prim.o")
    old_subr_line = str(M2D / "xnu-objs/subr_log.o")
    old_pwr_line = str(BRINGUP / "m2c-base/drivers/power/Tb375fcPower.o")
    old_iopm_matches = [l for l in base_fl if l.endswith("/iokit/DEVELOPMENT/IOPMrootDomain.cpo")]
    assert base_fl.count(old_iobmd_line) == 1, f"Expected 1 IOBMD entry in link.filelist, got {base_fl.count(old_iobmd_line)}"
    assert base_fl.count(old_kexec_line) == 1, f"Expected 1 kern_exec entry in link.filelist, got {base_fl.count(old_kexec_line)}"
    assert base_fl.count(old_ipck_line) == 1, f"Expected 1 ipc_kobject entry in link.filelist, got {base_fl.count(old_ipck_line)}"
    assert base_fl.count(old_sp_line) == 1, f"Expected 1 sched_prim entry in link.filelist, got {base_fl.count(old_sp_line)}"
    assert base_fl.count(old_subr_line) == 1, f"Expected 1 subr_log entry in link.filelist, got {base_fl.count(old_subr_line)}"
    assert base_fl.count(old_pwr_line) == 1, f"Expected 1 Tb375fcPower entry in link.filelist, got {base_fl.count(old_pwr_line)}"
    assert len(old_iopm_matches) == 1, f"Expected 1 IOPMrootDomain entry in link.filelist, got {len(old_iopm_matches)}"
    old_iopm_line = old_iopm_matches[0]
    iso_fl = KDRV_DIR / "link.filelist"
    iso_fl.write_text("\n".join(
        str(iobmd_obj) if l == old_iobmd_line
        else str(kexec_obj) if l == old_kexec_line
        else str(ipck_obj) if l == old_ipck_line
        else str(sp_iso_obj) if l == old_sp_line
        else str(cdc_subr_obj) if l == old_subr_line
        else str(pwr_iso_obj) if l == old_pwr_line
        else str(iopm_obj) if l == old_iopm_line
        else l
        for l in base_fl
    ) + "\n")

    base_cmd = json.loads((M2D / "native-ipados27-m2d-command.json").read_text())
    out_macho = KDRV_DIR / "native-ipados27-nativemali.macho"
    new_cmd = []
    swapped_mali = False
    swapped_gop = False
    swapped_wifi = False
    swapped_bt = False
    swapped_bl = False
    swapped_touch = False
    swapped_stor = False
    swapped_armcpu = False
    swapped_audio = False
    swapped_out = False
    swapped_fl = False
    i = 0
    while i < len(base_cmd):
        tok = base_cmd[i]
        if tok == "-o" and i + 1 < len(base_cmd):
            new_cmd.extend(["-o", str(out_macho)])
            swapped_out = True
            i += 2
            continue
        if "libTb375fcMali.m5.a" in tok:
            new_cmd.append("-Wl,-force_load," + str(out_arc))
            swapped_mali = True
        elif "libGopFramebuffer.m3.a" in tok:
            new_cmd.append("-Wl,-force_load," + str(gop_arc))
            swapped_gop = True
        elif "libTb375fcWifi.m6.a" in tok:
            new_cmd.append("-Wl,-force_load," + str(wifi_arc))
            swapped_wifi = True
        elif "libTb375fcBluetooth.m8.a" in tok:
            new_cmd.append("-Wl,-force_load," + str(bt_arc))
            swapped_bt = True
        elif "libTb375fcBacklight.m7.a" in tok:
            new_cmd.append("-Wl,-force_load," + str(bl_arc))
            swapped_bl = True
        elif "libTb375fcTouch.m4.a" in tok:
            new_cmd.append("-Wl,-force_load," + str(touch_arc))
            swapped_touch = True
        elif "libTb375fcIpadosStorage.a" in tok:
            new_cmd.append("-Wl,-force_load," + str(stor_arc))
            swapped_stor = True
        elif "libArmCpu.a" in tok:
            new_cmd.append("-Wl,-force_load," + str(armcpu_arc))
            swapped_armcpu = True
        elif "libTb375fcAudio.m9.a" in tok:
            new_cmd.append("-Wl,-force_load," + str(audio_arc))
            swapped_audio = True
        elif tok.startswith("-Wl,-filelist,") and tok.endswith("/m2d-root/link.filelist"):
            new_cmd.append("-Wl,-filelist," + str(iso_fl))
            swapped_fl = True
        else:
            new_cmd.append(tok)
        i += 1
    assert swapped_mali and swapped_gop and swapped_wifi and swapped_bt and swapped_bl and swapped_touch and swapped_stor and swapped_armcpu and swapped_audio and swapped_out and swapped_fl, (
        f"Failed swap: mali={swapped_mali} gop={swapped_gop} wifi={swapped_wifi} bt={swapped_bt} bl={swapped_bl} touch={swapped_touch} stor={swapped_stor} armcpu={swapped_armcpu} audio={swapped_audio} out={swapped_out} fl={swapped_fl}"
    )

    link_log = KDRV_DIR / "link.log"
    with link_log.open("w") as lf:
        r = subprocess.run(new_cmd, cwd=k_mod.OBJ_DIR, stdout=lf, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        raise SystemExit("Kernel link failed:\n" + link_log.read_text()[-4000:])
    print(f"[3/4] Linked {out_macho.name} ({out_macho.stat().st_size:,} B)", flush=True)

    # 4. Prelink fileset + diag patch + DarwinBoot ParseKernel audit
    profile = tomllib.loads((UPSTREAM / "profiles/os/ipados-27.0.1-24A446/profile.toml").read_text())
    spec = profile["kernel"]["prelink"]
    roots = list(spec["roots"])
    native_img = k_mod.Image(out_macho.read_bytes())
    dyn_syms = k_mod.collect_syms(native_img, {"_thread_tid", "_thread_set_allocation_name"})
    assert len(dyn_syms) == 2

    out_fileset = KDRV_DIR / "ipados27-nativemali-fileset.macho"
    out_report = KDRV_DIR / "ipados27-nativemali-fileset.json"
    map_path = KDRV_DIR / "ipados27-nativemali-fileset.map.json"
    tool = k_mod.CPU_MATCH_PRELINK / "emit_prelink.py"
    pcmd = [
        sys.executable, str(tool),
        "--kernel", str(out_macho),
        "--prelinked", str(KC_PATH),
        f"--slide={spec['slide']}",
    ]
    for rname in roots:
        pcmd.extend(["--root", rname])
    pcmd.extend([
        "--early-security-init", spec["early_security_init"],
        "--fileset-reference", str(k_mod.FILESET_REF),
        "--allow-missing",
        "--output", str(out_fileset),
    ])
    for p in (out_fileset, out_report, map_path):
        p.unlink(missing_ok=True)
    with (KDRV_DIR / "prelink-pass1.log").open("w") as lf:
        subprocess.run(pcmd, cwd=KDRV_DIR, stdout=lf, stderr=subprocess.STDOUT, check=True)

    m = json.loads(map_path.read_text())
    m["functions"]["0xfffffe000ad94128"] = {
        "native": hex(dyn_syms["_thread_tid"]), "name": "_thread_tid", "addend": 0, "how": "reviewed-thread-tid",
    }
    m["functions"]["0xfffffe000ad94e9c"] = {
        "native": hex(dyn_syms["_thread_set_allocation_name"]), "name": "_thread_set_allocation_name", "addend": 0,
        "how": "reviewed-thread-set-allocation-name",
    }
    map_path.write_text(json.dumps(m, indent=2) + "\n")
    out_fileset.unlink(missing_ok=True)
    with (KDRV_DIR / "prelink.log").open("w") as lf:
        subprocess.run(pcmd, cwd=KDRV_DIR, stdout=lf, stderr=subprocess.STDOUT, check=True)

    diag_macho = KDRV_DIR / "ipados27-nativemali-diag.macho"
    shutil.copyfile(out_fileset, diag_macho)
    tmp_dir = KDRV_DIR / "tmp"
    tmp_dir.mkdir(exist_ok=True)
    env = dict(os.environ, TMPDIR=str(tmp_dir))
    subprocess.run(
        [sys.executable, str(M2D / "patch-ipados27-diag-nobar.py"), str(diag_macho), "--uefi", str(k_mod.UEFI_MU_SILICIUM)],
        env=env, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    subprocess.run(
        [str(WORKSPACE / ".tools/venv/bin/python"), str(UPSTREAM / "drivers/DarwinBoot/Test/test-kernel-parser.py"), str(diag_macho)],
        check=True,
    )
    h = sha256_file(diag_macho)
    print(f"[4/4] PASS: {diag_macho} ({diag_macho.stat().st_size:,} B, sha256={h})", flush=True)


if __name__ == "__main__":
    main()

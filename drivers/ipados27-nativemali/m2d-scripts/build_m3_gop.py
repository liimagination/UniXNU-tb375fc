#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build M3 GopFramebuffer archive (m2d-root/gop-m3/libGopFramebuffer.m3.a) for TB375FC iPadOS 27.0.1 (24A446).

Fixes two bugs in the Stage-4 GopFramebuffer build without modifying stage4-drivers/:
  1. Complete IOMobileFramebufferLegacy base-slot inheritance (all 13 slots in 0..167 overridden by 24A446
     IOMobileGraphicsFamily, adding missing init, setProperties, systemWillShutdown, probe, getWorkLoop)
     with a strict assertion that ZERO IOMobileGraphicsFamily vtable slots fall through to IOService.
  2. Proper OSMetaClass::preModLoad / postModLoad around legacy_disp_mod_init() + gop_pres_mod_init()
     so NativeLegacyDisplay::gMetaClass.className is promoted from raw C-string to OSSymbol.
"""
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BRINGUP = HERE.parent
WORKSPACE = BRINGUP.parents[1]
STAGE4_DIR = BRINGUP / "stage4-drivers"
STAGE4_GOP = STAGE4_DIR / "kexts/GopFramebuffer"
OUT_DIR = HERE / "gop-m3"
MACOS_BASE = WORKSPACE / "local-artifacts/macos27-firstboot"
UPSTREAM = MACOS_BASE / "upstream"
KC_PATH = WORKSPACE / "UniXNU/out/ipsw/24A446/kernelcache.decompressed"


def load_stage4():
    spec = importlib.util.spec_from_file_location("stage4_builder", STAGE4_DIR / "build-stage4-drivers.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def replace_once(text: str, old: str, new: str, label: str) -> str:
    cnt = text.count(old)
    assert cnt == 1, f"{label}: expected 1 match, got {cnt}"
    return text.replace(old, new, 1)


def main():
    s4 = load_stage4()
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    kc = s4.Image(KC_PATH.read_bytes())
    orig_classes = json.loads(s4.ORIG_CLASSES_PATH.read_text())
    info = orig_classes["classes"]["IOMobileFramebufferLegacy"]

    # 1. Generate complete OriginalLegacyFramebufferABI.h with:
    #    - ALL 5 missing IOService overrides (init, setProperties, systemWillShutdown, probe, getWorkLoop)
    #    - NATIVE_LEGACY_DEFAULT_SURFACE=1 (installDefaultSurface -> 24A446 IOSurfaceRoot::createSurface @ 0xfffffe000a444a68, stored at [this + 0x1b58])
    #    - NATIVE_LEGACY_CANCEL_SWAPS=1 (slot 366 cancelSwapsAfterTimeout)
    base_hdr = (STAGE4_GOP / "OriginalLegacyFramebufferABI.h").read_text()
    full_hdr = replace_once(
        base_hdr,
        "static constexpr unsigned kLegacyDisplayHeight = 0x1bf4;\n",
        "static constexpr unsigned kLegacyDisplayHeight = 0x1bf4;\n"
        "static constexpr unsigned kLegacySurfaceRoot   = 0x1b40;\n"
        "static constexpr unsigned kLegacyDefaultSurface = 0x1b58;\n\n"
        "#define NATIVE_LEGACY_DEFAULT_SURFACE 1\n"
        "#define NATIVE_LEGACY_CANCEL_SWAPS 1\n"
        'extern "C" OSObject *native_legacy_create_default_surface(void *surface_root, uint32_t width, uint32_t height);\n',
        "OriginalLegacyFramebufferABI.h default surface decl",
    )
    full_hdr = replace_once(
        full_hdr,
        "    void installBootDimensions(uint32_t width, uint32_t height) {\n"
        "        unsigned char *self = reinterpret_cast<unsigned char *>(this);\n"
        "        memcpy(self + kLegacyDisplayWidth, &width, sizeof(width));\n"
        "        memcpy(self + kLegacyDisplayHeight, &height, sizeof(height));\n"
        "    }\n",
        "    void installBootDimensions(uint32_t width, uint32_t height) {\n"
        "        unsigned char *self = reinterpret_cast<unsigned char *>(this);\n"
        "        memcpy(self + kLegacyDisplayWidth, &width, sizeof(width));\n"
        "        memcpy(self + kLegacyDisplayHeight, &height, sizeof(height));\n"
        "    }\n"
        "    bool installDefaultSurface(uint32_t width, uint32_t height) {\n"
        "        unsigned char *self = reinterpret_cast<unsigned char *>(this);\n"
        "        void *root = nullptr;\n"
        "        memcpy(&root, self + kLegacySurfaceRoot, sizeof(root));\n"
        "        OSObject *surface = native_legacy_create_default_surface(root, width, height);\n"
        "        if (!surface) return false;\n"
        "        OSObject *prev = nullptr;\n"
        "        memcpy(&prev, self + kLegacyDefaultSurface, sizeof(prev));\n"
        "        memcpy(self + kLegacyDefaultSurface, &surface, sizeof(surface));\n"
        "        if (prev) prev->release();\n"
        "        return true;\n"
        "    }\n",
        "OriginalLegacyFramebufferABI.h installDefaultSurface",
    )
    full_hdr = replace_once(
        full_hdr,
        "public:\n"
        "    void free() override;\n"
        "    bool start(IOService *provider) override;\n"
        "    void stop(IOService *provider) override;\n"
        "    IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **client) override;\n"
        "    IOReturn setPowerState(unsigned long ordinal, IOService *device) override;\n",
        "public:\n"
        "    void free() override;\n"
        "    bool init(OSDictionary *dictionary = nullptr) override;\n"
        "    IOReturn setProperties(OSObject *properties) override;\n"
        "    void systemWillShutdown(IOOptionBits specifier) override;\n"
        "    IOService *probe(IOService *provider, SInt32 *score) override;\n"
        "    bool start(IOService *provider) override;\n"
        "    void stop(IOService *provider) override;\n"
        "    IOWorkLoop *getWorkLoop() const override;\n"
        "    IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **client) override;\n"
        "    IOReturn setPowerState(unsigned long ordinal, IOService *device) override;\n",
        "OriginalLegacyFramebufferABI.h complete base overrides",
    )
    full_hdr = replace_once(
        full_hdr,
        "    virtual __attribute__((noreturn)) void opaque366() = 0;\n",
        "    virtual bool cancelSwapsAfterTimeout() = 0;\n",
        "OriginalLegacyFramebufferABI.h slot 366 cancelSwapsAfterTimeout",
    )
    full_hdr = replace_once(
        full_hdr,
        "#define NATIVE_LEGACY_LEAVES(M) M(214) M(257) M(258) M(324) M(325) M(359) M(366)",
        "#define NATIVE_LEGACY_LEAVES(M) M(214) M(257) M(258) M(324) M(325) M(359)",
        "OriginalLegacyFramebufferABI.h leaves without 366",
    )
    abi_hdr = OUT_DIR / "OriginalLegacyFramebufferABI.h"
    abi_hdr.write_text(full_hdr)

    # 2. Compile upgraded NativeLegacyDisplay.cpp (with Mali CSG0 fence sync + BGRA/RGhA fast scanout)
    #    against m2d-root/gop-m3/OriginalLegacyFramebufferABI.h
    ram_disp_src = MACOS_BASE / "ram-expansion/kernel/NativeLegacyDisplay.cpp"
    assert ram_disp_src.is_file(), f"Missing {ram_disp_src}"
    m5_disp_src = OUT_DIR / "NativeLegacyDisplay.cpp"
    m5_disp_txt = ram_disp_src.read_text()
    # Cache iPadOS 2944x1840 BGRA swapchain surfaces (20.66 MiB <= 24 MiB) to avoid per-frame TLB shootdowns
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "if (source->getLength() <= (16ULL << 20)) {",
        "if (source->getLength() <= (24ULL << 20)) {",
        "NativeLegacyDisplay swapchain cache cap 24 MiB",
    )
    # Default to native 1x physical resolution (2944x1840) on iPadOS 27 (UIKit already applies 2x Retina scale)
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "            unsigned halfRes=1;\n"
        '            PE_parse_boot_argn("fb-half-res",&halfRes,sizeof(halfRes));',
        "            unsigned halfRes=0;\n"
        '            PE_parse_boot_argn("fb-half-res",&halfRes,sizeof(halfRes));',
        "NativeLegacyDisplay default halfRes=0 (native 2944x1840)",
    )
    # Upgrade 1x 2944x1840 BGRA scanout to synchronous 4-thread P-core work-stealing dirty-row blit:
    # - Parallelizes flush_dcache64 + 100%-pixel dirty-row hash + opaque-alpha memcpy across 4 P-cores
    # - Drops full-frame blit from ~20-25ms down to ~2-4ms (partial frames <1.5ms) for smooth 60 FPS
    # - Stays 100% synchronous inside kickOnce() -> finishTransfer() (zero early-retire/async queue race)
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "    bool forceFull;\n    bool isHalf;\n};",
        "    bool forceFull;\n    bool isHalf;\n    bool is1x;\n};",
        "NativeLegacyDisplay HalfBandJob is1x field",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "static uint64_t gBlitPrevH1[1024] = {0}, gBlitPrevH2[1024] = {0};",
        "static uint64_t gBlitPrevH1[2048] = {0}, gBlitPrevH2[2048] = {0};",
        "NativeLegacyDisplay expand dirty-row hash arrays to 2048 rows",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "static void halfBlitWorkerLoop(void *param, wait_result_t) {",
        "static uint32_t convertBgraSteal1x(const HalfBandJob &j, uint64_t *rowBuf) {\n"
        "    const size_t rowBytes = (size_t)j.width * 4u;\n"
        "    const uint32_t pairs = j.width >> 1;\n"
        "    uint32_t dirtyRows = 0;\n"
        "    const uint32_t sRows = j.stripeRows ? j.stripeRows : 16u;\n"
        "    for (;;) {\n"
        "        const uint32_t sb = __atomic_fetch_add(&gHalfNextRow, sRows, __ATOMIC_RELAXED);\n"
        "        if (sb >= j.height) break;\n"
        "        const uint32_t se = (sb + sRows < j.height) ? (sb + sRows) : j.height;\n"
        "        if (j.doFlush) {\n"
        "            const uint64_t off = j.srcStride * sb;\n"
        "            const uint64_t len = j.srcStride * (se - sb);\n"
        "            flush_dcache64((addr64_t)(reinterpret_cast<uintptr_t>(j.src) + off), (unsigned)len, false);\n"
        "        }\n"
        "        for (uint32_t y = sb; y < se; ++y) {\n"
        "            const uint64_t *in64 = reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(j.src) + j.srcStride * y);\n"
        "            uint64_t h0 = 0x100000001b3ULL, h1 = 0x9e3779b97f4a7c15ULL;\n"
        "            uint64_t h2 = 0xbf58476d1ce4e5b9ULL, h3 = 0x94d049bb133111ebULL;\n"
        "            uint32_t p = 0;\n"
        "            for (; p + 8u <= pairs; p += 8u) {\n"
        "                h0 = (h0 + in64[p + 0u]) ^ in64[p + 4u];\n"
        "                h1 = (h1 ^ in64[p + 1u]) + in64[p + 5u];\n"
        "                h2 = (h2 + in64[p + 2u]) ^ in64[p + 6u];\n"
        "                h3 = (h3 ^ in64[p + 3u]) + in64[p + 7u];\n"
        "                h0 = (h0 << 7) | (h0 >> 57);\n"
        "                h2 = (h2 << 13) | (h2 >> 51);\n"
        "            }\n"
        "            for (; p < pairs; ++p) h0 = (h0 + in64[p]) ^ (h0 >> 17);\n"
        "            const uint64_t fh1 = (h0 ^ (h2 * 0x9e3779b97f4a7c15ULL)) + (h1 >> 11);\n"
        "            const uint64_t fh2 = (h1 ^ (h3 * 0xbf58476d1ce4e5b9ULL)) + (h0 >> 13);\n"
        "            if (!j.forceFull && fh1 == j.prevH1[y] && fh2 == j.prevH2[y]) continue;\n"
        "            j.prevH1[y] = fh1; j.prevH2[y] = fh2;\n"
        "            dirtyRows++;\n"
        "            uint32_t q = 0;\n"
        "            for (; q + 4u <= pairs; q += 4u) {\n"
        "                rowBuf[q + 0u] = in64[q + 0u] | 0xFF000000FF000000ULL;\n"
        "                rowBuf[q + 1u] = in64[q + 1u] | 0xFF000000FF000000ULL;\n"
        "                rowBuf[q + 2u] = in64[q + 2u] | 0xFF000000FF000000ULL;\n"
        "                rowBuf[q + 3u] = in64[q + 3u] | 0xFF000000FF000000ULL;\n"
        "            }\n"
        "            for (; q < pairs; ++q) rowBuf[q] = in64[q] | 0xFF000000FF000000ULL;\n"
        "            uint8_t *out = const_cast<uint8_t *>(static_cast<volatile uint8_t *>(j.dst)) + j.dstStride * y;\n"
        "            memcpy(out, rowBuf, rowBytes);\n"
        "        }\n"
        "    }\n"
        "    return dirtyRows;\n"
        "}\n\n"
        "static void halfBlitWorkerLoop(void *param, wait_result_t) {",
        "NativeLegacyDisplay convertBgraSteal1x helper",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "        slot.dirtyOut = gHalfShared.isHalf\n"
        "            ? convertHalfSteal2x(gHalfShared, slot.rowBuf)\n"
        "            : convertBgraSteal2x(gHalfShared, slot.rowBuf);",
        "        slot.dirtyOut = gHalfShared.isHalf\n"
        "            ? convertHalfSteal2x(gHalfShared, slot.rowBuf)\n"
        "            : (gHalfShared.is1x ? convertBgraSteal1x(gHalfShared, slot.rowBuf)\n"
        "                                : convertBgraSteal2x(gHalfShared, slot.rowBuf));",
        "NativeLegacyDisplay worker dispatch is1x",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "            gHalfShared = { dst, dstStride, src, srcStride, lut4k, gBlitPrevH1, gBlitPrevH2, width, height,\n"
        "                            16u, needFlush, forceFull, true };",
        "            gHalfShared = { dst, dstStride, src, srcStride, lut4k, gBlitPrevH1, gBlitPrevH2, width, height,\n"
        "                            16u, needFlush, forceFull, true, false };",
        "NativeLegacyDisplay HalfBandJob init RGhA workers",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "            gHalfShared = { dst, dstStride, src, srcStride, lut4k, gBlitPrevH1, gBlitPrevH2, width, height, 16u, (flushAllocation > 0), forceFull, true };",
        "            gHalfShared = { dst, dstStride, src, srcStride, lut4k, gBlitPrevH1, gBlitPrevH2, width, height, 16u, (flushAllocation > 0), forceFull, true, false };",
        "NativeLegacyDisplay HalfBandJob init RGhA main",
    )
    old_bgra_job = (
        "            gHalfShared = { dst, dstStride, src, srcStride, nullptr, gBlitPrevH1, gBlitPrevH2, width, height,\n"
        "                            16u, (flushAllocation > 0), forceFull, false };"
    )
    assert m5_disp_txt.count(old_bgra_job) == 2, f"Expected 2 BGRA2x HalfBandJob inits, got {m5_disp_txt.count(old_bgra_job)}"
    m5_disp_txt = m5_disp_txt.replace(
        old_bgra_job,
        "            gHalfShared = { dst, dstStride, src, srcStride, nullptr, gBlitPrevH1, gBlitPrevH2, width, height,\n"
        "                            16u, (flushAllocation > 0), forceFull, false, false };",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "    if (fbScale != 2 || dstStride < uint64_t(outW) * 4 || srcStride < uint64_t(width) * 4 || !height ||\n"
        "        dstStride * (outH - 1) + uint64_t(outW) * 4 > dstLength ||\n"
        "        srcStride * (height - 1) + uint64_t(width) * 4 > srcLength) return false;\n"
        "    static uint32_t bgraFrames = 0;\n"
        "    ensureHalfWorkers();\n"
        "    const bool forceFull = (bgraFrames < 4) || (gBlitPrevMode != 0) || (width != gBlitPrevW) || (height != gBlitPrevH) || (height > 1024) || !gHalfRowBufMain;\n"
        "    gBlitPrevMode = 0; gBlitPrevW = width; gBlitPrevH = height;\n"
        "    const uint64_t t0 = mach_continuous_time();\n"
        "    uint32_t dirtyRows = 0;\n"
        "    if (gHalfRowBufMain && width <= 2048 && height <= 1024) {\n"
        "        const uint32_t nWorkers = gHalfWorkerCount;\n"
        "        if (nWorkers > 0u && height >= 64u) {\n"
        "            gHalfShared = { dst, dstStride, src, srcStride, nullptr, gBlitPrevH1, gBlitPrevH2, width, height,\n"
        "                            16u, (flushAllocation > 0), forceFull, false, false };\n"
        "            __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);\n"
        "            __atomic_store_n(&gHalfDoneCount, 0u, __ATOMIC_RELAXED);\n"
        "            uint32_t nextEp = gHalfEpoch + 1u;\n"
        "            __atomic_store_n(&gHalfEpoch, nextEp, __ATOMIC_SEQ_CST);\n"
        "            bool anySleeping = false;\n"
        "            for (uint32_t i = 0; i < nWorkers; ++i) {\n"
        "                if (__atomic_load_n(&gHalfSlots[i].sleeping, __ATOMIC_SEQ_CST)) { anySleeping = true; break; }\n"
        "            }\n"
        "            if (anySleeping) {\n"
        "                IOLockLock(gHalfLock);\n"
        "                IOLockWakeup(gHalfLock, (void *)&gHalfEpoch, false);\n"
        "                IOLockUnlock(gHalfLock);\n"
        "            }\n"
        "            uint32_t d = convertBgraSteal2x(gHalfShared, gHalfRowBufMain);\n"
        "            while (__atomic_load_n(&gHalfDoneCount, __ATOMIC_ACQUIRE) < nWorkers) {\n"
        "                __asm__ volatile(\"yield\" ::: \"memory\");\n"
        "            }\n"
        "            dirtyRows = d;\n"
        "            for (uint32_t i = 0; i < nWorkers; ++i) dirtyRows += gHalfSlots[i].dirtyOut;\n"
        "        } else {\n"
        "            gHalfShared = { dst, dstStride, src, srcStride, nullptr, gBlitPrevH1, gBlitPrevH2, width, height,\n"
        "                            16u, (flushAllocation > 0), forceFull, false, false };\n"
        "            __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);\n"
        "            dirtyRows = convertBgraSteal2x(gHalfShared, gHalfRowBufMain);\n"
        "        }\n"
        "    } else {\n"
        "        if (flushAllocation > 0) flush_dcache64((addr64_t)src, (unsigned)flushAllocation, false);\n"
        "        for (uint32_t y = 0; y < height; ++y) {\n"
        "            const uint32_t *in = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(src) + srcStride * y);\n"
        "            volatile uint64_t *out0 = reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst) + dstStride * (y * 2));\n"
        "            volatile uint64_t *out1 = reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst) + dstStride * (y * 2 + 1));\n"
        "            for (uint32_t x = 0; x < width; ++x) {\n"
        "                const uint32_t p = in[x] | 0xff000000u;\n"
        "                const uint64_t pair = (uint64_t)p | ((uint64_t)p << 32);\n"
        "                out0[x] = pair;\n"
        "                out1[x] = pair;\n"
        "            }\n"
        "        }\n"
        "        dirtyRows = height;\n"
        "    }",
        "    if ((fbScale != 1 && fbScale != 2) || dstStride < uint64_t(outW) * 4 || srcStride < uint64_t(width) * 4 || !height ||\n"
        "        dstStride * (outH - 1) + uint64_t(outW) * 4 > dstLength ||\n"
        "        srcStride * (height - 1) + uint64_t(width) * 4 > srcLength) return false;\n"
        "    static uint32_t bgraFrames = 0;\n"
        "    ensureHalfWorkers();\n"
        "    const bool is1x = (fbScale == 1);\n"
        "    const int modeId = is1x ? 2 : 0;\n"
        "    const uint32_t maxW = is1x ? 4096u : 2048u;\n"
        "    const uint32_t maxH = is1x ? 2048u : 1024u;\n"
        "    const bool forceFull = (bgraFrames < 4) || (gBlitPrevMode != modeId) || (width != gBlitPrevW) || (height != gBlitPrevH) || (height > maxH) || !gHalfRowBufMain;\n"
        "    gBlitPrevMode = modeId; gBlitPrevW = width; gBlitPrevH = height;\n"
        "    const uint64_t t0 = mach_continuous_time();\n"
        "    uint32_t dirtyRows = 0;\n"
        "    if (gHalfRowBufMain && width <= maxW && height <= maxH) {\n"
        "        const uint32_t nWorkers = gHalfWorkerCount;\n"
        "        if (nWorkers > 0u && height >= 64u) {\n"
        "            gHalfShared = { dst, dstStride, src, srcStride, nullptr, gBlitPrevH1, gBlitPrevH2, width, height,\n"
        "                            16u, (flushAllocation > 0), forceFull, false, is1x };\n"
        "            __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);\n"
        "            __atomic_store_n(&gHalfDoneCount, 0u, __ATOMIC_RELAXED);\n"
        "            uint32_t nextEp = gHalfEpoch + 1u;\n"
        "            __atomic_store_n(&gHalfEpoch, nextEp, __ATOMIC_SEQ_CST);\n"
        "            bool anySleeping = false;\n"
        "            for (uint32_t i = 0; i < nWorkers; ++i) {\n"
        "                if (__atomic_load_n(&gHalfSlots[i].sleeping, __ATOMIC_SEQ_CST)) { anySleeping = true; break; }\n"
        "            }\n"
        "            if (anySleeping) {\n"
        "                IOLockLock(gHalfLock);\n"
        "                IOLockWakeup(gHalfLock, (void *)&gHalfEpoch, false);\n"
        "                IOLockUnlock(gHalfLock);\n"
        "            }\n"
        "            uint32_t d = is1x ? convertBgraSteal1x(gHalfShared, gHalfRowBufMain) : convertBgraSteal2x(gHalfShared, gHalfRowBufMain);\n"
        "            while (__atomic_load_n(&gHalfDoneCount, __ATOMIC_ACQUIRE) < nWorkers) {\n"
        "                __asm__ volatile(\"yield\" ::: \"memory\");\n"
        "            }\n"
        "            dirtyRows = d;\n"
        "            for (uint32_t i = 0; i < nWorkers; ++i) dirtyRows += gHalfSlots[i].dirtyOut;\n"
        "        } else {\n"
        "            gHalfShared = { dst, dstStride, src, srcStride, nullptr, gBlitPrevH1, gBlitPrevH2, width, height,\n"
        "                            16u, (flushAllocation > 0), forceFull, false, is1x };\n"
        "            __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);\n"
        "            dirtyRows = is1x ? convertBgraSteal1x(gHalfShared, gHalfRowBufMain) : convertBgraSteal2x(gHalfShared, gHalfRowBufMain);\n"
        "        }\n"
        "    } else {\n"
        "        if (flushAllocation > 0) flush_dcache64((addr64_t)src, (unsigned)flushAllocation, false);\n"
        "        if (is1x) {\n"
        "            const uint32_t pairs = width >> 1;\n"
        "            for (uint32_t y = 0; y < height; ++y) {\n"
        "                const uint64_t *in64 = reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src) + srcStride * y);\n"
        "                volatile uint64_t *out64 = reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst) + dstStride * y);\n"
        "                for (uint32_t p = 0; p < pairs; ++p) out64[p] = in64[p] | 0xFF000000FF000000ULL;\n"
        "            }\n"
        "        } else {\n"
        "            for (uint32_t y = 0; y < height; ++y) {\n"
        "                const uint32_t *in = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(src) + srcStride * y);\n"
        "                volatile uint64_t *out0 = reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst) + dstStride * (y * 2));\n"
        "                volatile uint64_t *out1 = reinterpret_cast<volatile uint64_t *>(static_cast<volatile uint8_t *>(dst) + dstStride * (y * 2 + 1));\n"
        "                for (uint32_t x = 0; x < width; ++x) {\n"
        "                    const uint32_t p = in[x] | 0xff000000u;\n"
        "                    const uint64_t pair = (uint64_t)p | ((uint64_t)p << 32);\n"
        "                    out0[x] = pair;\n"
        "                    out1[x] = pair;\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        dirtyRows = height;\n"
        "    }",
        "NativeLegacyDisplay convertBgraRows support 1x and 2x",
    )
    # Publish IOMFBDisplayRefresh and apply vsync-fixed=1 at hz >= 60 (previously skipped hz == 60!)
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "        if(primary && hz>60 && hz<=240)native_legacy_set_refresh_properties(this);",
        "        if(primary && hz>=60 && hz<=240)native_legacy_set_refresh_properties(this);",
        "NativeLegacyDisplay publish IOMFBDisplayRefresh at hz>=60",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "        if(hz<=60 || hz>240)return true;",
        "        if(hz<60 || hz>240)return true;",
        "NativeLegacyDisplay honor vsync-fixed=1 at hz>=60",
    )
    # Route fbScale == 1 (native 2944x1840) through the async triple-buffered halfPresenterLoop + early-retire
    # so backboardd encodes Frame N+1 in parallel while P-cores wait for GPU fence + blit Frame N!
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "        if (half || fbScale == 2) {",
        "        if (half || fbScale == 2 || fbScale == 1) {",
        "NativeLegacyDisplay async pipelined presenter for 1x BGRA",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '            if (++timingLogs <= 16) {\n'
        '                IOLog("NativeLegacyDisplay: timing #%u fmt=%s async=1',
        '            if (++timingLogs <= 16 || (timingLogs % 120u) == 0u) {\n'
        '                IOLog("NativeLegacyDisplay: timing #%u fmt=%s async=1',
        "NativeLegacyDisplay periodic async presenter timing telemetry",
    )
    # Skip redundant single-threaded 21.6MB flush_dcache64 when 4-thread 1x BGRA handles parallel per-stripe flush!
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)allocation,false);\n"
        "        if(fbScale==1 && !native_legacy_copy_layout(",
        "        if(fbScale!=1) flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)allocation,false);\n"
        "        if(fbScale==1 && !native_legacy_copy_layout(",
        "NativeLegacyDisplay defer flush_dcache64 to 4-core 1x blit",
    )
    # Use synchronous 4-thread dirty-row 1x BGRA presenter for fbScale == 1 (native 2944x1840)
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "            } else {\n"
        "                for (uint32_t r=0; r<height; ++r) {\n"
        "                    volatile uint64_t *out64=(volatile uint64_t *)(dst + (uint64_t)r*dstStride);\n"
        "                    const unsigned char *in=(const unsigned char *)(src + (uint64_t)r*sourceStride);\n"
        "                    for (uint32_t c=0; c+2<=width; c+=2) {\n"
        "                        uint64_t v;\n"
        "                        __builtin_memcpy(&v, in + (uint64_t)c*4, 8);\n"
        "                        if ((v & 0x00FFFFFF00FFFFFFULL) != 0) nonZeroRgb++;\n"
        "                        if (r==0 && c==0) px0=(uint32_t)v;\n"
        "                        if (r==height/2 && c==(width/2 & ~1U)) pxMid=(uint32_t)v;\n"
        "                        out64[c/2] = v | 0xFF000000FF000000ULL;\n"
        "                    }\n"
        "                }\n"
        "            }\n"
        "            static uint32_t dbgFrames = 0;",
        "            } else {\n"
        "                static uint32_t s1xCount = 0;\n"
        "                ensureHalfWorkers();\n"
        "                const bool forceFull = (s1xCount < 4u) || (gBlitPrevMode != 2) || (width != gBlitPrevW) || (height != gBlitPrevH) || (height > 2048u) || !gHalfRowBufMain;\n"
        "                gBlitPrevMode = 2; gBlitPrevW = width; gBlitPrevH = height;\n"
        "                const uint64_t t1x0 = mach_continuous_time();\n"
        "                uint32_t dirtyRows = 0;\n"
        "                if (gHalfRowBufMain && width <= 4096u && height <= 2048u) {\n"
        "                    const uint32_t nWorkers = gHalfWorkerCount;\n"
        "                    gHalfShared = { (volatile void *)dst, dstStride, (const void *)src, sourceStride, nullptr,\n"
        "                                    gBlitPrevH1, gBlitPrevH2, width, height, 16u, (allocation > 0), forceFull, false, true };\n"
        "                    __atomic_store_n(&gHalfNextRow, 0u, __ATOMIC_RELAXED);\n"
        "                    if (nWorkers > 0u && height >= 64u) {\n"
        "                        __atomic_store_n(&gHalfDoneCount, 0u, __ATOMIC_RELAXED);\n"
        "                        __atomic_fetch_add(&gHalfEpoch, 1u, __ATOMIC_SEQ_CST);\n"
        "                        bool needWake = false;\n"
        "                        for (uint32_t i = 0; i < nWorkers; ++i) {\n"
        "                            if (__atomic_load_n(&gHalfSlots[i].sleeping, __ATOMIC_SEQ_CST)) { needWake = true; break; }\n"
        "                        }\n"
        "                        if (needWake) {\n"
        "                            IOLockLock(gHalfLock);\n"
        "                            IOLockWakeup(gHalfLock, (void *)&gHalfEpoch, false);\n"
        "                            IOLockUnlock(gHalfLock);\n"
        "                        }\n"
        "                        uint32_t d = convertBgraSteal1x(gHalfShared, gHalfRowBufMain);\n"
        "                        while (__atomic_load_n(&gHalfDoneCount, __ATOMIC_ACQUIRE) < nWorkers) {\n"
        "                            __asm__ volatile(\"yield\" ::: \"memory\");\n"
        "                        }\n"
        "                        dirtyRows = d;\n"
        "                        for (uint32_t i = 0; i < nWorkers; ++i) dirtyRows += gHalfSlots[i].dirtyOut;\n"
        "                    } else {\n"
        "                        dirtyRows = convertBgraSteal1x(gHalfShared, gHalfRowBufMain);\n"
        "                    }\n"
        "                } else {\n"
        "                    if (allocation > 0) flush_dcache64((addr64_t)src, (unsigned)allocation, false);\n"
        "                    const uint32_t pairs = width >> 1;\n"
        "                    for (uint32_t r=0; r<height; ++r) {\n"
        "                        volatile uint64_t *out64=(volatile uint64_t *)(dst + (uint64_t)r*dstStride);\n"
        "                        const uint64_t *in64=(const uint64_t *)(src + (uint64_t)r*sourceStride);\n"
        "                        for (uint32_t p=0; p<pairs; ++p) out64[p] = in64[p] | 0xFF000000FF000000ULL;\n"
        "                    }\n"
        "                    dirtyRows = height;\n"
        "                }\n"
        "                const uint64_t dt1xUs = (mach_continuous_time() - t1x0) / 24ULL;\n"
        "                ++s1xCount;\n"
        "                if (s1xCount <= 12u || (s1xCount % 120u) == 0u) {\n"
        "                    if (height > 0 && width > 0) {\n"
        "                        __builtin_memcpy(&px0, (const unsigned char *)src, 4);\n"
        "                        __builtin_memcpy(&pxMid, (const unsigned char *)(src + (uint64_t)(height/2)*sourceStride + (uint64_t)(width/2)*4), 4);\n"
        "                    }\n"
        "                    IOLog(\"NativeLegacyDisplay: bgra1x blit #%u dirty=%u/%u time=%lluus px0=0x%08x mid=0x%08x\\n\",\n"
        "                          s1xCount, dirtyRows, height, (unsigned long long)dt1xUs, px0, pxMid);\n"
        "                }\n"
        "            }\n"
        "            static uint32_t dbgFrames = 0;",
        "NativeLegacyDisplay 4-core synchronous dirty-row 1x BGRA blit",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        'extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);',
        'extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);\n'
        'extern "C" void tb375fc_backlight_display_power(bool on);\n'
        'extern "C" void tb375fc_backlight_on_frame_presented(void);\n'
        'extern "C" void delay_for_interval(uint32_t interval, uint32_t scale_factor);\n'
        'static inline uint64_t tbTicksToUs(uint64_t ticks) {\n'
        '    uint64_t ns = 0;\n'
        '    absolutetime_to_nanoseconds(ticks, &ns);\n'
        '    return ns / 1000ULL;\n'
        '}',
        "NativeLegacyDisplay extern C backlight power + tbTicksToUs decl",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '            if (ok) __asm__ volatile("dsb sy" ::: "memory");',
        '            if (ok) {\n'
        '                __asm__ volatile("dsb sy" ::: "memory");\n'
        '                tb375fc_backlight_on_frame_presented();\n'
        '            }',
        "NativeLegacyDisplay async presenter wake backlight on non-blank frame",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '            __asm__ volatile("dsb sy" ::: "memory");\n'
        '            shadowValid=false;',
        '            __asm__ volatile("dsb sy" ::: "memory");\n'
        '            gBlitPrevMode = -1;\n'
        '            shadowValid=false;',
        "NativeLegacyDisplay reset dirty-row cache on blank swap",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {\n'
        '        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);\n'
        '        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}\n'
        '        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);\n'
        '        IOReturn status=IOMobileFramebufferLegacy::setPowerState(ordinal,device);\n'
        '        native_legacy_pm_observed(4,status,ordinal);return status;\n'
        '    }',
        '    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {\n'
        '        IOLog("NativeLegacyDisplay: setPowerState(%lu) logicalPM=%u\\n", ordinal, logicalPM ? 1u : 0u);\n'
        '        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);\n'
        '        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}\n'
        '        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);\n'
        '        IOReturn status=IOMobileFramebufferLegacy::setPowerState(ordinal,device);\n'
        '        native_legacy_pm_observed(4,status,ordinal);\n'
        '        IOLog("NativeLegacyDisplay: setPowerState(%lu) done rc=0x%x\\n", ordinal, status);\n'
        '        if(status==kIOReturnSuccess){\n'
        '            if(ordinal==1){\n'
        '                gBlitPrevMode = -1;\n'
        '                armVsync();\n'
        '                tb375fc_backlight_display_power(true);\n'
        '            }else{\n'
        '                tb375fc_backlight_display_power(false);\n'
        '            }\n'
        '        }\n'
        '        return status;\n'
        '    }',
        "NativeLegacyDisplay setPowerState backlight wake restore + PM trace",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        "    bool earlyRetired;\n    bool isHalf;\n};",
        "    bool earlyRetired;\n    bool isHalf;\n    int zcSlot;\n    uint32_t zcPhys;\n    bool isMtkZeroCopy;\n};",
        "NativeLegacyDisplay HalfPresentJob MT6897 zero-copy fields",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        'extern "C" void native_legacy_direct_snapshot(void);',
        'extern "C" void native_legacy_direct_snapshot(void);\n'
        '\n'
        '/* MT6897 Dual-Pipe DISP_OVL Hardware Zero-Copy Scanout (mtk-zerocopy=1)\n'
        ' * Verified live on TB375FC Run 32l:\n'
        ' *   disp0-ovl0 = 0x14402000 (left  1483x1840 @ pa + 0x0000)\n'
        ' *   disp1-ovl0 = 0x14602000 (right 1483x1840 @ pa + 0x16d4, 1461*4 overlap=22px)\n'
        ' *   omutx0     = 0x14401000 (intsta +0x04 = 0x00010001, DSI video-mode SOF/EOF)\n'
        ' *   mutex0     = 0x14001000 (intsta +0x04 = 0x00010001)\n'
        ' *   L0_CON(+0x030)=0x20ff (CLRFMT=2 ARGB/BGRA, AEN=0, ALPHA=0xff)\n'
        ' *   L0_PITCH(+0x044)=0x10000000|stride (OVL_CONST_BLEND BIT(28) ignores alpha byte!)\n'
        ' *   SRC_CON(+0x02C)=0x1 (Layer 0 only -> disables Layer 1, halves EMI bandwidth!)\n'
        ' */\n'
        'struct MtkZcSlot {\n'
        '    OSObject *surface;\n'
        '    IOMemoryDescriptor *memory;\n'
        '    uint32_t phys;\n'
        '    uint32_t stride;\n'
        '    uint64_t used;\n'
        '};\n'
        'static constexpr unsigned kMtkZcSlots = 4u;\n'
        'static constexpr uint32_t kMtkRightOff = 0x16d4u;\n'
        'static MtkZcSlot gMtkZcSlots[kMtkZcSlots] = {};\n'
        'static IOLock *gMtkZcLock = nullptr;\n'
        'static IOMemoryMap *gMtkOvl0Map = nullptr, *gMtkOvl1Map = nullptr;\n'
        'static IOMemoryMap *gMtkOmutx0Map = nullptr, *gMtkDmutx0Map = nullptr;\n'
        'static IOMemoryMap *gMtkOmutx1Map = nullptr, *gMtkDmutx1Map = nullptr;\n'
        'static IOMemoryMap *gMtkDsi0Map = nullptr, *gMtkDsi1Map = nullptr;\n'
        'static volatile uint32_t *gMtkOvl0 = nullptr, *gMtkOvl1 = nullptr;\n'
        'static volatile uint32_t *gMtkOmutx0 = nullptr, *gMtkDmutx0 = nullptr;\n'
        'static volatile uint32_t *gMtkOmutx1 = nullptr, *gMtkDmutx1 = nullptr;\n'
        'static volatile uint32_t *gMtkDsi0 = nullptr, *gMtkDsi1 = nullptr;\n'
        'static uint32_t gMtkDsiBootMode0 = 0, gMtkDsiBootMode1 = 0;\n'
        'static uint32_t gMtkDsiBootCon0 = 0, gMtkDsiBootCon1 = 0;\n'
        'static uint32_t gMtkDsiBootHsa0 = 0, gMtkDsiBootHbp0 = 0, gMtkDsiBootHfp0 = 0, gMtkDsiBootVfp0 = 0;\n'
        'static uint32_t gMtkDsiBootHsa1 = 0, gMtkDsiBootHbp1 = 0, gMtkDsiBootHfp1 = 0, gMtkDsiBootVfp1 = 0;\n'
        'static bool gMtkDsiSaved = false;\n'
        'static uint32_t gMtkDsiCurHz = 144u;\n'
        'static bool gMtkZcOn = false;\n'
        'static bool gMtkDirectBoot = true;\n'
        'static bool gMtkZcWaitEn = true;\n'
        'static bool gMtkZcPipeEn = false;\n'
        'static bool gMtkClearW1C = false;\n'
        'static bool gMtkSofReady = false;\n'
        'static bool gMtkOvl1Ready = false;\n'
        'static uint32_t gMtkWaitMode = 0; /* 0=none, 1=ovl0_intsta(bit1), 2=omutx0(bit16), 3=omutx0(bit0), 4=dmutx0(bit0) */\n'
        'static int gMtkShownSlot = -1, gMtkPendingSlot = -1;\n'
        'static uint32_t gMtkShownStride = 0;\n'
        'static uint64_t gMtkClock = 0;\n'
        'static uint32_t gMtkFlipCount = 0, gMtkNonContigLogs = 0, gMtkVbTimeouts = 0;\n'
        'static uint32_t gMtkPinnedCount = 0, gMtkPipeStalls = 0;\n'
        'static volatile uint32_t gMtkTraceLeft = 0;\n'
        'static uint64_t gMtkLastFlipTicks = 0;\n'
        'struct MtkFlipReq {\n'
        '    int slot;\n'
        '    uint32_t phys;\n'
        '    uint32_t stride;\n'
        '    uint32_t wsWaitUs;\n'
        '    uint32_t stallUs;\n'
        '};\n'
        'static IOLock *gMtkFlipLock = nullptr;\n'
        'static MtkFlipReq gMtkFlipReq = {};\n'
        'static bool gMtkFlipPending = false;\n'
        'static bool gMtkFlipBusy = false;\n'
        'static bool gMtkFlipReady = false;\n'
        'static bool gMtkFlipInit = false;\n'
        'static uint32_t gMtkBootSrc0 = 0x3u, gMtkBootSrc1 = 0x3u;\n'
        'static uint32_t gMtkBootL0Con0 = 0x21ffu, gMtkBootL0Con1 = 0x21ffu;\n'
        'static uint32_t gMtkBootL0Pit0 = 0x2e00u, gMtkBootL0Pit1 = 0x2e00u;\n'
        'static uint32_t gMtkBootL0Addr0 = 0xfc16f000u, gMtkBootL0Addr1 = 0xfc1706d4u;\n'
        'static uint32_t gMtkBootPeBase = 0xfd619000u;\n'
        '\n'
        'static IOMemoryMap *mtkMapPage(uint64_t pa) {\n'
        '    IODeviceMemory *dm = IODeviceMemory::withRange(pa, 0x1000u);\n'
        '    if (!dm) return nullptr;\n'
        '    IOMemoryMap *m = dm->map(kIOMapAnywhere | kIOMapInhibitCache);\n'
        '    dm->release();\n'
        '    return m;\n'
        '}\n'
        '\n'
        'static inline void mtkClearIntsta(volatile uint32_t *reg, uint32_t cur) {\n'
        '    *reg = gMtkClearW1C ? cur : 0u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '}\n'
        '\n'
        'static void mtkProbeVblankSource() {\n'
        '    /* Non-destructive 16ms hardware VBlank/SOF probe: auto-detects W0C vs W1C and live refresh period! */\n'
        '    auto testReg = [](volatile uint32_t *reg, uint32_t mask, const char *name, bool &outW1c, uint32_t &outPeriodUs) -> bool {\n'
        '        if (!reg) return false;\n'
        '        uint32_t init = *reg;\n'
        '        bool w1c = false;\n'
        '        *reg = 0u;\n'
        '        __asm__ volatile("dsb sy" ::: "memory");\n'
        '        uint32_t after0 = *reg;\n'
        '        if ((after0 & mask) != 0u) {\n'
        '            *reg = mask;\n'
        '            __asm__ volatile("dsb sy" ::: "memory");\n'
        '            uint32_t after1 = *reg;\n'
        '            if ((after1 & mask) == 0u) w1c = true;\n'
        '            else return false;\n'
        '        }\n'
        '        uint64_t t0 = mach_continuous_time();\n'
        '        uint64_t t1 = 0, t2 = 0;\n'
        '        for (uint32_t i = 0; i < 160u; ++i) {\n'
        '            if ((*reg & mask) != 0u) {\n'
        '                t1 = mach_continuous_time();\n'
        '                *reg = w1c ? mask : 0u;\n'
        '                __asm__ volatile("dsb sy" ::: "memory");\n'
        '                break;\n'
        '            }\n'
        '            IODelay(100);\n'
        '        }\n'
        '        if (!t1) return false;\n'
        '        for (uint32_t i = 0; i < 160u; ++i) {\n'
        '            if ((*reg & mask) != 0u) {\n'
        '                t2 = mach_continuous_time();\n'
        '                break;\n'
        '            }\n'
        '            IODelay(100);\n'
        '        }\n'
        '        uint32_t e1 = (uint32_t)tbTicksToUs(t1 - t0);\n'
        '        uint32_t per = t2 ? (uint32_t)tbTicksToUs(t2 - t1) : 0u;\n'
        '        IOLog("NativeLegacyDisplay: MT6897 ZC vblank probe %s init=0x%x w1c=%u edge1=%uus period=%uus\\n",\n'
        '              name, init, w1c ? 1u : 0u, e1, per);\n'
        '        if (per >= 3000u && per <= 25000u) {\n'
        '            outW1c = w1c;\n'
        '            outPeriodUs = per;\n'
        '            return true;\n'
        '        }\n'
        '        return false;\n'
        '    };\n'
        '    bool w1c = false;\n'
        '    uint32_t per = 0;\n'
        '    if (testReg(&gMtkOvl0[0x008 / 4], 0x2u, "ovl0_fme_cpl", w1c, per)) {\n'
        '        gMtkWaitMode = 1u; gMtkClearW1C = w1c;\n'
        '        bool sofW1c = false; uint32_t sofPer = 0;\n'
        '        gMtkSofReady = testReg(&gMtkOvl0[0x008 / 4], 0x1u, "ovl0_fme_sof", sofW1c, sofPer);\n'
        '        bool o1cW1c = false, o1sW1c = false; uint32_t o1cPer = 0, o1sPer = 0;\n'
        '        if (gMtkOvl1 &&\n'
        '            testReg(&gMtkOvl1[0x008 / 4], 0x2u, "ovl1_fme_cpl", o1cW1c, o1cPer) &&\n'
        '            testReg(&gMtkOvl1[0x008 / 4], 0x1u, "ovl1_fme_sof", o1sW1c, o1sPer) &&\n'
        '            o1cW1c == w1c && o1sW1c == w1c) {\n'
        '            gMtkOvl1Ready = true;\n'
        '        }\n'
        '    } else if (testReg(&gMtkOmutx0[0x004 / 4], 0x10000u, "omutx0_eof", w1c, per)) {\n'
        '        gMtkWaitMode = 2u; gMtkClearW1C = w1c;\n'
        '    } else if (testReg(&gMtkOmutx0[0x004 / 4], 0x1u, "omutx0_sof", w1c, per)) {\n'
        '        gMtkWaitMode = 3u; gMtkClearW1C = w1c;\n'
        '    } else if (testReg(&gMtkDmutx0[0x004 / 4], 0x1u, "dmutx0_sof", w1c, per)) {\n'
        '        gMtkWaitMode = 4u; gMtkClearW1C = w1c;\n'
        '    } else {\n'
        '        gMtkWaitMode = 0u;\n'
        '    }\n'
        '    IOLog("NativeLegacyDisplay: MT6897 ZC vblank mode=%u sof=%u ovl1=%u w1c=%u period=%uus (~%uHz) waitEn=%u pipe=%u\\n",\n'
        '          gMtkWaitMode, gMtkSofReady ? 1u : 0u, gMtkOvl1Ready ? 1u : 0u, gMtkClearW1C ? 1u : 0u, per, per ? (1000000u / per) : 0u,\n'
        '          gMtkZcWaitEn ? 1u : 0u, gMtkZcPipeEn ? 1u : 0u);\n'
        '}\n'
        '\n'
        'static uint32_t mtkWaitVblank() {\n'
        '    if (!gMtkZcWaitEn || gMtkWaitMode == 0u) return 0u;\n'
        '    volatile uint32_t *reg = nullptr;\n'
        '    uint32_t mask = 0u;\n'
        '    switch (gMtkWaitMode) {\n'
        '        case 1u: reg = &gMtkOvl0[0x008 / 4]; mask = 0x2u; break;\n'
        '        case 2u: reg = &gMtkOmutx0[0x004 / 4]; mask = 0x10000u; break;\n'
        '        case 3u: reg = &gMtkOmutx0[0x004 / 4]; mask = 0x1u; break;\n'
        '        case 4u: reg = &gMtkDmutx0[0x004 / 4]; mask = 0x1u; break;\n'
        '        default: return 0u;\n'
        '    }\n'
        '    const bool waitOvl1 = (gMtkWaitMode == 1u && gMtkOvl1Ready && gMtkOvl1 != nullptr);\n'
        '    volatile uint32_t *reg1 = waitOvl1 ? &gMtkOvl1[0x008 / 4] : nullptr;\n'
        '    uint64_t t0 = mach_continuous_time();\n'
        '    mtkClearIntsta(reg, mask);\n'
        '    if (reg1) mtkClearIntsta(reg1, mask);\n'
        '    for (uint32_t i = 0; i < 800u; ++i) {\n'
        '        if (((*reg & mask) != 0u) && (!reg1 || ((*reg1 & mask) != 0u))) {\n'
        '            return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);\n'
        '        }\n'
        '        delay_for_interval(25u, 1000u /* NSEC_PER_USEC */);\n'
        '    }\n'
        '    if (++gMtkVbTimeouts <= 8u) {\n'
        '        IOLog("NativeLegacyDisplay: MT6897 ZC vblank wait timeout #%u (mode=%u reg=0x%x reg1=0x%x)\\n",\n'
        '              gMtkVbTimeouts, gMtkWaitMode, *reg, reg1 ? *reg1 : 0u);\n'
        '    }\n'
        '    return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);\n'
        '}\n'
        '\n'
        'static uint32_t mtkWaitSofLatch() {\n'
        '    if (!gMtkZcWaitEn || gMtkWaitMode != 1u || !gMtkSofReady || !gMtkOvl0) return 0u;\n'
        '    volatile uint32_t *reg = &gMtkOvl0[0x008 / 4];\n'
        '    volatile uint32_t *reg1 = (gMtkOvl1Ready && gMtkOvl1) ? &gMtkOvl1[0x008 / 4] : nullptr;\n'
        '    uint64_t t0 = mach_continuous_time();\n'
        '    for (uint32_t i = 0; i < 400u; ++i) {\n'
        '        if (((*reg & 0x1u) != 0u) && (!reg1 || ((*reg1 & 0x1u) != 0u))) {\n'
        '            return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);\n'
        '        }\n'
        '        delay_for_interval(25u, 1000u);\n'
        '    }\n'
        '    return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);\n'
        '}\n'
        '\n'
        'static void mtkFlipPhys(uint32_t pa, uint32_t stride) {\n'
        '    const uint32_t con0 = gMtkBootL0Con0 & ~0x100u; /* Clear OVL_CON_AEN (bit 8) */\n'
        '    const uint32_t con1 = gMtkBootL0Con1 & ~0x100u;\n'
        '    const uint32_t pit  = 0x10000000u | (stride & 0xFFFFu); /* OVL_CONST_BLEND BIT(28) | stride */\n'
        '    const uint32_t paL  = pa;\n'
        '    const uint32_t paR  = pa + kMtkRightOff;\n'
        '    gMtkOvl0[0x030 / 4] = con0;\n'
        '    gMtkOvl0[0x044 / 4] = pit;\n'
        '    gMtkOvl0[0xF40 / 4] = paL;\n'
        '    gMtkOvl0[0x02C / 4] = 0x1u; /* Layer 0 only */\n'
        '    gMtkOvl1[0x030 / 4] = con1;\n'
        '    gMtkOvl1[0x044 / 4] = pit;\n'
        '    gMtkOvl1[0xF40 / 4] = paR;\n'
        '    gMtkOvl1[0x02C / 4] = 0x1u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '}\n'
        '\n'
        'static void mtkDrainFlipThread() {\n'
        '    if (!gMtkFlipReady || !gMtkFlipLock) return;\n'
        '    uint64_t t0 = mach_continuous_time();\n'
        '    IOLockLock(gMtkFlipLock);\n'
        '    while (gMtkFlipBusy && tbTicksToUs(mach_continuous_time() - t0) < 20000ULL) {\n'
        '        IOLockUnlock(gMtkFlipLock);\n'
        '        delay_for_interval(200u, 1000u);\n'
        '        IOLockLock(gMtkFlipLock);\n'
        '    }\n'
        '    IOLockUnlock(gMtkFlipLock);\n'
        '}\n'
        '\n'
        'static void mtkVblankFlipLoop(void *, wait_result_t) {\n'
        '    extern kern_return_t thread_policy_set(thread_t, uint32_t, int32_t *, uint32_t);\n'
        '    int32_t imp = 63;\n'
        '    (void)thread_policy_set(current_thread(), 3u, &imp, 1u);\n'
        '    for (;;) {\n'
        '        IOLockLock(gMtkFlipLock);\n'
        '        while (!gMtkFlipPending) {\n'
        '            IOLockSleep(gMtkFlipLock, (void *)&gMtkFlipPending, THREAD_UNINT);\n'
        '        }\n'
        '        MtkFlipReq req = gMtkFlipReq;\n'
        '        gMtkFlipPending = false;\n'
        '        IOLockUnlock(gMtkFlipLock);\n'
        '\n'
        '        const uint32_t vbUs = mtkWaitVblank();\n'
        '        if (gMtkWaitMode == 1u && gMtkSofReady && gMtkOvl0) {\n'
        '            mtkClearIntsta(&gMtkOvl0[0x008 / 4], 0x1u);\n'
        '            if (gMtkOvl1Ready && gMtkOvl1) mtkClearIntsta(&gMtkOvl1[0x008 / 4], 0x1u);\n'
        '        }\n'
        '        const uint64_t tFlip0 = mach_continuous_time();\n'
        '        uint32_t sofUs = 0u;\n'
        '        if (gMtkZcOn) {\n'
        '            mtkFlipPhys(req.phys, req.stride);\n'
        '            const uint64_t flipUsInner = tbTicksToUs(mach_continuous_time() - tFlip0);\n'
        '            sofUs = mtkWaitSofLatch();\n'
        '            (void)flipUsInner;\n'
        '            if (gMtkZcLock) IOLockLock(gMtkZcLock);\n'
        '            gMtkShownSlot = req.slot;\n'
        '            gMtkDirectBoot = false;\n'
        '            gMtkShownStride = req.stride;\n'
        '            if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n'
        '            tb375fc_backlight_on_frame_presented();\n'
        '        }\n'
        '        const uint64_t flipUs = tbTicksToUs(mach_continuous_time() - tFlip0);\n'
        '        IOLockLock(gMtkFlipLock);\n'
        '        gMtkFlipBusy = false;\n'
        '        IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipBusy, false);\n'
        '        IOLockUnlock(gMtkFlipLock);\n'
        '\n'
        '        const uint32_t nFlip = ++gMtkFlipCount;\n'
        '        if (nFlip <= 16u || (nFlip % 120u) == 0u) {\n'
        '            IOLog("NativeLegacyDisplay: ZC flip #%u pipe=1 slot=%d pa=0x%08x stride=%u wsWait=%uus stall=%uus vbWait=%uus sofWait=%uus flip=%lluus\\n",\n'
        '                  nFlip, req.slot, req.phys, req.stride, req.wsWaitUs, req.stallUs, vbUs, sofUs, (unsigned long long)flipUs);\n'
        '        }\n'
        '    }\n'
        '}\n'
        '\n'
        'static bool mtkEnsureFlipThread() {\n'
        '    if (gMtkFlipInit) return gMtkFlipReady;\n'
        '    gMtkFlipInit = true;\n'
        '    if (!gMtkFlipLock) gMtkFlipLock = IOLockAlloc();\n'
        '    if (!gMtkFlipLock) return false;\n'
        '    thread_t th = nullptr;\n'
        '    if (kernel_thread_start(mtkVblankFlipLoop, nullptr, &th) == KERN_SUCCESS && th) {\n'
        '        thread_deallocate(th);\n'
        '        gMtkFlipReady = true;\n'
        '        IOLog("NativeLegacyDisplay: MT6897 ZC Stage-2 VBlank flip thread ready (pipe=%u)\\n", gMtkZcPipeEn ? 1u : 0u);\n'
        '    }\n'
        '    return gMtkFlipReady;\n'
        '}\n'
        '\n'
        'static void mtkDirectToBoot() {\n'
        '    if (!gMtkZcOn || gMtkDirectBoot) return;\n'
        '    mtkDrainFlipThread();\n'
        '    mtkFlipPhys(gMtkBootPeBase, 0x2e00u);\n'
        '    if (gMtkZcLock) IOLockLock(gMtkZcLock);\n'
        '    gMtkDirectBoot = true;\n'
        '    gMtkShownSlot = -1;\n'
        '    gMtkShownStride = 0;\n'
        '    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n'
        '}\n'
        '\n'
        'static void mtkDumpDsiRegs(const char *tag) {\n'
        '    if (gMtkDsi0) {\n'
        '        IOLog("NativeLegacyDisplay: MT6897 DSI0[%s] st=0x%x int=0x%x con=0x%x mode=0x%x txrx=0x%x ps=0x%x cphy=0x%x | "\n'
        '              "v=%u/%u/%u/%u hsa=0x%x hbp=0x%x hfp=0x%x bllp=0x%x csz=0x%x vm=0x%x\\n",\n'
        '              tag, gMtkDsi0[0x000/4], gMtkDsi0[0x00C/4], gMtkDsi0[0x010/4], gMtkDsi0[0x014/4],\n'
        '              gMtkDsi0[0x018/4], gMtkDsi0[0x01C/4], gMtkDsi0[0x120/4],\n'
        '              gMtkDsi0[0x020/4], gMtkDsi0[0x024/4], gMtkDsi0[0x028/4], gMtkDsi0[0x02C/4],\n'
        '              gMtkDsi0[0x050/4], gMtkDsi0[0x054/4], gMtkDsi0[0x058/4], gMtkDsi0[0x05C/4],\n'
        '              gMtkDsi0[0x060/4], gMtkDsi0[0x200/4]);\n'
        '    }\n'
        '    if (gMtkDsi1) {\n'
        '        IOLog("NativeLegacyDisplay: MT6897 DSI1[%s] st=0x%x int=0x%x con=0x%x mode=0x%x txrx=0x%x ps=0x%x cphy=0x%x | "\n'
        '              "v=%u/%u/%u/%u hsa=0x%x hbp=0x%x hfp=0x%x bllp=0x%x csz=0x%x vm=0x%x\\n",\n'
        '              tag, gMtkDsi1[0x000/4], gMtkDsi1[0x00C/4], gMtkDsi1[0x010/4], gMtkDsi1[0x014/4],\n'
        '              gMtkDsi1[0x018/4], gMtkDsi1[0x01C/4], gMtkDsi1[0x120/4],\n'
        '              gMtkDsi1[0x020/4], gMtkDsi1[0x024/4], gMtkDsi1[0x028/4], gMtkDsi1[0x02C/4],\n'
        '              gMtkDsi1[0x050/4], gMtkDsi1[0x054/4], gMtkDsi1[0x058/4], gMtkDsi1[0x05C/4],\n'
        '              gMtkDsi1[0x060/4], gMtkDsi1[0x200/4]);\n'
        '    }\n'
        '    IOLog("NativeLegacyDisplay: MT6897 MUTEX[%s] en=(d0=0x%x d1=0x%x o0=0x%x o1=0x%x) curHz=%u pipe=%u\\n",\n'
        '          tag, gMtkDmutx0 ? gMtkDmutx0[0x020/4] : 0u, gMtkDmutx1 ? gMtkDmutx1[0x020/4] : 0u,\n'
        '          gMtkOmutx0 ? gMtkOmutx0[0x020/4] : 0u, gMtkOmutx1 ? gMtkOmutx1[0x020/4] : 0u,\n'
        '          gMtkDsiCurHz, gMtkZcPipeEn ? 1u : 0u);\n'
        '}\n'
        '\n'
        'static uint32_t mtkMeasureRefreshUs() {\n'
        '    if (!gMtkOvl0) return 0u;\n'
        '    volatile uint32_t *reg = &gMtkOvl0[0x008 / 4];\n'
        '    mtkClearIntsta(reg, 0x2u);\n'
        '    uint64_t t1 = 0, t2 = 0;\n'
        '    for (uint32_t i = 0; i < 1600u; ++i) {\n'
        '        if ((*reg & 0x2u) != 0u) { t1 = mach_continuous_time(); mtkClearIntsta(reg, 0x2u); break; }\n'
        '        delay_for_interval(25u, 1000u);\n'
        '    }\n'
        '    if (!t1) return 0u;\n'
        '    for (uint32_t i = 0; i < 1600u; ++i) {\n'
        '        if ((*reg & 0x2u) != 0u) { t2 = mach_continuous_time(); break; }\n'
        '        delay_for_interval(25u, 1000u);\n'
        '    }\n'
        '    return t2 ? (uint32_t)tbTicksToUs(t2 - t1) : 0u;\n'
        '}\n'
        '\n'
        'static uint32_t mtkDsiPollIdle(volatile uint32_t *dsi, uint32_t maxUs) {\n'
        '    if (!dsi) return 0u;\n'
        '    uint64_t t0 = mach_continuous_time();\n'
        '    const uint32_t steps = (maxUs + 24u) / 25u;\n'
        '    for (uint32_t i = 0; i <= steps; ++i) {\n'
        '        if ((dsi[0x00C / 4] & 0x80000000u) == 0u) {\n'
        '            return (uint32_t)tbTicksToUs(mach_continuous_time() - t0);\n'
        '        }\n'
        '        delay_for_interval(25u, 1000u);\n'
        '    }\n'
        '    return 0xFFFFFFFFu;\n'
        '}\n'
        '\n'
        'static bool mtkDsiSendCmdDual(uint8_t dataId, uint8_t p0, uint8_t p1) {\n'
        '    if (!gMtkDsi0 || !gMtkDsi1) return false;\n'
        '    (void)mtkDsiPollIdle(gMtkDsi0, 20000u);\n'
        '    (void)mtkDsiPollIdle(gMtkDsi1, 20000u);\n'
        '    const uint32_t word = ((uint32_t)p1 << 24) | ((uint32_t)p0 << 16) | ((uint32_t)dataId << 8) | 0x00u;\n'
        '    gMtkDsi0[0xD00 / 4] = word;\n'
        '    gMtkDsi1[0xD00 / 4] = word;\n'
        '    gMtkDsi0[0x060 / 4] = (gMtkDsi0[0x060 / 4] & ~0xFFu) | 1u | 0x8000u;\n'
        '    gMtkDsi1[0x060 / 4] = (gMtkDsi1[0x060 / 4] & ~0xFFu) | 1u | 0x8000u;\n'
        '    gMtkDsi1[0x010 / 4] |= 0x10u; /* DSI_DUAL_EN */\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    gMtkDsi0[0x000 / 4] = 0u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    gMtkDsi0[0x000 / 4] = 1u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    gMtkDsi0[0x000 / 4] = 0u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    uint32_t u0 = mtkDsiPollIdle(gMtkDsi0, 20000u);\n'
        '    uint32_t u1 = mtkDsiPollIdle(gMtkDsi1, 20000u);\n'
        '    return (u0 != 0xFFFFFFFFu && u1 != 0xFFFFFFFFu);\n'
        '}\n'
        '\n'
        'static bool mtkDsiSendVmCmdDual(uint8_t dataId, uint8_t p0, uint8_t p1) {\n'
        '    if (!gMtkDsi0 || !gMtkDsi1) return false;\n'
        '    const uint32_t val = ((uint32_t)p1 << 24) | ((uint32_t)p0 << 16) | ((uint32_t)dataId << 8) | 0x21u;\n'
        '    gMtkDsi0[0x200 / 4] = val;\n'
        '    gMtkDsi1[0x200 / 4] = val;\n'
        '    gMtkDsi0[0x00C / 4] &= ~0x20u;\n'
        '    gMtkDsi1[0x00C / 4] &= ~0x20u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    gMtkDsi0[0x000 / 4] &= ~0x10000u;\n'
        '    gMtkDsi1[0x000 / 4] &= ~0x10000u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    gMtkDsi0[0x000 / 4] |= 0x10000u;\n'
        '    gMtkDsi1[0x000 / 4] |= 0x10000u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    bool ok = false;\n'
        '    for (uint32_t i = 0; i < 1200u; ++i) {\n'
        '        if ((gMtkDsi0[0x00C / 4] & 0x20u) != 0u) { ok = true; break; }\n'
        '        delay_for_interval(25u, 1000u);\n'
        '    }\n'
        '    gMtkDsi0[0x000 / 4] &= ~0x10000u;\n'
        '    gMtkDsi1[0x000 / 4] &= ~0x10000u;\n'
        '    gMtkDsi0[0x00C / 4] &= ~0x20u;\n'
        '    gMtkDsi1[0x00C / 4] &= ~0x20u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    return ok;\n'
        '}\n'
        '\n'
        'static void mtkSwitchDsiRefresh(uint32_t targetHz, uint8_t cmdDataId) {\n'
        '    if (!gMtkZcOn || !gMtkDsi0 || !gMtkDsi1 || !gMtkDsiSaved) {\n'
        '        IOLog("NativeLegacyDisplay: MT6897 DSI switch skipped (zc=%u dsi=%p/%p saved=%u)\\n",\n'
        '              gMtkZcOn ? 1u : 0u, (const void *)gMtkDsi0, (const void *)gMtkDsi1, gMtkDsiSaved ? 1u : 0u);\n'
        '        return;\n'
        '    }\n'
        '    const uint32_t perBefore = mtkMeasureRefreshUs();\n'
        '    /* Pause flip thread cleanly during ~2ms VDO stop/restart */\n'
        '    bool lockedFlip = false;\n'
        '    if (gMtkFlipLock) {\n'
        '        uint64_t tWait = mach_continuous_time();\n'
        '        IOLockLock(gMtkFlipLock);\n'
        '        while (gMtkFlipBusy && tbTicksToUs(mach_continuous_time() - tWait) < 25000ULL) {\n'
        '            IOLockUnlock(gMtkFlipLock);\n'
        '            delay_for_interval(200u, 1000u);\n'
        '            IOLockLock(gMtkFlipLock);\n'
        '        }\n'
        '        gMtkFlipBusy = true;\n'
        '        IOLockUnlock(gMtkFlipLock);\n'
        '        lockedFlip = true;\n'
        '    }\n'
        '    (void)mtkWaitVblank();\n'
        '    /* 1. mtk_dsi_stop_vdo_mode: CMD_MODE + START=0 + poll DSI_BUSY==0 */\n'
        '    gMtkDsi0[0x014 / 4] = 0u;\n'
        '    gMtkDsi1[0x014 / 4] = 0u;\n'
        '    gMtkDsi0[0x000 / 4] = 0u;\n'
        '    gMtkDsi1[0x000 / 4] = 0u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    const uint32_t stopUs0 = mtkDsiPollIdle(gMtkDsi0, 50000u);\n'
        '    const uint32_t stopUs1 = mtkDsiPollIdle(gMtkDsi1, 50000u);\n'
        '    /* 2. Update HFP/HBP/HSA/VFP (exact stock panel-nt36532-dsi-vdo-tianma.ko timings, same 502MHz PLL!) */\n'
        '    uint32_t hsa0, hbp0, hfp0, vfp0, hsa1, hbp1, hfp1, vfp1;\n'
        '    if (targetHz == 144u) {\n'
        '        hsa0 = gMtkDsiBootHsa0; hbp0 = gMtkDsiBootHbp0; hfp0 = gMtkDsiBootHfp0; vfp0 = gMtkDsiBootVfp0;\n'
        '        hsa1 = gMtkDsiBootHsa1; hbp1 = gMtkDsiBootHbp1; hfp1 = gMtkDsiBootHfp1; vfp1 = gMtkDsiBootVfp1;\n'
        '    } else {\n'
        '        const bool isSyncPulse = ((gMtkDsiBootMode0 & 3u) == 1u);\n'
        '        const uint32_t newHsa = isSyncPulse ? 20u : 28u;\n'
        '        const uint32_t newHbp = isSyncPulse ? 256u : 284u;\n'
        '        const uint32_t newHfp = 260u;\n'
        '        const uint32_t newVfp = (targetHz == 60u) ? 2076u : 26u;\n'
        '        hsa0 = newHsa; hbp0 = newHbp; hfp0 = (gMtkDsiBootHfp0 & ~0x7FFFu) | (newHfp & 0x7FFFu); vfp0 = newVfp;\n'
        '        hsa1 = newHsa; hbp1 = newHbp; hfp1 = (gMtkDsiBootHfp1 & ~0x7FFFu) | (newHfp & 0x7FFFu); vfp1 = newVfp;\n'
        '    }\n'
        '    gMtkDsi0[0x050 / 4] = hsa0; gMtkDsi1[0x050 / 4] = hsa1;\n'
        '    gMtkDsi0[0x054 / 4] = hbp0; gMtkDsi1[0x054 / 4] = hbp1;\n'
        '    gMtkDsi0[0x058 / 4] = hfp0; gMtkDsi1[0x058 / 4] = hfp1;\n'
        '    gMtkDsi0[0x028 / 4] = vfp0; gMtkDsi1[0x028 / 4] = vfp1;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    /* 3. Send 4 NT36532 panel switch cmds simultaneously on dual-port (MTK_PANEL_DUAL_PORT) */\n'
        '    const uint8_t b2 = (targetHz == 144u) ? 0x80u : 0x91u;\n'
        '    const uint8_t b3 = (targetHz == 144u) ? 0x00u : 0x40u;\n'
        '    uint32_t cmdOk = 0u;\n'
        '    if (mtkDsiSendCmdDual(cmdDataId, 0xFFu, 0x10u)) cmdOk |= 1u;\n'
        '    if (mtkDsiSendCmdDual(cmdDataId, 0xFBu, 0x01u)) cmdOk |= 2u;\n'
        '    if (mtkDsiSendCmdDual(cmdDataId, 0xB2u, b2))    cmdOk |= 4u;\n'
        '    if (mtkDsiSendCmdDual(cmdDataId, 0xB3u, b3))    cmdOk |= 8u;\n'
        '    /* 4. mtk_dsi_start_vdo_mode + mtk_disp_mutex_trigger(4 mutexes) + mtk_dsi_trigger(dsi0) */\n'
        '    gMtkDsi0[0x000 / 4] = 0u;\n'
        '    gMtkDsi1[0x000 / 4] = 0u;\n'
        '    gMtkDsi0[0x014 / 4] = gMtkDsiBootMode0;\n'
        '    gMtkDsi1[0x014 / 4] = gMtkDsiBootMode1;\n'
        '    gMtkDsi1[0x010 / 4] = gMtkDsiBootCon1;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    if (gMtkDmutx0) gMtkDmutx0[0x020 / 4] = 1u;\n'
        '    if (gMtkOmutx0) gMtkOmutx0[0x020 / 4] = 1u;\n'
        '    if (gMtkDmutx1) gMtkDmutx1[0x020 / 4] = 1u;\n'
        '    if (gMtkOmutx1) gMtkOmutx1[0x020 / 4] = 1u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    gMtkDsi0[0x000 / 4] = 0u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    gMtkDsi0[0x000 / 4] = 1u;\n'
        '    __asm__ volatile("dsb sy" ::: "memory");\n'
        '    if (lockedFlip) {\n'
        '        IOLockLock(gMtkFlipLock);\n'
        '        gMtkFlipBusy = false;\n'
        '        IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipBusy, false);\n'
        '        IOLockUnlock(gMtkFlipLock);\n'
        '    }\n'
        '    IOSleep(35);\n'
        '    const uint32_t perAfter = mtkMeasureRefreshUs();\n'
        '    if (perAfter >= 4000u && perAfter <= 40000u) gMtkDsiCurHz = (1000000u + perAfter / 2u) / perAfter;\n'
        '    IOLog("NativeLegacyDisplay: MT6897 DSI switch -> %uHz (dt=0x%02x) stopUs=(%u,%u) cmdOk=0x%x | period %uus(~%uHz) -> %uus(~%uHz)\\n",\n'
        '          targetHz, (unsigned)cmdDataId, stopUs0, stopUs1, cmdOk,\n'
        '          perBefore, perBefore ? (1000000u / perBefore) : 0u,\n'
        '          perAfter, perAfter ? (1000000u / perAfter) : 0u);\n'
        '    mtkDumpDsiRegs("after");\n'
        '}\n'
        '\n'
        'extern "C" void tb375fc_dsi_control(uint32_t cmd);\n'
        'extern "C" void tb375fc_dsi_control(uint32_t cmd) {\n'
        '    switch (cmd) {\n'
        '        case \'D\': case \'d\': {\n'
        '            const uint32_t per = mtkMeasureRefreshUs();\n'
        '            IOLog("NativeLegacyDisplay: MT6897 DSI diag period=%uus (~%uHz) pipe=%u\\n",\n'
        '                  per, per ? (1000000u / per) : 0u, gMtkZcPipeEn ? 1u : 0u);\n'
        '            mtkDumpDsiRegs("diag");\n'
        '            break;\n'
        '        }\n'
        '        case \'2\': mtkSwitchDsiRefresh(120u, 0x15u); break;\n'
        '        case \'G\': case \'g\': mtkSwitchDsiRefresh(120u, 0x23u); break;\n'
        '        case \'6\': mtkSwitchDsiRefresh(60u, 0x15u); break;\n'
        '        case \'4\': mtkSwitchDsiRefresh(144u, 0x15u); break;\n'
        '        case \'V\': case \'v\': {\n'
        '            uint32_t ok = 0u;\n'
        '            if (mtkDsiSendVmCmdDual(0x23u, 0xFFu, 0x10u)) ok |= 1u;\n'
        '            if (mtkDsiSendVmCmdDual(0x23u, 0xFBu, 0x01u)) ok |= 2u;\n'
        '            if (mtkDsiSendVmCmdDual(0x23u, 0xB2u, 0x91u)) ok |= 4u;\n'
        '            if (mtkDsiSendVmCmdDual(0x23u, 0xB3u, 0x40u)) ok |= 8u;\n'
        '            IOLog("NativeLegacyDisplay: MT6897 DSI VM_CMD 120Hz panel cmds ok=0x%x\\n", ok);\n'
        '            mtkDumpDsiRegs("vmcmd");\n'
        '            break;\n'
        '        }\n'
        '        case \'P\': case \'p\':\n'
        '            gMtkZcPipeEn = !gMtkZcPipeEn;\n'
        '            IOLog("NativeLegacyDisplay: MT6897 ZC pipe toggled -> %u\\n", gMtkZcPipeEn ? 1u : 0u);\n'
        '            break;\n'
        '        case \'0\':\n'
        '            gMtkZcPipeEn = false;\n'
        '            IOLog("NativeLegacyDisplay: MT6897 ZC pipe set -> 0\\n");\n'
        '            break;\n'
        '        case \'1\':\n'
        '            gMtkZcPipeEn = true;\n'
        '            IOLog("NativeLegacyDisplay: MT6897 ZC pipe set -> 1\\n");\n'
        '            break;\n'
        '        case \'T\': case \'t\':\n'
        '            gMtkTraceLeft = 24u;\n'
        '            IOLog("NativeLegacyDisplay: MT6897 ZC flip trace armed (next 24 flips)\\n");\n'
        '            break;\n'
        '        default:\n'
        '            IOLog("NativeLegacyDisplay: MT6897 DSI unknown cmd=0x%x\\n", cmd);\n'
        '            break;\n'
        '    }\n'
        '}\n'
        '\n'
        'static bool mtkStartDirect(IOMemoryMap *bootMapping) {\n'
        '    unsigned en = 0;\n'
        '    PE_parse_boot_argn("mtk-zerocopy", &en, sizeof(en));\n'
        '    if (en != 1u || !bootMapping) return false;\n'
        '    unsigned waitArg = 1u;\n'
        '    PE_parse_boot_argn("mtk-zc-wait", &waitArg, sizeof(waitArg));\n'
        '    gMtkZcWaitEn = (waitArg != 0u);\n'
        '    unsigned pipeArg = 0u;\n'
        '    PE_parse_boot_argn("mtk-zc-pipe", &pipeArg, sizeof(pipeArg));\n'
        '    gMtkZcPipeEn = (pipeArg != 0u);\n'
        '    gMtkOvl0Map = mtkMapPage(0x14402000ULL);\n'
        '    gMtkOvl1Map = mtkMapPage(0x14602000ULL);\n'
        '    gMtkOmutx0Map = mtkMapPage(0x14401000ULL);\n'
        '    gMtkDmutx0Map = mtkMapPage(0x14001000ULL);\n'
        '    gMtkOmutx1Map = mtkMapPage(0x14601000ULL);\n'
        '    gMtkDmutx1Map = mtkMapPage(0x14201000ULL);\n'
        '    gMtkDsi0Map   = mtkMapPage(0x1400D000ULL);\n'
        '    gMtkDsi1Map   = mtkMapPage(0x1420D000ULL);\n'
        '    if (!gMtkOvl0Map || !gMtkOvl1Map) {\n'
        '        IOLog("NativeLegacyDisplay: MT6897 ZC MMIO map failed\\n");\n'
        '        OSSafeReleaseNULL(gMtkOvl0Map); OSSafeReleaseNULL(gMtkOvl1Map);\n'
        '        OSSafeReleaseNULL(gMtkOmutx0Map); OSSafeReleaseNULL(gMtkDmutx0Map);\n'
        '        OSSafeReleaseNULL(gMtkOmutx1Map); OSSafeReleaseNULL(gMtkDmutx1Map);\n'
        '        OSSafeReleaseNULL(gMtkDsi0Map); OSSafeReleaseNULL(gMtkDsi1Map);\n'
        '        return false;\n'
        '    }\n'
        '    gMtkOvl0 = reinterpret_cast<volatile uint32_t *>(gMtkOvl0Map->getVirtualAddress());\n'
        '    gMtkOvl1 = reinterpret_cast<volatile uint32_t *>(gMtkOvl1Map->getVirtualAddress());\n'
        '    gMtkOmutx0 = gMtkOmutx0Map ? reinterpret_cast<volatile uint32_t *>(gMtkOmutx0Map->getVirtualAddress()) : nullptr;\n'
        '    gMtkDmutx0 = gMtkDmutx0Map ? reinterpret_cast<volatile uint32_t *>(gMtkDmutx0Map->getVirtualAddress()) : nullptr;\n'
        '    gMtkOmutx1 = gMtkOmutx1Map ? reinterpret_cast<volatile uint32_t *>(gMtkOmutx1Map->getVirtualAddress()) : nullptr;\n'
        '    gMtkDmutx1 = gMtkDmutx1Map ? reinterpret_cast<volatile uint32_t *>(gMtkDmutx1Map->getVirtualAddress()) : nullptr;\n'
        '    gMtkDsi0   = gMtkDsi0Map   ? reinterpret_cast<volatile uint32_t *>(gMtkDsi0Map->getVirtualAddress())   : nullptr;\n'
        '    gMtkDsi1   = gMtkDsi1Map   ? reinterpret_cast<volatile uint32_t *>(gMtkDsi1Map->getVirtualAddress())   : nullptr;\n'
        '    if (gMtkDsi0 && gMtkDsi1) {\n'
        '        gMtkDsiBootMode0 = gMtkDsi0[0x014 / 4]; gMtkDsiBootMode1 = gMtkDsi1[0x014 / 4];\n'
        '        gMtkDsiBootCon0  = gMtkDsi0[0x010 / 4]; gMtkDsiBootCon1  = gMtkDsi1[0x010 / 4];\n'
        '        gMtkDsiBootHsa0  = gMtkDsi0[0x050 / 4]; gMtkDsiBootHbp0  = gMtkDsi0[0x054 / 4];\n'
        '        gMtkDsiBootHfp0  = gMtkDsi0[0x058 / 4]; gMtkDsiBootVfp0  = gMtkDsi0[0x028 / 4];\n'
        '        gMtkDsiBootHsa1  = gMtkDsi1[0x050 / 4]; gMtkDsiBootHbp1  = gMtkDsi1[0x054 / 4];\n'
        '        gMtkDsiBootHfp1  = gMtkDsi1[0x058 / 4]; gMtkDsiBootVfp1  = gMtkDsi1[0x028 / 4];\n'
        '        gMtkDsiSaved = true;\n'
        '        mtkDumpDsiRegs("boot");\n'
        '    }\n'
        '    uint32_t en0 = gMtkOvl0[0x00C / 4], en1 = gMtkOvl1[0x00C / 4];\n'
        '    uint32_t roi0 = gMtkOvl0[0x020 / 4], roi1 = gMtkOvl1[0x020 / 4];\n'
        '    gMtkBootSrc0 = gMtkOvl0[0x02C / 4]; gMtkBootSrc1 = gMtkOvl1[0x02C / 4];\n'
        '    gMtkBootL0Con0 = gMtkOvl0[0x030 / 4]; gMtkBootL0Con1 = gMtkOvl1[0x030 / 4];\n'
        '    gMtkBootL0Pit0 = gMtkOvl0[0x044 / 4]; gMtkBootL0Pit1 = gMtkOvl1[0x044 / 4];\n'
        '    gMtkBootL0Addr0 = gMtkOvl0[0xF40 / 4]; gMtkBootL0Addr1 = gMtkOvl1[0xF40 / 4];\n'
        '    uint32_t l1Con0 = gMtkOvl0[0x050 / 4], l1Sz0 = gMtkOvl0[0x058 / 4];\n'
        '    uint32_t l1Off0 = gMtkOvl0[0x05C / 4], l1Pit0 = gMtkOvl0[0x064 / 4];\n'
        '    uint32_t l1Addr0 = gMtkOvl0[0xF60 / 4], l1Addr1 = gMtkOvl1[0xF60 / 4];\n'
        '    uint32_t f30_0 = gMtkOvl0[0xF30 / 4], f30_1 = gMtkOvl1[0xF30 / 4];\n'
        '    gMtkBootPeBase = (uint32_t)bootMapping->getPhysicalAddress();\n'
        '    IOLog("NativeLegacyDisplay: MT6897 ZC probe en=(0x%x,0x%x) roi=(0x%x,0x%x) src=(0x%x,0x%x) L0(con=0x%x pit=0x%x a=0x%x/0x%x f30=0x%x/0x%x) L1(con=0x%x sz=0x%x off=0x%x pit=0x%x a=0x%x/0x%x) pe=0x%x\\n",\n'
        '          en0, en1, roi0, roi1, gMtkBootSrc0, gMtkBootSrc1,\n'
        '          gMtkBootL0Con0, gMtkBootL0Pit0, gMtkBootL0Addr0, gMtkBootL0Addr1, f30_0, f30_1,\n'
        '          l1Con0, l1Sz0, l1Off0, l1Pit0, l1Addr0, l1Addr1, gMtkBootPeBase);\n'
        '    if (!(en0 & 1u) || !(en1 & 1u) || roi0 != 0x073005cbu || roi1 != 0x073005cbu ||\n'
        '        (gMtkBootL0Addr1 - gMtkBootL0Addr0) != kMtkRightOff || f30_0 != 0u || f30_1 != 0u) {\n'
        '        IOLog("NativeLegacyDisplay: MT6897 ZC signature mismatch — keeping CPU blit\\n");\n'
        '        OSSafeReleaseNULL(gMtkOvl0Map); OSSafeReleaseNULL(gMtkOvl1Map);\n'
        '        OSSafeReleaseNULL(gMtkOmutx0Map); OSSafeReleaseNULL(gMtkDmutx0Map);\n'
        '        OSSafeReleaseNULL(gMtkOmutx1Map); OSSafeReleaseNULL(gMtkDmutx1Map);\n'
        '        OSSafeReleaseNULL(gMtkDsi0Map); OSSafeReleaseNULL(gMtkDsi1Map);\n'
        '        gMtkOvl0 = gMtkOvl1 = gMtkOmutx0 = gMtkDmutx0 = gMtkOmutx1 = gMtkDmutx1 = gMtkDsi0 = gMtkDsi1 = nullptr;\n'
        '        gMtkDsiSaved = false;\n'
        '        return false;\n'
        '    }\n'
        '    if (!gMtkZcLock) gMtkZcLock = IOLockAlloc();\n'
        '    mtkProbeVblankSource();\n'
        '    gMtkZcOn = true;\n'
        '    gMtkDirectBoot = true;\n'
        '    gMtkShownSlot = -1;\n'
        '    gMtkPendingSlot = -1;\n'
        '    /* Run 33g: auto-switch dual-DSI NT36532 panel from 144Hz -> native 120Hz at boot\n'
        '     * (expands H-blanking 2.6x for AP500U/AP501U WGP stylus + 1:1 iPadOS ProMotion match;\n'
        '     * pass dsi-144hz=1 to keep 144Hz or toggle live via @@TB375FC_DSI:2/6/4@@). */\n'
        '    unsigned dsi144 = 0u;\n'
        '    PE_parse_boot_argn("dsi-144hz", &dsi144, sizeof(dsi144));\n'
        '    if (dsi144 == 0u && gMtkDsiSaved) {\n'
        '        mtkSwitchDsiRefresh(120u, 0x15u);\n'
        '    }\n'
        '    return true;\n'
        '}\n'
        '\n'
        'static void mtkStopDirect() {\n'
        '    if (!gMtkZcOn) return;\n'
        '    gMtkZcOn = false;\n'
        '    mtkDrainFlipThread();\n'
        '    if (gMtkOvl0 && gMtkOvl1) {\n'
        '        gMtkOvl0[0x030 / 4] = gMtkBootL0Con0;\n'
        '        gMtkOvl0[0x044 / 4] = gMtkBootL0Pit0;\n'
        '        gMtkOvl0[0xF40 / 4] = gMtkBootL0Addr0;\n'
        '        gMtkOvl0[0x02C / 4] = gMtkBootSrc0;\n'
        '        gMtkOvl1[0x030 / 4] = gMtkBootL0Con1;\n'
        '        gMtkOvl1[0x044 / 4] = gMtkBootL0Pit1;\n'
        '        gMtkOvl1[0xF40 / 4] = gMtkBootL0Addr1;\n'
        '        gMtkOvl1[0x02C / 4] = gMtkBootSrc1;\n'
        '        __asm__ volatile("dsb sy" ::: "memory");\n'
        '    }\n'
        '    if (gMtkZcLock) IOLockLock(gMtkZcLock);\n'
        '    gMtkShownSlot = -1; gMtkPendingSlot = -1; gMtkDirectBoot = true;\n'
        '    MtkZcSlot old[kMtkZcSlots];\n'
        '    for (unsigned k = 0; k < kMtkZcSlots; ++k) { old[k] = gMtkZcSlots[k]; gMtkZcSlots[k] = {}; }\n'
        '    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n'
        '    for (unsigned k = 0; k < kMtkZcSlots; ++k) {\n'
        '        if (old[k].memory) { old[k].memory->complete(); old[k].memory->release(); }\n'
        '        if (old[k].surface) old[k].surface->release();\n'
        '    }\n'
        '    OSSafeReleaseNULL(gMtkOvl0Map); OSSafeReleaseNULL(gMtkOvl1Map);\n'
        '    OSSafeReleaseNULL(gMtkOmutx0Map); OSSafeReleaseNULL(gMtkDmutx0Map);\n'
        '    OSSafeReleaseNULL(gMtkOmutx1Map); OSSafeReleaseNULL(gMtkDmutx1Map);\n'
        '    OSSafeReleaseNULL(gMtkDsi0Map); OSSafeReleaseNULL(gMtkDsi1Map);\n'
        '    gMtkOvl0 = gMtkOvl1 = gMtkOmutx0 = gMtkDmutx0 = gMtkOmutx1 = gMtkDmutx1 = gMtkDsi0 = gMtkDsi1 = nullptr;\n'
        '    gMtkDsiSaved = false;\n'
        '}\n'
        '\n'
        'static int mtkDirectSlot(OSObject *surface, IOMemoryDescriptor *memory, uint32_t stride, uint64_t allocation) {\n'
        '    ++gMtkClock;\n'
        '    for (unsigned k = 0; k < kMtkZcSlots; ++k) {\n'
        '        if (gMtkZcSlots[k].surface == surface && gMtkZcSlots[k].memory == memory) {\n'
        '            gMtkZcSlots[k].used = gMtkClock;\n'
        '            gMtkZcSlots[k].stride = stride;\n'
        '            return (int)k;\n'
        '        }\n'
        '    }\n'
        '    int pick = -1;\n'
        '    for (unsigned k = 0; k < kMtkZcSlots; ++k) {\n'
        '        if ((int)k == gMtkShownSlot || (int)k == gMtkPendingSlot) continue;\n'
        '        if (pick < 0 || !gMtkZcSlots[k].surface ||\n'
        '            (gMtkZcSlots[pick].surface && gMtkZcSlots[k].used < gMtkZcSlots[pick].used)) {\n'
        '            pick = (int)k;\n'
        '        }\n'
        '    }\n'
        '    if (pick < 0) return -1;\n'
        '    if (memory->prepare() != kIOReturnSuccess) return -1;\n'
        '    IOByteCount segLen = 0;\n'
        '    const addr64_t pa = memory->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);\n'
        '    if (pa < 0x40000000ULL || (pa & 0xFFFULL) != 0ULL || segLen < allocation || (pa + allocation) > 0x100000000ULL) {\n'
        '        memory->complete();\n'
        '        if (++gMtkNonContigLogs <= 12u) {\n'
        '            IOLog("NativeLegacyDisplay: MT6897 ZC skip non-contig surf=%p pa=0x%llx segLen=%llu need=%llu (CPU blit fallback)\\n",\n'
        '                  surface, (unsigned long long)pa, (unsigned long long)segLen, (unsigned long long)allocation);\n'
        '        }\n'
        '        return -1;\n'
        '    }\n'
        '    surface->retain();\n'
        '    memory->retain();\n'
        '    OSObject *oldSurf = nullptr;\n'
        '    IOMemoryDescriptor *oldMem = nullptr;\n'
        '    if (gMtkZcLock) IOLockLock(gMtkZcLock);\n'
        '    oldSurf = gMtkZcSlots[pick].surface;\n'
        '    oldMem = gMtkZcSlots[pick].memory;\n'
        '    gMtkZcSlots[pick] = { surface, memory, (uint32_t)pa, stride, gMtkClock };\n'
        '    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n'
        '    if (oldMem) { oldMem->complete(); oldMem->release(); }\n'
        '    if (oldSurf) oldSurf->release();\n'
        '    if (!oldSurf) ++gMtkPinnedCount;\n'
        '    IOLog("NativeLegacyDisplay: MT6897 ZC pinned slot[%d] surf=%p pa=0x%08x segLen=%llu stride=%u pinned=%u\\n",\n'
        '          pick, surface, (uint32_t)pa, (unsigned long long)segLen, stride, gMtkPinnedCount);\n'
        '    return pick;\n'
        '}\n'
        '\n'
        'static bool mtkSnapshot(IOMemoryMap *bootMapping, uint32_t width, uint32_t height) {\n'
        '    if (!gMtkZcOn || gMtkDirectBoot || !bootMapping || !gMtkZcLock) return false;\n'
        '    IOMemoryDescriptor *srcMem = nullptr;\n'
        '    uint32_t srcStride = 0;\n'
        '    IOLockLock(gMtkZcLock);\n'
        '    if (!gMtkDirectBoot && gMtkShownSlot >= 0 && gMtkShownSlot < (int)kMtkZcSlots && gMtkZcSlots[gMtkShownSlot].memory) {\n'
        '        srcMem = gMtkZcSlots[gMtkShownSlot].memory;\n'
        '        srcStride = gMtkShownStride ? gMtkShownStride : gMtkZcSlots[gMtkShownSlot].stride;\n'
        '        srcMem->retain();\n'
        '    }\n'
        '    IOLockUnlock(gMtkZcLock);\n'
        '    if (!srcMem || !srcStride) return false;\n'
        '    PE_Video video = {};\n'
        '    if (PE_current_console(&video) || video.v_width != width || video.v_height != height) {\n'
        '        srcMem->release();\n'
        '        return false;\n'
        '    }\n'
        '    uint64_t needBytes = (uint64_t)srcStride * height;\n'
        '    IOMemoryMap *srcMap = srcMem->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);\n'
        '    if (srcMap && srcMap->getVirtualAddress() && srcMap->getLength() >= needBytes) {\n'
        '        flush_dcache64((addr64_t)srcMap->getVirtualAddress(), (unsigned)needBytes, false);\n'
        '        const uint8_t *inBase = reinterpret_cast<const uint8_t *>(srcMap->getVirtualAddress());\n'
        '        uint8_t *outBase = reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress());\n'
        '        const uint32_t pairs = width >> 1;\n'
        '        for (uint32_t y = 0; y < height && (uint64_t)(y + 1u) * video.v_rowBytes <= bootMapping->getLength(); ++y) {\n'
        '            const uint64_t *in64 = reinterpret_cast<const uint64_t *>(inBase + (uint64_t)y * srcStride);\n'
        '            uint64_t *out64 = reinterpret_cast<uint64_t *>(outBase + (uint64_t)y * video.v_rowBytes);\n'
        '            for (uint32_t p = 0; p < pairs; ++p) out64[p] = in64[p] | 0xFF000000FF000000ULL;\n'
        '        }\n'
        '        __asm__ volatile("dsb sy" ::: "memory");\n'
        '    }\n'
        '    OSSafeReleaseNULL(srcMap);\n'
        '    srcMem->release();\n'
        '    return true;\n'
        '}',
        "NativeLegacyDisplay MT6897 zero-copy state & helpers",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '    void startDirect() {\n'
        '        unsigned mode=0;PE_parse_boot_argn("dpu-scanout",&mode,sizeof(mode));',
        '    void startDirect() {\n'
        '        if (primary && mtkStartDirect(bootMapping)) { gDirectDisplay = this; return; }\n'
        '        unsigned mode=0;PE_parse_boot_argn("dpu-scanout",&mode,sizeof(mode));',
        "NativeLegacyDisplay hook mtkStartDirect in startDirect",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '    void snapshot() {\n'
        '        if(!directOn || directBoot || shownSlot<0 || !bootMapping || !shownStride)return;',
        '    void snapshot() {\n'
        '        if (gMtkZcOn && !gMtkDirectBoot && bootMapping) {\n'
        '            uint32_t w = 0, h = 0; getDisplayDimensions(&w, &h);\n'
        '            if (mtkSnapshot(bootMapping, w, h)) return;\n'
        '        }\n'
        '        if(!directOn || directBoot || shownSlot<0 || !bootMapping || !shownStride)return;',
        "NativeLegacyDisplay hook mtkSnapshot in snapshot",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '            const uint64_t tConv0 = mach_continuous_time();\n'
        '            uint64_t copyStart;\n'
        '            __asm__ volatile("isb\\n\\tmrs %0, cntpct_el0" : "=r"(copyStart));\n'
        '            const bool ok = job.isHalf\n'
        '                ? convertHalfRows(\n'
        '                    reinterpret_cast<volatile void *>(job.bootMap->getVirtualAddress()),\n'
        '                    job.bootMap->getLength(), job.dstStride,\n'
        '                    reinterpret_cast<const void *>(job.source->getVirtualAddress()),\n'
        '                    job.source->getLength(), job.srcStride,\n'
        '                    job.width, job.height, job.fbScale, job.allocation)\n'
        '                : convertBgraRows(\n'
        '                    reinterpret_cast<volatile void *>(job.bootMap->getVirtualAddress()),\n'
        '                    job.bootMap->getLength(), job.dstStride,\n'
        '                    reinterpret_cast<const void *>(job.source->getVirtualAddress()),\n'
        '                    job.source->getLength(), job.srcStride,\n'
        '                    job.width, job.height, job.fbScale, job.allocation);\n'
        '            if (ok) {\n'
        '                __asm__ volatile("dsb sy" ::: "memory");\n'
        '                tb375fc_backlight_on_frame_presented();\n'
        '            }\n'
        '            uint64_t copyEnd;\n'
        '            __asm__ volatile("isb\\n\\tmrs %0, cntpct_el0" : "=r"(copyEnd));\n'
        '            const uint64_t tDone = mach_continuous_time();\n'
        '\n'
        '            if (++timingLogs <= 16 || (timingLogs % 120u) == 0u) {\n'
        '                IOLog("NativeLegacyDisplay: timing #%u fmt=%s async=1 early=%u map=%lluus wsWait=%uus flush+conv=%lluus\\n",\n'
        '                      timingLogs, job.isHalf ? "RGhA" : "BGRA", job.earlyRetired ? 1u : 0u,\n'
        '                      (unsigned long long)job.mapUs, wsWaitUs,\n'
        '                      (unsigned long long)((tDone - tConv0) / 24ULL));\n'
        '            }',
        '            const uint64_t tConv0 = mach_continuous_time();\n'
        '            uint64_t copyStart;\n'
        '            __asm__ volatile("isb\\n\\tmrs %0, cntpct_el0" : "=r"(copyStart));\n'
        '            bool ok = false;\n'
        '            if (job.isMtkZeroCopy) {\n'
        '                if (gMtkZcPipeEn && gMtkPinnedCount >= 3u && mtkEnsureFlipThread()) {\n'
        '                    /* Stage-2 pipelined zero-copy: wait only if previous VBlank flip has not latched yet\n'
        '                     * (at 120Hz = 8.33ms vs 144Hz panel = 6.95ms, stall is 0us in steady state -> locked 120 FPS\n'
        '                     * with 0% tearing and 0% buffer-reuse flicker!). */\n'
        '                    uint64_t tStall0 = mach_continuous_time();\n'
        '                    IOLockLock(gMtkFlipLock);\n'
        '                    while (gMtkFlipBusy) {\n'
        '                        ++gMtkPipeStalls;\n'
        '                        IOLockSleep(gMtkFlipLock, (void *)&gMtkFlipBusy, THREAD_UNINT);\n'
        '                    }\n'
        '                    uint32_t stallUs = (uint32_t)tbTicksToUs(mach_continuous_time() - tStall0);\n'
        '                    gMtkFlipReq = { job.zcSlot, job.zcPhys, (uint32_t)job.srcStride, wsWaitUs, stallUs };\n'
        '                    gMtkFlipPending = true;\n'
        '                    gMtkFlipBusy = true;\n'
        '                    IOLockWakeup(gMtkFlipLock, (void *)&gMtkFlipPending, true);\n'
        '                    IOLockUnlock(gMtkFlipLock);\n'
        '                    ok = true;\n'
        '                } else {\n'
        '                    /* Run 33e ghosting-free strict VBlank+SOF latch:\n'
        '                     *  1. Wait for FME_CPL (40us poll -> catches VBlank cleanly).\n'
        '                     *  2. Clear FME_SOF, write both OVL0 & OVL1 L0_ADDR (1us inside VBlank).\n'
        '                     *  3. Wait for FME_SOF (~50-150us later) proving OVL latched slot_N and\n'
        '                     *     previous slot_{N-1} is 100% off-screen BEFORE retiring to WindowServer! */\n'
        '                    const uint32_t vbUs = mtkWaitVblank();\n'
        '                    if (gMtkWaitMode == 1u && gMtkSofReady && gMtkOvl0) {\n'
        '                        mtkClearIntsta(&gMtkOvl0[0x008 / 4], 0x1u);\n'
        '                        if (gMtkOvl1Ready && gMtkOvl1) mtkClearIntsta(&gMtkOvl1[0x008 / 4], 0x1u);\n'
        '                    }\n'
        '                    const uint64_t tFlip0 = mach_continuous_time();\n'
        '                    mtkFlipPhys(job.zcPhys, (uint32_t)job.srcStride);\n'
        '                    const uint64_t flipUs = tbTicksToUs(mach_continuous_time() - tFlip0);\n'
        '                    const uint32_t sofUs = mtkWaitSofLatch();\n'
        '                    const uint64_t tNowFlip = mach_continuous_time();\n'
        '                    const uint64_t dtPrevUs = gMtkLastFlipTicks ? tbTicksToUs(tNowFlip - gMtkLastFlipTicks) : 0ULL;\n'
        '                    gMtkLastFlipTicks = tNowFlip;\n'
        '                    if (gMtkZcLock) IOLockLock(gMtkZcLock);\n'
        '                    gMtkShownSlot = job.zcSlot;\n'
        '                    gMtkDirectBoot = false;\n'
        '                    gMtkShownStride = (uint32_t)job.srcStride;\n'
        '                    if (gMtkZcLock) IOLockUnlock(gMtkZcLock);\n'
        '                    tb375fc_backlight_on_frame_presented();\n'
        '                    ok = true;\n'
        '                    const uint32_t nFlip = ++gMtkFlipCount;\n'
        '                    bool traceNow = false;\n'
        '                    if (gMtkTraceLeft > 0u) { gMtkTraceLeft = gMtkTraceLeft - 1u; traceNow = true; }\n'
        '                    if (traceNow || nFlip <= 16u || (nFlip % 120u) == 0u) {\n'
        '                        IOLog("NativeLegacyDisplay: ZC flip #%u pipe=0 slot=%d pa=0x%08x stride=%llu want=%llu wsWait=%uus vbWait=%uus flip=%lluus sofWait=%uus total=%lluus dt=%lluus\\n",\n'
        '                              nFlip, job.zcSlot, job.zcPhys, (unsigned long long)job.srcStride,\n'
        '                              (unsigned long long)job.wantWsSeq,\n'
        '                              wsWaitUs, vbUs, (unsigned long long)flipUs, sofUs,\n'
        '                              (unsigned long long)tbTicksToUs(tNowFlip - tConv0),\n'
        '                              (unsigned long long)dtPrevUs);\n'
        '                    }\n'
        '                }\n'
        '            } else {\n'
        '                ok = job.isHalf\n'
        '                    ? convertHalfRows(\n'
        '                        reinterpret_cast<volatile void *>(job.bootMap->getVirtualAddress()),\n'
        '                        job.bootMap->getLength(), job.dstStride,\n'
        '                        reinterpret_cast<const void *>(job.source->getVirtualAddress()),\n'
        '                        job.source->getLength(), job.srcStride,\n'
        '                        job.width, job.height, job.fbScale, job.allocation)\n'
        '                    : convertBgraRows(\n'
        '                        reinterpret_cast<volatile void *>(job.bootMap->getVirtualAddress()),\n'
        '                        job.bootMap->getLength(), job.dstStride,\n'
        '                        reinterpret_cast<const void *>(job.source->getVirtualAddress()),\n'
        '                        job.source->getLength(), job.srcStride,\n'
        '                        job.width, job.height, job.fbScale, job.allocation);\n'
        '                if (ok) {\n'
        '                    __asm__ volatile("dsb sy" ::: "memory");\n'
        '                    tb375fc_backlight_on_frame_presented();\n'
        '                }\n'
        '            }\n'
        '            uint64_t copyEnd;\n'
        '            __asm__ volatile("isb\\n\\tmrs %0, cntpct_el0" : "=r"(copyEnd));\n'
        '            const uint64_t tDone = mach_continuous_time();\n'
        '\n'
        '            if (!job.isMtkZeroCopy && (++timingLogs <= 16 || (timingLogs % 120u) == 0u)) {\n'
        '                IOLog("NativeLegacyDisplay: timing #%u fmt=%s async=1 early=%u map=%lluus wsWait=%uus flush+conv=%lluus\\n",\n'
        '                      timingLogs, job.isHalf ? "RGhA" : "BGRA", job.earlyRetired ? 1u : 0u,\n'
        '                      (unsigned long long)job.mapUs, wsWaitUs,\n'
        '                      (unsigned long long)tbTicksToUs(tDone - tConv0));\n'
        '            }',
        "NativeLegacyDisplay halfPresenterLoop MT6897 zero-copy flip path",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '        directToBoot();latchRequest=nullptr;pendingSlot=-1;',
        '        directToBoot();mtkStopDirect();latchRequest=nullptr;pendingSlot=-1;',
        "NativeLegacyDisplay stop calls mtkStopDirect",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}\n'
        '            directToBoot();',
        '            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}\n'
        '            directToBoot();mtkDirectToBoot();',
        "NativeLegacyDisplay blank swap calls mtkDirectToBoot",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '        static IOMemoryDescriptor *cachedDesc[3] = {};',
        '        if (gMtkZcOn && !half && !gpuBypass && fbScale == 1 && width == 2944u && height == 1840u &&\n'
        '            sourceStride >= 11776u && sourceStride <= 0xFFFFu) {\n'
        '            const int zcSlot = mtkDirectSlot(surface, memory, (uint32_t)sourceStride, allocation);\n'
        '            if (zcSlot >= 0 && ensureHalfPresenter()) {\n'
        '                const uint64_t wantWsSeqZc = validatedSeq(request);\n'
        '                unsigned earlyZc = 0;\n'
        '                PE_parse_boot_argn("early-retire", &earlyZc, sizeof(earlyZc));\n'
        '                this->retain();\n'
        '                bootMapping->retain();\n'
        '                memory->retain();\n'
        '                HalfPresentJob job = {\n'
        '                    this, request, bootMapping, memory, nullptr,\n'
        '                    video.v_rowBytes, sourceStride, allocation, length,\n'
        '                    wantWsSeqZc, 0ULL,\n'
        '                    width, height, fbScale, false, false,\n'
        '                    zcSlot, gMtkZcSlots[zcSlot].phys, true\n'
        '                };\n'
        '                shadowValid = false;\n'
        '                halfRequest = request;\n'
        '                halfLength = length;\n'
        '                halfRetired = false;\n'
        '                gMtkPendingSlot = zcSlot;\n'
        '                transferred = true;\n'
        '                if (earlyZc == 1 && retireSwap(request, true)) {\n'
        '                    halfRetired = true;\n'
        '                    job.earlyRetired = true;\n'
        '                    native_legacy_early_retires = native_legacy_early_retires + 1;\n'
        '                }\n'
        '                IOLockLock(gHalfPresLock);\n'
        '                if (gHalfPresPending) {\n'
        '                    HalfPresentJob stale = gHalfPresJob;\n'
        '                    gHalfPresJob = job;\n'
        '                    IOLockUnlock(gHalfPresLock);\n'
        '                    OSSafeReleaseNULL(stale.source);\n'
        '                    OSSafeReleaseNULL(stale.memory);\n'
        '                    OSSafeReleaseNULL(stale.bootMap);\n'
        '                    if (stale.display) stale.display->release();\n'
        '                } else {\n'
        '                    gHalfPresJob = job;\n'
        '                    gHalfPresPending = true;\n'
        '                    IOLockWakeup(gHalfPresLock, (void *)&gHalfPresPending, true);\n'
        '                    IOLockUnlock(gHalfPresLock);\n'
        '                }\n'
        '                return;\n'
        '            }\n'
        '            mtkDirectToBoot();\n'
        '        } else if (gMtkZcOn) {\n'
        '            mtkDirectToBoot();\n'
        '        }\n'
        '        static IOMemoryDescriptor *cachedDesc[3] = {};',
        "NativeLegacyDisplay kickOnce MT6897 zero-copy fast path + fallback",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '                    width, height, fbScale, false, half\n'
        '                };',
        '                    width, height, fbScale, false, half,\n'
        '                    -1, 0u, false\n'
        '                };',
        "NativeLegacyDisplay CPU HalfPresentJob zero-copy defaults",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '    void finishAsyncHalfSwap(const OriginalLegacySwapRequest *request, bool ok, uint64_t length, uint64_t copyTicks, bool isHalf) {\n'
        '        if (halfRequest != request) return;\n'
        '        halfRequest = nullptr;',
        '    void finishAsyncHalfSwap(const OriginalLegacySwapRequest *request, bool ok, uint64_t length, uint64_t copyTicks, bool isHalf) {\n'
        '        gMtkPendingSlot = -1;\n'
        '        if (halfRequest != request) return;\n'
        '        halfRequest = nullptr;',
        "NativeLegacyDisplay clear gMtkPendingSlot in finishAsyncHalfSwap",
    )
    m5_disp_txt = replace_once(
        m5_disp_txt,
        '        gpuRequest=nullptr;gpuRetired=false;halfRequest=nullptr;halfRetired=false;transferred=false;',
        '        gpuRequest=nullptr;gpuRetired=false;halfRequest=nullptr;halfRetired=false;gMtkPendingSlot=-1;transferred=false;',
        "NativeLegacyDisplay clear gMtkPendingSlot in cancelSwapsAfterTimeout",
    )
    assert m5_disp_txt.count('const uint64_t dtUs = (mach_continuous_time() - t0) / 24ULL;') == 2
    m5_disp_txt = m5_disp_txt.replace(
        'const uint64_t dtUs = (mach_continuous_time() - t0) / 24ULL;',
        'const uint64_t dtUs = tbTicksToUs(mach_continuous_time() - t0);',
    )
    m5_disp_txt = m5_disp_txt.replace("kLegacyPendingSwapHead", "kLegacyPendingHead")
    m5_disp_txt = m5_disp_txt.replace("kLegacyPendingSwapTail", "kLegacyPendingTail")
    m5_disp_src.write_text(m5_disp_txt)

    disp_cmd = json.loads((STAGE4_GOP / "NativeLegacyDisplay.command.json").read_text())
    disp_obj = OUT_DIR / "NativeLegacyDisplay.o"
    disp_cmd = [
        str(disp_obj) if tok == str(STAGE4_GOP / "NativeLegacyDisplay.o")
        else str(OUT_DIR) if tok == str(STAGE4_GOP)
        else str(m5_disp_src) if tok.endswith("/NativeLegacyDisplay.cpp")
        else tok
        for tok in disp_cmd
    ] + ["-I", str(UPSTREAM / "drivers/GopFramebuffer")]
    res = subprocess.run(disp_cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for NativeLegacyDisplay_m5.cpp:\n{res.stderr}\n{res.stdout}")

    # 3. Audit ALL 379 vtable slots against 24A446 IOMobileFramebufferLegacy
    leg_vt_va = int(info["vtable"], 16)
    leg_c2_va = int(info["constructor"], 16)
    leg_d2_va = int(info["destructor"], 16)
    fixups = kc.fixups()
    target_slots = [fixups[leg_vt_va + 16 + i * 8] for i in range(info["slots"])]

    disp_bytes = bytearray(disp_obj.read_bytes())
    compiled, _, _, _, _ = s4.parse_object_vtable(bytes(disp_bytes), "__ZTV19NativeLegacyDisplay")
    assert len(compiled) == 379, f"Expected 379 slots, got {len(compiled)}"

    # Locate __ZTV19NativeLegacyDisplay section offset for exact PAC diversity alignment
    commands = []
    off = 32
    for _ in range(struct.unpack_from("<I", disp_bytes, 16)[0]):
        k, sz = struct.unpack_from("<II", disp_bytes, off)
        commands.append((k, off, sz))
        off += sz
    (symtab,) = [o for k, o, _ in commands if k == 2]
    symoff, symcount, strings, _ = struct.unpack_from("<4I", disp_bytes, symtab + 8)
    vt_va = None
    for i in range(symcount):
        strx, _, _, _, va = struct.unpack_from("<IBBHQ", disp_bytes, symoff + 16 * i)
        at = strings + strx
        if disp_bytes[at : disp_bytes.index(b"\0", at)].decode() == "__ZTV19NativeLegacyDisplay":
            vt_va = va
            break
    sec_va = sec_fileoff = None
    text_va = text_sz = text_fileoff = None
    for k, o, _ in commands:
        if k == 0x19:
            sc = struct.unpack_from("<I", disp_bytes, o + 64)[0]
            for idx in range(sc):
                at = o + 72 + idx * 80
                sname = disp_bytes[at : at + 16].split(b"\x00", 1)[0].decode("latin1")
                sva, ssz, sfo = struct.unpack_from("<QQI", disp_bytes, at + 32)
                if sname == "__text":
                    text_va, text_sz, text_fileoff = sva, ssz, sfo
                if sva <= vt_va < sva + ssz:
                    sec_va, sec_fileoff = sva, sfo
    assert text_fileoff is not None and sec_fileoff is not None

    # Capture Clang->Apple PAC diversity mapping for synthetic-named IOMobileFramebufferLegacy slots (>= 168)
    # so EVERY virtual/super call or tail-call (movk x16/x17, #div, lsl #48 ; blraa/braa) inside NativeLegacyDisplay.o
    # uses the EXACT same Apple 24A446 diversity stored in __ZTV19NativeLegacyDisplay & __ZTV25IOMobileFramebufferLegacy!
    synth_div_map = {}
    for slot_idx in (261, 307, 312, 319, 375):
        clang_div = (compiled[slot_idx][1] >> 32) & 0xFFFF
        apple_div = target_slots[slot_idx][3]
        assert clang_div not in synth_div_map, f"Duplicate clang_div {hex(clang_div)}"
        synth_div_map[clang_div] = (slot_idx, apple_div)

    patched_sites = []
    for off_in_text in range(0, text_sz - 4, 4):
        fo = text_fileoff + off_in_text
        insn, next_insn = struct.unpack_from("<II", disp_bytes, fo)
        # movk x16/x17, #imm16, lsl #48: (insn & 0xffe0001e) == 0xf2e00010
        if (insn & 0xFFE0001E) == 0xF2E00010:
            rd = insn & 0x1F
            imm16 = (insn >> 5) & 0xFFFF
            # Next instruction must be blraa (0xd73f0800) or braa (0xd71f0800) with modifier == rd
            if (next_insn & 0xFFDFFC00) == 0xD71F0800 and (next_insn & 0x1F) == rd and imm16 in synth_div_map:
                slot_idx, apple_div = synth_div_map[imm16]
                new_insn = (insn & ~(0xFFFF << 5)) | (apple_div << 5)
                struct.pack_into("<I", disp_bytes, fo, new_insn)
                kind = "blraa" if (next_insn & 0x00200000) else "braa"
                patched_sites.append((hex(text_va + off_in_text), kind, slot_idx, hex(imm16), hex(apple_div)))
    assert len(patched_sites) >= 9, f"Expected >= 9 synthetic blraa/braa PAC sites, patched {len(patched_sites)}: {patched_sites}"
    # Verify ZERO unpatched Clang synthetic movk diversities remain anywhere in __text
    for off_in_text in range(0, text_sz, 4):
        insn = struct.unpack_from("<I", disp_bytes, text_fileoff + off_in_text)[0]
        if (insn & 0xFFE00000) == 0xF2E00000:
            imm16 = (insn >> 5) & 0xFFFF
            assert imm16 not in synth_div_map, f"Unpatched Clang synthetic PAC movk {hex(imm16)} at {hex(text_va + off_in_text)}"
    print(f"PASS: Aligned {len(patched_sites)} NativeLegacyDisplay call-site blraa/braa PAC diversities to 24A446 Apple ABI:", flush=True)
    for site in patched_sites:
        print(f"      @{site[0]} ({site[1]:5s}) slot {site[2]}: {site[3]} -> {site[4]}", flush=True)

    ioservice_slots = s4.load_native_ioservice_slots()
    k_lo, k_hi = s4.kext_text_bounds(kc, "com.apple.iokit.IOMobileGraphicsFamily")
    slot_func_bindings = {}
    parent_vt_specs = []
    pure_set = set(info["pure_slots"])
    missed_imf_slots = []
    bound_base_overrides = []
    # Pure virtual slots in 24A446 IOMobileFramebufferLegacy whose Apple call sites in IOMobileGraphicsFamily
    # use the real method PAC diversity instead of ___cxa_pure_virtual's vtable diversity:
    #   slot 216 (supportedFrameInfo): @0xa27f0dc & @0xa280fa8 call_div=0xbd70 (vtable had 0x7dc3)
    #   slot 214 (opaque214):          @0xa298070 call_div=0xb486 (vtable had 0xd5cf)
    #   slot 257 (opaque257):          @0xa27f7c0 call_div=0x358b (vtable had 0xf329)
    pure_callsite_divs = {216: 0xBD70, 214: 0xB486, 257: 0x358B}

    for idx, ((sym_name, raw_qword, _), (tgt_va, auth, key, div, addr_div)) in enumerate(zip(compiled, target_slots)):
        eff_div = pure_callsite_divs.get(idx, div)
        exact_qword = (auth << 63) | (key << 49) | (addr_div << 48) | (eff_div << 32)
        if raw_qword != exact_qword:
            q_fileoff = sec_fileoff + (vt_va + 16 + idx * 8 - sec_va)
            struct.pack_into("<Q", disp_bytes, q_fileoff, exact_qword)

        if sym_name.startswith(("__ZN19NativeLegacyDisplay", "__ZNK19NativeLegacyDisplay")):
            if idx in pure_set or idx < 2 or not (k_lo <= tgt_va < k_hi):
                fallback = ioservice_slots[idx] if (idx >= 2 and idx < 168 and idx not in pure_set) else "___cxa_pure_virtual"
                parent_vt_specs.append((fallback, div))
            else:
                p_stub = f"__unixnu_IOMobileFramebufferLegacy_slot_{idx}"
                slot_func_bindings[p_stub] = tgt_va
                parent_vt_specs.append((p_stub, div))
        else:
            if "IOMobileFramebufferLegacy" in sym_name:
                if k_lo <= tgt_va < k_hi:
                    slot_func_bindings[sym_name] = tgt_va
                    parent_vt_specs.append((sym_name, div))
                    if idx < 168:
                        bound_base_overrides.append((idx, sym_name, hex(tgt_va), hex(div)))
                else:
                    fallback = ioservice_slots[idx] if idx < 168 else "___cxa_pure_virtual"
                    parent_vt_specs.append((fallback, div))
            else:
                if k_lo <= tgt_va < k_hi:
                    missed_imf_slots.append((idx, sym_name, hex(tgt_va)))
                parent_vt_specs.append((sym_name, div))

    assert not missed_imf_slots, f"CRITICAL: missed IOMobileGraphicsFamily overrides: {missed_imf_slots}"
    assert len(bound_base_overrides) == 5, f"Expected 5 base overrides, got {bound_base_overrides}"
    print(f"PASS: 0 missed IOMobileGraphicsFamily slots across all 379 vtable entries (+ 3 pure-slot call-site PAC overrides)!", flush=True)
    for b in bound_base_overrides:
        print(f"      bound base override slot {b[0]}: {b[1]} -> {b[2]} (div={b[3]})", flush=True)

    repaired_disp = OUT_DIR / "NativeLegacyDisplay.pac.o"
    repaired_disp.write_bytes(bytes(disp_bytes))
    s4.KERNEL_TARGET.check_object(repaired_disp.read_bytes(), repaired_disp.name)

    verified_slots, _, _, _, _ = s4.parse_object_vtable(repaired_disp.read_bytes(), "__ZTV19NativeLegacyDisplay")
    for idx, ((_, rq, _), (_, auth, key, div, addr_div)) in enumerate(zip(verified_slots, target_slots)):
        eff_div = pure_callsite_divs.get(idx, div)
        assert rq == ((auth << 63) | (key << 49) | (addr_div << 48) | (eff_div << 32)), f"Slot {idx} PAC mismatch"

    # 4. Emit BTI/B stubs + absolute symbols
    undefs = s4.nm_undefined(repaired_disp)
    mfb_undefs = sorted(u for u in undefs if "IOMobileFramebufferLegacy" in u)
    iosurf = orig_classes["classes"]["IOSurface"]["function"]
    mfb_fn = info["function"]
    func_bindings = {
        "__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass": leg_c2_va,
        "__ZN25IOMobileFramebufferLegacyD2Ev": leg_d2_va,
        "_native_legacy_vsync_notify": int(mfb_fn["vsync_notify"], 16),
        "_native_legacy_set_refresh_properties": int(mfb_fn["set_refresh_properties"], 16),
        "_native_legacy_surface_descriptor": int(iosurf["descriptor"], 16),
        "_native_legacy_surface_width": int(iosurf["width"], 16),
        "_native_legacy_surface_height": int(iosurf["height"], 16),
        "_native_legacy_surface_stride": int(iosurf["stride"], 16),
        "_native_legacy_surface_allocation": int(iosurf["allocation"], 16),
        "_native_legacy_surface_format": int(iosurf["format"], 16),
        "_native_legacy_surface_planes": int(iosurf["planes"], 16),
        # 24A446 IOSurfaceRoot::createSurface(task_t task, OSDictionary *props) (resolved from slot 316 stub 0xa2995d0 -> GOT 0x836b138)
        "_native_legacy_iosurface_create": 0xFFFFFE000A444A68,
    }
    for u in mfb_undefs:
        if u in slot_func_bindings:
            func_bindings[u] = slot_func_bindings[u]
    need_parent_vt = "__ZTV25IOMobileFramebufferLegacy" in undefs
    if need_parent_vt:
        for s_sym, _ in parent_vt_specs:
            if s_sym in slot_func_bindings:
                func_bindings[s_sym] = slot_func_bindings[s_sym]
    unhandled = [u for u in mfb_undefs if u not in func_bindings and u != "__ZTV25IOMobileFramebufferLegacy"]
    assert not unhandled, f"Unhandled GopFramebuffer imports: {unhandled}"

    stubs_asm, abs_asm = s4.emit_bti_stubs_asm(
        func_bindings,
        [("__ZTV25IOMobileFramebufferLegacy", parent_vt_specs)] if need_parent_vt else None,
    )
    (OUT_DIR / "gop-24A446-bindings.S").write_text(stubs_asm)
    (OUT_DIR / "gop-24A446-abs.S").write_text(abs_asm)
    bind_obj = s4.assemble_bindings(OUT_DIR / "gop-24A446-bindings.S", OUT_DIR / "gop-24A446-bindings.o")
    abs_obj = s4.assemble_bindings(OUT_DIR / "gop-24A446-abs.S", OUT_DIR / "gop-24A446-abs.o")
    disp_late, _ = s4.make_late_object(repaired_disp, "NativeLegacyDisplay.cpp")

    # 5. Compile fixed LegacyDisplayGlue24A446.cpp with:
    #    - OSMetaClass::preModLoad / postModLoad
    #    - IOSurfaceRoot readiness wait before NativeLegacyDisplay::start
    #    - native_legacy_create_default_surface() via 24A446 IOSurfaceRoot::createSurface
    #    - dot-pitch (273 DPI) + BuiltIn=true on display0 nub
    #    - Full M3 client/validation/rejection/transfer/retirement/vsync telemetry
    glue_txt = (STAGE4_GOP / "LegacyDisplayGlue24A446.cpp").read_text()
    glue_txt = replace_once(
        glue_txt,
        "#include <IOKit/IOService.h>\n",
        "#include <mach/kmod.h>\n"
        "extern kmod_info_t g_kernel_kmod_info;\n"
        "#include <IOKit/IOService.h>\n"
        "#include <IOKit/IOMemoryDescriptor.h>\n"
        "#include <libkern/c++/OSData.h>\n"
        "#include <libkern/c++/OSDictionary.h>\n"
        "#include <libkern/c++/OSNumber.h>\n",
        "LegacyDisplayGlue24A446.cpp headers",
    )
    glue_txt = replace_once(
        glue_txt,
        "volatile uint64_t native_legacy_transfers_ok;\n"
        "volatile uint64_t native_legacy_retirements;\n",
        "volatile uint64_t native_legacy_transfers_ok;\n"
        "volatile uint64_t native_legacy_retirements;\n"
        "volatile uint64_t native_legacy_clients;\n"
        "volatile int32_t  native_legacy_client_last_rc;\n"
        "volatile uint64_t native_legacy_val_ok;\n"
        "volatile uint64_t native_legacy_val_rej;\n"
        "volatile uint64_t native_legacy_vsyncs;\n"
        "volatile uint32_t native_legacy_default_surf_ok;\n"
        'extern OSObject *native_legacy_iosurface_create(void *surface_root, task_t task, OSDictionary *props);\n'
        'extern IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);\n'
        'extern uint64_t native_legacy_surface_width(OSObject *), native_legacy_surface_height(OSObject *);\n'
        'extern uint64_t native_legacy_surface_allocation(OSObject *);\n',
        "LegacyDisplayGlue24A446.cpp counters",
    )
    glue_txt = replace_once(
        glue_txt,
        "extern \"C\" void native_legacy_client_enter(task_t, uint32_t) {}\n"
        "extern \"C\" void native_legacy_client_observed(IOReturn, IOUserClient *) {}\n"
        "extern \"C\" void native_legacy_pm_observed(unsigned, IOReturn, unsigned long) {}\n"
        "extern \"C\" void native_legacy_frame_observed(unsigned, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {}\n"
        "extern \"C\" void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}\n"
        "extern \"C\" void native_legacy_swap_validation_observed(bool, unsigned, const void *, const void *) {}\n"
        "extern \"C\" void native_legacy_surface_rejected(uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint64_t, uint64_t) {}\n",
        "extern \"C\" OSObject *native_legacy_create_default_surface(void *surface_root, uint32_t width, uint32_t height) {\n"
        "    IOService *owned_root = nullptr;\n"
        "    if (!surface_root) {\n"
        '        OSDictionary *m = IOService::serviceMatching("IOSurfaceRoot");\n'
        "        if (m) {\n"
        "            owned_root = IOService::waitForMatchingService(m, 5000000000ULL);\n"
        "            m->release();\n"
        "            surface_root = owned_root;\n"
        "        }\n"
        "    }\n"
        "    if (!surface_root || !width || !height) {\n"
        '        IOLog("TB375FC GopFramebuffer: installDefaultSurface missing root=%p %ux%u\\n", surface_root, width, height);\n'
        "        OSSafeReleaseNULL(owned_root);\n"
        "        return nullptr;\n"
        "    }\n"
        "    uint32_t bpr = (width * 4u + 63u) & ~63u;\n"
        "    uint32_t alloc_sz = bpr * height;\n"
        "    OSDictionary *dict = OSDictionary::withCapacity(8);\n"
        "    if (!dict) { OSSafeReleaseNULL(owned_root); return nullptr; }\n"
        "    auto setU32 = [&](const char *k, uint32_t v) {\n"
        "        OSNumber *n = OSNumber::withNumber((unsigned long long)v, 32);\n"
        "        bool ok = n && dict->setObject(k, n);\n"
        "        OSSafeReleaseNULL(n);\n"
        "        return ok;\n"
        "    };\n"
        '    bool ok = setU32("IOSurfaceWidth", width) &&\n'
        '              setU32("IOSurfaceHeight", height) &&\n'
        '              setU32("IOSurfaceBytesPerElement", 4u) &&\n'
        '              setU32("IOSurfaceBytesPerRow", bpr) &&\n'
        '              setU32("IOSurfaceAllocSize", alloc_sz) &&\n'
        '              setU32("IOSurfacePixelFormat", 0x42475241u);\n'
        "    OSObject *surf = ok ? native_legacy_iosurface_create(surface_root, nullptr, dict) : nullptr;\n"
        "    dict->release();\n"
        "    OSSafeReleaseNULL(owned_root);\n"
        "    if (!surf) {\n"
        '        IOLog("TB375FC GopFramebuffer: IOSurfaceRoot::createSurface(%ux%u) returned NULL\\n", width, height);\n'
        "        return nullptr;\n"
        "    }\n"
        "    IOMemoryDescriptor *mem = native_legacy_surface_descriptor(surf);\n"
        "    uint64_t sw = native_legacy_surface_width(surf), sh = native_legacy_surface_height(surf), sa = native_legacy_surface_allocation(surf);\n"
        "    if (!mem || sw < width || sh < height || sa < (uint64_t)alloc_sz) {\n"
        '        IOLog("TB375FC GopFramebuffer: default surface geometry invalid mem=%p %llux%llu alloc=%llu\\n", mem, sw, sh, sa);\n'
        "        surf->release();\n"
        "        return nullptr;\n"
        "    }\n"
        "    native_legacy_default_surf_ok = 1;\n"
        '    IOLog("TB375FC GopFramebuffer: default BGRA IOSurface ready %llux%llu alloc=%llu surf=%p\\n", sw, sh, sa, surf);\n'
        "    return surf;\n"
        "}\n"
        "extern \"C\" void native_legacy_client_enter(task_t, uint32_t type) {\n"
        "    uint64_t n = __atomic_add_fetch(&native_legacy_clients, 1, __ATOMIC_RELAXED);\n"
        '    if (n <= 12) IOLog("M3-DISP-EVENT: newUserClient #%llu type=%u\\n", (unsigned long long)n, type);\n'
        "}\n"
        "extern \"C\" void native_legacy_client_observed(IOReturn rc, IOUserClient *uc) {\n"
        "    native_legacy_client_last_rc = (int32_t)rc;\n"
        "    uint64_t n = __atomic_load_n(&native_legacy_clients, __ATOMIC_RELAXED);\n"
        '    if (n <= 12) IOLog("M3-DISP-EVENT: newUserClient #%llu rc=0x%x uc=%p\\n", (unsigned long long)n, (unsigned)rc, uc);\n'
        "}\n"
        "extern \"C\" void native_legacy_pm_observed(unsigned step, IOReturn rc, unsigned long ordinal) {\n"
        '    IOLog("M3-DISP-PM: step=%u rc=0x%x ord=%lu\\n", step, (unsigned)rc, ordinal);\n'
        "}\n"
        "extern \"C\" void native_legacy_frame_observed(unsigned, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {}\n"
        "extern \"C\" void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}\n"
        "extern \"C\" void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *, const void *) {\n"
        "    if (accepted) {\n"
        "        uint64_t n = __atomic_add_fetch(&native_legacy_val_ok, 1, __ATOMIC_RELAXED);\n"
        '        if (n <= 8) IOLog("M3-DISP-EVENT: swap validated #%llu reason=%u\\n", (unsigned long long)n, reason);\n'
        "    } else {\n"
        "        uint64_t n = __atomic_add_fetch(&native_legacy_val_rej, 1, __ATOMIC_RELAXED);\n"
        '        if (n <= 8) IOLog("M3-DISP-EVENT: swap REJECTED #%llu reason=%u\\n", (unsigned long long)n, reason);\n'
        "    }\n"
        "}\n"
        "extern \"C\" void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t fmt, uint32_t planes, uint64_t stride, uint64_t alloc, uint64_t len) {\n"
        "    static uint32_t seen;\n"
        "    if (__atomic_fetch_add(&seen, 1, __ATOMIC_RELAXED) < 8) {\n"
        '        IOLog("M3-DISP-EVENT: surface REJECTED %llux%llu fmt=0x%x planes=%u stride=%llu alloc=%llu len=%llu\\n", w, h, fmt, planes, stride, alloc, len);\n'
        "    }\n"
        "}\n",
        "LegacyDisplayGlue24A446.cpp telemetry and default surface",
    )
    glue_txt = replace_once(
        glue_txt,
        "extern \"C\" void native_legacy_transfer_observed(IOReturn rc, const void *, uint64_t) {\n"
        "    if (rc == kIOReturnSuccess) __atomic_fetch_add(&native_legacy_transfers_ok, 1, __ATOMIC_RELAXED);\n"
        "}\n"
        "extern \"C\" void native_legacy_copy_timing_observed(uint64_t, uint64_t) {}\n"
        "extern \"C\" void native_legacy_retirement_observed(IOService *) {\n"
        "    __atomic_fetch_add(&native_legacy_retirements, 1, __ATOMIC_RELAXED);\n"
        "}\n",
        "extern \"C\" void native_legacy_transfer_observed(IOReturn rc, const void *, uint64_t bytes) {\n"
        "    static uint32_t seen;\n"
        "    if (rc == kIOReturnSuccess) {\n"
        "        uint64_t n = __atomic_add_fetch(&native_legacy_transfers_ok, 1, __ATOMIC_RELAXED);\n"
        '        if (n <= 8) IOLog("M3-DISP-EVENT: transfer OK #%llu bytes=%llu\\n", (unsigned long long)n, (unsigned long long)bytes);\n'
        "    } else if (__atomic_fetch_add(&seen, 1, __ATOMIC_RELAXED) < 8) {\n"
        '        IOLog("M3-DISP-EVENT: transfer ERR rc=0x%x bytes=%llu\\n", (unsigned)rc, (unsigned long long)bytes);\n'
        "    }\n"
        "}\n"
        "extern \"C\" void native_legacy_copy_timing_observed(uint64_t, uint64_t) {}\n"
        "extern \"C\" void native_legacy_retirement_observed(IOService *) {\n"
        "    uint64_t n = __atomic_add_fetch(&native_legacy_retirements, 1, __ATOMIC_RELAXED);\n"
        '    if (n <= 8) IOLog("M3-DISP-EVENT: retire #%llu\\n", (unsigned long long)n);\n'
        "}\n",
        "LegacyDisplayGlue24A446.cpp transfer/retire log",
    )
    glue_txt = replace_once(
        glue_txt,
        "extern \"C\" void native_legacy_vsync_observed(unsigned, unsigned) {}\n",
        "extern \"C\" void native_legacy_vsync_observed(unsigned ev, unsigned hz) {\n"
        "    if (ev == 1) {\n"
        "        uint64_t n = __atomic_add_fetch(&native_legacy_vsyncs, 1, __ATOMIC_RELAXED);\n"
        "        if (n <= 4) IOLog(\"M3-DISP-VSYNC: ev=1 (tick #%llu) hz=%u\\n\", (unsigned long long)n, hz);\n"
        "    } else {\n"
        "        static uint32_t sEvLog = 0;\n"
        "        if (__atomic_fetch_add(&sEvLog, 1, __ATOMIC_RELAXED) < 24)\n"
        "            IOLog(\"M3-DISP-VSYNC: ev=%u hz=%u\\n\", ev, hz);\n"
        "    }\n"
        "}\n",
        "LegacyDisplayGlue24A446.cpp vsync counter",
    )
    glue_txt = replace_once(
        glue_txt,
        "    if (!classes_registered) {\n"
        "        legacy_disp_mod_init();\n"
        "        gop_pres_mod_init();\n"
        "        classes_registered = true;\n"
        "    }\n",
        "    if (OSDictionary *surf_match = IOService::serviceMatching(\"IOSurfaceRoot\")) {\n"
        "        IOService *surf_root = IOService::waitForMatchingService(surf_match, 5000000000ULL);\n"
        "        surf_match->release();\n"
        '        IOLog("TB375FC GopFramebuffer: IOSurfaceRoot ready=%d\\n", surf_root != nullptr);\n'
        "        OSSafeReleaseNULL(surf_root);\n"
        "    }\n"
        "    if (!classes_registered) {\n"
        "        void *mc_handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);\n"
        '        if (!mc_handle) { IOLog("TB375FC GopFramebuffer: preModLoad failed\\n"); return; }\n'
        "        legacy_disp_mod_init();\n"
        "        gop_pres_mod_init();\n"
        "        OSReturn mc_rc = OSMetaClass::postModLoad(mc_handle);\n"
        '        if (mc_rc != kOSReturnSuccess) { IOLog("TB375FC GopFramebuffer: postModLoad failed rc=0x%x\\n", mc_rc); return; }\n'
        "        classes_registered = true;\n"
        "    }\n",
        "LegacyDisplayGlue24A446.cpp IOSurfaceRoot wait + preModLoad/postModLoad",
    )
    glue_txt = replace_once(
        glue_txt,
        '    nub->setName("display0");\n',
        '    nub->setName("display0");\n'
        "    unsigned halfResPitch = 0;\n"
        '    PE_parse_boot_argn("fb-half-res", &halfResPitch, sizeof(halfResPitch));\n'
        "    if (!halfResPitch) {\n"
        "        uint32_t dotPitch = 273u;\n"
        "        if (OSData *dp = OSData::withBytes(&dotPitch, sizeof(dotPitch))) {\n"
        '            nub->setProperty("dot-pitch", dp);\n'
        "            dp->release();\n"
        "        }\n"
        "    }\n"
        '    nub->setProperty("BuiltIn", kOSBooleanTrue);\n',
        "LegacyDisplayGlue24A446.cpp dot-pitch + BuiltIn",
    )
    glue_src = OUT_DIR / "LegacyDisplayGlue24A446.cpp"
    glue_src.write_text(glue_txt)
    glue_obj = OUT_DIR / "LegacyDisplayGlue24A446.o"
    glue_cmd = json.loads((STAGE4_GOP / "LegacyDisplayGlue24A446.command.json").read_text())
    glue_cmd = [
        str(glue_src) if tok.endswith("/LegacyDisplayGlue24A446.cpp")
        else str(glue_obj) if tok.endswith("/LegacyDisplayGlue24A446.o")
        else tok
        for tok in glue_cmd
    ]
    res = subprocess.run(glue_cmd, cwd=s4.OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Compile FAILED for LegacyDisplayGlue24A446.cpp:\n{res.stderr}\n{res.stdout}")

    # 6. Archive libGopFramebuffer.m3.a
    archive = OUT_DIR / "libGopFramebuffer.m3.a"
    archive.unlink(missing_ok=True)
    subprocess.run(
        [
            "ar", "rcs", str(archive),
            str(disp_late),
            str(STAGE4_GOP / "NativeGOPPresenter.late.o"),
            str(bind_obj),
            str(abs_obj),
            str(STAGE4_GOP / "LegacyDisplayWeakDefaults.o"),
            str(glue_obj),
        ],
        check=True,
    )
    sha = hashlib.sha256(archive.read_bytes()).hexdigest()
    print(f"PASS: Built {archive} ({archive.stat().st_size:,} B, sha256={sha[:16]}...)", flush=True)


if __name__ == "__main__":
    main()

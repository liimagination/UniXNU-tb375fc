#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build M2-D Full Verified-Root + 64 GiB Persistent Data Kernel for TB375FC iPadOS 27.0.1 (24A446, arm64e).

Reuses all verified M2-C hardware base objects (8C SMP, 7.03G RAM, 512M kmem_io, NativeSandboxGrantAll,
Tb375fcPower, Bidirectional USB CDC, Stage-4 drivers) and replaces storage + BSD root/cache/data hooks with:
  - libTb375fcIpadosStorage.a (VerifiedRoot OS + SystemOS at LBA 54,220,288 + bounded 64 GiB Data at [16,350,000..33,128,000))
  - bsd_init.o: native_source_storage_start() + strict verified OS root authentication
  - kern_exec.o: XNU_OWNER_CACHE_MOUNT + XNU_OWNER_UNION_SYSTEMOS + XNU_OWNER_BOOT_MANIFEST +
    XNU_OWNER_DATA_MOUNT + XNU_NATIVE_RAM_BLOCK + unconditional native_cryptex_os_view()
  - IOKitBSDInit.cpo: XNU_OWNER_BOOT_MANIFEST=1
"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shlex
import shutil
import struct
import subprocess
import sys
import tomllib

HERE = Path(__file__).resolve().parent
BRINGUP = HERE.parent
WORKSPACE = BRINGUP.parents[1]

M2C_DIR = BRINGUP / "m2c-base"
CDC_DIR = BRINGUP / "cdc-kernel"
STAGE4_DIR = BRINGUP / "stage4-drivers"
STAGE4_KEXTS = STAGE4_DIR / "kexts"
MACOS_BASE = WORKSPACE / "local-artifacts/macos27-firstboot"
UPSTREAM = MACOS_BASE / "upstream"
CPU_MATCH_PRELINK = MACOS_BASE / "postmmu-diag/cpu-match/prelink"
UEFI_MU_SILICIUM = WORKSPACE / "local-artifacts/kernel27-rebuild/mu-silicium"

IPADOS_TREE = WORKSPACE / "UniXNU/out/tb375fc/ipados-27.0.1-24A446/tb375fc/tree"
IPADOS_XNU_SRC = IPADOS_TREE / ".cache/xnu-work"
OBJ_DIR = IPADOS_TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
FILESET_REF = IPADOS_TREE / "build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf"
KC_PATH = WORKSPACE / "UniXNU/out/ipsw/24A446/kernelcache.decompressed"
LLVM_BIN = Path("/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin")

XNU_SRC_DIR = HERE / "xnu-src"
XNU_OBJS_DIR = HERE / "xnu-objs"
VA47_INC_DIR = HERE / "va47-include"
TMP_DIR = HERE / ".tmp"

sys.path.insert(0, str(CPU_MATCH_PRELINK))
from kc_image import Image  # noqa: E402


def load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def replace_once(text: str, old: str, new: str, label: str) -> str:
    cnt = text.count(old)
    assert cnt == 1, f"{label}: expected 1 match, got {cnt}"
    return text.replace(old, new, 1)


def collect_syms(img: Image, wanted: set[str]) -> dict[str, int]:
    return {
        name: addr
        for addr, names in img.symbols().items()
        for name in names
        if name in wanted
    }


def prepare_va47_headers() -> list[str]:
    """Generate isolated 47-bit user VA (T0SZ_USER=17) + M2-C excluded-memory headers under m2d-root/va47-include/."""
    if VA47_INC_DIR.exists():
        shutil.rmtree(VA47_INC_DIR)
    VA47_INC_DIR.mkdir(parents=True)

    # Copy M2-C excluded-memory headers first
    for rel_hdr in ("arm/pmap/pmap.h", "arm/pmap/pmap_data.h", "vm/pmap.h"):
        dst = VA47_INC_DIR / rel_hdr
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(M2C_DIR / "xnu-src/osfmk" / rel_hdr, dst)

    # 1. arm64/proc_reg.h: T0SZ_USER = 17ULL (47-bit TTBR0 user VA so PAC bits live in [63:47],
    #    keeping libobjc.A.dylib's 43-bit ISA_MASK 0x7fffffffff8 clean!) + TCR_EL1_KVA_ENTRY
    proc_reg = (IPADOS_XNU_SRC / "osfmk/arm64/proc_reg.h").read_text()
    proc_reg = replace_once(
        proc_reg,
        "#else /* __ARM64_PMAP_SUBPAGE_L1__ */\n#define T0SZ_BOOT 25ULL\n#endif /* __ARM64_PMAP_SUBPAGE_L1__ */\n#endif /* __ARM_16K_PG__ */\n",
        "#else /* __ARM64_PMAP_SUBPAGE_L1__ */\n#define T0SZ_BOOT 25ULL\n#endif /* __ARM64_PMAP_SUBPAGE_L1__ */\n#endif /* __ARM_16K_PG__ */\n\n"
        "#if (defined(BCM2837) || defined(ARM64_BOARD_CONFIG_BCM2837)) && !defined(__ARM_16K_PG__) && defined(__arm64e__)\n"
        "#define T0SZ_USER 17ULL\n"
        "#else\n"
        "#define T0SZ_USER T0SZ_BOOT\n"
        "#endif\n",
        "proc_reg.h T0SZ_USER",
    )
    proc_reg = replace_once(
        proc_reg,
        "#define TCR_EL1_16KB (TCR_EL1_BASE | (T1SZ_BOOT << TCR_T1SZ_SHIFT) | (TCR_TG0_GRANULE_16KB))\n",
        "#define TCR_EL1_16KB (TCR_EL1_BASE | (T1SZ_BOOT << TCR_T1SZ_SHIFT) | (TCR_TG0_GRANULE_16KB))\n\n"
        "#define TCR_EPD0_DISABLE (1ULL << 7)\n"
        "#if T0SZ_USER != T0SZ_BOOT\n"
        "#define TCR_EL1_KVA_ENTRY ((TCR_EL1_BOOT & ~(TCR_TSZ_MASK << TCR_T0SZ_SHIFT)) | (T0SZ_USER << TCR_T0SZ_SHIFT) | TCR_EPD0_DISABLE)\n"
        "#endif\n",
        "proc_reg.h TCR_EL1_KVA_ENTRY",
    )
    (VA47_INC_DIR / "arm64").mkdir(parents=True, exist_ok=True)
    (VA47_INC_DIR / "arm64/proc_reg.h").write_text(proc_reg)

    # 2. arm/pmap/pmap.h (already copied from M2-C with excluded-memory decls)
    pmap_h_p = VA47_INC_DIR / "arm/pmap/pmap.h"
    pmap_h = pmap_h_p.read_text()
    pmap_h = replace_once(
        pmap_h,
        "extern void set_tcr(uint64_t);\n",
        "extern void set_tcr(uint64_t);\n#if T0SZ_USER != T0SZ_BOOT\nextern void pmap_apply_user_tcr(void);\n#endif\n",
        "pmap.h pmap_apply_user_tcr",
    )
    pmap_h_p.write_text(pmap_h)

    # 3. arm/pmap/pmap_pt_geometry.h: dispatch kernel vs user 4-level 4K page table geometry
    geom_h = (IPADOS_XNU_SRC / "osfmk/arm/pmap/pmap_pt_geometry.h").read_text()
    geom_h = replace_once(
        geom_h,
        "/* The page table attributes are fixed (to allow for const propagation) */\n#define pmap_get_pt_attr(pmap) (native_pt_attr)\n",
        "#if T0SZ_USER != T0SZ_BOOT\n"
        "extern const struct page_table_attr * const native_user_pt_attr;\n"
        "#define pmap_get_pt_attr(pmap) ((pmap)->type == PMAP_TYPE_KERNEL ? native_pt_attr : native_user_pt_attr)\n"
        "#else\n"
        "/* The page table attributes are fixed (to allow for const propagation) */\n"
        "#define pmap_get_pt_attr(pmap) (native_pt_attr)\n"
        "#endif\n",
        "pmap_pt_geometry.h pmap_get_pt_attr",
    )
    (VA47_INC_DIR / "arm/pmap/pmap_pt_geometry.h").write_text(geom_h)

    # 4. mach/arm/vm_param.h: VM_USER_STRIP_MASK uses T0SZ_USER
    vm_param_h = (IPADOS_XNU_SRC / "osfmk/mach/arm/vm_param.h").read_text()
    vm_param_h = replace_once(
        vm_param_h,
        "#define VM_USER_STRIP_MASK              (-1ULL >> (T0SZ_BOOT))",
        "#define VM_USER_STRIP_MASK              (-1ULL >> (T0SZ_USER))",
        "vm_param.h VM_USER_STRIP_MASK",
    )
    (VA47_INC_DIR / "mach/arm").mkdir(parents=True, exist_ok=True)
    (VA47_INC_DIR / "mach/arm/vm_param.h").write_text(vm_param_h)

    return ["-I", str(VA47_INC_DIR)]


def compile_m2d_xnu_objects(m2c, os_uuid: str, sysos_uuid: str, data_uuid: str) -> dict[str, Path]:
    print("[1/4] Compiling M2-D + va47 (T0SZ_USER=17) + Nov12 XNU objects in parallel...", flush=True)
    XNU_SRC_DIR.mkdir(parents=True, exist_ok=True)
    XNU_OBJS_DIR.mkdir(parents=True, exist_ok=True)
    va47_inc = prepare_va47_headers()
    out = {}

    # 1. bsd_init.c
    bsd_rec = m2c.load_compile_record("bsd/DEVELOPMENT/bsd_init.o.json")
    bsd_txt = (IPADOS_XNU_SRC / "bsd/kern/bsd_init.c").read_text()
    bsd_txt = replace_once(
        bsd_txt,
        "\tvfsinit();\n",
        "\tvfsinit();\n"
        "\t{\n"
        "\t\textern void native_source_storage_start(void);\n"
        "\t\tnative_source_storage_start();\n"
        "\t}\n",
        "bsd_init.c native_source_storage_start",
    )
    bsd_txt = replace_once(
        bsd_txt,
        "\tkern_return_t result = IOKitBSDInit();\n",
        "\tkern_return_t result = IOKitBSDInit();\n"
        "\t{\n"
        "\t\textern void tb375fc_software_aes_late_start(void);\n"
        "\t\textern void tb375fc_keystore_late_start(void);\n"
        "\t\ttb375fc_software_aes_late_start();\n"
        "\t\ttb375fc_keystore_late_start();\n"
        "\t}\n",
        "bsd_init.c aes/keystore",
    )
    bsd_txt = replace_once(
        bsd_txt,
        "\textern void native_legacy_display_late_probe(void);\n"
        "\tnative_legacy_display_late_probe();\n",
        "\textern void native_legacy_display_late_probe(void);\n"
        "\tnative_legacy_display_late_probe();\n"
        "\t{\n"
        "\t\textern void tb375fc_touch_probe(void);\n"
        "\t\ttb375fc_touch_probe();\n"
        "\t}\n"
        "\t{\n"
        "\t\textern void tb375fc_buttons_probe(void);\n"
        "\t\ttb375fc_buttons_probe();\n"
        "\t}\n"
        "\t{\n"
        "\t\textern void tb375fc_backlight_probe(void);\n"
        "\t\ttb375fc_backlight_probe();\n"
        "\t}\n"
        "\t{\n"
        "\t\textern void tb375fc_mali_probe(void);\n"
        "\t\ttb375fc_mali_probe();\n"
        "\t}\n"
        "\t{\n"
        "\t\textern void tb375fc_wifi_probe(void);\n"
        "\t\ttb375fc_wifi_probe();\n"
        "\t}\n"
        "\t{\n"
        "\t\textern void tb375fc_bluetooth_probe(void);\n"
        "\t\ttb375fc_bluetooth_probe();\n"
        "\t}\n"
        "\t{\n"
        "\t\textern void tb375fc_audio_probe(void);\n"
        "\t\ttb375fc_audio_probe();\n"
        "\t}\n"
        "\t{\n"
        "\t\tthread_t m3_disp_thr = THREAD_NULL;\n"
        "\t\textern void m3_disp_watch_thread(void *arg, wait_result_t wr);\n"
        "\t\tif (kernel_thread_start((thread_continue_t)m3_disp_watch_thread, NULL, &m3_disp_thr) == KERN_SUCCESS) {\n"
        "\t\t\tthread_deallocate(m3_disp_thr);\n"
        "\t\t}\n"
        "\t}\n",
        "bsd_init.c M3 display telemetry watcher",
    )
    bsd_txt = replace_once(
        bsd_txt,
        "void\nbsd_init(void)\n{",
        "extern volatile uint32_t native_legacy_stage;\n"
        "extern volatile uint32_t native_legacy_gop_width;\n"
        "extern volatile uint32_t native_legacy_gop_height;\n"
        "extern volatile uint64_t native_legacy_transfers_ok;\n"
        "extern volatile uint64_t native_legacy_retirements;\n"
        "extern volatile uint64_t native_legacy_clients;\n"
        "extern volatile int32_t  native_legacy_client_last_rc;\n"
        "extern volatile uint64_t native_legacy_val_ok;\n"
        "extern volatile uint64_t native_legacy_val_rej;\n"
        "extern volatile uint64_t native_legacy_vsyncs;\n"
        "extern volatile uint64_t native_legacy_swap_timeouts;\n"
        "extern volatile uint32_t native_legacy_default_surf_ok;\n"
        "void m3_disp_watch_thread(void *arg __unused, wait_result_t wr __unused) {\n"
        "\tstatic int m3_disp_chan;\n"
        "\tfor (int i = 0; ; i++) {\n"
        "\t\t(void)tsleep(&m3_disp_chan, PZERO, \"m3disp\", (i < 24 ? 5 : 30) * hz);\n"
        "\t\tprintf(\"M3-DISP[%d]: stage=%u defsurf=%u gop=%ux%u clients=%llu(rc=0x%x) val=%llu/%llu xfers=%llu retires=%llu vsync=%llu to=%llu\\n\",\n"
        "\t\t    i, native_legacy_stage, native_legacy_default_surf_ok,\n"
        "\t\t    native_legacy_gop_width, native_legacy_gop_height,\n"
        "\t\t    (unsigned long long)native_legacy_clients, (unsigned)native_legacy_client_last_rc,\n"
        "\t\t    (unsigned long long)native_legacy_val_ok, (unsigned long long)native_legacy_val_rej,\n"
        "\t\t    (unsigned long long)native_legacy_transfers_ok,\n"
        "\t\t    (unsigned long long)native_legacy_retirements,\n"
        "\t\t    (unsigned long long)native_legacy_vsyncs,\n"
        "\t\t    (unsigned long long)native_legacy_swap_timeouts);\n"
        "\t}\n"
        "}\n\n"
        "void\nbsd_init(void)\n{",
        "bsd_init.c M3 display watcher def",
    )
    old_auth_block = (
        "\t\t\t\tint owner = readonly && device_vnode && native_verified_block_root_authorized(device);\n"
        "\t\t\t\tif (device_vnode) vnode_put(device_vnode);"
    )
    new_auth_block = (
        "\t\t\t\textern int native_verified_block_manifest_sha384(dev_t, const char *, uint8_t[48]);\n"
        "\t\t\t\tuint8_t root_digest[48];\n"
        "\t\t\t\tint owner = readonly && device_vnode && device != NODEV &&\n"
        "\t\t\t\t    native_verified_block_manifest_sha384(device, XNU_OWNER_ROOT_VOLUME_UUID, root_digest);\n"
        "\t\t\t\tif (device_vnode) vnode_put(device_vnode);\n"
        '\t\t\t\tprintf("IpadosRoot: root check device=0x%x readonly=%d owner=%d apple=%d\\n", (unsigned)device, readonly, owner, autherr);'
    )
    bsd_txt = replace_once(bsd_txt, old_auth_block, new_auth_block, "bsd_init.c verified OS manifest check")
    bsd_src = XNU_SRC_DIR / "bsd/kern/bsd_init.c"
    bsd_src.parent.mkdir(parents=True, exist_ok=True)
    bsd_src.write_text(bsd_txt)
    out["bsd_init.o"] = m2c.compile_from_record(
        bsd_rec, bsd_src, XNU_OBJS_DIR / "bsd_init.o",
        append_flags=[
            "-DXNU_NATIVE_LEGACY_DISPLAY=1",
            "-DXNU_OWNER_ROOT_AUDIT=1",
            "-DXNU_OWNER_ROOT_TRUST=1",
            f'-DXNU_OWNER_ROOT_VOLUME_UUID="{os_uuid}"',
        ],
        drop_prefixes=("-DXNU_NATIVE_LEGACY_DISPLAY=", "-DXNU_OWNER_ROOT_AUDIT=", "-DXNU_OWNER_ROOT_TRUST="),
    )

    # 2. kern_exec.c (SystemOS union mount + Owner Boot Manifest + 64 GiB Data mount + Cryptex OS view)
    kexec_rec = m2c.load_compile_record("bsd/DEVELOPMENT/kern_exec.o.json")
    kexec_txt = (IPADOS_XNU_SRC / "bsd/kern/kern_exec.c").read_text()
    old_data_tail = (
        "\tif (!error) native_owner_data_stage = 4;\n"
        "\tif (!error) native_gpu_addon_prepare(p, scratch);\n"
        "\tif (!error) native_staged_apps_prepare(p, scratch, data_mount);"
    )
    new_data_tail = (
        "\tif (!error) native_owner_data_stage = 4;\n"
        "\tif (!error) {\n"
        "\t\tnative_cryptex_os_view(p, scratch);\n"
        '\t\tprintf("IpadosRoot: Data mounted on /private/var dev=0x%x cryptex_view=(stage=%d status=%d)\\n",\n'
        "\t\t    (unsigned)actual, native_cryptex_os_stage, native_cryptex_os_status);\n"
        "\t}\n"
        "\tif (!error) native_gpu_addon_prepare(p, scratch);\n"
        "\tif (!error) native_staged_apps_prepare(p, scratch, data_mount);"
    )
    kexec_txt = replace_once(kexec_txt, old_data_tail, new_data_tail, "kern_exec.c unconditional cryptex view")
    old_cache_tail = "\tnative_owner_cache_checkpoint(error, cache_authorized);"
    new_cache_tail = (
        '\tprintf("IpadosRoot: SystemOS union mount stage=%d err=%d auth=%d dev=%s\\n",\n'
        "\t    native_owner_cache_stage, error, cache_authorized, native_owner_cache_device_path);\n"
        "\tnative_owner_cache_checkpoint(error, cache_authorized);"
    )
    kexec_txt = replace_once(kexec_txt, old_cache_tail, new_cache_tail, "kern_exec.c cache trace")
    kexec_txt = replace_once(
        kexec_txt,
        "\t\tKERNEL_DEBUG_CONSTANT_IST1(TRACE_STRING_EXEC, args[0], args[1],\n"
        "\t\t    args[2], args[3], (uintptr_t)thread_tid(thread));\n"
        "\t}\n",
        "\t\tKERNEL_DEBUG_CONSTANT_IST1(TRACE_STRING_EXEC, args[0], args[1],\n"
        "\t\t    args[2], args[3], (uintptr_t)thread_tid(thread));\n"
        "\t}\n"
        "\t{\n"
        "\t\tstatic unsigned va47_exec_seen;\n"
        "\t\tunsigned va47_idx = __atomic_fetch_add(&va47_exec_seen, 1, __ATOMIC_RELAXED);\n"
        "\t\tif (va47_idx < 128) {\n"
        "\t\t\tprintf(\"va47-exec[%u]: pid %d ppid %d %s\\n\", va47_idx, proc_getpid(p), p->p_ppid, p->p_comm);\n"
        "\t\t}\n"
        "\t}\n",
        "kern_exec.c va47-exec log",
    )
    psa_helper = """
#define PSA_DARWIN26_SIZE       0x100
#define PSA_DARWIN26_HEAD       0xc8
_Static_assert(sizeof(struct _posix_spawnattr) != PSA_DARWIN26_SIZE, "native and Darwin 26 spawn attributes need distinct sizes");
_Static_assert(offsetof(struct _posix_spawnattr, psa_sec_flags) == 0xaa, "native psa_sec_flags moved");
_Static_assert(offsetof(struct _posix_spawnattr, psa_crash_count) == 0xac, "native psa_crash_count moved");
_Static_assert(offsetof(struct _posix_spawnattr, psa_conclave_mem_limit) == 0xbc, "native psa_conclave_mem_limit moved");

static int
psa_from_darwin26(user_addr_t attrp, struct _posix_spawnattr *psa)
{
\tuint8_t raw[PSA_DARWIN26_HEAD];
\tuint32_t word;
\tint error;

\tif ((error = copyin(attrp, raw, sizeof(raw))) != 0) {
\t\treturn error;
\t}
\tbzero(psa, offsetof(struct _posix_spawnattr, psa_ports));
\tmemcpy(psa, raw, offsetof(struct _posix_spawnattr, psa_sec_flags));
\tmemcpy(&word, raw + 0xac, sizeof(word));
\tpsa->psa_sec_flags = (uint16_t)word;
\tmemcpy(&psa->psa_crash_count, raw + 0xb4, sizeof(psa->psa_crash_count));
\tmemcpy(&psa->psa_throttle_timeout, raw + 0xb8, sizeof(psa->psa_throttle_timeout));
\tmemcpy(&psa->psa_kqworkloop_soft_limit, raw + 0xbc, sizeof(psa->psa_kqworkloop_soft_limit));
\tmemcpy(&psa->psa_kqworkloop_hard_limit, raw + 0xc0, sizeof(psa->psa_kqworkloop_hard_limit));
\tmemcpy(&psa->psa_conclave_mem_limit, raw + 0xc4, sizeof(psa->psa_conclave_mem_limit));
\treturn 0;
}
"""
    kexec_txt = replace_once(
        kexec_txt,
        "int\nposix_spawn(proc_t ap, struct posix_spawn_args *uap, int32_t *retval)\n",
        psa_helper + "\nint\nposix_spawn(proc_t ap, struct posix_spawn_args *uap, int32_t *retval)\n",
        "kern_exec.c psa_from_darwin26 def",
    )
    kexec_txt = replace_once(
        kexec_txt,
        "\t\t\tif ((error = copyin(px_args.attrp, &px_sa, px_sa_offset)) != 0) {\n\t\t\t\tgoto bad;\n\t\t\t}\n",
        "\t\t\tif (px_args.attr_size == PSA_DARWIN26_SIZE) {\n"
        "\t\t\t\tif ((error = psa_from_darwin26(px_args.attrp, &px_sa)) != 0) {\n"
        "\t\t\t\t\tgoto bad;\n"
        "\t\t\t\t}\n"
        "\t\t\t} else if ((error = copyin(px_args.attrp, &px_sa, px_sa_offset)) != 0) {\n"
        "\t\t\t\tgoto bad;\n"
        "\t\t\t}\n",
        "kern_exec.c psa_from_darwin26 call",
    )
    kexec_txt = replace_once(
        kexec_txt,
        '\t    sizeof(extensions_point), "/System/Library/Extensions/AGXMetalA10.bundle",\n'
        '\t    "/System/Library/Extensions/NativeAdrenoMetal.bundle/Info.plist", &native_gpu_addon_stage,\n'
        '\t    &native_gpu_addon_status);\n',
        '\t    sizeof(extensions_point), "/System/Library/Extensions/AGXMetalG17G.bundle",\n'
        '\t    "/System/Library/Extensions/NativeAdrenoMetal.bundle/Info.plist", &native_gpu_addon_stage,\n'
        '\t    &native_gpu_addon_status);\n'
        '\tprintf("M5-GPU-ADDON: files=%d written=%d same=%d failed=%d err=%d ext_stage=%d ext_status=%d\\n",\n'
        '\t    native_gpu_addon_files, native_gpu_addon_written, native_gpu_addon_same,\n'
        '\t    native_gpu_addon_failed, native_gpu_addon_error, native_gpu_addon_stage, native_gpu_addon_status);\n',
        "kern_exec.c AGXMetalG17G probe & M5-GPU-ADDON log",
    )
    kexec_txt = replace_once(
        kexec_txt,
        '\tstatic const char wallpaper_source[] = "/private/var/ngpu/wallpaper",\n'
        '\t    wallpaper_point[] = "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/"\n'
        '\t    "7570.iPadOS_17_Flat-1024w-1366h@2x~ipad.wallpaper/7570.iPadOS_17_Flat_Background-1024w-1366h@2x~ipad.ca";\n'
        '\tnative_gpu_addon_mount(p, scratch, 0x800, wallpaper_source, sizeof(wallpaper_source), wallpaper_point, sizeof(wallpaper_point),\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17_Flat-1024w-1366h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Flat_Background-1024w-1366h@2x~ipad.ca/assets/J120.HEIC",\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17_Flat-1024w-1366h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Flat_Background-1024w-1366h@2x~ipad.ca/J120.png", &native_gpu_addon3_stage, &native_gpu_addon3_status);\n',
        '\t/* iPadOS 27 (24A446 iPad17,3) default wallpaper 7570 Background + Floating PNG overlays (both 1032w-1376h & 834w-1210h). */\n'
        '\tstatic const char wallpaper_source[] = "/private/var/ngpu/wallpaper",\n'
        '\t    wallpaper_point[] = "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/"\n'
        '\t    "7570.iPadOS_17-1032w-1376h@2x~ipad.wallpaper/7570.iPadOS_17_Background-1032w-1376h@2x~ipad.ca";\n'
        '\tnative_gpu_addon_mount(p, scratch, 0x800, wallpaper_source, sizeof(wallpaper_source), wallpaper_point, sizeof(wallpaper_point),\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17-1032w-1376h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Background-1032w-1376h@2x~ipad.ca/assets/Background Light.HEIC",\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17-1032w-1376h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Background-1032w-1376h@2x~ipad.ca/Background-Light.png", &native_gpu_addon3_stage, &native_gpu_addon3_status);\n'
        '\tvolatile int wp_flt_stage = 0, wp_flt_status = -1;\n'
        '\tstatic const char wp_flt_source[] = "/private/var/ngpu/wallpaper-floating",\n'
        '\t    wp_flt_point[] = "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/"\n'
        '\t    "7570.iPadOS_17-1032w-1376h@2x~ipad.wallpaper/7570.iPadOS_17_Floating-1032w-1376h@2x~ipad.ca";\n'
        '\tnative_gpu_addon_mount(p, scratch, 0x800, wp_flt_source, sizeof(wp_flt_source), wp_flt_point, sizeof(wp_flt_point),\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17-1032w-1376h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Floating-1032w-1376h@2x~ipad.ca/assets/Aqua Light.HEIC",\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17-1032w-1376h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Floating-1032w-1376h@2x~ipad.ca/Aqua-Light.png", &wp_flt_stage, &wp_flt_status);\n'
        '\tvolatile int wp8_bg_stage = 0, wp8_bg_status = -1, wp8_flt_stage = 0, wp8_flt_status = -1;\n'
        '\tstatic const char wp8_bg_point[] = "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/"\n'
        '\t    "7570.iPadOS_17-834w-1210h@2x~ipad.wallpaper/7570.iPadOS_17_Background-834w-1210h@2x~ipad.ca";\n'
        '\tnative_gpu_addon_mount(p, scratch, 0x800, wallpaper_source, sizeof(wallpaper_source), wp8_bg_point, sizeof(wp8_bg_point),\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17-834w-1210h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Background-834w-1210h@2x~ipad.ca/assets/Background Light.HEIC",\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17-834w-1210h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Background-834w-1210h@2x~ipad.ca/Background-Light.png", &wp8_bg_stage, &wp8_bg_status);\n'
        '\tstatic const char wp8_flt_point[] = "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/"\n'
        '\t    "7570.iPadOS_17-834w-1210h@2x~ipad.wallpaper/7570.iPadOS_17_Floating-834w-1210h@2x~ipad.ca";\n'
        '\tnative_gpu_addon_mount(p, scratch, 0x800, wp_flt_source, sizeof(wp_flt_source), wp8_flt_point, sizeof(wp8_flt_point),\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17-834w-1210h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Floating-834w-1210h@2x~ipad.ca/assets/Aqua Light.HEIC",\n'
        '\t    "/Library/Wallpaper/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17-834w-1210h@2x~ipad.wallpaper/"\n'
        '\t    "7570.iPadOS_17_Floating-834w-1210h@2x~ipad.ca/Aqua-Light.png", &wp8_flt_stage, &wp8_flt_status);\n'
        '\tprintf("M5-WALLPAPER: 1032_bg=(%d/%d) 1032_flt=(%d/%d) 834_bg=(%d/%d) 834_flt=(%d/%d)\\n",\n'
        '\t    native_gpu_addon3_stage, native_gpu_addon3_status, wp_flt_stage, wp_flt_status,\n'
        '\t    wp8_bg_stage, wp8_bg_status, wp8_flt_stage, wp8_flt_status);\n'
        '\t{\n'
        '\t    uint32_t as_en = 0;\n'
        '\t    if (PE_parse_boot_argn("appsync", &as_en, sizeof(as_en)) && as_en == 1) {\n'
        '\t        /* Ensure writable /private/var/mobile/AppSync exists so Wi-Fi Stage 1 can populate it */\n'
        '\t        (void)native_gpu_addon_parents(p, scratch, "/private/var/mobile/AppSync/.keep");\n'
        '\t        vnode_t asvp = NULLVP;\n'
        '\t        if (!vnode_lookup("/private/var/mobile/AppSync", 0, &asvp, vfs_context_current())) {\n'
        '\t            struct vnode_attr asva;\n'
        '\t            VATTR_INIT(&asva);\n'
        '\t            VATTR_SET(&asva, va_mode, 0777);\n'
        '\t            (void)vnode_setattr(asvp, &asva, vfs_context_current());\n'
        '\t            vnode_put(asvp);\n'
        '\t        }\n'
        '\t        vnode_t rdy = NULLVP;\n'
        '\t        if (!vnode_lookup("/private/var/mobile/AppSync/.appsync-ready", 0, &rdy, vfs_context_current())) {\n'
        '\t            vnode_put(rdy);\n'
        '\t            volatile int as_lib_st = 0, as_lib_rc = -1, as_lex_st = 0, as_lex_rc = -1;\n'
        '\t            volatile int as_hlp_st = 0, as_hlp_rc = -1;\n'
        '\t            static const char as_lib_s[] = "/private/var/mobile/AppSync/lib", as_lib_p[] = "/usr/lib";\n'
        '\t            static const char as_lex_s[] = "/private/var/mobile/AppSync/libexec", as_lex_p[] = "/usr/libexec";\n'
        '\t            static const char as_hlp_s[] = "/private/var/mobile/AppSync/helper",\n'
        '\t                as_hlp_p[] = "/System/Library/PrivateFrameworks/MobileInstallation.framework/XPCServices/com.apple.MobileInstallationHelperService.xpc";\n'
        '\t            /* Run 30: Do NOT bindfs-mount over /System/Library/CoreServices! bindfs sets\n'
        '\t             * MNT_DONTBROWSE + ephemeral fsid + f_create_time=0, causing lsd to lose\n'
        '\t             * com.apple.springboard on the next reboot ("Got nil for _systemAppInfo.").\n'
        '\t             * SpringBoard AppSync FrontBoard hook now lives in NativeAdrenoMetal.bundle. */\n'
        '\t            native_gpu_addon_mount(p, scratch, 0x800, as_lib_s, sizeof(as_lib_s), as_lib_p, sizeof(as_lib_p),\n'
        '\t                "/usr/lib/dyld", "/usr/lib/UniXNUAppSync.dylib", &as_lib_st, &as_lib_rc);\n'
        '\t            native_gpu_addon_mount(p, scratch, 0x800, as_lex_s, sizeof(as_lex_s), as_lex_p, sizeof(as_lex_p),\n'
        '\t                "/usr/libexec/mobile_installation_proxy", "/usr/libexec/unixnu-appinst", &as_lex_st, &as_lex_rc);\n'
        '\t            native_gpu_addon_mount(p, scratch, 0x800, as_hlp_s, sizeof(as_hlp_s), as_hlp_p, sizeof(as_hlp_p),\n'
        '\t                "/System/Library/PrivateFrameworks/MobileInstallation.framework/XPCServices/com.apple.MobileInstallationHelperService.xpc/Info.plist",\n'
        '\t                "/System/Library/PrivateFrameworks/MobileInstallation.framework/XPCServices/com.apple.MobileInstallationHelperService.xpc/UniXNUAppSync.runtime",\n'
        '\t                &as_hlp_st, &as_hlp_rc);\n'
        '\t            printf("M5-APPSYNC: lib=(%d/%d) libexec=(%d/%d) helper=(%d/%d) cs=skipped(metal-hook)\\n",\n'
        '\t                as_lib_st, as_lib_rc, as_lex_st, as_lex_rc, as_hlp_st, as_hlp_rc);\n'
        '\t        } else {\n'
        '\t            printf("M5-APPSYNC: waiting for /private/var/mobile/AppSync/.appsync-ready\\n");\n'
        '\t        }\n'
        '\t    }\n'
        '\t}\n'
        '\t{\n'
        '\t    uint32_t bt_en = 0;\n'
        '\t    if (PE_parse_boot_argn("bt", &bt_en, sizeof(bt_en)) && bt_en >= 1) {\n'
        '\t        (void)native_gpu_addon_parents(p, scratch, "/private/var/mobile/Bluetooth/.keep");\n'
        '\t        vnode_t btvp = NULLVP;\n'
        '\t        if (!vnode_lookup("/private/var/mobile/Bluetooth", 0, &btvp, vfs_context_current())) {\n'
        '\t            struct vnode_attr btva;\n'
        '\t            VATTR_INIT(&btva);\n'
        '\t            VATTR_SET(&btva, va_mode, 0777);\n'
        '\t            (void)vnode_setattr(btvp, &btva, vfs_context_current());\n'
        '\t            vnode_put(btvp);\n'
        '\t        }\n'
        '\t        vnode_t btrdy = NULLVP;\n'
        '\t        if (!vnode_lookup("/private/var/mobile/Bluetooth/.bt-ready", 0, &btrdy, vfs_context_current())) {\n'
        '\t            vnode_put(btrdy);\n'
        '\t            volatile int bt_lib_st = 0, bt_lib_rc = -1, bt_bin_st = 0, bt_bin_rc = -1, bt_xpc_st = 0, bt_xpc_rc = -1;\n'
        '\t            static const char bt_lib_s[] = "/private/var/mobile/Bluetooth/lib", bt_lib_p[] = "/usr/lib";\n'
        '\t            static const char bt_bin_s[] = "/private/var/mobile/Bluetooth/bin", bt_bin_p[] = "/usr/sbin";\n'
        '\t            static const char bt_xpc_s[] = "/private/var/mobile/Bluetooth/xpc", bt_xpc_p[] = "/System/Library/xpc";\n'
        '\t            vnode_t qbtlib = NULLVP;\n'
        '\t            if (!vnode_lookup("/usr/lib/QcaBTType0.dylib", 0, &qbtlib, vfs_context_current())) {\n'
        '\t                vnode_put(qbtlib);\n'
        '\t                bt_lib_st = 9; bt_lib_rc = 0;\n'
        '\t            } else {\n'
        '\t                native_gpu_addon_mount(p, scratch, 0x800, bt_lib_s, sizeof(bt_lib_s), bt_lib_p, sizeof(bt_lib_p),\n'
        '\t                    "/usr/lib/dyld", "/usr/lib/QcaBTType0.dylib", &bt_lib_st, &bt_lib_rc);\n'
        '\t            }\n'
        '\t            native_gpu_addon_mount(p, scratch, 0x800, bt_bin_s, sizeof(bt_bin_s), bt_bin_p, sizeof(bt_bin_p),\n'
        '\t                "/usr/sbin/bluetoothd", "/usr/sbin/QcaBluetooth.runtime", &bt_bin_st, &bt_bin_rc);\n'
        '\t            native_gpu_addon_mount(p, scratch, 0x800, bt_xpc_s, sizeof(bt_xpc_s), bt_xpc_p, sizeof(bt_xpc_p),\n'
        '\t                "/System/Library/xpc/launchd.plist", "/System/Library/xpc/QcaBluetooth.xpc", &bt_xpc_st, &bt_xpc_rc);\n'
        '\t            printf("M5-BT: lib=(%d/%d) bin=(%d/%d) xpc=(%d/%d)\\n",\n'
        '\t                bt_lib_st, bt_lib_rc, bt_bin_st, bt_bin_rc, bt_xpc_st, bt_xpc_rc);\n'
        '\t        } else {\n'
        '\t            printf("M5-BT: waiting for /private/var/mobile/Bluetooth/.bt-ready\\n");\n'
        '\t        }\n'
        '\t    }\n'
        '\t}\n'
        '\t{\n'
        '\t    uint32_t aud_en = 0;\n'
        '\t    if (PE_parse_boot_argn("audio", &aud_en, sizeof(aud_en)) && aud_en >= 1) {\n'
        '\t        volatile int aud_hal_st = 0, aud_hal_rc = -1;\n'
        '\t        static const char aud_hal_s[] = "/private/var/ngpu/audio", aud_hal_p[] = "/System/Library/Audio/Plug-Ins/HAL";\n'
        '\t        native_gpu_addon_mount(p, scratch, 0x800, aud_hal_s, sizeof(aud_hal_s), aud_hal_p, sizeof(aud_hal_p),\n'
        '\t            "/System/Library/Audio/Plug-Ins/HAL",\n'
        '\t            "/System/Library/Audio/Plug-Ins/HAL/ShengAudio.driver/Info.plist", &aud_hal_st, &aud_hal_rc);\n'
        '\t        printf("M5-AUDIO: hal=(%d/%d)\\n", aud_hal_st, aud_hal_rc);\n'
        '\t    }\n'
        '\t}\n'
        '\t{\n'
        '\t    /* Mount writable /private/var/mobile/CryptexApp as MNT_UNION over /private/preboot/Cryptexes/App */\n'
        '\t    (void)native_gpu_addon_parents(p, scratch, "/private/var/mobile/CryptexApp/.keep");\n'
        '\t    (void)native_gpu_addon_parents(p, scratch, "/private/var/ngpu/preboot/Cryptexes/App/.keep");\n'
        '\t    vnode_t cvp = NULLVP;\n'
        '\t    if (!vnode_lookup("/private/var/mobile/CryptexApp", 0, &cvp, vfs_context_current())) {\n'
        '\t        struct vnode_attr va;\n'
        '\t        VATTR_INIT(&va);\n'
        '\t        VATTR_SET(&va, va_mode, 0777);\n'
        '\t        (void)vnode_setattr(cvp, &va, vfs_context_current());\n'
        '\t        vnode_put(cvp);\n'
        '\t    }\n'
        '\t    int app_bind_err = native_cryptex_os_bind(p, scratch, "/private/var/mobile/CryptexApp",\n'
        '\t        "/private/preboot/Cryptexes/App", MNT_UNION);\n'
        '\t    printf("M5-CRYPTEX-APP: bind_err=%d\\n", app_bind_err);\n'
        '\t}\n',
        "kern_exec.c iPadOS 27 dual-size Background+Floating PNG wallpaper overlays + AppSync 24A446 mounts",
    )
    # Also drop mobile MobileGestalt preference caches so /buttons (home-button-type=2) & /product/thin-bezel=1 apply immediately
    kexec_txt = replace_once(
        kexec_txt,
        '\tnative_gestalt_cache_status = error;\n}',
        '\tnative_gestalt_cache_status = error;\n'
        '\tstatic const char *const kMgPrefs[] = {\n'
        '\t    "/private/var/mobile/Library/Preferences/com.apple.MobileGestalt.plist",\n'
        '\t    "/private/var/mobile/Library/Preferences/com.apple.mobilegestalt.plist",\n'
        '\t};\n'
        '\tfor (unsigned mi = 0; mi < 2u; ++mi) {\n'
        '\t    if (!copyout(kMgPrefs[mi], request.path, strlen(kMgPrefs[mi]) + 1)) {\n'
        '\t        (void)unlink(p, &request, &result);\n'
        '\t    }\n'
        '\t}\n'
        '}',
        "kern_exec.c drop mobile MobileGestalt preference caches",
    )
    # Replace hardcoded sheng UUID in native_ls_store_drop() with a dynamic scan of
    # both InternalDaemon and Data/System Library/Caches for com.apple.LaunchServices-*
    # (one-shot marker ls-store-rebuilt-7 to recover from unclean-unmount .csstore corruption).
    old_ls_drop = (
        '\tstatic const char marker[] = "/private/var/ngpu/ls-store-rebuilt-1";\n'
        '\tstatic const char caches[] = "/private/var/mobile/Containers/Data/InternalDaemon/5C583048-0C53-456F-B110-BB12068B787F/Library/Caches";\n'
        '\tstatic const char prefix[] = "com.apple.LaunchServices-";\n'
        '\tvfs_context_t ctx = vfs_context_current();\n'
        '\tvnode_t vp = NULLVP;\n'
        '\tif (!vnode_lookup(marker, 0, &vp, ctx)) {\n'
        '\t\tvnode_put(vp);\n'
        '\t\tnative_ls_store_status = -2;\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tint error = vnode_lookup(caches, 0, &vp, ctx);\n'
        '\tif (error) {\n'
        '\t\tnative_ls_store_status = -error;\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tchar names[8][64];\n'
        '\tunsigned found = 0;\n'
        '\tchar *buffer = kalloc_data(4096, Z_WAITOK);\n'
        '\tuio_t uio = buffer ? uio_create(1, 0, UIO_SYSSPACE, UIO_READ) : NULL;\n'
        '\tint eof = 0;\n'
        '\twhile (uio && !eof && found < 8) {\n'
        '\t\tuio_reset(uio, uio_offset(uio), UIO_SYSSPACE, UIO_READ);\n'
        '\t\tuio_addiov(uio, CAST_USER_ADDR_T(buffer), 4096);\n'
        '\t\tint entries = 0;\n'
        '\t\tif ((error = VNOP_READDIR(vp, uio, 0, &eof, &entries, ctx))) {\n'
        '\t\t\tbreak;\n'
        '\t\t}\n'
        '\t\tconst size_t used = 4096 - (size_t)uio_resid(uio);\n'
        '\t\tif (!used) {\n'
        '\t\t\tbreak;\n'
        '\t\t}\n'
        '\t\tfor (size_t at = 0; at + sizeof(struct dirent) - sizeof(((struct dirent *)0)->d_name) <= used && found < 8;) {\n'
        '\t\t\tconst struct dirent *entry = (const struct dirent *)(buffer + at);\n'
        '\t\t\tif (!entry->d_reclen) {\n'
        '\t\t\t\tbreak;\n'
        '\t\t\t}\n'
        '\t\t\tif (entry->d_namlen < sizeof(names[0]) && !strncmp(entry->d_name, prefix, sizeof(prefix) - 1)) {\n'
        '\t\t\t\tmemcpy(names[found], entry->d_name, entry->d_namlen);\n'
        '\t\t\t\tnames[found++][entry->d_namlen] = 0;\n'
        '\t\t\t}\n'
        '\t\t\tat += entry->d_reclen;\n'
        '\t\t}\n'
        '\t}\n'
        '\tif (uio) {\n'
        '\t\tuio_free(uio);\n'
        '\t}\n'
        '\tif (buffer) {\n'
        '\t\tkfree_data(buffer, 4096);\n'
        '\t}\n'
        '\tvnode_put(vp);\n'
        '\tif (error) {\n'
        '\t\tnative_ls_store_status = -error;\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tint removed = 0;\n'
        '\tchar path[192];\n'
        '\tfor (unsigned i = 0; i < found; ++i) {\n'
        '\t\tsnprintf(path, sizeof(path), "%s/%s", caches, names[i]);\n'
        '\t\tstruct unlink_args request = {.path = scratch + 0xc00};\n'
        '\t\tint32_t result = 0;\n'
        '\t\tif (!copyout(path, request.path, strlen(path) + 1) && !unlink(p, &request, &result)) {\n'
        '\t\t\tremoved++;\n'
        '\t\t}\n'
        '\t}\n'
        '\t(void)native_gpu_addon_write(marker, (const uint8_t *)"1\\n", 2, 0644, ctx);\n'
        '\tnative_ls_store_status = removed;\n'
        '}'
    )
    new_ls_drop = (
        '\tstatic const char marker[] = "/private/var/ngpu/ls-store-fsids";\n'
        '\tstatic const char *const kRoots[2] = {\n'
        '\t\t"/private/var/mobile/Containers/Data/InternalDaemon",\n'
        '\t\t"/private/var/containers/Data/System",\n'
        '\t};\n'
        '\tstatic const char *const kFsidPaths[4] = {\n'
        '\t\t"/", "/System/Cryptexes/OS", "/private/var", "/private/preboot/Cryptexes/App",\n'
        '\t};\n'
        '\tstatic const char prefix[] = "com.apple.LaunchServices-";\n'
        '\tvfs_context_t ctx = vfs_context_current();\n'
        '\tuint32_t fsids[4] = {0, 0, 0, 0};\n'
        '\tfor (unsigned fi = 0; fi < 4u; ++fi) {\n'
        '\t\tvnode_t fvp = NULLVP;\n'
        '\t\tif (!vnode_lookup(kFsidPaths[fi], 0, &fvp, ctx)) {\n'
        '\t\t\tmount_t fmp = vnode_mount(fvp);\n'
        '\t\t\tif (fmp) fsids[fi] = (uint32_t)fmp->mnt_vfsstat.f_fsid.val[0];\n'
        '\t\t\tvnode_put(fvp);\n'
        '\t\t}\n'
        '\t}\n'
        '\tchar cur_sig[64];\n'
        '\tsnprintf(cur_sig, sizeof(cur_sig), "v10:%08x:%08x:%08x:%08x\\n",\n'
        '\t    fsids[0], fsids[1], fsids[2], fsids[3]);\n'
        '\tconst size_t cur_len = strlen(cur_sig);\n'
        '\tchar saved_sig[64];\n'
        '\tmemset(saved_sig, 0, sizeof(saved_sig));\n'
        '\tvnode_t vp = NULLVP;\n'
        '\tif (!vnode_lookup(marker, 0, &vp, ctx)) {\n'
        '\t\tint resid = 0;\n'
        '\t\tint rerr = vn_rdwr(UIO_READ, vp, saved_sig, (int)(sizeof(saved_sig) - 1), 0,\n'
        '\t\t    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));\n'
        '\t\tvnode_put(vp);\n'
        '\t\tif (!rerr && !strcmp(saved_sig, cur_sig)) {\n'
        '\t\t\tunsigned forceDrop = 0;\n'
        '\t\t\tPE_parse_boot_argn("ls-drop", &forceDrop, sizeof(forceDrop));\n'
        '\t\t\tlong long valid_sz = 0;\n'
        '\t\t\tif (!forceDrop) {\n'
        '\t\t\t\tvnode_t dvp = NULLVP;\n'
        '\t\t\t\tif (!vnode_lookup(kRoots[0], 0, &dvp, ctx)) {\n'
        '\t\t\t\t\tchar *db = kalloc_data(4096, Z_WAITOK);\n'
        '\t\t\t\t\tuio_t du = db ? uio_create(1, 0, UIO_SYSSPACE, UIO_READ) : NULL;\n'
        '\t\t\t\t\tint deof = 0;\n'
        '\t\t\t\t\twhile (du && !deof && valid_sz < (8LL << 20)) {\n'
        '\t\t\t\t\t\tuio_reset(du, uio_offset(du), UIO_SYSSPACE, UIO_READ);\n'
        '\t\t\t\t\t\tuio_addiov(du, CAST_USER_ADDR_T(db), 4096);\n'
        '\t\t\t\t\t\tint dent = 0;\n'
        '\t\t\t\t\t\tif (VNOP_READDIR(dvp, du, 0, &deof, &dent, ctx)) break;\n'
        '\t\t\t\t\t\tsize_t dused = 4096 - (size_t)uio_resid(du);\n'
        '\t\t\t\t\t\tif (!dused) break;\n'
        '\t\t\t\t\t\tfor (size_t at = 0; at + sizeof(struct dirent) - sizeof(((struct dirent *)0)->d_name) <= dused && valid_sz < (8LL << 20);) {\n'
        '\t\t\t\t\t\t\tconst struct dirent *de = (const struct dirent *)(db + at);\n'
        '\t\t\t\t\t\t\tif (!de->d_reclen) break;\n'
        '\t\t\t\t\t\t\tif (de->d_namlen >= 8 && de->d_namlen < 64 && de->d_name[0] != \'.\') {\n'
        '\t\t\t\t\t\t\t\tchar cand[160];\n'
        '\t\t\t\t\t\t\t\tsnprintf(cand, sizeof(cand), "%s/%.*s/Library/Caches", kRoots[0], (int)de->d_namlen, de->d_name);\n'
        '\t\t\t\t\t\t\t\tvnode_t cvp = NULLVP;\n'
        '\t\t\t\t\t\t\t\tif (!vnode_lookup(cand, 0, &cvp, ctx)) {\n'
        '\t\t\t\t\t\t\t\t\tchar *cb = kalloc_data(4096, Z_WAITOK);\n'
        '\t\t\t\t\t\t\t\t\tuio_t cu = cb ? uio_create(1, 0, UIO_SYSSPACE, UIO_READ) : NULL;\n'
        '\t\t\t\t\t\t\t\t\tint ceof = 0;\n'
        '\t\t\t\t\t\t\t\t\twhile (cu && !ceof && valid_sz < (8LL << 20)) {\n'
        '\t\t\t\t\t\t\t\t\t\tuio_reset(cu, uio_offset(cu), UIO_SYSSPACE, UIO_READ);\n'
        '\t\t\t\t\t\t\t\t\t\tuio_addiov(cu, CAST_USER_ADDR_T(cb), 4096);\n'
        '\t\t\t\t\t\t\t\t\t\tint cent = 0;\n'
        '\t\t\t\t\t\t\t\t\t\tif (VNOP_READDIR(cvp, cu, 0, &ceof, &cent, ctx)) break;\n'
        '\t\t\t\t\t\t\t\t\t\tsize_t cused = 4096 - (size_t)uio_resid(cu);\n'
        '\t\t\t\t\t\t\t\t\t\tif (!cused) break;\n'
        '\t\t\t\t\t\t\t\t\t\tfor (size_t cat = 0; cat + sizeof(struct dirent) - sizeof(((struct dirent *)0)->d_name) <= cused && valid_sz < (8LL << 20);) {\n'
        '\t\t\t\t\t\t\t\t\t\t\tconst struct dirent *ce = (const struct dirent *)(cb + cat);\n'
        '\t\t\t\t\t\t\t\t\t\t\tif (!ce->d_reclen) break;\n'
        '\t\t\t\t\t\t\t\t\t\t\tif (ce->d_namlen < 96 && !strncmp(ce->d_name, prefix, sizeof(prefix) - 1)) {\n'
        '\t\t\t\t\t\t\t\t\t\t\t\tchar p2[224];\n'
        '\t\t\t\t\t\t\t\t\t\t\t\tsnprintf(p2, sizeof(p2), "%s/%.*s", cand, (int)ce->d_namlen, ce->d_name);\n'
        '\t\t\t\t\t\t\t\t\t\t\t\tvnode_t fvp = NULLVP;\n'
        '\t\t\t\t\t\t\t\t\t\t\t\tif (!vnode_lookup(p2, 0, &fvp, ctx)) {\n'
        '\t\t\t\t\t\t\t\t\t\t\t\t\tstruct vnode_attr fva;\n'
        '\t\t\t\t\t\t\t\t\t\t\t\t\tVATTR_INIT(&fva);\n'
        '\t\t\t\t\t\t\t\t\t\t\t\t\tVATTR_WANTED(&fva, va_data_size);\n'
        '\t\t\t\t\t\t\t\t\t\t\t\t\tif (!vnode_getattr(fvp, &fva, ctx) && VATTR_IS_SUPPORTED(&fva, va_data_size) && (long long)fva.va_data_size > valid_sz) {\n'
        '\t\t\t\t\t\t\t\t\t\t\t\t\t\tvalid_sz = (long long)fva.va_data_size;\n'
        '\t\t\t\t\t\t\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\t\t\t\t\t\t\tvnode_put(fvp);\n'
        '\t\t\t\t\t\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\t\t\t\t\tcat += ce->d_reclen;\n'
        '\t\t\t\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\t\t\tif (cu) uio_free(cu);\n'
        '\t\t\t\t\t\t\t\t\tif (cb) kfree_data(cb, 4096);\n'
        '\t\t\t\t\t\t\t\t\tvnode_put(cvp);\n'
        '\t\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\tat += de->d_reclen;\n'
        '\t\t\t\t\t\t}\n'
        '\t\t\t\t\t}\n'
        '\t\t\t\t\tif (du) uio_free(du);\n'
        '\t\t\t\t\tif (db) kfree_data(db, 4096);\n'
        '\t\t\t\t\tvnode_put(dvp);\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t\tif (valid_sz >= (8LL << 20)) {\n'
        '\t\t\t\tprintf("M5-LS-FSIDS: keep valid csstore (%lld B, sig=%.*s) — fast cold boot!\\n", valid_sz, (int)(cur_len - 1), cur_sig);\n'
        '\t\t\t\tnative_ls_store_status = 0;\n'
        '\t\t\t\treturn;\n'
        '\t\t\t}\n'
        '\t\t\tprintf("M5-LS-FSIDS: csstore incomplete/forced (sz=%lld force=%u) — rebuilding %.*s\\n", valid_sz, forceDrop, (int)(cur_len - 1), cur_sig);\n'
        '\t\t}\n'
        '\t}\n'
        '\tprintf("M5-LS-FSIDS: rebuild cur=%.*s prev=%s\\n",\n'
        '\t    (int)(cur_len - 1), cur_sig, saved_sig[0] ? saved_sig : "none");\n'
        '\tint removed = 0;\n'
        '\tfor (unsigned ri = 0; ri < 2u; ++ri) {\n'
        '\t\tconst char *daemon_root = kRoots[ri];\n'
        '\t\tvp = NULLVP;\n'
        '\t\tif (vnode_lookup(daemon_root, 0, &vp, ctx) != 0) continue;\n'
        '\t\tchar *dbuf = kalloc_data(4096, Z_WAITOK);\n'
        '\t\tuio_t duio = dbuf ? uio_create(1, 0, UIO_SYSSPACE, UIO_READ) : NULL;\n'
        '\t\tint deof = 0;\n'
        '\t\twhile (duio && !deof) {\n'
        '\t\t\tuio_reset(duio, uio_offset(duio), UIO_SYSSPACE, UIO_READ);\n'
        '\t\t\tuio_addiov(duio, CAST_USER_ADDR_T(dbuf), 4096);\n'
        '\t\t\tint dent = 0;\n'
        '\t\t\tif (VNOP_READDIR(vp, duio, 0, &deof, &dent, ctx)) break;\n'
        '\t\t\tconst size_t dused = 4096 - (size_t)uio_resid(duio);\n'
        '\t\t\tif (!dused) break;\n'
        '\t\t\tfor (size_t at = 0; at + sizeof(struct dirent) - sizeof(((struct dirent *)0)->d_name) <= dused;) {\n'
        '\t\t\t\tconst struct dirent *de = (const struct dirent *)(dbuf + at);\n'
        '\t\t\t\tif (!de->d_reclen) break;\n'
        '\t\t\t\tif (de->d_namlen >= 8 && de->d_namlen < 64 && de->d_name[0] != \'.\') {\n'
        '\t\t\t\t\tchar cand[160];\n'
        '\t\t\t\t\tsnprintf(cand, sizeof(cand), "%s/%.*s/Library/Caches", daemon_root, (int)de->d_namlen, de->d_name);\n'
        '\t\t\t\t\tvnode_t cvp = NULLVP;\n'
        '\t\t\t\t\tif (!vnode_lookup(cand, 0, &cvp, ctx)) {\n'
        '\t\t\t\t\t\tchar names[16][96];\n'
        '\t\t\t\t\t\tunsigned found = 0;\n'
        '\t\t\t\t\t\tchar *cbuf = kalloc_data(4096, Z_WAITOK);\n'
        '\t\t\t\t\t\tuio_t cuio = cbuf ? uio_create(1, 0, UIO_SYSSPACE, UIO_READ) : NULL;\n'
        '\t\t\t\t\t\tint ceof = 0;\n'
        '\t\t\t\t\t\twhile (cuio && !ceof && found < 16u) {\n'
        '\t\t\t\t\t\t\tuio_reset(cuio, uio_offset(cuio), UIO_SYSSPACE, UIO_READ);\n'
        '\t\t\t\t\t\t\tuio_addiov(cuio, CAST_USER_ADDR_T(cbuf), 4096);\n'
        '\t\t\t\t\t\t\tint cent = 0;\n'
        '\t\t\t\t\t\t\tif (VNOP_READDIR(cvp, cuio, 0, &ceof, &cent, ctx)) break;\n'
        '\t\t\t\t\t\t\tconst size_t cused = 4096 - (size_t)uio_resid(cuio);\n'
        '\t\t\t\t\t\t\tif (!cused) break;\n'
        '\t\t\t\t\t\t\tfor (size_t cat = 0; cat + sizeof(struct dirent) - sizeof(((struct dirent *)0)->d_name) <= cused && found < 16u;) {\n'
        '\t\t\t\t\t\t\t\tconst struct dirent *ce = (const struct dirent *)(cbuf + cat);\n'
        '\t\t\t\t\t\t\t\tif (!ce->d_reclen) break;\n'
        '\t\t\t\t\t\t\t\tif (ce->d_namlen < sizeof(names[0]) && !strncmp(ce->d_name, prefix, sizeof(prefix) - 1)) {\n'
        '\t\t\t\t\t\t\t\t\tmemcpy(names[found], ce->d_name, ce->d_namlen);\n'
        '\t\t\t\t\t\t\t\t\tnames[found++][ce->d_namlen] = 0;\n'
        '\t\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\t\tcat += ce->d_reclen;\n'
        '\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\tif (cuio) uio_free(cuio);\n'
        '\t\t\t\t\t\tif (cbuf) kfree_data(cbuf, 4096);\n'
        '\t\t\t\t\t\tvnode_put(cvp);\n'
        '\t\t\t\t\t\tfor (unsigned fi = 0; fi < found; ++fi) {\n'
        '\t\t\t\t\t\t\tchar path[224];\n'
        '\t\t\t\t\t\t\tsnprintf(path, sizeof(path), "%s/%s", cand, names[fi]);\n'
        '\t\t\t\t\t\t\tlong long fsz = -1;\n'
        '\t\t\t\t\t\t\tvnode_t fvp = NULLVP;\n'
        '\t\t\t\t\t\t\tif (!vnode_lookup(path, 0, &fvp, ctx)) {\n'
        '\t\t\t\t\t\t\t\tstruct vnode_attr fva;\n'
        '\t\t\t\t\t\t\t\tVATTR_INIT(&fva);\n'
        '\t\t\t\t\t\t\t\tVATTR_WANTED(&fva, va_data_size);\n'
        '\t\t\t\t\t\t\t\tif (!vnode_getattr(fvp, &fva, ctx) && VATTR_IS_SUPPORTED(&fva, va_data_size)) {\n'
        '\t\t\t\t\t\t\t\t\tfsz = (long long)fva.va_data_size;\n'
        '\t\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\t\tvnode_put(fvp);\n'
        '\t\t\t\t\t\t\t}\n'
        '\t\t\t\t\t\t\tstruct unlink_args request = {.path = scratch + 0xc00};\n'
        '\t\t\t\t\t\t\tint32_t result = 0;\n'
        '\t\t\t\t\t\t\tint uerr = copyout(path, request.path, strlen(path) + 1);\n'
        '\t\t\t\t\t\t\tif (!uerr) uerr = unlink(p, &request, &result);\n'
        '\t\t\t\t\t\t\tprintf("M5-LS-DROP: %s sz=%lld rc=%d\\n", path, fsz, uerr);\n'
        '\t\t\t\t\t\t\tif (!uerr) removed++;\n'
        '\t\t\t\t\t\t}\n'
        '\t\t\t\t\t}\n'
        '\t\t\t\t}\n'
        '\t\t\t\tat += de->d_reclen;\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t\tif (duio) uio_free(duio);\n'
        '\t\tif (dbuf) kfree_data(dbuf, 4096);\n'
        '\t\tvnode_put(vp);\n'
        '\t}\n'
        '\t(void)native_gpu_addon_write(marker, (const uint8_t *)cur_sig, cur_len, 0644, ctx);\n'
        '\tnative_ls_store_status = removed;\n'
        '}'
    )
    kexec_txt = replace_once(kexec_txt, old_ls_drop, new_ls_drop, "kern_exec.c dynamic LaunchServices cache UUID scan")
    # Log M5-STAGED-APPS + real on-disk directory counts + one-time datamigrator sentinel (/private/var/datamigrator/migrate)
    kexec_txt = replace_once(
        kexec_txt,
        "\tvnode_put(vp);\n}\n\nstatic int\nnative_owner_data_prepare",
        "\tvnode_put(vp);\n"
        '\tprintf("M5-STAGED-APPS: stage=%d dirs=%d files=%d mib=%d failed=%d err=%d\\n",\n'
        '\t    native_staged_apps_stage, native_staged_apps_dirs, native_staged_apps_files,\n'
        '\t    native_staged_apps_mib, native_staged_apps_failed, native_staged_apps_error);\n'
        "}\n\n"
        "static int\n"
        "m5_count_dir_entries(const char *dirpath, char *sample, size_t sample_sz)\n"
        "{\n"
        "\tvfs_context_t ctx = vfs_context_current();\n"
        "\tvnode_t vp = NULLVP;\n"
        "\tint err = vnode_lookup(dirpath, 0, &vp, ctx);\n"
        "\tif (err) return -err;\n"
        "\tchar *buf = kalloc_data(4096, Z_WAITOK);\n"
        "\tuio_t uio = buf ? uio_create(1, 0, UIO_SYSSPACE, UIO_READ) : NULL;\n"
        "\tint eof = 0, total = 0;\n"
        "\tsize_t spos = 0;\n"
        "\tif (sample && sample_sz) sample[0] = 0;\n"
        "\twhile (uio && !eof) {\n"
        "\t\tuio_reset(uio, uio_offset(uio), UIO_SYSSPACE, UIO_READ);\n"
        "\t\tuio_addiov(uio, CAST_USER_ADDR_T(buf), 4096);\n"
        "\t\tint ent = 0;\n"
        "\t\tif (VNOP_READDIR(vp, uio, 0, &eof, &ent, ctx)) break;\n"
        "\t\tconst size_t used = 4096 - (size_t)uio_resid(uio);\n"
        "\t\tif (!used) break;\n"
        "\t\tfor (size_t at = 0; at + sizeof(struct dirent) - sizeof(((struct dirent *)0)->d_name) <= used;) {\n"
        "\t\t\tconst struct dirent *de = (const struct dirent *)(buf + at);\n"
        "\t\t\tif (!de->d_reclen) break;\n"
        "\t\t\tif (de->d_namlen && strcmp(de->d_name, \".\") && strcmp(de->d_name, \"..\")) {\n"
        "\t\t\t\ttotal++;\n"
        "\t\t\t\tif (sample && spos + de->d_namlen + 2 < sample_sz) {\n"
        "\t\t\t\t\tif (spos) sample[spos++] = \',\';\n"
        "\t\t\t\t\tmemcpy(sample + spos, de->d_name, de->d_namlen);\n"
        "\t\t\t\t\tspos += de->d_namlen;\n"
        "\t\t\t\t\tsample[spos] = 0;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\tat += de->d_reclen;\n"
        "\t\t}\n"
        "\t}\n"
        "\tif (uio) uio_free(uio);\n"
        "\tif (buf) kfree_data(buf, 4096);\n"
        "\tvnode_put(vp);\n"
        "\treturn total;\n"
        "}\n\n"
        "static int\n"
        "m5_write_root_file_posix(proc_t p, user_addr_t scratch, const char *path, const char *data, size_t len, int mode, int unlink_first, int *out_sz)\n"
        "{\n"
        "\tif (out_sz) *out_sz = -1;\n"
        "\tint32_t res = 0;\n"
        "\tint err = copyout(path, scratch, strlen(path) + 1);\n"
        "\tif (err) return err;\n"
        "\tif (unlink_first) {\n"
        "\t\tstruct unlink_args rm = {.path = scratch};\n"
        "\t\tint uerr = unlink(p, &rm, &res);\n"
        "\t\tif (uerr && uerr != ENOENT) return uerr;\n"
        "\t}\n"
        "\tstruct open_args op = {.path = scratch, .flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, .mode = mode};\n"
        "\terr = open(p, &op, &res);\n"
        "\tif (err) return err;\n"
        "\tint fd = res;\n"
        "\tfor (size_t sent = 0; sent < len;) {\n"
        "\t\tsize_t piece = (len - sent < 0x1f0u) ? (len - sent) : 0x1f0u;\n"
        "\t\terr = copyout(data + sent, scratch + 0x200, piece);\n"
        "\t\tif (err) break;\n"
        "\t\tstruct write_args wr = {.fd = fd, .cbuf = scratch + 0x200, .nbyte = piece};\n"
        "\t\tuser_ssize_t written = 0;\n"
        "\t\terr = write(p, &wr, &written);\n"
        "\t\tif (err) break;\n"
        "\t\tif (written != (user_ssize_t)piece) { err = EIO; break; }\n"
        "\t\tsent += piece;\n"
        "\t}\n"
        "\tif (!err) {\n"
        "\t\tstruct fchown_args ow = {.fd = fd, .uid = 0, .gid = 0};\n"
        "\t\terr = fchown(p, &ow, &res);\n"
        "\t}\n"
        "\tif (!err) {\n"
        "\t\tstruct fchmod_args cm = {.fd = fd, .mode = mode};\n"
        "\t\terr = fchmod(p, &cm, &res);\n"
        "\t}\n"
        "\tif (!err) {\n"
        "\t\tstruct fsync_args sy = {.fd = fd};\n"
        "\t\terr = fsync(p, &sy, &res);\n"
        "\t}\n"
        "\tif (!err) {\n"
        "\t\tstruct fstat64_args sa = {.fd = fd, .ub = scratch + 0x800};\n"
        "\t\tstruct stat64 st = {0};\n"
        "\t\terr = sys_fstat64(p, &sa, &res);\n"
        "\t\tif (!err) err = copyin(sa.ub, &st, sizeof(st));\n"
        "\t\tif (!err) {\n"
        "\t\t\tif (out_sz) *out_sz = (int)st.st_size;\n"
        "\t\t\tif (st.st_uid != 0 || st.st_gid != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 0777) != mode || st.st_size != (off_t)len) err = EINVAL;\n"
        "\t\t}\n"
        "\t}\n"
        "\tstruct close_args cl = {.fd = fd};\n"
        "\tint cerr = sys_close(p, &cl, &res);\n"
        "\treturn err ? err : cerr;\n"
        "}\n\n"
        "static void\n"
        "m5_rename_if_exists(proc_t p, user_addr_t scratch, const char *from_path, const char *suffix, int *moved_cnt)\n"
        "{\n"
        "\tvfs_context_t ctx = vfs_context_current();\n"
        "\tvnode_t vp = NULLVP;\n"
        "\tif (vnode_lookup(from_path, 0, &vp, ctx) != 0) return;\n"
        "\tvnode_put(vp);\n"
        "\tchar to_path[256];\n"
        "\tsnprintf(to_path, sizeof(to_path), \"%s%s\", from_path, suffix);\n"
        "\tstruct rename_args rreq = {.from = scratch + 0x900, .to = scratch + 0xb00};\n"
        "\tint32_t rres = 0;\n"
        "\tif (!copyout(from_path, rreq.from, strlen(from_path) + 1) && !copyout(to_path, rreq.to, strlen(to_path) + 1)) {\n"
        "\t\tif (rename(p, &rreq, &rres) == 0 && moved_cnt) (*moved_cnt)++;\n"
        "\t}\n"
        "}\n\n"
        "static void\n"
        "native_ipados_migrate_and_diag(proc_t p, user_addr_t scratch)\n"
        "{\n"
        "\tvfs_context_t ctx = vfs_context_current();\n"
        "\tchar mi_list[128] = {0}, sa_list[96] = {0};\n"
        "\tint n_staged = m5_count_dir_entries(\"/private/var/staged_system_apps\", sa_list, sizeof(sa_list));\n"
        "\tint n_bundle = m5_count_dir_entries(\"/private/var/containers/Bundle/Application\", NULL, 0);\n"
        "\tint n_sys    = m5_count_dir_entries(\"/private/var/containers/Data/System\", NULL, 0);\n"
        "\tint n_sysgrp = m5_count_dir_entries(\"/private/var/containers/Shared/SystemGroup\", NULL, 0);\n"
        "\tint n_mi     = m5_count_dir_entries(\"/private/var/installd/Library/MobileInstallation\", mi_list, sizeof(mi_list));\n"
        "\tint n_id     = m5_count_dir_entries(\"/private/var/mobile/Containers/Data/InternalDaemon\", NULL, 0);\n"
        "\tint dm_had_sent = 0;\n"
        "\t{ vnode_t tvp = NULLVP; if (!vnode_lookup(\"/private/var/datamigrator/migrate\", 0, &tvp, ctx)) { dm_had_sent = 1; vnode_put(tvp); } }\n"
        "\t/* Write root-owned launchd disabled.plist + disabled.migrated using unlink-first POSIX syscalls\n"
        "\t * (exact BootWatchdogPolicy.c verification) so disabled.plist survives every reboot cleanly. */\n"
        "\tstatic const char kDisabledPlist[] =\n"
        "\t    \"<?xml version=\\\"1.0\\\" encoding=\\\"UTF-8\\\"?>\\n\"\n"
        "\t    \"<!DOCTYPE plist PUBLIC \\\"-//Apple//DTD PLIST 1.0//EN\\\" \\\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\\\">\\n\"\n"
        "\t    \"<plist version=\\\"1.0\\\"><dict>\\n\"\n"
        "\t    \"<key>com.apple.CommCenter</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.PerfPowerServices</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.PerfPowerServicesExtended</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.adid</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.amsengagementd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.aonsensed</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.biomesyncd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.cameracaptured</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.coreduetd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.duetexpertd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.email.maild</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.eyereliefd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.fairplayd.A2</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.familycircled</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.financed</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.findmy.findmybeaconingd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.fskit.fskitd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.icloud.searchpartyd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.identityservicesd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.locationd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.mediaanalysisd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.mediastream.mstreamd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.mobile.obliteration</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.modelcatalogd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.ndoagent</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.passd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.perfpowermetricd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.pfd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.photoanalysisd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.siriactionsd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.siriinferenced</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.siriknowledged</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.softwareupdateservicesd</key><true/>\\n\"\n"
        "\t    \"<key>com.apple.watchdogd</key><true/>\\n\"\n"
        "\t    \"</dict></plist>\\n\";\n"
        "\t(void)native_gpu_addon_parents(p, scratch, \"/private/var/db/com.apple.xpc.launchd/disabled.plist\");\n"
        "\tint dis_sz = -1, mig_sz = -1;\n"
        "\tint dis_err = m5_write_root_file_posix(p, scratch, \"/private/var/db/com.apple.xpc.launchd/disabled.plist\", kDisabledPlist, sizeof(kDisabledPlist) - 1, 0644, 1, &dis_sz);\n"
        "\tint mig_err = m5_write_root_file_posix(p, scratch, \"/private/var/db/com.apple.xpc.launchd/disabled.migrated\", \"\", 0, 0644, 0, &mig_sz);\n"
        "\t/* One-time clean reset of Run 11-13 icon caches & stale m2v shader caches after reverting Turnip patches */\n"
        "\tint icon_reset = 0;\n"
        "\t{\n"
        "\t    static const char ic_marker[] = \"/private/var/ngpu/m14-iconcache-reset-v2\";\n"
        "\t    vnode_t ivp = NULLVP;\n"
        "\t    if (vnode_lookup(ic_marker, 0, &ivp, ctx) != 0) {\n"
        "\t        m5_rename_if_exists(p, scratch, \"/private/var/mobile/Library/Caches/com.apple.IconsCache\", \".old_m13\", &icon_reset);\n"
        "\t        m5_rename_if_exists(p, scratch, \"/private/var/mobile/Library/Caches/com.apple.IconServices\", \".old_m13\", &icon_reset);\n"
        "\t        m5_rename_if_exists(p, scratch, \"/private/var/mobile/Library/Caches/com.apple.SpringBoard.iconCache\", \".old_m13\", &icon_reset);\n"
        "\t        m5_rename_if_exists(p, scratch, \"/private/var/mobile/Library/Caches/com.apple.SpringBoard\", \".old_m13\", &icon_reset);\n"
        "\t        m5_rename_if_exists(p, scratch, \"/private/var/tmp/m2v\", \".old_m13\", &icon_reset);\n"
        "\t        m5_rename_if_exists(p, scratch, \"/private/var/mobile/tmp/m2v\", \".old_m13\", &icon_reset);\n"
        "\t        m5_rename_if_exists(p, scratch, \"/private/var/mobile/tmp/com.apple.backboardd/m2v\", \".old_m13\", &icon_reset);\n"
        "\t        vnode_t sgvp = NULLVP;\n"
        "\t        if (!vnode_lookup(\"/private/var/containers/Shared/SystemGroup\", 0, &sgvp, ctx)) {\n"
        "\t            char *sbuf = kalloc_data(4096, Z_WAITOK);\n"
        "\t            uio_t suio = sbuf ? uio_create(1, 0, UIO_SYSSPACE, UIO_READ) : NULL;\n"
        "\t            int seof = 0;\n"
        "\t            while (suio && !seof) {\n"
        "\t                uio_reset(suio, uio_offset(suio), UIO_SYSSPACE, UIO_READ);\n"
        "\t                uio_addiov(suio, CAST_USER_ADDR_T(sbuf), 4096);\n"
        "\t                int sent = 0;\n"
        "\t                if (VNOP_READDIR(sgvp, suio, 0, &seof, &sent, ctx)) break;\n"
        "\t                size_t sused = 4096 - (size_t)uio_resid(suio);\n"
        "\t                if (!sused) break;\n"
        "\t                for (size_t at = 0; at + sizeof(struct dirent) - sizeof(((struct dirent *)0)->d_name) <= sused;) {\n"
        "\t                    const struct dirent *de = (const struct dirent *)(sbuf + at);\n"
        "\t                    if (!de->d_reclen) break;\n"
        "\t                    if (de->d_namlen >= 8 && de->d_namlen < 64 && de->d_name[0] != '.') {\n"
        "\t                        char icp[224];\n"
        "\t                        snprintf(icp, sizeof(icp), \"/private/var/containers/Shared/SystemGroup/%.*s/Library/Caches/com.apple.IconsCache\", (int)de->d_namlen, de->d_name);\n"
        "\t                        m5_rename_if_exists(p, scratch, icp, \".old_m13\", &icon_reset);\n"
        "\t                    }\n"
        "\t                    at += de->d_reclen;\n"
        "\t                }\n"
        "\t            }\n"
        "\t            if (suio) uio_free(suio);\n"
        "\t            if (sbuf) kfree_data(sbuf, 4096);\n"
        "\t            vnode_put(sgvp);\n"
        "\t        }\n"
        "\t        (void)native_gpu_addon_write(ic_marker, (const uint8_t *)\"2\\n\", 2, 0644, ctx);\n"
        "\t    } else {\n"
        "\t        vnode_put(ivp);\n"
        "\t        icon_reset = -1;\n"
        "\t    }\n"
        "\t}\n"
        '\tprintf("M5-DISK-DIAG: staged=%d(%s) bundle_apps=%d sys=%d sysgrp=%d id_cnt=%d dm_sent=%d dis=(%d/%d/%d) ic_rst=%d mi=%d(%s) ls_drop=%d mg_drop=%d\\n",\n'
        "\t    n_staged, sa_list, n_bundle, n_sys, n_sysgrp, n_id, dm_had_sent, dis_err, mig_err, dis_sz, icon_reset, n_mi, mi_list, native_ls_store_status, native_gestalt_cache_status);\n"
        "\t{\n"
        "\t    char sb_list[128] = {0}, cr_list[128] = {0}, sys_cr[128] = {0}, pb_list[128] = {0}, sc_list[128] = {0};\n"
        "\t    int n_sb = m5_count_dir_entries(\"/private/var/mobile/Library/SpringBoard\", sb_list, sizeof(sb_list));\n"
        "\t    int n_cr = m5_count_dir_entries(\"/private/var/mobile/Library/Logs/CrashReporter\", cr_list, sizeof(cr_list));\n"
        "\t    int n_syscr = m5_count_dir_entries(\"/private/var/logs/CrashReporter\", sys_cr, sizeof(sys_cr));\n"
        "\t    int n_sc = m5_count_dir_entries(\"/private/var/preferences/SystemConfiguration\", sc_list, sizeof(sc_list));\n"
        "\t    int n_appd = m5_count_dir_entries(\"/private/var/mobile/Containers/Data/Application\", NULL, 0);\n"
        '\t    if (n_syscr > 0) printf("M5-PANIC-DIAG: var_logs_cr=%d(%s)\\n", n_syscr, sys_cr);\n'
        "\t    {\n"
        "\t        char pan_list[128] = {0};\n"
        "\t        int n_pan = m5_count_dir_entries(\"/private/var/logs/CrashReporter/Panics\", pan_list, sizeof(pan_list));\n"
        '\t        printf("M5-PANIC-DIAG: panics_dir=%d(%s)\\n", n_pan, pan_list);\n'
        "\t        static const char *const kScanDirs[2] = {\n"
        "\t            \"/private/var/logs/CrashReporter/Panics\",\n"
        "\t            \"/private/var/mobile/Library/Logs/CrashReporter\",\n"
        "\t        };\n"
        "\t        static const char *const kCats[6] = {\n"
        "\t            \"panic\", \"ResetCounter\", \"backboardd\", \"SpringBoard\", \"JetsamEvent\", \"thermal\"\n"
        "\t        };\n"
        "\t        char best[6][96];\n"
        "\t        int best_dir[6] = {-1, -1, -1, -1, -1, -1};\n"
        "\t        int cat_cnt[6] = {0, 0, 0, 0, 0, 0};\n"
        "\t        memset(best, 0, sizeof(best));\n"
        "\t        char *dbuf = kalloc_data(4096, Z_WAITOK);\n"
        "\t        for (int di = 0; di < 2 && dbuf; ++di) {\n"
        "\t            vnode_t dvp = NULLVP;\n"
        "\t            if (vnode_lookup(kScanDirs[di], 0, &dvp, ctx)) continue;\n"
        "\t            uio_t duio = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);\n"
        "\t            int deof = 0;\n"
        "\t            while (duio && !deof) {\n"
        "\t                uio_reset(duio, uio_offset(duio), UIO_SYSSPACE, UIO_READ);\n"
        "\t                uio_addiov(duio, CAST_USER_ADDR_T(dbuf), 4096);\n"
        "\t                int dent = 0;\n"
        "\t                if (VNOP_READDIR(dvp, duio, 0, &deof, &dent, ctx)) break;\n"
        "\t                size_t dused = 4096 - (size_t)uio_resid(duio);\n"
        "\t                if (!dused) break;\n"
        "\t                for (size_t at = 0; at + sizeof(struct dirent) - sizeof(((struct dirent *)0)->d_name) <= dused;) {\n"
        "\t                    const struct dirent *de = (const struct dirent *)(dbuf + at);\n"
        "\t                    if (!de->d_reclen) break;\n"
        "\t                    if (de->d_namlen > 0 && de->d_namlen < 95 && de->d_name[0] != '.') {\n"
        "\t                        char nm[96];\n"
        "\t                        memcpy(nm, de->d_name, de->d_namlen);\n"
        "\t                        nm[de->d_namlen] = 0;\n"
        "\t                        for (int ci = 0; ci < 6; ++ci) {\n"
        "\t                            size_t pl = strlen(kCats[ci]);\n"
        "\t                            if (de->d_namlen >= pl && memcmp(nm, kCats[ci], pl) == 0) {\n"
        "\t                                cat_cnt[ci]++;\n"
        "\t                                if (best[ci][0] == 0 || strcmp(nm, best[ci]) > 0) {\n"
        "\t                                    memcpy(best[ci], nm, de->d_namlen + 1);\n"
        "\t                                    best_dir[ci] = di;\n"
        "\t                                }\n"
        "\t                            }\n"
        "\t                        }\n"
        "\t                    }\n"
        "\t                    at += de->d_reclen;\n"
        "\t                }\n"
        "\t            }\n"
        "\t            if (duio) uio_free(duio);\n"
        "\t            vnode_put(dvp);\n"
        "\t        }\n"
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
        '\t            printf("M5-CRASH-LATEST[%s cnt=%d]: %s | (%dB) %s\\n", kCats[ci], cat_cnt[ci], best[ci], rbytes, head);\n'
        "\t        }\n"
        "\t        if (dbuf) kfree_data(dbuf, 4096);\n"
        "\t    }\n"
        "\t    int pb_found = 0;\n"
        "\t    static const char *const kRoots[2] = {\"/private/var/mobile/Containers/Data/Application\", \"/private/var/containers/Data/System\"};\n"
        "\t    for (int ri = 0; ri < 2 && !pb_found; ++ri) {\n"
        "\t        vnode_t rvp = NULLVP;\n"
        "\t        if (vnode_lookup(kRoots[ri], 0, &rvp, ctx)) continue;\n"
        "\t        char *rbuf = kalloc_data(4096, Z_WAITOK);\n"
        "\t        uio_t ruio = rbuf ? uio_create(1, 0, UIO_SYSSPACE, UIO_READ) : NULL;\n"
        "\t        int reof = 0;\n"
        "\t        while (ruio && !reof && !pb_found) {\n"
        "\t            uio_reset(ruio, uio_offset(ruio), UIO_SYSSPACE, UIO_READ);\n"
        "\t            uio_addiov(ruio, CAST_USER_ADDR_T(rbuf), 4096);\n"
        "\t            int rent = 0;\n"
        "\t            if (VNOP_READDIR(rvp, ruio, 0, &reof, &rent, ctx)) break;\n"
        "\t            size_t rused = 4096 - (size_t)uio_resid(ruio);\n"
        "\t            if (!rused) break;\n"
        "\t            for (size_t at = 0; at + sizeof(struct dirent) - sizeof(((struct dirent *)0)->d_name) <= rused && !pb_found;) {\n"
        "\t                const struct dirent *de = (const struct dirent *)(rbuf + at);\n"
        "\t                if (!de->d_reclen) break;\n"
        "\t                if (de->d_namlen >= 8 && de->d_namlen < 64 && de->d_name[0] != '.') {\n"
        "\t                    char ds[224];\n"
        "\t                    snprintf(ds, sizeof(ds), \"%s/%.*s/Library/Application Support/PRBPosterExtensionDataStore\", kRoots[ri], (int)de->d_namlen, de->d_name);\n"
        "\t                    int nd = m5_count_dir_entries(ds, pb_list, sizeof(pb_list));\n"
        "\t                    if (nd >= 0) {\n"
        "\t                        pb_found = ri + 1;\n"
        "\t                        printf(\"M5-WP-STORE: root=%d path=%s entries=%d(%s)\\n\", ri, ds, nd, pb_list);\n"
        "\t                        static const char wp_marker[] = \"/private/var/ngpu/m7-wp-reset-v1\";\n"
        "\t                        vnode_t wmvp = NULLVP;\n"
        "\t                        if (vnode_lookup(wp_marker, 0, &wmvp, ctx) != 0) {\n"
        "\t                            char ds_old[240];\n"
        "\t                            snprintf(ds_old, sizeof(ds_old), \"%s.broken\", ds);\n"
        "\t                            struct rename_args rreq = {.from = scratch + 0x900, .to = scratch + 0xb00};\n"
        "\t                            int32_t rres = 0;\n"
        "\t                            int rrc = -1;\n"
        "\t                            if (!copyout(ds, rreq.from, strlen(ds) + 1) && !copyout(ds_old, rreq.to, strlen(ds_old) + 1)) {\n"
        "\t                                rrc = rename(p, &rreq, &rres);\n"
        "\t                            }\n"
        "\t                            if (rrc == 0) {\n"
        "\t                                (void)native_gpu_addon_write(wp_marker, (const uint8_t *)\"1\\n\", 2, 0644, ctx);\n"
        "\t                            }\n"
        "\t                            printf(\"M7-WP-RESET: renamed %s -> %s rc=%d\\n\", ds, ds_old, rrc);\n"
        "\t                        } else {\n"
        "\t                            vnode_put(wmvp);\n"
        "\t                        }\n"
        "\t                    }\n"
        "\t                }\n"
        "\t                at += de->d_reclen;\n"
        "\t            }\n"
        "\t        }\n"
        "\t        if (ruio) uio_free(ruio);\n"
        "\t        if (rbuf) kfree_data(rbuf, 4096);\n"
        "\t        vnode_put(rvp);\n"
        "\t    }\n"
        '\t    printf("M5-WP-DISK: sb=%d(%s) sc=%d(%s) crash=%d(%s) app_data=%d pb_store=%d\\n", n_sb, sb_list, n_sc, sc_list, n_cr, cr_list, n_appd, pb_found);\n'
        "\t}\n"
        "\tstatic const char trig_marker[] = \"/private/var/ngpu/m5-apps-migrate-v3\";\n"
        "\tvnode_t mvp = NULLVP;\n"
        "\tif (!vnode_lookup(trig_marker, 0, &mvp, ctx)) {\n"
        "\t\tvnode_put(mvp);\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tif (n_staged <= 0) return;\n"
        "\tstatic const char *const kCleanPaths[] = {\n"
        "\t    \"/private/var/mobile/Library/Preferences/com.apple.migration.plist\",\n"
        "\t    \"/private/var/installd/Library/MobileInstallation/LastBuildInfo.plist\",\n"
        "\t    \"/private/var/installd/Library/MobileInstallation/MigrationInfo.plist\",\n"
        "\t    \"/private/var/installd/Library/MobileInstallation/SystemAppState.plist\",\n"
        "\t    \"/private/var/mobile/Library/MobileInstallation/LastBuildInfo.plist\",\n"
        "\t};\n"
        "\tint unlinked = 0;\n"
        "\tfor (unsigned i = 0; i < 5u; ++i) {\n"
        "\t    struct unlink_args ureq = {.path = scratch + 0xc00};\n"
        "\t    int32_t ures = 0;\n"
        "\t    if (!copyout(kCleanPaths[i], ureq.path, strlen(kCleanPaths[i]) + 1) && !unlink(p, &ureq, &ures)) {\n"
        "\t        unlinked++;\n"
        "\t    }\n"
        "\t}\n"
        "\t/* Create /private/var/datamigrator/migrate sentinel (uid/gid=501 mobile) to force DMMigrationSentinelManager -> SystemAppMigrator + SpringBoard.migrator */\n"
        "\tint dm_dir_err = native_staged_apps_mkdir(p, scratch, \"/private/var/datamigrator\");\n"
        "\tint sent_err = dm_dir_err;\n"
        "\tif (!dm_dir_err) {\n"
        "\t    vnode_t svp = NULLVP;\n"
        "\t    sent_err = vnode_open(\"/private/var/datamigrator/migrate\", O_CREAT | O_TRUNC | FWRITE | O_NOFOLLOW, 0644, 0, &svp, ctx);\n"
        "\t    if (!sent_err && svp) {\n"
        "\t        struct vnode_attr va;\n"
        "\t        VATTR_INIT(&va);\n"
        "\t        VATTR_SET(&va, va_uid, 501);\n"
        "\t        VATTR_SET(&va, va_gid, 501);\n"
        "\t        VATTR_SET(&va, va_mode, 0644);\n"
        "\t        (void)vnode_setattr(svp, &va, ctx);\n"
        "\t        (void)VNOP_FSYNC(svp, MNT_WAIT, ctx);\n"
        "\t        sent_err = vnode_close(svp, FWRITE, ctx);\n"
        "\t    }\n"
        "\t}\n"
        "\tif (!sent_err) {\n"
        "\t    (void)native_gpu_addon_write(trig_marker, (const uint8_t *)\"3\\n\", 2, 0644, ctx);\n"
        "\t}\n"
        '\tprintf("M5-MIGRATE-TRIGGER: unlinked=%d dm_dir_err=%d sentinel_err=%d\\n", unlinked, dm_dir_err, sent_err);\n'
        "}\n\nstatic int\nnative_owner_data_prepare",
        "kern_exec.c M5-DISK-DIAG and one-time datamigrator sentinel trigger",
    )
    kexec_txt = replace_once(
        kexec_txt,
        "\tif (!error) native_staged_apps_prepare(p, scratch, data_mount);",
        "\tif (!error) native_staged_apps_prepare(p, scratch, data_mount);\n"
        "\tif (!error) native_ipados_migrate_and_diag(p, scratch);",
        "kern_exec.c invoke native_ipados_migrate_and_diag",
    )
    kexec_txt = replace_once(
        kexec_txt,
        "\tnative_cryptex_os_view(p, scratch);\n"
        "\tnative_gestalt_cache_drop(p, scratch);\n"
        "\tnative_ls_store_drop(p, scratch);\n",
        "\t/* native_cryptex_os_view already mounted unconditionally before native_gpu_addon_prepare */\n"
        "\tnative_gestalt_cache_drop(p, scratch);\n"
        "\tnative_ls_store_drop(p, scratch);\n",
        "kern_exec.c avoid duplicate cryptex_os_view",
    )
    kexec_txt = replace_once(
        kexec_txt,
        "\t/*\n\t * Setup runtime mitigations.\n\t */\n"
        "\tif ((error = imgact_setup_runtime_mitigations(imgp, &load_result, current_task(), new_task, map, p)) != 0) {",
        "\t/* Strip platform flags only for code admitted through AppSync's runtime trust path. */\n"
        "\tif (load_result.platform_binary && imgp->ip_vp != NULLVP) {\n"
        "\t\tuint32_t as_en = 0;\n"
        "\t\tif (PE_parse_boot_argn(\"appsync\", &as_en, sizeof(as_en)) && as_en == 1) {\n"
        "\t\t\textern int appsync_is_dynamic_cdhash(const uint8_t *cdhash);\n"
        "\t\t\tstruct cs_blob *as_blob = csvnode_get_blob(imgp->ip_vp, imgp->ip_arch_offset);\n"
        "\t\t\tif (as_blob != NULL && appsync_is_dynamic_cdhash(as_blob->csb_cdhash)) {\n"
        "\t\t\t\tload_result.platform_binary = FALSE;\n"
        "\t\t\t\tload_result.csflags &= ~(CS_PLATFORM_BINARY | CS_PLATFORM_PATH);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\t/*\n\t * Setup runtime mitigations.\n\t */\n"
        "\tif ((error = imgact_setup_runtime_mitigations(imgp, &load_result, current_task(), new_task, map, p)) != 0) {",
        "kern_exec.c clear platform flags for AppSync runtime trust entries",
    )
    kexec_src = XNU_SRC_DIR / "bsd/kern/kern_exec.c"
    kexec_src.parent.mkdir(parents=True, exist_ok=True)
    kexec_src.write_text(kexec_txt)
    out["kern_exec.o"] = m2c.compile_from_record(
        kexec_rec, kexec_src, XNU_OBJS_DIR / "kern_exec.o",
        prepend_flags=va47_inc,
        append_flags=[
            "-DXNU_OWNER_DATA_MOUNT=1",
            "-DXNU_OWNER_BOOT_MANIFEST=1",
            "-DXNU_NATIVE_RAM_BLOCK=1",
            "-DXNU_OWNER_CACHE_MOUNT=1",
            "-DXNU_OWNER_CACHE_STARTUP=1",
            "-DXNU_OWNER_UNION_SYSTEMOS=1",
            f'-DXNU_OWNER_ROOT_VOLUME_UUID="{os_uuid}"',
            f'-DXNU_OWNER_CACHE_VOLUME_UUID="{sysos_uuid}"',
            f'-DXNU_OWNER_DATA_VOLUME_UUID="{data_uuid}"',
        ],
        drop_prefixes=(
            "-DXNU_OWNER_DATA_MOUNT=", "-DXNU_OWNER_BOOT_MANIFEST=", "-DXNU_NATIVE_RAM_BLOCK=",
            "-DXNU_OWNER_CACHE_MOUNT=", "-DXNU_OWNER_CACHE_STARTUP=", "-DXNU_OWNER_UNION_SYSTEMOS=",
        ),
    )

    # 2b. kern_shutdown.c: log exact reboot_kernel() caller PID/name/howto/message to CDC + sync flush
    kshut_rec = m2c.load_compile_record("bsd/DEVELOPMENT/kern_shutdown.o.json")
    kshut_txt = (IPADOS_XNU_SRC / "bsd/kern/kern_shutdown.c").read_text()
    kshut_txt = replace_once(
        kshut_txt,
        "int\nreboot_kernel(int howto, char *message)\n{\n"
        "\tint hostboot_option = 0;\n"
        "\tuint64_t startTime;\n",
        "extern void tb375fc_cdc_flush_now(const char *msg);\n"
        "int\nreboot_kernel(int howto, char *message)\n{\n"
        "\tint hostboot_option = 0;\n"
        "\tuint64_t startTime;\n"
        "\t{\n"
        "\t\tproc_t cp = current_proc();\n"
        "\t\tchar audit_buf[192];\n"
        '\t\tsnprintf(audit_buf, sizeof(audit_buf), "[REBOOT-AUDIT] reboot_kernel howto=0x%x caller=%s[%d] msg=%s\\n",\n'
        '\t\t    howto, cp ? cp->p_comm : "kernel", cp ? proc_getpid(cp) : 0, message ? message : "(null)");\n'
        '\t\tprintf("%s", audit_buf);\n'
        "\t\ttb375fc_cdc_flush_now(audit_buf);\n"
        "\t}\n",
        "kern_shutdown.c reboot audit log + sync CDC flush",
    )
    kshut_src = XNU_SRC_DIR / "bsd/kern/kern_shutdown.c"
    kshut_src.parent.mkdir(parents=True, exist_ok=True)
    kshut_src.write_text(kshut_txt)
    out["kern_shutdown.o"] = m2c.compile_from_record(
        kshut_rec, kshut_src, XNU_OBJS_DIR / "kern_shutdown.o", prepend_flags=va47_inc
    )

    # 2b2. IOPlatformExpert.cpp: block unsupported IOCPUSleepKernel() (which halts all CPUs in WFI
    #      until TOPRGU WDT resets the SoC) and sync-flush CDC on any PEHaltRestartInternal call.
    iope_rec = m2c.load_compile_record("iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    iope_txt = (IPADOS_XNU_SRC / "iokit/Kernel/IOPlatformExpert.cpp").read_text()
    iope_txt = replace_once(
        iope_txt,
        "void\nIOPlatformExpert::sleepKernel(void)\n{\n"
        "#if 0\n"
        "\tlong cnt;\n"
        "\tboolean_t intState;\n\n"
        "\tintState = ml_set_interrupts_enabled(false);\n\n"
        "\tfor (cnt = 0; cnt < 10000; cnt++) {\n"
        "\t\tIODelay(1000);\n"
        "\t}\n\n"
        "\tml_set_interrupts_enabled(intState);\n"
        "#else\n"
        "//  PE_initialize_console(0, kPEDisableScreen);\n\n"
        "\tIOCPUSleepKernel();\n\n"
        "//  PE_initialize_console(0, kPEEnableScreen);\n"
        "#endif\n"
        "}\n",
        'extern "C" void tb375fc_cdc_flush_now(const char *msg);\n'
        "void\nIOPlatformExpert::sleepKernel(void)\n{\n"
        '\tstatic const char msg[] = "[SLEEP-AUDIT] IOPlatformExpert::sleepKernel() BLOCKED on TB375FC (no-sleep guard)\\n";\n'
        '\tIOLog("%s", msg);\n'
        "\ttb375fc_cdc_flush_now(msg);\n"
        "\treturn;\n"
        "}\n",
        "IOPlatformExpert.cpp block sleepKernel + audit flush",
    )
    iope_txt = replace_once(
        iope_txt,
        "int\nPEHaltRestartInternal(unsigned int type, uint32_t details)\n{\n"
        "\tIOPMrootDomain    *pmRootDomain;\n",
        "int\nPEHaltRestartInternal(unsigned int type, uint32_t details)\n{\n"
        "\tIOPMrootDomain    *pmRootDomain;\n"
        "\t{\n"
        "\t\tchar hbuf[128];\n"
        '\t\tsnprintf(hbuf, sizeof(hbuf), "[HALT-AUDIT] PEHaltRestartInternal type=%u details=0x%x\\n", type, details);\n'
        '\t\tIOLog("%s", hbuf);\n'
        "\t\ttb375fc_cdc_flush_now(hbuf);\n"
        "\t}\n",
        "IOPlatformExpert.cpp PEHaltRestartInternal audit flush",
    )
    iope_src = XNU_SRC_DIR / "iokit/Kernel/IOPlatformExpert.cpp"
    iope_src.parent.mkdir(parents=True, exist_ok=True)
    iope_src.write_text(iope_txt)
    out["IOPlatformExpert.cpo"] = m2c.compile_from_record(
        iope_rec, iope_src, XNU_OBJS_DIR / "IOPlatformExpert.cpo", prepend_flags=va47_inc
    )

    # 2c. ipc_kobject.c: allow Metal/PanVK/metal2vulkan IOKit + self-VM-read MIG calls
    #     under iPadOS Sandbox Autobox (fixes iconservicesagent syscall-mig 115 vkCreateDevice
    #     ERROR_OUT_OF_HOST_MEMORY and cameracaptured/apps syscall-mig 312 VM status 53 KERN_DENIED).
    #     Per-service IOKit access control (NativeSandboxGrantAll / MACF iokit-open) remains active.
    ipck_rec = m2c.load_compile_record("osfmk/DEVELOPMENT/ipc_kobject.o.json")
    ipck_txt = (IPADOS_XNU_SRC / "osfmk/kern/ipc_kobject.c").read_text()
    ipck_txt = replace_once(
        ipck_txt,
        "\t/* Check kobject mig filter mask, if exists. */\n"
        "\tif (filter_mask != NULL &&\n"
        "\t    (idx == KOBJ_IDX_NOT_SET || !bitstr_test(filter_mask, idx)) &&\n"
        "\t    mac_task_kobj_msg_evaluate != NULL) {\n"
        "\t\t/* No index registered by Sandbox, or not in filter mask: evaluate policy. */\n"
        "\t\tkern_return_t kr = mac_task_kobj_msg_evaluate(curproc,\n"
        "\t\t    request_msgh_id, idx);\n"
        "\t\tif (kr != KERN_SUCCESS) {\n"
        "\t\t\tipc_kobject_set_reply_error_status(reply, kr);\n"
        "\t\t\tgoto skip_kobjcall;\n"
        "\t\t}\n"
        "\t}\n",
        "\t/* Check kobject mig filter mask, if exists. */\n"
        "\tif (filter_mask != NULL &&\n"
        "\t    (idx == KOBJ_IDX_NOT_SET || !bitstr_test(filter_mask, idx)) &&\n"
        "\t    mac_task_kobj_msg_evaluate != NULL) {\n"
        "\t\tbool m5_gpu_mig_allow =\n"
        "\t\t    (request_msgh_id >= 2800 && request_msgh_id <= 2890) ||\n"
        "\t\t    request_msgh_id == 3612 ||\n"
        "\t\t    request_msgh_id == 4808 || request_msgh_id == 3809 ||\n"
        "\t\t    request_msgh_id == 4815 || request_msgh_id == 4816 ||\n"
        "\t\t    idx == 115 || idx == 254 || idx == 312 || idx == 319;\n"
        "\t\tif (m5_gpu_mig_allow) {\n"
        "\t\t\tstatic uint32_t s_m5_mig_allow_logs = 0;\n"
        "\t\t\tuint32_t n = __atomic_fetch_add(&s_m5_mig_allow_logs, 1u, __ATOMIC_RELAXED);\n"
        "\t\t\tif (n < 32u) {\n"
        '\t\t\t\tprintf("[M5-MIG-ALLOW] #%u proc=%s msgh_id=%d idx=%d\\n",\n'
        '\t\t\t\t    n + 1u, curproc ? proc_name_address(curproc) : "?",\n'
        "\t\t\t\t    request_msgh_id, idx);\n"
        "\t\t\t}\n"
        "\t\t} else {\n"
        "\t\t\t/* No index registered by Sandbox, or not in filter mask: evaluate policy. */\n"
        "\t\t\tkern_return_t kr = mac_task_kobj_msg_evaluate(curproc,\n"
        "\t\t\t    request_msgh_id, idx);\n"
        "\t\t\tif (kr != KERN_SUCCESS) {\n"
        "\t\t\t\tstatic uint32_t s_m5_mig_deny_logs = 0;\n"
        "\t\t\t\tuint32_t n = __atomic_fetch_add(&s_m5_mig_deny_logs, 1u, __ATOMIC_RELAXED);\n"
        "\t\t\t\tif (n < 96u) {\n"
        '\t\t\t\t\tprintf("[M5-MIG-DENY] #%u proc=%s msgh_id=%d idx=%d kr=%d\\n",\n'
        '\t\t\t\t\t    n + 1u, curproc ? proc_name_address(curproc) : "?",\n'
        "\t\t\t\t\t    request_msgh_id, idx, kr);\n"
        "\t\t\t\t}\n"
        "\t\t\t\tipc_kobject_set_reply_error_status(reply, kr);\n"
        "\t\t\t\tgoto skip_kobjcall;\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n",
        "ipc_kobject.c M5 GPU Autobox MIG filter allow",
    )
    ipck_src = XNU_SRC_DIR / "osfmk/kern/ipc_kobject.c"
    ipck_src.parent.mkdir(parents=True, exist_ok=True)
    ipck_src.write_text(ipck_txt)
    out["ipc_kobject.o"] = m2c.compile_from_record(
        ipck_rec, ipck_src, XNU_OBJS_DIR / "ipc_kobject.o", prepend_flags=va47_inc
    )

    # 2c2. sched_prim.c + sched_rt.c: Run 32 MT6897 heterogeneous P/E core placement steering
    #      (cpu0..3 = Cortex-A510 E-cores 0x0F, cpu4..6 = Cortex-A715 Big, cpu7 = Cortex-A715 Prime 0xF0).
    #      Without __AMP__/CONFIG_SCHED_EDGE, stock lsb_first(idle_map) prefers cpu0 (A510 E-core!)
    #      for SpringBoard/backboardd/video decode/RT threads! Steer foreground/default/UI/RT threads
    #      (sched_pri > BASEPRI_UTILITY) onto idle P-cores (cpu7..4 first) and utility/background
    #      threads (<= BASEPRI_UTILITY) onto E-cores (cpu0..3 first), zero struct ABI change!
    sp_rec = m2c.load_compile_record("osfmk/DEVELOPMENT/sched_prim.o.json")
    sp_txt = (IPADOS_XNU_SRC / "osfmk/kern/sched_prim.c").read_text()
    sp_txt = replace_once(
        sp_txt,
        "\t\t\tcase PROCESSOR_IDLE:\n"
        "\t\t\t\t/*\n"
        "\t\t\t\t * Hint is for an idle processor. Assume it is no worse than any other\n"
        "\t\t\t\t * idle processor. The platform layer had an opportunity to provide\n"
        "\t\t\t\t * the \"least cost idle\" processor above.\n"
        "\t\t\t\t */\n"
        "\t\t\t\tif ((thread->sched_pri < BASEPRI_RTQUEUES) || processor_is_fast_track_candidate_for_realtime_thread(pset, processor)) {\n"
        "\t\t\t\t\tuint64_t idle_map = (pset->cpu_state_map[PROCESSOR_IDLE] & pset->recommended_bitmask);\n"
        "\t\t\t\t\tuint64_t non_avoided_idle_map = idle_map & ~pset->perfcontrol_cpu_migration_bitmask;\n"
        "\t\t\t\t\t/*\n"
        "\t\t\t\t\t * If the rotation bitmask to force a migration is set for this core and there's an idle core that\n"
        "\t\t\t\t\t * that needn't be avoided, don't continue running on the same core.\n"
        "\t\t\t\t\t */\n"
        "\t\t\t\t\tif (!(bit_test(processor->processor_set->perfcontrol_cpu_migration_bitmask, processor->cpu_id) && non_avoided_idle_map != 0)) {\n"
        "\t\t\t\t\t\treturn processor;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t}\n"
        "\t\t\t\tprocessor = PROCESSOR_NULL;\n"
        "\t\t\t\tbreak;",
        "\t\t\tcase PROCESSOR_IDLE:\n"
        "\t\t\t\tif ((thread->sched_pri < BASEPRI_RTQUEUES) || processor_is_fast_track_candidate_for_realtime_thread(pset, processor)) {\n"
        "\t\t\t\t\tuint64_t idle_map = (pset->cpu_state_map[PROCESSOR_IDLE] & pset->recommended_bitmask);\n"
        "\t\t\t\t\tuint64_t non_avoided_idle_map = idle_map & ~pset->perfcontrol_cpu_migration_bitmask;\n"
        "\t\t\t\t\t/* MT6897 P/E hint steering: migrate foreground/UI/RT hints off E-cores (0..3) when a P-core (4..7) is idle,\n"
        "\t\t\t\t\t * and migrate utility/background hints off P-cores when an E-core is idle. */\n"
        "\t\t\t\t\tbool tb_want_p = (thread->sched_pri > BASEPRI_UTILITY) || (thread->base_pri > BASEPRI_UTILITY);\n"
        "\t\t\t\t\tbool tb_hint_mismatch = (tb_want_p && processor->cpu_id < 4 && (idle_map & 0xF0ULL) != 0ULL) ||\n"
        "\t\t\t\t\t                        (!tb_want_p && processor->cpu_id >= 4 && (idle_map & 0x0FULL) != 0ULL);\n"
        "\t\t\t\t\tif (!tb_hint_mismatch && !(bit_test(processor->processor_set->perfcontrol_cpu_migration_bitmask, processor->cpu_id) && non_avoided_idle_map != 0)) {\n"
        "\t\t\t\t\t\treturn processor;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t}\n"
        "\t\t\t\tprocessor = PROCESSOR_NULL;\n"
        "\t\t\t\tbreak;",
        "sched_prim.c MT6897 P/E idle hint steering",
    )
    sp_txt = replace_once(
        sp_txt,
        "\t\t/*\n"
        "\t\t * Fall back to any remaining idle cores if none of the preferred ones and non-avoided ones are available.\n"
        "\t\t */\n"
        "\t\tcpuid = lsb_first(idle_map);\n"
        "\t\tif (cpuid >= 0) {\n"
        "\t\t\tprocessor = processor_array[cpuid];\n"
        "\t\t\treturn processor;\n"
        "\t\t}",
        "\t\t/* MT6897 heterogeneous P/E idle selection:\n"
        "\t\t *   - sched_pri/base_pri > BASEPRI_UTILITY (UI, render, video decode, default foreground): P-cores cpu7..4 first!\n"
        "\t\t *   - <= BASEPRI_UTILITY (background/maintenance/crash/indexing): E-cores cpu0..3 first! */\n"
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
        "sched_prim.c MT6897 P/E idle cluster selection",
    )
    sp_src = XNU_SRC_DIR / "osfmk/kern/sched_prim.c"
    sp_src.parent.mkdir(parents=True, exist_ok=True)
    sp_src.write_text(sp_txt)
    out["sched_prim.o"] = m2c.compile_from_record(
        sp_rec, sp_src, XNU_OBJS_DIR / "sched_prim.o", prepend_flags=va47_inc
    )

    srt_rec = m2c.load_compile_record("osfmk/DEVELOPMENT/sched_rt.o.json")
    srt_txt = (IPADOS_XNU_SRC / "osfmk/kern/sched_rt.c").read_text()
    srt_txt = replace_once(
        srt_txt,
        "\tint rotid = lsb_first(cpu_map);\n"
        "\tif (rotid >= 0) {\n"
        "\t\treturn processor_array[rotid];\n"
        "\t}",
        "\t/* MT6897: place real-time threads (CoreAnimation, Metal workers, Audio IO) on A715 P-cores (cpu7..4) first! */\n"
        "\tuint64_t p_rt = cpu_map & 0xF0ULL;\n"
        "\tint rotid = (p_rt != 0ULL) ? (63 - __builtin_clzll(p_rt)) : lsb_first(cpu_map);\n"
        "\tif (rotid >= 0) {\n"
        "\t\treturn processor_array[rotid];\n"
        "\t}",
        "sched_rt.c MT6897 RT P-core first placement",
    )
    srt_src = XNU_SRC_DIR / "osfmk/kern/sched_rt.c"
    srt_src.parent.mkdir(parents=True, exist_ok=True)
    srt_src.write_text(srt_txt)
    out["sched_rt.o"] = m2c.compile_from_record(
        srt_rec, srt_src, XNU_OBJS_DIR / "sched_rt.o", prepend_flags=va47_inc
    )

    # 2d. kern_memorystatus.c: raise per-process Jetsam floor to 256 MB on 7.03 GiB RAM so
    #     lsd (12 MB), iconservicesagent (15 MB, ~70 MB with PanVK+Metal2Vulkan), PosterBoard,
    #     and wallpaper/widget extensions are never Jetsam-killed while 4+ GiB RAM is free.
    km_rec = m2c.load_compile_record("bsd/DEVELOPMENT/kern_memorystatus.o.json")
    km_txt = (IPADOS_XNU_SRC / "bsd/kern/kern_memorystatus.c").read_text()
    km_txt = replace_once(
        km_txt,
        "\t/*\n"
        "\t * Work around a bug in JetsamProperties whereby processes may mistakenly receive\n"
        "\t * ActiveSoftMemoryLimit := -1 by forcing the default task limit to be fatal.\n"
        "\t */\n",
        "\t/* M5 iPadOS PanVK + Metal2Vulkan headroom on 7.03 GiB RAM: floor per-process limits at 256 MB */\n"
        "\tif (active_limit > 0 && active_limit < 256) {\n"
        "\t\tactive_limit = 256;\n"
        "\t}\n"
        "\tif (inactive_limit > 0 && inactive_limit < 256) {\n"
        "\t\tinactive_limit = 256;\n"
        "\t}\n\n"
        "\t/*\n"
        "\t * Work around a bug in JetsamProperties whereby processes may mistakenly receive\n"
        "\t * ActiveSoftMemoryLimit := -1 by forcing the default task limit to be fatal.\n"
        "\t */\n",
        "kern_memorystatus.c 256MB Jetsam floor for GPU daemons",
    )
    km_src = XNU_SRC_DIR / "bsd/kern/kern_memorystatus.c"
    km_src.parent.mkdir(parents=True, exist_ok=True)
    km_src.write_text(km_txt)
    out["kern_memorystatus.o"] = m2c.compile_from_record(
        km_rec, km_src, XNU_OBJS_DIR / "kern_memorystatus.o", prepend_flags=va47_inc
    )

    # 2e. kpi_vfs.c: owner-dataprotect=1 xattr-backed data protection class emulation on unencrypted
    #     owner Data volume (fixes PosterBoard PRBPosterExtensionDataStore viability -> live wallpaper!)
    kvfs_rec = m2c.load_compile_record("bsd/DEVELOPMENT/kpi_vfs.o.json")
    kvfs_txt = (IPADOS_XNU_SRC / "bsd/vfs/kpi_vfs.c").read_text()
    kvfs_txt = replace_once(
        kvfs_txt,
        "#include <sys/xattr.h>\n#include <sys/kdebug.h>\n",
        "#include <sys/xattr.h>\n#include <pexpert/pexpert.h>\n#include <sys/kdebug.h>\n",
        "kpi_vfs.c include pexpert.h",
    )
    kvfs_txt = replace_once(
        kvfs_txt,
        "errno_t\nVNOP_GETATTR(vnode_t vp, struct vnode_attr * vap, vfs_context_t ctx)\n{\n",
        "#define NATIVE_DATAPROTECT_XATTR \"com.unixnu.dataprotect-class\"\n"
        "#define NATIVE_DATAPROTECT_CLASS_D 4\n\n"
        "static int\n"
        "native_dataprotect_emulated(vnode_t vp)\n"
        "{\n"
        "\tstatic int enabled = -1;\n"
        "\tif (enabled < 0) {\n"
        "\t\tuint32_t value = 0;\n"
        "\t\tenabled = PE_parse_boot_argn(\"owner-dataprotect\", &value, sizeof(value)) && value == 1;\n"
        "\t}\n"
        "\tmount_t mp = vnode_mount(vp);\n"
        "\treturn enabled && mp != NULL && !(vfs_flags(mp) & MNT_CPROTECT) && !vfs_isrdonly(mp) &&\n"
        "\t       (vnode_isreg(vp) || vnode_isdir(vp));\n"
        "}\n\n"
        "static void\n"
        "native_dataprotect_getattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx)\n"
        "{\n"
        "\tuint32_t dp_class = 0;\n"
        "\tsize_t size = sizeof(dp_class);\n"
        "\tuio_t uio = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);\n"
        "\tif (uio == NULL) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tuio_addiov(uio, CAST_USER_ADDR_T(&dp_class), sizeof(dp_class));\n"
        "\tif (vn_getxattr(vp, NATIVE_DATAPROTECT_XATTR, uio, &size, XATTR_NOSECURITY, ctx) != 0 || dp_class == 0 || dp_class > 7) {\n"
        "\t\tdp_class = NATIVE_DATAPROTECT_CLASS_D;\n"
        "\t}\n"
        "\tuio_free(uio);\n"
        "\tvap->va_dataprotect_class = dp_class;\n"
        "\tVATTR_SET_SUPPORTED(vap, va_dataprotect_class);\n"
        "}\n\n"
        "static void\n"
        "native_dataprotect_setattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx)\n"
        "{\n"
        "\tuint32_t dp_class = vap->va_dataprotect_class;\n"
        "\tuio_t uio = uio_create(1, 0, UIO_SYSSPACE, UIO_WRITE);\n"
        "\tif (uio == NULL) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tuio_addiov(uio, CAST_USER_ADDR_T(&dp_class), sizeof(dp_class));\n"
        "\tif (vn_setxattr(vp, NATIVE_DATAPROTECT_XATTR, uio, XATTR_NOSECURITY, ctx) == 0) {\n"
        "\t\tVATTR_SET_SUPPORTED(vap, va_dataprotect_class);\n"
        "\t\tVATTR_CLEAR_ACTIVE(vap, va_dataprotect_class);\n"
        "\t}\n"
        "\tuio_free(uio);\n"
        "}\n\n"
        "errno_t\nVNOP_GETATTR(vnode_t vp, struct vnode_attr * vap, vfs_context_t ctx)\n{\n",
        "kpi_vfs.c native_dataprotect helpers",
    )
    kvfs_txt = replace_once(
        kvfs_txt,
        "\t_err = (*vp->v_op[vnop_getattr_desc.vdesc_offset])(&a);\n"
        "\tDTRACE_FSINFO(getattr, vnode_t, vp);\n\n"
        "\treturn _err;\n",
        "\t_err = (*vp->v_op[vnop_getattr_desc.vdesc_offset])(&a);\n"
        "\tDTRACE_FSINFO(getattr, vnode_t, vp);\n"
        "\tif (_err == 0 && VATTR_IS_ACTIVE(vap, va_dataprotect_class) && native_dataprotect_emulated(vp)) {\n"
        "\t\tnative_dataprotect_getattr(vp, vap, ctx);\n"
        "\t}\n\n"
        "\treturn _err;\n",
        "kpi_vfs.c VNOP_GETATTR dataprotect hook",
    )
    kvfs_txt = replace_once(
        kvfs_txt,
        "\ta.a_context = ctx;\n\n"
        "\t_err = (*vp->v_op[vnop_setattr_desc.vdesc_offset])(&a);\n"
        "\tDTRACE_FSINFO(setattr, vnode_t, vp);\n",
        "\ta.a_context = ctx;\n\n"
        "\tif (VATTR_IS_ACTIVE(vap, va_dataprotect_class) && native_dataprotect_emulated(vp)) {\n"
        "\t\tnative_dataprotect_setattr(vp, vap, ctx);\n"
        "\t\tif (vap->va_active == 0) {\n"
        "\t\t\treturn 0;\n"
        "\t\t}\n"
        "\t}\n"
        "\t_err = (*vp->v_op[vnop_setattr_desc.vdesc_offset])(&a);\n"
        "\tDTRACE_FSINFO(setattr, vnode_t, vp);\n",
        "kpi_vfs.c VNOP_SETATTR dataprotect hook",
    )
    kvfs_src = XNU_SRC_DIR / "bsd/vfs/kpi_vfs.c"
    kvfs_src.parent.mkdir(parents=True, exist_ok=True)
    kvfs_src.write_text(kvfs_txt)
    out["kpi_vfs.o"] = m2c.compile_from_record(
        kvfs_rec, kvfs_src, XNU_OBJS_DIR / "kpi_vfs.o", prepend_flags=va47_inc
    )

    # 2f. bind_vfsops.c: MNTK_PATH_FROM_ID + bindfs_vget so LaunchServices/chronod/PosterBoard
    #     resolve bundle & extension file IDs cleanly across bind mounts (/System/Cryptexes/OS, wallpapers).
    bvfs_rec = m2c.load_compile_record("bsd/DEVELOPMENT/bind_vfsops.o.json")
    bvfs_txt = (IPADOS_XNU_SRC / "bsd/miscfs/bindfs/bind_vfsops.c").read_text()
    bvfs_txt = replace_once(
        bvfs_txt,
        "\tvfs_setfsprivate(mp, xmp);\n"
        "\tvfs_getnewfsid(mp);\n"
        "\tvfs_setlocklocal(mp);\n",
        "\tvfs_setfsprivate(mp, xmp);\n"
        "\tvfs_getnewfsid(mp);\n"
        "\tvfs_setlocklocal(mp);\n"
        "\tmp->mnt_kern_flag |= MNTK_PATH_FROM_ID;\n",
        "bind_vfsops.c MNTK_PATH_FROM_ID",
    )
    bvfs_txt = replace_once(
        bvfs_txt,
        "\t\t\t/* don't support vget */\n"
        "\t\t\tcapabilities.capabilities[VOL_CAPABILITIES_FORMAT] &= ~(VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_PATH_FROM_ID);\n\n"
        "\t\t\tcapabilities.capabilities[VOL_CAPABILITIES_FORMAT] |= VOL_CAP_FMT_HIDDEN_FILES; /* Always support UF_HIDDEN */\n\n"
        "\t\t\tcapabilities.valid[VOL_CAPABILITIES_FORMAT] &= ~(VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_PATH_FROM_ID);\n\n"
        "\t\t\tcapabilities.valid[VOL_CAPABILITIES_FORMAT] |= VOL_CAP_FMT_HIDDEN_FILES; /* Always support UF_HIDDEN */\n",
        "\t\t\tcapabilities.capabilities[VOL_CAPABILITIES_FORMAT] |= VOL_CAP_FMT_HIDDEN_FILES; /* Always support UF_HIDDEN */\n\n"
        "\t\t\tcapabilities.valid[VOL_CAPABILITIES_FORMAT] |= VOL_CAP_FMT_HIDDEN_FILES; /* Always support UF_HIDDEN */\n",
        "bind_vfsops.c keep PERSISTENTOBJECTIDS and PATH_FROM_ID",
    )
    bvfs_txt = replace_once(
        bvfs_txt,
        "extern const struct vnodeopv_desc bindfs_vnodeop_opv_desc;\n",
        "static int\n"
        "bindfs_vget(struct mount * mp, ino64_t ino, struct vnode ** vpp, vfs_context_t ctx)\n"
        "{\n"
        "\tstruct bind_mount * bindm = MOUNTTOBINDMOUNT(mp);\n"
        "\tvnode_t lowervp = NULLVP;\n"
        "\tchar * lowerpath = NULL;\n"
        "\tchar * rootpath = NULL;\n"
        "\tconst char * relative = NULL;\n"
        "\tsize_t rootlen;\n"
        "\tint len, error;\n\n"
        "\t*vpp = NULLVP;\n"
        "\tif (bindm == NULL || bindm->bindm_rootvp == NULLVP || bindm->bindm_lowerrootvp == NULLVP) {\n"
        "\t\treturn ENOTSUP;\n"
        "\t}\n"
        "\terror = VFS_VGET(vnode_mount(bindm->bindm_lowerrootvp), ino, &lowervp, ctx);\n"
        "\tif (error) {\n"
        "\t\treturn error;\n"
        "\t}\n"
        "\tif (lowervp == bindm->bindm_lowerrootvp) {\n"
        "\t\tvnode_put(lowervp);\n"
        "\t\terror = vnode_get(bindm->bindm_rootvp);\n"
        "\t\tif (error == 0) {\n"
        "\t\t\t*vpp = bindm->bindm_rootvp;\n"
        "\t\t}\n"
        "\t\treturn error;\n"
        "\t}\n"
        "\tlowerpath = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);\n"
        "\trootpath = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);\n"
        "\tlen = MAXPATHLEN;\n"
        "\terror = vn_getpath(lowervp, lowerpath, &len);\n"
        "\tvnode_put(lowervp);\n"
        "\tif (error == 0) {\n"
        "\t\tlen = MAXPATHLEN;\n"
        "\t\terror = vn_getpath(bindm->bindm_lowerrootvp, rootpath, &len);\n"
        "\t}\n"
        "\tif (error == 0) {\n"
        "\t\trootlen = strlen(rootpath);\n"
        "\t\tif (rootlen == 1 && rootpath[0] == '/') {\n"
        "\t\t\trelative = lowerpath + 1;\n"
        "\t\t} else if (strncmp(lowerpath, rootpath, rootlen) == 0 && lowerpath[rootlen] == '/') {\n"
        "\t\t\trelative = lowerpath + rootlen + 1;\n"
        "\t\t}\n"
        "\t\terror = relative && *relative ? vnode_lookupat(relative, VNODE_LOOKUP_NOFOLLOW, vpp, ctx, bindm->bindm_rootvp) : ENOENT;\n"
        "\t}\n"
        "\tkfree_data(lowerpath, MAXPATHLEN);\n"
        "\tkfree_data(rootpath, MAXPATHLEN);\n"
        "\treturn error;\n"
        "}\n\n"
        "extern const struct vnodeopv_desc bindfs_vnodeop_opv_desc;\n",
        "bind_vfsops.c bindfs_vget",
    )
    bvfs_txt = replace_once(
        bvfs_txt,
        "\t.vfs_sync               = bindfs_sync,\n"
        "\t.vfs_init               = bindfs_init,\n",
        "\t.vfs_sync               = bindfs_sync,\n"
        "\t.vfs_vget               = bindfs_vget,\n"
        "\t.vfs_init               = bindfs_init,\n",
        "bind_vfsops.c wire vfs_vget",
    )
    bvfs_src = XNU_SRC_DIR / "bsd/miscfs/bindfs/bind_vfsops.c"
    bvfs_src.parent.mkdir(parents=True, exist_ok=True)
    bvfs_src.write_text(bvfs_txt)
    out["bind_vfsops.o"] = m2c.compile_from_record(
        bvfs_rec, bvfs_src, XNU_OBJS_DIR / "bind_vfsops.o", prepend_flags=va47_inc
    )

    # 2g. kern_newsysctl.c: allow CTL_HW/HW_PAGESIZE read for WebKit GPU process & sandboxed Metal clients
    ksys_rec = m2c.load_compile_record("bsd/DEVELOPMENT/kern_newsysctl.o.json")
    ksys_txt = (IPADOS_XNU_SRC / "bsd/kern/kern_newsysctl.c").read_text()
    ksys_txt = replace_once(
        ksys_txt,
        "#if CONFIG_MACF\n"
        "\tif (!from_kernel) {\n"
        "\t\terror = mac_system_check_sysctlbyname(kauth_cred_get(),\n",
        "#if CONFIG_MACF\n"
        "\tconst bool page_size_read = namelen == 2 && name[0] == CTL_HW && name[1] == HW_PAGESIZE && req->newptr == USER_ADDR_NULL;\n"
        "\tif (!from_kernel && !page_size_read) {\n"
        "\t\terror = mac_system_check_sysctlbyname(kauth_cred_get(),\n",
        "kern_newsysctl.c HW_PAGESIZE allow",
    )
    ksys_src = XNU_SRC_DIR / "bsd/kern/kern_newsysctl.c"
    ksys_src.parent.mkdir(parents=True, exist_ok=True)
    ksys_src.write_text(ksys_txt)
    out["kern_newsysctl.o"] = m2c.compile_from_record(
        ksys_rec, ksys_src, XNU_OBJS_DIR / "kern_newsysctl.o", prepend_flags=va47_inc
    )

    # 2h. kern_event.c: allow up to MCLBYTES (m_getcl) for KEV_IEEE80211_CLASS so 540-byte
    #     iPadOS 27 association result events post to wifid without EMSGSIZE.
    kev_rec = m2c.load_compile_record("bsd/DEVELOPMENT/kern_event.o.json")
    kev_txt = (IPADOS_XNU_SRC / "bsd/kern/kern_event.c").read_text()
    kev_txt = replace_once(
        kev_txt,
        "\t/* Verify the message is small enough to fit in one mbuf w/o cluster */\n"
        "\ttotal_size = KEV_MSG_HEADER_SIZE;\n\n"
        "\tfor (i = 0; i < 5; i++) {\n"
        "\t\tif (event_msg->dv[i].data_length == 0) {\n"
        "\t\t\tbreak;\n"
        "\t\t}\n"
        "\t\ttotal_size += event_msg->dv[i].data_length;\n"
        "\t}\n\n"
        "\tif (total_size > MLEN) {\n"
        "\t\tos_atomic_inc(&kevtstat.kes_toobig, relaxed);\n"
        "\t\treturn EMSGSIZE;\n"
        "\t}\n\n"
        "\tm = m_get(wait, MT_DATA);\n",
        "\t/* iPadOS 27 association events carry a 540-byte result structure. */\n"
        "\tu_int32_t maximum = event_msg->vendor_code == KEV_VENDOR_APPLE &&\n"
        "\t    event_msg->kev_class == KEV_IEEE80211_CLASS ? MCLBYTES : MLEN;\n"
        "\ttotal_size = KEV_MSG_HEADER_SIZE;\n"
        "\tfor (i = 0; i < 5; i++) {\n"
        "\t\tif (event_msg->dv[i].data_length == 0) {\n"
        "\t\t\tbreak;\n"
        "\t\t}\n"
        "\t\tif (event_msg->dv[i].data_length > maximum - total_size) {\n"
        "\t\t\tos_atomic_inc(&kevtstat.kes_toobig, relaxed);\n"
        "\t\t\treturn EMSGSIZE;\n"
        "\t\t}\n"
        "\t\ttotal_size += event_msg->dv[i].data_length;\n"
        "\t}\n"
        "\tm = total_size > MLEN ? m_getcl(wait, MT_DATA, 0) : m_get(wait, MT_DATA);\n",
        "kern_event.c 540-byte KEV_IEEE80211_CLASS m_getcl",
    )
    kev_src = XNU_SRC_DIR / "bsd/kern/kern_event.c"
    kev_src.parent.mkdir(parents=True, exist_ok=True)
    kev_src.write_text(kev_txt)
    out["kern_event.o"] = m2c.compile_from_record(
        kev_rec, kev_src, XNU_OBJS_DIR / "kern_event.o", prepend_flags=va47_inc
    )

    # 3. IOKitBSDInit.cpp (XNU_OWNER_BOOT_MANIFEST=1)
    iokit_rec = m2c.load_compile_record("iokit/DEVELOPMENT/IOKitBSDInit.cpo.json")
    iokit_txt = (IPADOS_XNU_SRC / "iokit/bsddev/IOKitBSDInit.cpp").read_text()
    iokit_txt = replace_once(
        iokit_txt,
        'if (chosen->getProperty("boot-manifest-hash") || chosen->getProperty("owner-boot-manifest-domain")) {',
        'if (chosen->getProperty("owner-boot-manifest-domain")) {',
        "IOKitBSDInit.cpp owner-boot-manifest guard",
    )
    iokit_src = XNU_SRC_DIR / "iokit/bsddev/IOKitBSDInit.cpp"
    iokit_src.parent.mkdir(parents=True, exist_ok=True)
    iokit_src.write_text(iokit_txt)
    out["IOKitBSDInit.cpo"] = m2c.compile_from_record(
        iokit_rec, iokit_src, XNU_OBJS_DIR / "IOKitBSDInit.cpo",
        append_flags=["-DXNU_OWNER_BOOT_MANIFEST=1"],
        drop_prefixes=("-DXNU_OWNER_BOOT_MANIFEST=",),
    )

    # 4. machine_routines_apple.c (Nov 12 native-pac-keys.patch: ml_default_jop_pid() -> 1 under HAS_NATIVE_PAC;
    #    fixes launchd[1] EXC_ARM_PAC_FAIL on autda x16, x17 where shared_region_pager skipped signing auth GOTs!)
    mra_rec = m2c.load_compile_record("osfmk/DEVELOPMENT/machine_routines_apple.o.json")
    mra_txt = (IPADOS_XNU_SRC / "osfmk/arm/machine_routines_apple.c").read_text()
    mra_txt = replace_once(
        mra_txt,
        "uint64_t\n"
        "ml_default_jop_pid(void)\n"
        "{\n"
        "#if HAS_PARAVIRTUALIZED_PAC\n"
        "\tvmapple_pac_get_default_keys();\n"
        "\treturn vmapple_default_jop_pid;\n"
        "#else\n"
        "\treturn 0;\n"
        "#endif /* HAS_PARAVIRTUALIZED_PAC */\n"
        "}",
        "uint64_t\n"
        "ml_default_jop_pid(void)\n"
        "{\n"
        "#if HAS_PARAVIRTUALIZED_PAC\n"
        "\tvmapple_pac_get_default_keys();\n"
        "\treturn vmapple_default_jop_pid;\n"
        "#elif HAS_NATIVE_PAC\n"
        "\treturn 1;\n"
        "#else\n"
        "\treturn 0;\n"
        "#endif /* HAS_PARAVIRTUALIZED_PAC */\n"
        "}",
        "machine_routines_apple.c ml_default_jop_pid",
    )
    mra_src = XNU_SRC_DIR / "osfmk/arm/machine_routines_apple.c"
    mra_src.parent.mkdir(parents=True, exist_ok=True)
    mra_src.write_text(mra_txt)
    out["machine_routines_apple.o"] = m2c.compile_from_record(
        mra_rec, mra_src, XNU_OBJS_DIR / "machine_routines_apple.o",
    )

    # 5. locore.s (Nov 12 native-pac-arm64-user-jop.patch: toggle PAC keys on EL0 entry/exit for arm64 threads)
    loc_rec = m2c.load_compile_record("osfmk/DEVELOPMENT/locore.o.json")
    loc_txt = (IPADOS_XNU_SRC / "osfmk/arm64/locore.s").read_text()
    loc_txt = replace_once(
        loc_txt,
        ".macro EL0_64_VECTOR guest_label\n"
        "\tstp\t\tx0, x1, [sp, #-16]!\t\t\t\t\t// Save x0 and x1 to the exception stack\n",
        ".macro EL0_64_VECTOR guest_label\n"
        "\tstp\t\tx0, x1, [sp, #-16]!\t\t\t\t\t// Save x0 and x1 to the exception stack\n"
        "#if HAS_NATIVE_PAC\n"
        "\tmrs\t\tx0, SCTLR_EL1\n"
        "\ttbnz\tx0, #SCTLR_PACIA_ENABLED_SHIFT, Lel0_jop_keys_on_\\@\n"
        "\tMOV64\tx1, SCTLR_PAC_KEYS_ENABLED\n"
        "\torr\t\tx0, x0, x1\n"
        "\tmsr\t\tSCTLR_EL1, x0\n"
        "\tisb\t\tsy\n"
        "Lel0_jop_keys_on_\\@:\n"
        "#endif /* HAS_NATIVE_PAC */\n",
        "locore.s EL0_64_VECTOR PAC keys on",
    )
    loc_txt = replace_once(
        loc_txt,
        "\tstrb\twzr, [x1, CPU_SYNC_ON_CSWITCH]\n"
        "\n"
        "\n"
        "#if ERET_NEEDS_ISB\n",
        "\tstrb\twzr, [x1, CPU_SYNC_ON_CSWITCH]\n"
        "\n"
        "#if HAS_NATIVE_PAC\n"
        "\tmrs\t\tx2, SPSR_EL1\n"
        "\ttst\t\tw2, PSR64_MODE_EL_MASK\n"
        "\tb.ne\tLskip_user_jop_keys_off\n"
        "\tmrs\t\tx2, TPIDR_EL1\n"
        "\tldr\t\tw2, [x2, TH_ARM_MACHINE_FLAGS]\n"
        "\ttbz\t\tw2, #ARM_MACHINE_THREAD_DISABLE_USER_JOP_SHIFT, Lskip_user_jop_keys_off\n"
        "\tmrs\t\tx2, SCTLR_EL1\n"
        "\tMOV64\tx3, SCTLR_PAC_KEYS_ENABLED\n"
        "\tbic\t\tx2, x2, x3\n"
        "\tmsr\t\tSCTLR_EL1, x2\n"
        "#if ERET_NEEDS_ISB\n"
        "\torr\t\tx5, x5, #(1 << BIT_ISB_PENDING)\n"
        "#endif /* ERET_NEEDS_ISB */\n"
        "Lskip_user_jop_keys_off:\n"
        "#endif /* HAS_NATIVE_PAC */\n"
        "\n"
        "#if ERET_NEEDS_ISB\n",
        "locore.s return to EL0 arm64 PAC keys off",
    )
    loc_src = XNU_SRC_DIR / "osfmk/arm64/locore.s"
    loc_src.parent.mkdir(parents=True, exist_ok=True)
    loc_src.write_text(loc_txt)
    out["locore.o"] = m2c.compile_from_record(loc_rec, loc_src, XNU_OBJS_DIR / "locore.o")

    # 6. machine_routines_asm.s (Nov 12 native-at-par-sync.patch: ISB after AT S1E1W before MRS PAR_EL1)
    mrasm_rec = m2c.load_compile_record("osfmk/DEVELOPMENT/machine_routines_asm.o.json")
    mrasm_txt = (IPADOS_XNU_SRC / "osfmk/arm64/machine_routines_asm.s").read_text()
    mrasm_txt = replace_once(
        mrasm_txt,
        "\tat\t\ts1e1w, x0\t\t\t\t\t\t\t\t\t// Translation Stage 1 EL1\n"
        "\tmrs\t\tx1, PAR_EL1\t\t\t\t\t\t\t\t\t// Read result\n",
        "\tat\t\ts1e1w, x0\t\t\t\t\t\t\t\t\t// Translation Stage 1 EL1\n"
        "\tisb\t\tsy\t\t\t\t\t\t\t\t\t\t\t// Context sync before PAR_EL1\n"
        "\tmrs\t\tx1, PAR_EL1\t\t\t\t\t\t\t\t\t// Read result\n",
        "machine_routines_asm.s mmu_kvtop_wpreflight ISB",
    )
    mrasm_src = XNU_SRC_DIR / "osfmk/arm64/machine_routines_asm.s"
    mrasm_src.parent.mkdir(parents=True, exist_ok=True)
    mrasm_src.write_text(mrasm_txt)
    out["machine_routines_asm.o"] = m2c.compile_from_record(
        mrasm_rec, mrasm_src, XNU_OBJS_DIR / "machine_routines_asm.o",
    )

    # 7. vm_shared_region_pager.c (Nov 12 native-4k-shared-region-slide.patch:
    #    speculative queue reclaim + release src_page/top_page before slide_part to prevent APFS UPL self-deadlock)
    srp_rec = m2c.load_compile_record("osfmk/DEVELOPMENT/vm_shared_region_pager.o.json")
    srp_txt = (IPADOS_XNU_SRC / "osfmk/vm/vm_shared_region_pager.c").read_text()
    srp_txt = replace_once(
        srp_txt,
        "\tconst bool tainted = page->vmp_cs_tainted;\n"
        "\tif (!tainted) {\n"
        "\t\tbcopy(source, buffer, PAGE_SIZE);\n"
        "\t}\n",
        "\tconst bool tainted = page->vmp_cs_tainted;\n"
        "\tif (page->vmp_q_state != VM_PAGE_ON_SPECULATIVE_Q) {\n"
        "\t\tvm_page_lockspin_queues();\n"
        "\t\tif (page->vmp_q_state != VM_PAGE_ON_SPECULATIVE_Q) {\n"
        "\t\t\tvm_page_speculate(page, FALSE);\n"
        "\t\t}\n"
        "\t\tvm_page_unlock_queues();\n"
        "\t}\n"
        "\tif (!tainted) {\n"
        "\t\tbcopy(source, buffer, PAGE_SIZE);\n"
        "\t}\n",
        "vm_shared_region_pager.c speculative queue",
    )
    srp_txt = replace_once(
        srp_txt,
        "\t\t\t} else {\n"
        "\t\t\t\tkr = shared_region_pager_slide_part(pager, dst_vaddr, offset_in_backing_object, slide_start_address, &fault_info);\n"
        "\t\t\t\tif (kr != KERN_SUCCESS) {\n"
        "\t\t\t\t\tif (panic_on_dyld_issue) {\n"
        "\t\t\t\t\t\tpanic(\"%s(): shared region 4 KiB part slide error %d\", __func__, kr);\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t\tshared_region_pager_slid_error++;\n"
        "\t\t\t\t\tretval = KERN_MEMORY_ERROR;\n"
        "\t\t\t\t} else {\n"
        "\t\t\t\t\tshared_region_pager_slid++;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\tgoto part_done;\n",
        "\t\t\t} else {\n"
        "\t\t\t\tvm_object_lock(src_page_object);\n"
        "\t\t\t\tvm_page_wakeup_done(src_page_object, src_page);\n"
        "\t\t\t\tsrc_page = VM_PAGE_NULL;\n"
        "\t\t\t\tvm_object_paging_end(src_page_object);\n"
        "\t\t\t\tvm_object_unlock(src_page_object);\n"
        "\t\t\t\tif (top_page != VM_PAGE_NULL) {\n"
        "\t\t\t\t\tvm_object_lock(src_top_object);\n"
        "\t\t\t\t\tVM_PAGE_FREE(top_page);\n"
        "\t\t\t\t\tvm_object_paging_end(src_top_object);\n"
        "\t\t\t\t\tvm_object_unlock(src_top_object);\n"
        "\t\t\t\t\ttop_page = VM_PAGE_NULL;\n"
        "\t\t\t\t}\n"
        "\t\t\t\tkr = shared_region_pager_slide_part(pager, dst_vaddr, offset_in_backing_object, slide_start_address, &fault_info);\n"
        "\t\t\t\tif (kr != KERN_SUCCESS) {\n"
        "\t\t\t\t\tif (panic_on_dyld_issue) {\n"
        "\t\t\t\t\t\tpanic(\"%s(): shared region 4 KiB part slide error %d\", __func__, kr);\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t\tshared_region_pager_slid_error++;\n"
        "\t\t\t\t\tretval = KERN_MEMORY_ERROR;\n"
        "\t\t\t\t} else {\n"
        "\t\t\t\t\tshared_region_pager_slid++;\n"
        "\t\t\t\t}\n"
        "\t\t\t\tcontinue;\n"
        "\t\t\t}\n"
        "\t\t\tgoto part_done;\n",
        "vm_shared_region_pager.c release src_page before slide_part",
    )
    srp_src = XNU_SRC_DIR / "osfmk/vm/vm_shared_region_pager.c"
    srp_src.parent.mkdir(parents=True, exist_ok=True)
    srp_src.write_text(srp_txt)
    out["vm_shared_region_pager.o"] = m2c.compile_from_record(
        srp_rec, srp_src, XNU_OBJS_DIR / "vm_shared_region_pager.o",
    )

    # 8. OSKext.cpp + OSMetaClass.cpp (Nov 12 native-modload-lock-order.patch: prevent sKextLock/sStalledClassesLock ABBA)
    osk_rec = m2c.load_compile_record("libkern/DEVELOPMENT/OSKext.cpo.json")
    osk_txt = (IPADOS_XNU_SRC / "libkern/c++/OSKext.cpp").read_text()
    osk_txt = replace_once(
        osk_txt,
        "OSSharedPtr<OSKext>\n"
        "OSKext::lookupKextWithIdentifier(const char * kextIdentifier)\n",
        "volatile uint32_t native_modload_kext_waits = 0;\n"
        "extern \"C\" bool\n"
        "OSKextLockForModLoad(void)\n"
        "{\n"
        "\tif (!sKextLock) {\n"
        "\t\treturn false;\n"
        "\t}\n"
        "\tif (!IORecursiveLockTryLock(sKextLock)) {\n"
        "\t\tnative_modload_kext_waits = native_modload_kext_waits + 1;\n"
        "\t\tIORecursiveLockLock(sKextLock);\n"
        "\t\tprintf(\"OSKext: class registration waited for a kext load (%u)\\n\", native_modload_kext_waits);\n"
        "\t}\n"
        "\treturn true;\n"
        "}\n"
        "extern \"C\" void\n"
        "OSKextUnlockForModLoad(void)\n"
        "{\n"
        "\tIORecursiveLockUnlock(sKextLock);\n"
        "}\n"
        "\n"
        "OSSharedPtr<OSKext>\n"
        "OSKext::lookupKextWithIdentifier(const char * kextIdentifier)\n",
        "OSKext.cpp OSKextLockForModLoad",
    )
    osk_src = XNU_SRC_DIR / "libkern/c++/OSKext.cpp"
    osk_src.parent.mkdir(parents=True, exist_ok=True)
    osk_src.write_text(osk_txt)
    out["OSKext.cpo"] = m2c.compile_from_record(osk_rec, osk_src, XNU_OBJS_DIR / "OSKext.cpo")

    osm_rec = m2c.load_compile_record("libkern/DEVELOPMENT/OSMetaClass.cpo.json")
    osm_txt = (IPADOS_XNU_SRC / "libkern/c++/OSMetaClass.cpp").read_text()
    osm_txt = replace_once(
        osm_txt,
        "IOLock * sStalledClassesLock = NULL;\n",
        "IOLock * sStalledClassesLock = NULL;\n"
        "static bool sStalledKextLocked;\n"
        "extern \"C\" bool OSKextLockForModLoad(void);\n"
        "extern \"C\" void OSKextUnlockForModLoad(void);\n",
        "OSMetaClass.cpp decls",
    )
    osm_txt = replace_once(
        osm_txt,
        "void *\n"
        "OSMetaClass::preModLoad(const char * kextIdentifier)\n"
        "{\n"
        "\tIOLockLock(sStalledClassesLock);\n"
        "\n"
        "\tassert(sStalled == NULL);\n"
        "\tsStalled = kalloc_type(StalledData, Z_WAITOK_ZERO_NOFAIL);\n"
        "\n"
        "\tsStalled->classes = kalloc_type_tag(OSMetaClass *,\n"
        "\t    kKModCapacityIncrement, Z_WAITOK_ZERO, VM_KERN_MEMORY_OSKEXT);\n"
        "\tif (!sStalled->classes) {\n"
        "\t\tkfree_type(StalledData, sStalled);\n"
        "\t\treturn NULL;\n"
        "\t}\n",
        "void *\n"
        "OSMetaClass::preModLoad(const char * kextIdentifier)\n"
        "{\n"
        "\tconst bool kextLocked = OSKextLockForModLoad();\n"
        "\tIOLockLock(sStalledClassesLock);\n"
        "\tsStalledKextLocked = kextLocked;\n"
        "\n"
        "\tassert(sStalled == NULL);\n"
        "\tsStalled = kalloc_type(StalledData, Z_WAITOK_ZERO_NOFAIL);\n"
        "\n"
        "\tsStalled->classes = kalloc_type_tag(OSMetaClass *,\n"
        "\t    kKModCapacityIncrement, Z_WAITOK_ZERO, VM_KERN_MEMORY_OSKEXT);\n"
        "\tif (!sStalled->classes) {\n"
        "\t\tkfree_type(StalledData, sStalled);\n"
        "\t\tsStalled = NULL;\n"
        "\t\tsStalledKextLocked = false;\n"
        "\t\tIOLockUnlock(sStalledClassesLock);\n"
        "\t\tif (kextLocked) {\n"
        "\t\t\tOSKextUnlockForModLoad();\n"
        "\t\t}\n"
        "\t\treturn NULL;\n"
        "\t}\n",
        "OSMetaClass.cpp preModLoad",
    )
    osm_txt = replace_once(
        osm_txt,
        "\tIOLockUnlock(sStalledClassesLock);\n"
        "\n"
        "\treturn result;\n",
        "\tconst bool kextLocked = sStalledKextLocked;\n"
        "\tsStalledKextLocked = false;\n"
        "\tIOLockUnlock(sStalledClassesLock);\n"
        "\tif (kextLocked) {\n"
        "\t\tOSKextUnlockForModLoad();\n"
        "\t}\n"
        "\n"
        "\treturn result;\n",
        "OSMetaClass.cpp postModLoad",
    )
    osm_src = XNU_SRC_DIR / "libkern/c++/OSMetaClass.cpp"
    osm_src.parent.mkdir(parents=True, exist_ok=True)
    osm_src.write_text(osm_txt)
    out["OSMetaClass.cpo"] = m2c.compile_from_record(osm_rec, osm_src, XNU_OBJS_DIR / "OSMetaClass.cpo")

    # 9. vfs_syscalls.c (Nov 12 native-union-statfs-fsid.patch for iPadOS BaseBoard + native-union-readdir-eof.patch)
    vfs_rec = m2c.load_compile_record("bsd/DEVELOPMENT/vfs_syscalls.o.json")
    vfs_txt = (IPADOS_XNU_SRC / "bsd/vfs/vfs_syscalls.c").read_text()
    vfs_txt = replace_once(
        vfs_txt,
        "\tsfs->f_fsid = vsfs->f_fsid;\n"
        "\tsfs->f_owner = vsfs->f_owner;\n",
        "\tsfs->f_fsid = vsfs->f_fsid;\n"
        "#if !XNU_TARGET_OS_OSX\n"
        "\tif ((mp->mnt_flag & MNT_UNION) && mp->mnt_vnodecovered != NULLVP && (mp->mnt_vnodecovered->v_flag & VROOT) &&\n"
        "\t    (mp->mnt_vnodecovered->v_mount->mnt_flag & MNT_ROOTFS)) {\n"
        "\t\tsfs->f_fsid = mp->mnt_vnodecovered->v_mount->mnt_vfsstat.f_fsid;\n"
        "\t}\n"
        "#endif\n"
        "\tsfs->f_owner = vsfs->f_owner;\n",
        "vfs_syscalls.c native-union-statfs-fsid",
    )
    vfs_txt = replace_once(
        vfs_txt,
        "\t\t\t} else {\n"
        "\t\t\t\t/* can't replace in fd */\n"
        "\t\t\t\tvnode_put(uvp);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "#endif /* CONFIG_UNION_MOUNTS */\n",
        "\t\t\t} else {\n"
        "\t\t\t\t/* can't replace in fd */\n"
        "\t\t\t\tvnode_put(uvp);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\tif (*eofflag && (vp->v_mount->mnt_flag & MNT_UNION) && (user_ssize_t)bufsize != uio_resid(auio)) {\n"
        "\t\t*eofflag = 0;\n"
        "\t}\n"
        "#endif /* CONFIG_UNION_MOUNTS */\n",
        "vfs_syscalls.c native-union-readdir-eof",
    )
    vfs_src = XNU_SRC_DIR / "bsd/vfs/vfs_syscalls.c"
    vfs_src.parent.mkdir(parents=True, exist_ok=True)
    vfs_src.write_text(vfs_txt)
    out["vfs_syscalls.o"] = m2c.compile_from_record(vfs_rec, vfs_src, XNU_OBJS_DIR / "vfs_syscalls.o")

    # 10. ubc_subr.c (Nov 12 cshash-native4k-parallel.patch: 8-core parallel cs_native4k_prepare for >32 MiB files)
    ubc_rec = m2c.load_compile_record("bsd/DEVELOPMENT/ubc_subr.o.json")
    ubc_txt = (IPADOS_XNU_SRC / "bsd/kern/ubc_subr.c").read_text()
    ubc_txt = replace_once(
        ubc_txt,
        "#include <kern/thread.h>\n"
        "#include <vm/pmap.h>\n",
        "#include <kern/thread.h>\n"
        "#include <mach/thread_act.h>\n"
        "#include <machine/machine_routines.h>\n"
        "#include <vm/pmap.h>\n",
        "ubc_subr.c parallel includes",
    )
    old_cs_prep = ubc_txt[
        ubc_txt.index("__attribute__((noinline))\nstatic int\ncs_native4k_prepare(vnode_t vp, struct cs_blob *blob)") :
        ubc_txt.index("#endif\nstatic boolean_t\ncs_validate_hash(")
    ]
    new_cs_prep = """struct cs_native4k_pass {
\tvnode_t                 vp;
\tstruct cs_blob          *blob;
\tconst CS_CodeDirectory  *cd;
\tconst struct cs_hash    *md;
\tvm_offset_t             storage;
\tuint64_t                limit;
\tint                     ioflags;
\tkauth_cred_t            cred;
\t_Atomic uint64_t        next;
\t_Atomic int             error;
\tlck_mtx_t               lock;
\tunsigned int            helpers;
};
static LCK_GRP_DECLARE(cs_native4k_pass_grp, "cs_native4k_pass");

static void
cs_native4k_pass_run(struct cs_native4k_pass *pass)
{
\tconst CS_CodeDirectory *cd = pass->cd;
\tconst struct cs_hash *md = pass->md;
\tconst struct cs_blob *blob = pass->blob;
\tuint8_t *buffer = kalloc_data(CS_NATIVE4K_CHUNK, Z_WAITOK);
\tint error = 0;

\tif (buffer == NULL) {
\t\terror = ENOMEM;
\t}
\twhile (error == 0 && os_atomic_load(&pass->error, relaxed) == 0) {
\t\tconst uint64_t chunk = os_atomic_add_orig(&pass->next, (uint64_t)CS_NATIVE4K_CHUNK, relaxed);
\t\tif (chunk >= pass->limit) {
\t\t\tbreak;
\t\t}
\t\tsize_t chunk_length = MIN((uint64_t)CS_NATIVE4K_CHUNK, pass->limit - chunk);
\t\tint resid = 0;
\t\toff_t position;
\t\tif (os_add_overflow(blob->csb_base_offset, (off_t)chunk, &position)) {
\t\t\terror = EOVERFLOW;
\t\t\tbreak;
\t\t}
\t\tconst uint64_t read_start = mach_absolute_time();
\t\terror = vn_rdwr(UIO_READ, pass->vp, (caddr_t)buffer, (int)chunk_length, position,
\t\t    UIO_SYSSPACE, pass->ioflags, pass->cred, &resid, current_proc());
\t\tconst uint64_t hash_start = mach_absolute_time();
\t\tos_atomic_add(&cs_native4k_read_ticks, hash_start - read_start, relaxed);
\t\tos_atomic_add(&cs_native4k_bytes, (uint64_t)chunk_length, relaxed);
\t\tif (error || resid) {
\t\t\terror = error ? error : EIO;
\t\t\tbreak;
\t\t}
\t\tfor (size_t block = 0; block < chunk_length && error == 0; block += 16384) {
\t\t\tunion cs_hash_union ctx;
\t\t\tuint8_t digest[CS_HASH_MAX_SIZE];
\t\t\tconst uint8_t *expected;
\t\t\tconst uint8_t *data = buffer + block;
\t\t\tconst char *lower = blob->csb_mem_kaddr;
\t\t\tconst char *upper = lower + blob->csb_mem_size;
\t\t\tsize_t length = MIN((size_t)16384, chunk_length - block);
\t\t\tconst uint64_t offset = chunk + block;
\t\t\texpected = hashes(cd, (uint32_t)(offset >> 14), md->cs_size, lower, upper);
\t\t\tif (expected == NULL) {
\t\t\t\terror = EBADEXEC;
\t\t\t\tbreak;
\t\t\t}
\t\t\tmd->cs_init(&ctx);
\t\t\tmd->cs_update(&ctx, data, length);
\t\t\tmd->cs_final(digest, &ctx);
\t\t\tif (bcmp(expected, digest, md->cs_size)) {
\t\t\t\tos_atomic_inc(&cs_validate_page_bad_hash, relaxed);
\t\t\t\terror = EBADEXEC;
\t\t\t\tbreak;
\t\t\t}
\t\t\tos_atomic_inc(&cs_native4k_full_blocks, relaxed);
\t\t\tfor (size_t sub = 0; sub < length; sub += PAGE_SIZE) {
\t\t\t\tsize_t bytes = MIN((size_t)PAGE_SIZE, length - sub);
\t\t\t\tvm_size_t index = (offset + sub) >> PAGE_SHIFT;
\t\t\t\tmd->cs_init(&ctx);
\t\t\t\tmd->cs_update(&ctx, data + sub, bytes);
\t\t\t\tmd->cs_final(digest, &ctx);
\t\t\t\tmemcpy((void *)(pass->storage + index * md->cs_size), digest, md->cs_size);
\t\t\t}
\t\t}
\t\tos_atomic_add(&cs_native4k_hash_ticks, mach_absolute_time() - hash_start, relaxed);
\t}
\tif (error != 0) {
\t\tint none = 0;
\t\t(void)os_atomic_cmpxchgv(&pass->error, 0, error, &none, relaxed);
\t}
\tif (buffer != NULL) {
\t\tkfree_data(buffer, CS_NATIVE4K_CHUNK);
\t}
}

static void
cs_native4k_pass_helper(void *parameter, __unused wait_result_t result)
{
\tstruct cs_native4k_pass *pass = parameter;

\tcs_native4k_pass_run(pass);
\tlck_mtx_lock(&pass->lock);
\tif (--pass->helpers == 0) {
\t\twakeup(&pass->helpers);
\t}
\tlck_mtx_unlock(&pass->lock);
\tthread_terminate(current_thread());
}

__attribute__((noinline))
static int
cs_native4k_prepare(vnode_t vp, struct cs_blob *blob)
{
\tconst CS_CodeDirectory *cd = blob->csb_cd;
\tconst struct cs_hash *md = blob->csb_hashtype;
\tvm_offset_t storage = 0;
\tvm_size_t allocation = 0, count = 0;
\tuint64_t limit;
\tint error = EBADEXEC;
\tkern_return_t kr;

\tif (blob->csb_hash_pageshift <= PAGE_SHIFT) {
\t\treturn 0;
\t}
\tif (PAGE_SHIFT != 12 || blob->csb_hash_pageshift != 14 || cd == NULL || md == NULL ||
\t    md->cs_size == 0 || md->cs_size > CS_HASH_MAX_SIZE ||
\t    md->cs_digest_size > CS_HASH_MAX_SIZE || blob->csb_base_offset < 0 ||
\t    (blob->csb_base_offset & PAGE_MASK) || blob->csb_hash_firstlevel_pageshift ||
\t    ((ntohl(cd->version) >= CS_SUPPORTSSCATTER) && ntohl(cd->scatterOffset))) {
\t\treturn ENOTSUP;
\t}
\tlimit = ntohl(cd->codeLimit);
\tif (!limit || ((ntohl(cd->version) >= CS_SUPPORTSCODELIMIT64) &&
\t    ntohll(cd->codeLimit64) && ntohll(cd->codeLimit64) != limit) ||
\t    ntohl(cd->nCodeSlots) != ((limit + 16383) >> 14)) {
\t\treturn ENOTSUP;
\t}
\tcount = (limit + PAGE_MASK) >> PAGE_SHIFT;
\tif (os_mul_overflow(count, (vm_size_t)md->cs_size, &allocation) ||
\t    round_page_overflow(allocation, &allocation)) {
\t\treturn EOVERFLOW;
\t}
\tkr = kmem_alloc(kernel_map, &storage, allocation,
\t    KMA_KOBJECT | KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_SECURITY);
\tif (kr != KERN_SUCCESS) {
\t\treturn ENOMEM;
\t}

\tstruct cs_native4k_pass pass = {
\t\t.vp = vp, .blob = blob, .cd = cd, .md = md, .storage = storage, .limit = limit,
\t\t.ioflags = limit > CS_NATIVE4K_UNCACHED ? IO_NOCACHE : 0,
\t\t.cred = vfs_context_ucred(vfs_context_current()),
\t};
\tlck_mtx_init(&pass.lock, &cs_native4k_pass_grp, LCK_ATTR_NULL);
\tif (limit > CS_NATIVE4K_UNCACHED) {
\t\tconst uint64_t chunks = (limit + CS_NATIVE4K_CHUNK - 1) / CS_NATIVE4K_CHUNK;
\t\tfor (uint32_t cpu = 1; cpu < ml_get_cpu_count() && cpu < chunks; cpu++) {
\t\t\tthread_t helper = THREAD_NULL;
\t\t\tlck_mtx_lock(&pass.lock);
\t\t\tpass.helpers++;
\t\t\tlck_mtx_unlock(&pass.lock);
\t\t\tif (kernel_thread_start(cs_native4k_pass_helper, &pass, &helper) != KERN_SUCCESS) {
\t\t\t\tlck_mtx_lock(&pass.lock);
\t\t\t\tpass.helpers--;
\t\t\t\tlck_mtx_unlock(&pass.lock);
\t\t\t\tbreak;
\t\t\t}
\t\t\tthread_deallocate(helper);
\t\t}
\t}
\tcs_native4k_pass_run(&pass);
\tlck_mtx_lock(&pass.lock);
\twhile (pass.helpers != 0) {
\t\t(void)msleep(&pass.helpers, &pass.lock, PVFS, "cs_native4k", NULL);
\t}
\tlck_mtx_unlock(&pass.lock);
\tlck_mtx_destroy(&pass.lock, &cs_native4k_pass_grp);
\terror = os_atomic_load(&pass.error, relaxed);
\tif (error != 0) {
\t\tgoto out;
\t}

\tkr = mach_vm_protect(kernel_map, storage, allocation, FALSE, VM_PROT_READ);
\tif (kr != KERN_SUCCESS) {
\t\terror = EPERM;
\t\tgoto out;
\t}
\tblob->csb_native4k_hashes = (const uint8_t *)storage;
\tblob->csb_native4k_hashes_size = allocation;
\tblob->csb_native4k_hash_count = count;
\tstorage = 0;
\tos_atomic_inc(&cs_native4k_ready_blobs, relaxed);
\terror = 0;
out:
\tif (storage) {
\t\tkmem_free(kernel_map, storage, allocation);
\t}
\treturn error;
}
"""
    ubc_txt = replace_once(ubc_txt, old_cs_prep, new_cs_prep, "ubc_subr.c cshash-native4k-parallel")
    ubc_txt = replace_once(
        ubc_txt,
        "\terror = mac_vnode_check_signature(\n"
        "\t\tvp,\n"
        "\t\t&tmp_blob,\n"
        "\t\timgp,\n"
        "\t\t&cs_flags,\n"
        "\t\t&signer_type,\n"
        "\t\tflags,\n"
        "\t\tplatform);",
        "\t{\n"
        "\t\textern kern_return_t appsync_trust_user_code(const char *path, const uint8_t *cdhash, uint8_t hash_type);\n"
        "\t\tuint32_t as_en = 0;\n"
        "\t\tif (vp != NULLVP && PE_parse_boot_argn(\"appsync\", &as_en, sizeof(as_en)) && as_en == 1) {\n"
        "\t\t\tchar *as_path = kalloc_data(MAXPATHLEN, Z_WAITOK);\n"
        "\t\t\tint as_len = MAXPATHLEN;\n"
        "\t\t\tif (as_path != NULL) {\n"
        "\t\t\t\tif (vn_getpath(vp, as_path, &as_len) == 0) {\n"
        "\t\t\t\t\tuint8_t htype = tmp_blob.csb_cd ? tmp_blob.csb_cd->hashType : CS_HASHTYPE_SHA256;\n"
        "\t\t\t\t\t(void)appsync_trust_user_code(as_path, tmp_blob.csb_cdhash, htype);\n"
        "\t\t\t\t}\n"
        "\t\t\t\tkfree_data(as_path, MAXPATHLEN);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\terror = mac_vnode_check_signature(\n"
        "\t\tvp,\n"
        "\t\t&tmp_blob,\n"
        "\t\timgp,\n"
        "\t\t&cs_flags,\n"
        "\t\t&signer_type,\n"
        "\t\tflags,\n"
        "\t\tplatform);",
        "ubc_subr.c appsync dynamic user trust hook",
    )
    ubc_txt = replace_once(
        ubc_txt,
        "uint32_t\ncs_text_fixup_page(struct vnode *vp, memory_object_offset_t page_offset, void *kva)\n{\n",
        '#include "tb375fc_dsc_13mhz_fixups.h"\n\n'
        "uint32_t\ncs_text_fixup_page(struct vnode *vp, memory_object_offset_t page_offset, void *kva)\n{\n",
        "ubc_subr.c include tb375fc_dsc_13mhz_fixups.h",
    )
    ubc_txt = replace_once(
        ubc_txt,
        "\t\tif (os_atomic_inc(&cs_text_fixup_applied, relaxed) <= 16) {\n"
        '\t\t\tprintf("text-fixup: %s+0x%llx (%u bytes) applied\\n", f->name, f->offset, f->length);\n'
        "\t\t}\n"
        "\t}\n"
        "\treturn written;\n"
        "}\n",
        "\t\tif (os_atomic_inc(&cs_text_fixup_applied, relaxed) <= 16) {\n"
        '\t\t\tprintf("text-fixup: %s+0x%llx (%u bytes) applied\\n", f->name, f->offset, f->length);\n'
        "\t\t}\n"
        "\t}\n"
        "\t/* TB375FC (MT6897 13 MHz CNTFRQ): patch hardcoded 24 MHz CAHostTimeBase constants\n"
        "\t * and inlined 125/3, 3/125 host-time conversions in dyld_shared_cache audio frameworks\n"
        "\t * after SHA-256 CS validation succeeds and before any process maps the page. */\n"
        "\tif (vp != NULLVP && vp->v_name != NULL &&\n"
        '\t    strncmp(vp->v_name, "dyld_shared_cache_arm64e.", 25) == 0) {\n'
        "\t\tconst char *suf = vp->v_name + 25;\n"
        "\t\tif (suf[0] >= '0' && suf[0] <= '9' && suf[1] >= '0' && suf[1] <= '9' && suf[2] == '\\0') {\n"
        "\t\t\tuint8_t sc = (uint8_t)((suf[0] - '0') * 10 + (suf[1] - '0'));\n"
        "\t\t\tuint32_t lo = 0, hi = TB375FC_DSC_13MHZ_FIXUP_COUNT;\n"
        "\t\t\twhile (lo < hi) {\n"
        "\t\t\t\tuint32_t mid = lo + ((hi - lo) >> 1);\n"
        "\t\t\t\tif (tb375fc_dsc_13mhz_fixups[mid].subcache < sc ||\n"
        "\t\t\t\t    (tb375fc_dsc_13mhz_fixups[mid].subcache == sc &&\n"
        "\t\t\t\t     (uint64_t)tb375fc_dsc_13mhz_fixups[mid].offset < (uint64_t)page_offset)) {\n"
        "\t\t\t\t\tlo = mid + 1;\n"
        "\t\t\t\t} else {\n"
        "\t\t\t\t\thi = mid;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\tuint32_t dsc_written = 0;\n"
        "\t\t\tfor (uint32_t k = lo; k < TB375FC_DSC_13MHZ_FIXUP_COUNT; k++) {\n"
        "\t\t\t\tconst struct tb375fc_dsc_fixup *df = &tb375fc_dsc_13mhz_fixups[k];\n"
        "\t\t\t\tif (df->subcache != sc ||\n"
        "\t\t\t\t    (uint64_t)df->offset >= (uint64_t)page_offset + PAGE_SIZE) {\n"
        "\t\t\t\t\tbreak;\n"
        "\t\t\t\t}\n"
        "\t\t\t\tif ((uint64_t)df->offset + df->len > (uint64_t)page_offset + PAGE_SIZE) {\n"
        "\t\t\t\t\tcontinue;\n"
        "\t\t\t\t}\n"
        "\t\t\t\tuint8_t *at = (uint8_t *)kva + ((uint64_t)df->offset - (uint64_t)page_offset);\n"
        "\t\t\t\tif (df->len == 4u) {\n"
        "\t\t\t\t\tuint32_t cur = 0;\n"
        "\t\t\t\t\tmemcpy(&cur, at, 4);\n"
        "\t\t\t\t\tif (cur == (uint32_t)df->orig) {\n"
        "\t\t\t\t\t\tuint32_t rep = (uint32_t)df->repl;\n"
        "\t\t\t\t\t\tmemcpy(at, &rep, 4);\n"
        "\t\t\t\t\t\tdsc_written++;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t} else if (df->len == 8u) {\n"
        "\t\t\t\t\tuint64_t cur = 0;\n"
        "\t\t\t\t\tmemcpy(&cur, at, 8);\n"
        "\t\t\t\t\tif (cur == df->orig) {\n"
        "\t\t\t\t\t\tuint64_t rep = df->repl;\n"
        "\t\t\t\t\t\tmemcpy(at, &rep, 8);\n"
        "\t\t\t\t\t\tdsc_written++;\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\tif (dsc_written > 0) {\n"
        "\t\t\t\tstatic uint32_t s_tb375fc_13mhz_applied = 0;\n"
        "\t\t\t\tuint32_t tot = os_atomic_add(&s_tb375fc_13mhz_applied, dsc_written, relaxed);\n"
        "\t\t\t\tif (tot <= 24u || (tot % 32u) < dsc_written) {\n"
        '\t\t\t\t\tprintf("[tb375fc-13mhz] patched %u site(s) in %s+0x%llx (total=%u)\\n",\n'
        "\t\t\t\t\t    dsc_written, vp->v_name, (unsigned long long)page_offset, tot);\n"
        "\t\t\t\t}\n"
        "\t\t\t\twritten += dsc_written;\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\treturn written;\n"
        "}\n",
        "ubc_subr.c tb375fc 13MHz dyld_shared_cache audio clock fixup",
    )
    ubc_src = XNU_SRC_DIR / "bsd/kern/ubc_subr.c"
    ubc_src.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(HERE / "tb375fc_dsc_13mhz_fixups.h", ubc_src.parent / "tb375fc_dsc_13mhz_fixups.h")
    ubc_src.write_text(ubc_txt)
    out["ubc_subr.o"] = m2c.compile_from_record(ubc_rec, ubc_src, XNU_OBJS_DIR / "ubc_subr.o")

    # 10b. kern_trustcache.c (AppSync dynamic engineering trust cache registration + writable trust_cache_rt_storage)
    ktc_rec = m2c.load_compile_record("bsd/DEVELOPMENT/kern_trustcache.o.json")
    ktc_txt = (IPADOS_XNU_SRC / "bsd/kern/kern_trustcache.c").read_text()
    ktc_txt = replace_once(
        ktc_txt,
        "SECURITY_READ_ONLY_LATE(TrustCacheRuntime_t) trust_cache_rt_storage;",
        "TrustCacheRuntime_t trust_cache_rt_storage;",
        "kern_trustcache.c writable trust_cache_rt_storage",
    )
    appsync_ktc_fn = """
/* AppSync 24A446 dynamic user application trust registration (mirrors upstream sheng-appsync-user-trust). */
int appsync_is_user_app_path(const char *path);
kern_return_t appsync_trust_user_code(const char *path, const uint8_t *cdhash, uint8_t hash_type);
int appsync_is_dynamic_cdhash(const uint8_t *cdhash);

int
appsync_is_user_app_path(const char *path)
{
\tif (path == NULL) {
\t\treturn 0;
\t}
\tconst char *p = NULL;
\tif (strncmp(path, "/private/var/", 13) == 0) {
\t\tp = path + 13;
\t} else if (strncmp(path, "/var/", 5) == 0) {
\t\tp = path + 5;
\t} else {
\t\treturn 0;
\t}
\tint has_app = 0;
\twhile (*p != '\\0') {
\t\twhile (*p == '/') {
\t\t\tp++;
\t\t}
\t\tif (*p == '\\0') {
\t\t\tbreak;
\t\t}
\t\tconst char *seg = p;
\t\twhile (*p != '\\0' && *p != '/') {
\t\t\tp++;
\t\t}
\t\tsize_t len = (size_t)(p - seg);
\t\tif (len == 2 && seg[0] == '.' && seg[1] == '.') {
\t\t\treturn 0;
\t\t}
\t\tif (len > 4 && memcmp(seg + len - 4, ".app", 4) == 0) {
\t\t\thas_app = 1;
\t\t}
\t}
\treturn has_app;
}

/* The loader and exec path share this table under trust_cache_rt_lock. */
static uint8_t appsync_dyn_hashes[4096][kTCEntryHashSize];
static uint32_t appsync_dynamic_tc_count = 0;

int
appsync_is_dynamic_cdhash(const uint8_t *cdhash)
{
\tint found = 0;
\tlck_rw_lock_shared(&trust_cache_rt_lock);
\tfor (uint32_t i = 0; i < appsync_dynamic_tc_count; i++) {
\t\tif (memcmp(appsync_dyn_hashes[i], cdhash, sizeof(appsync_dyn_hashes[i])) == 0) {
\t\t\tfound = 1;
\t\t\tbreak;
\t\t}
\t}
\tlck_rw_unlock_shared(&trust_cache_rt_lock);
\treturn found;
}

kern_return_t
appsync_trust_user_code(const char *path, const uint8_t *cdhash, uint8_t hash_type)
{
\tuint32_t enabled = 0;
\tif (!PE_parse_boot_argn("appsync", &enabled, sizeof(enabled)) || enabled != 1) {
\t\treturn KERN_SUCCESS;
\t}
\tif (!appsync_is_user_app_path(path)) {
\t\treturn KERN_SUCCESS;
\t}
\tif (cdhash == NULL || hash_type < 1 || hash_type > 4) {
\t\treturn KERN_INVALID_ARGUMENT;
\t}
\tif (trust_cache_rt == NULL || amfi == NULL || amfi->TrustCache.loadModule == NULL) {
\t\treturn KERN_NOT_SUPPORTED;
\t}

\tTrustCacheQueryToken_t token;
\tif (xnu_query_trust_cache(kTCQueryTypeAll, cdhash, &token) == KERN_SUCCESS) {
\t\treturn KERN_SUCCESS;
\t}

\tlck_rw_lock_exclusive(&trust_cache_rt_lock);
\tTCReturn_t qret = amfi->TrustCache.query(trust_cache_rt, kTCQueryTypeAll, cdhash, &token);
\tif (qret.error == kTCReturnSuccess) {
\t\tlck_rw_unlock_exclusive(&trust_cache_rt_lock);
\t\treturn KERN_SUCCESS;
\t}
\tif (qret.error != kTCReturnNotFound) {
\t\tlck_rw_unlock_exclusive(&trust_cache_rt_lock);
\t\treturn KERN_FAILURE;
\t}
\t/* Never admit a hash if exec would be unable to look up its provenance. */
\tif (appsync_dynamic_tc_count >= sizeof(appsync_dyn_hashes) / sizeof(appsync_dyn_hashes[0])) {
\t\tlck_rw_unlock_exclusive(&trust_cache_rt_lock);
\t\treturn KERN_RESOURCE_SHORTAGE;
\t}

\tsize_t mod_size = sizeof(TrustCacheModule2_t) + sizeof(TrustCacheEntry2_t);
\tTrustCache_t *tc = kalloc_type(TrustCache_t, Z_WAITOK_ZERO);
\tTrustCacheModule2_t *mod = kalloc_data(mod_size, Z_WAITOK_ZERO);
\tif (tc == NULL || mod == NULL) {
\t\tif (tc) kfree_type(TrustCache_t, tc);
\t\tif (mod) kfree_data(mod, mod_size);
\t\tlck_rw_unlock_exclusive(&trust_cache_rt_lock);
\t\treturn KERN_RESOURCE_SHORTAGE;
\t}

\tmod->version = 2;
\tmemcpy(mod->uuid, cdhash, sizeof(mod->uuid));
\tmod->uuid[6] = (uint8_t)((mod->uuid[6] & 0x0f) | 0x50);
\tmod->uuid[8] = (uint8_t)((mod->uuid[8] & 0x3f) | 0x80);
\tmod->numEntries = 1;
\tmemcpy(mod->entries[0].CDHash, cdhash, sizeof(mod->entries[0].CDHash));
\tmod->entries[0].hashType = hash_type;
\tmod->entries[0].flags = 0;
\tmod->entries[0].constraintCategory = 0;
\tmod->entries[0].reserved0 = 0;

\tTCReturn_t lret = amfi->TrustCache.loadModule(
\t    trust_cache_rt, kTCTypeEngineering, tc, (uintptr_t)mod, mod_size);
\tif (lret.error != kTCReturnSuccess) {
\t\tkfree_type(TrustCache_t, tc);
\t\tkfree_data(mod, mod_size);
\t\tlck_rw_unlock_exclusive(&trust_cache_rt_lock);
\t\tprintf("[appsync-tc] loadModule failed err=0x%x/%u for %s\\n",
\t\t    lret.component, lret.error, path);
\t\treturn KERN_FAILURE;
\t}
\tmemcpy(appsync_dyn_hashes[appsync_dynamic_tc_count], cdhash, sizeof(appsync_dyn_hashes[0]));
\tappsync_dynamic_tc_count++;
\tlck_rw_unlock_exclusive(&trust_cache_rt_lock);
\treturn KERN_SUCCESS;
}
"""
    ktc_txt = ktc_txt + "\n" + appsync_ktc_fn
    ktc_src = XNU_SRC_DIR / "bsd/kern/kern_trustcache.c"
    ktc_src.parent.mkdir(parents=True, exist_ok=True)
    ktc_src.write_text(ktc_txt)
    out["kern_trustcache.o"] = m2c.compile_from_record(ktc_rec, ktc_src, XNU_OBJS_DIR / "kern_trustcache.o")

    # 11. sleh.c (M2-C base + va47 T0SZ_USER PAC error bitmask + USER_ABORT register/instruction diagnostics)
    sleh_rec = m2c.load_compile_record("osfmk/DEVELOPMENT/sleh.o.json")
    sleh_txt = (M2C_DIR / "xnu-src/osfmk/arm64/sleh.c").read_text()
    sleh_txt = replace_once(
        sleh_txt,
        "fault_addr_bitmask(64 - T0SZ_BOOT, 54)",
        "fault_addr_bitmask(64 - T0SZ_USER, 54)",
        "sleh.c user_fault_matches_pac_error_code T0SZ_USER",
    )
    sleh_txt = replace_once(
        sleh_txt,
        "\tboot_progress_user_abort(state, esr, fault_addr);\n",
        "\tboot_progress_user_abort(state, esr, fault_addr);\n"
        "\t{\n"
        "\t\tstatic _Atomic uint32_t __uab_log_cnt;\n"
        "\t\tint __pid = proc_pid(current_proc());\n"
        "\t\tif (__pid <= 1 || os_atomic_inc_orig(&__uab_log_cnt, relaxed) < 24) {\n"
        "\t\t\tuint32_t __ins = 0;\n"
        "\t\t\tuint64_t __pc = get_saved_state_pc(state);\n"
        "\t\t\tCOPYIN(__pc, (char *)&__ins, sizeof(__ins));\n"
        "\t\t\tprintf(\"USER_ABORT[pid=%d]: exc=0x%x code0=0x%llx far=0x%llx esr=0x%llx fc=0x%x ft=0x%x pc=0x%llx lr=0x%llx sp=0x%llx fp=0x%llx ins=0x%08x x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx x8=0x%llx x16=0x%llx x17=0x%llx\\n\",\n"
        "\t\t\t    __pid, (unsigned)exc, (unsigned long long)codes[0], (unsigned long long)fault_addr,\n"
        "\t\t\t    (unsigned long long)esr, (unsigned)fault_code, (unsigned)fault_type,\n"
        "\t\t\t    (unsigned long long)__pc, (unsigned long long)get_saved_state_lr(state),\n"
        "\t\t\t    (unsigned long long)get_saved_state_sp(state), (unsigned long long)get_saved_state_fp(state), __ins,\n"
        "\t\t\t    (unsigned long long)saved_state64(state)->x[0], (unsigned long long)saved_state64(state)->x[1],\n"
        "\t\t\t    (unsigned long long)saved_state64(state)->x[2], (unsigned long long)saved_state64(state)->x[3],\n"
        "\t\t\t    (unsigned long long)saved_state64(state)->x[8], (unsigned long long)saved_state64(state)->x[16],\n"
        "\t\t\t    (unsigned long long)saved_state64(state)->x[17]);\n"
        "\t\t}\n"
        "\t}\n",
        "sleh.c USER_ABORT diagnostics",
    )
    sleh_src = XNU_SRC_DIR / "osfmk/arm64/sleh.c"
    sleh_src.parent.mkdir(parents=True, exist_ok=True)
    sleh_src.write_text(sleh_txt)

    # 12. va47 (47-bit user VA, T0SZ_USER=17, 4-level 4K user pmap) core + dependent units
    # start.s: keep TB375FC MPIDR Aff1:Aff0 + 448MiB clamp from M2-C, add TCR_EL1_KVA_ENTRY in arm_init_tramp
    start_txt = (M2C_DIR / "xnu-src/osfmk/arm64/start.s").read_text()
    start_txt = replace_once(
        start_txt,
        "\t *  +---Kernel Base---+\n\t */\n\n\n\tmov\t\tx19, lr\n",
        "\t *  +---Kernel Base---+\n\t */\n\n\n"
        "#if T0SZ_USER != T0SZ_BOOT\n"
        "\tMOV64\tx1, TCR_EL1_KVA_ENTRY\n"
        "\tMSR_TCR_EL1_X1\n"
        "\tisb\t\tsy\n"
        "\ttlbi\tvmalle1\n"
        "\tdsb\t\tish\n"
        "\tisb\t\tsy\n"
        "#endif /* T0SZ_USER != T0SZ_BOOT */\n\n"
        "\tmov\t\tx19, lr\n",
        "start.s arm_init_tramp TCR_EL1_KVA_ENTRY",
    )
    start_src = XNU_SRC_DIR / "osfmk/arm64/start.s"
    start_src.parent.mkdir(parents=True, exist_ok=True)
    start_src.write_text(start_txt)

    # arm_init.c: set TCR_EL1_KVA_ENTRY before arm_slide_rebase_and_sign_image
    arminit_txt = (IPADOS_XNU_SRC / "osfmk/arm/arm_init.c").read_text()
    arminit_txt = replace_once(
        arminit_txt,
        "\tarm_slide_rebase_and_sign_image();\n",
        "#if T0SZ_USER != T0SZ_BOOT\n"
        "\tset_tcr(TCR_EL1_KVA_ENTRY);\n"
        "\tflush_core_tlb();\n"
        "#endif /* T0SZ_USER != T0SZ_BOOT */\n\n"
        "\tarm_slide_rebase_and_sign_image();\n",
        "arm_init.c TCR_EL1_KVA_ENTRY",
    )
    arminit_txt = replace_once(
        arminit_txt,
        "\tfiq_context_init(FALSE);\n\n"
        "\tcpu_idle_exit(TRUE);\n",
        "\t{\n"
        "\t\textern void armcpu_resume_gic_and_timer(uint32_t cpu_num);\n"
        "\t\textern void ClearIdlePop(boolean_t wfi);\n"
        "\t\tarmcpu_resume_gic_and_timer((uint32_t)cpu_data_ptr->cpu_number);\n"
        "\t\tfiq_context_init(FALSE);\n"
        "\t\tClearIdlePop(TRUE);\n"
        "\t}\n\n"
        "\tcpu_idle_exit(TRUE);\n",
        "arm_init.c arm_init_idle_cpu GIC/timer warm-resume restore",
    )
    arminit_src = XNU_SRC_DIR / "osfmk/arm/arm_init.c"
    arminit_src.parent.mkdir(parents=True, exist_ok=True)
    arminit_src.write_text(arminit_txt)

    # arm_vm_init.c (from M2-C excluded-memory source): apply user TCR after invalid_ttep
    avmi_txt = (M2C_DIR / "xnu-src/osfmk/arm64/arm_vm_init.c").read_text()
    avmi_txt = replace_once(
        avmi_txt,
        "\tset_mmu_ttb(invalid_ttep & TTBR_BADDR_MASK);\n",
        "\tset_mmu_ttb(invalid_ttep & TTBR_BADDR_MASK);\n"
        "#if T0SZ_USER != T0SZ_BOOT\n"
        "\tpmap_apply_user_tcr();\n"
        "#endif\n",
        "arm_vm_init.c pmap_apply_user_tcr",
    )
    avmi_src = XNU_SRC_DIR / "osfmk/arm64/arm_vm_init.c"
    avmi_src.parent.mkdir(parents=True, exist_ok=True)
    avmi_src.write_text(avmi_txt)

    # pmap.c (from M2-C excluded-memory source): 4-level 4K user pmap + T0SZ_USER=17
    pmap_txt = (M2C_DIR / "xnu-src/osfmk/arm/pmap/pmap.c").read_text()
    pmap_txt = replace_once(
        pmap_txt,
        "const struct page_table_attr * const native_pt_attr = &pmap_pt_attr_4k;\n#endif /* !__ARM_16K_PG__ */\n",
        "const struct page_table_attr * const native_pt_attr = &pmap_pt_attr_4k;\n#endif /* !__ARM_16K_PG__ */\n\n"
        "#if T0SZ_USER != T0SZ_BOOT\n"
        "const struct page_table_attr pmap_pt_attr_4k_user = {\n"
        "\t.pta_level_info = pmap_table_level_info_4k,\n"
        "\t.pta_root_level = (T0SZ_USER - 16) / 9,\n"
        "\t.pta_commpage_level = PMAP_TT_L1_LEVEL,\n"
        "\t.pta_max_level  = PMAP_TT_L3_LEVEL,\n"
        "\t.pta_ops = &native_pt_ops,\n"
        "\t.ap_ro = ARM_PTE_AP(AP_RORO),\n"
        "\t.ap_rw = ARM_PTE_AP(AP_RWRW),\n"
        "\t.ap_rona = ARM_PTE_AP(AP_RONA),\n"
        "\t.ap_rwna = ARM_PTE_AP(AP_RWNA),\n"
        "\t.ap_xn = ARM_PTE_PNX | ARM_PTE_NX,\n"
        "\t.ap_x = ARM_PTE_PNX,\n"
        "\t.pta_page_size  = 4096,\n"
        "\t.pta_pagezero_size = 4096,\n"
        "\t.pta_page_shift = 12,\n"
        "\t.pta_va_valid_mask = ARM_PTE_REGION_MASK(T0SZ_USER),\n"
        "};\n"
        "const struct page_table_attr * const native_user_pt_attr = &pmap_pt_attr_4k_user;\n"
        "_Static_assert((ARM_PTE_REGION_MASK(T0SZ_USER) >> ARM_4K_TT_L0_SHIFT) + 1 == PMAP_ROOT_ALLOC_SIZE / sizeof(tt_entry_t),\n"
        "    \"the user L0 root must fit the root allocation size\");\n\n"
        "static inline uint64_t\n"
        "pmap_user_tcr(uint64_t tcr)\n"
        "{\n"
        "\treturn (tcr & ~((TCR_TSZ_MASK << TCR_T0SZ_SHIFT) | TCR_EPD0_DISABLE)) | (T0SZ_USER << TCR_T0SZ_SHIFT);\n"
        "}\n\n"
        "MARK_AS_PMAP_TEXT void\n"
        "pmap_apply_user_tcr(void)\n"
        "{\n"
        "\tconst uint64_t tcr = get_tcr();\n"
        "\tif (tcr != pmap_user_tcr(tcr)) {\n"
        "\t\tset_tcr(pmap_user_tcr(tcr));\n"
        "\t\tflush_core_tlb();\n"
        "\t}\n"
        "}\n"
        "#endif /* T0SZ_USER != T0SZ_BOOT */\n",
        "pmap.c pmap_pt_attr_4k_user",
    )
    pmap_txt = replace_once(
        pmap_txt,
        "\t/*\n\t *\tInitialize the kernel pmap.\n\t */\n#if ARM_PARAMETERIZED_PMAP\n",
        "\t/*\n\t *\tInitialize the kernel pmap.\n\t */\n"
        "\tkernel_pmap->type = PMAP_TYPE_KERNEL;\n"
        "#if ARM_PARAMETERIZED_PMAP\n",
        "pmap.c kernel_pmap->type",
    )
    pmap_txt = replace_once(
        pmap_txt,
        'panic("%s: attempt to map illegal VA 0x%llx in pmap %p", __func__, (unsigned long long)v, pmap);',
        'panic("%s: attempt to map illegal VA 0x%llx in pmap %p (min=0x%llx max=0x%llx pz=0x%llx type=%u)", '
        "__func__, (unsigned long long)v, pmap, (uint64_t)pmap->min, (uint64_t)pmap->max, "
        "(uint64_t)pt_attr_pagezero_size(pt_attr), (unsigned)pmap->type);",
        "pmap.c illegal VA panic message",
    )
    pmap_txt = replace_once(
        pmap_txt,
        "\tif (pmap != kernel_pmap) {\n\t\tset_mmu_ttb((pmap->ttep & TTBR_BADDR_MASK) | (((uint64_t)pmap->hw_asid) << TTBR_ASID_SHIFT));",
        "\tif (pmap != kernel_pmap) {\n"
        "#if T0SZ_USER != T0SZ_BOOT\n"
        "\t\tif (__improbable(get_tcr() != pmap_user_tcr(get_tcr()))) {\n"
        "\t\t\tset_mmu_ttb(invalid_ttep & TTBR_BADDR_MASK);\n"
        "\t\t\tpmap_apply_user_tcr();\n"
        "\t\t}\n"
        "#endif /* T0SZ_USER != T0SZ_BOOT */\n"
        "\t\tset_mmu_ttb((pmap->ttep & TTBR_BADDR_MASK) | (((uint64_t)pmap->hw_asid) << TTBR_ASID_SHIFT));",
        "pmap.c pmap_switch_user_ttb",
    )
    pmap_txt = replace_once(
        pmap_txt,
        "pmap_clear_user_ttb_internal(void)\n{\n\tset_mmu_ttb(invalid_ttep & TTBR_BADDR_MASK);\n}",
        "pmap_clear_user_ttb_internal(void)\n{\n"
        "\tset_mmu_ttb(invalid_ttep & TTBR_BADDR_MASK);\n"
        "#if T0SZ_USER != T0SZ_BOOT\n"
        "\tpmap_apply_user_tcr();\n"
        "#endif /* T0SZ_USER != T0SZ_BOOT */\n"
        "}",
        "pmap.c pmap_clear_user_ttb_internal",
    )
    pmap_txt = replace_once(
        pmap_txt,
        "pmap_user_va_bits(pmap_t pmap __unused)\n{\n#if __ARM_MIXED_PAGE_SIZE__\n"
        "\tuint64_t tcr_value = pmap_get_pt_attr(pmap)->pta_tcr_value;\n"
        "\treturn 64 - ((tcr_value >> TCR_T0SZ_SHIFT) & TCR_TSZ_MASK);\n"
        "#else\n"
        "\treturn 64 - T0SZ_BOOT;\n"
        "#endif\n}",
        "pmap_user_va_bits(pmap_t pmap __unused)\n{\n#if __ARM_MIXED_PAGE_SIZE__\n"
        "\tuint64_t tcr_value = pmap_get_pt_attr(pmap)->pta_tcr_value;\n"
        "\treturn 64 - ((tcr_value >> TCR_T0SZ_SHIFT) & TCR_TSZ_MASK);\n"
        "#else\n"
        "\treturn 64 - T0SZ_USER;\n"
        "#endif\n}",
        "pmap.c pmap_user_va_bits",
    )
    pmap_src = XNU_SRC_DIR / "osfmk/arm/pmap/pmap.c"
    pmap_src.parent.mkdir(parents=True, exist_ok=True)
    pmap_src.write_text(pmap_txt)

    # sysctl.c: hw.virtual_address_size reports 64 - T0SZ_USER (47)
    sysctl_txt = (IPADOS_XNU_SRC / "bsd/dev/arm64/sysctl.c").read_text()
    sysctl_txt = replace_once(sysctl_txt, "64 - T0SZ_BOOT", "64 - T0SZ_USER", "sysctl.c virtual_address_size")
    sysctl_src = XNU_SRC_DIR / "bsd/dev/arm64/sysctl.c"
    sysctl_src.parent.mkdir(parents=True, exist_ok=True)
    sysctl_src.write_text(sysctl_txt)

    # kern_exit.c: trace first 64 exits + PID 1 full user registers, dyld load base/slide, backtrace & abort_with_payload reason
    kexit_txt = (IPADOS_XNU_SRC / "bsd/kern/kern_exit.c").read_text()
    kexit_txt = replace_once(
        kexit_txt,
        "static int\nabort_with_payload_internal(proc_t p,\n",
        "#include <mach/arm/thread_status.h>\n"
        "extern struct arm_saved_state *get_user_regs(thread_t);\n\n"
        "static int\nabort_with_payload_internal(proc_t p,\n",
        "kern_exit.c arm_saved_state include",
    )
    kexit_txt = replace_once(
        kexit_txt,
        "abort_with_payload_internal(proc_t p,\n"
        "    uint32_t reason_namespace, uint64_t reason_code,\n"
        "    user_addr_t payload, uint32_t payload_size,\n"
        "    user_addr_t reason_string, uint64_t reason_flags,\n"
        "    uint32_t internal_flags)\n{\n",
        "abort_with_payload_internal(proc_t p,\n"
        "    uint32_t reason_namespace, uint64_t reason_code,\n"
        "    user_addr_t payload, uint32_t payload_size,\n"
        "    user_addr_t reason_string, uint64_t reason_flags,\n"
        "    uint32_t internal_flags)\n{\n"
        "\tif (proc_getpid(p) == 1) {\n"
        "\t\tchar rbuf[256];\n"
        "\t\tsize_t rgot = 0;\n"
        "\t\trbuf[0] = '\\0';\n"
        "\t\tif (reason_string) {\n"
        "\t\t\t(void)copyinstr(reason_string, rbuf, sizeof(rbuf), &rgot);\n"
        "\t\t\trbuf[sizeof(rbuf) - 1] = '\\0';\n"
        "\t\t}\n"
        "\t\tprintf(\"PID1-ABORT: ns=%u code=%#llx flags=%#llx iflags=%#x msg=%s\\n\",\n"
        "\t\t    reason_namespace, (unsigned long long)reason_code,\n"
        "\t\t    (unsigned long long)reason_flags, internal_flags, rbuf[0] ? rbuf : \"(none)\");\n"
        "\t}\n",
        "kern_exit.c PID1 abort_with_payload log",
    )
    kexit_txt = replace_once(
        kexit_txt,
        "int\nexit_with_reason(proc_t p, int rv, int *retval, boolean_t thread_can_terminate, boolean_t perf_notify,\n"
        "    int jetsam_flags, struct os_reason *exit_reason)\n{\n"
        "\tthread_t self = current_thread();\n",
        "int\nexit_with_reason(proc_t p, int rv, int *retval, boolean_t thread_can_terminate, boolean_t perf_notify,\n"
        "    int jetsam_flags, struct os_reason *exit_reason)\n{\n"
        "\tthread_t self = current_thread();\n"
        "\t{\n"
        "\t\tstatic unsigned va47_exit_seen;\n"
        "\t\tunsigned va47_idx = __atomic_fetch_add(&va47_exit_seen, 1, __ATOMIC_RELAXED);\n"
        "\t\tif (va47_idx < 128 || proc_getpid(p) == 1) {\n"
        "\t\t\tprintf(\"va47-exit[%u]: pid %d %s rv=%#x reason=%u/%llu\\n\",\n"
        "\t\t\t    va47_idx, proc_getpid(p), p->p_comm, rv,\n"
        "\t\t\t    exit_reason ? exit_reason->osr_namespace : 0u,\n"
        "\t\t\t    exit_reason ? (unsigned long long)exit_reason->osr_code : 0ull);\n"
        "\t\t}\n"
        "\t\tstatic unsigned ui_bt_dumped;\n"
        "\t\tbool want_bt = (proc_getpid(p) == 1) ||\n"
        "\t\t    ((rv & 0x7f) != 0 && (strcmp(p->p_comm, \"SpringBoard\") == 0 || strcmp(p->p_comm, \"backboardd\") == 0) &&\n"
        "\t\t     __atomic_fetch_add(&ui_bt_dumped, 1, __ATOMIC_RELAXED) < 2);\n"
        "\t\tif (want_bt) {\n"
        "\t\t\tstruct arm_saved_state *ss = get_user_regs(self);\n"
        "\t\t\tif (ss) {\n"
        "\t\t\t\tprintf(\"CRASH-REGS[%d:%s]: pc=%#llx lr=%#llx sp=%#llx fp=%#llx x0=%#llx x1=%#llx x2=%#llx x3=%#llx x4=%#llx x5=%#llx\\n\",\n"
        "\t\t\t\t    proc_getpid(p), p->p_comm,\n"
        "\t\t\t\t    (unsigned long long)ss->ss_64.pc, (unsigned long long)ss->ss_64.lr,\n"
        "\t\t\t\t    (unsigned long long)ss->ss_64.sp, (unsigned long long)ss->ss_64.fp,\n"
        "\t\t\t\t    (unsigned long long)ss->ss_64.x[0], (unsigned long long)ss->ss_64.x[1],\n"
        "\t\t\t\t    (unsigned long long)ss->ss_64.x[2], (unsigned long long)ss->ss_64.x[3],\n"
        "\t\t\t\t    (unsigned long long)ss->ss_64.x[4], (unsigned long long)ss->ss_64.x[5]);\n"
        "\t\t\t\tstruct user64_dyld_all_image_infos infos;\n"
        "\t\t\t\tbzero(&infos, sizeof(infos));\n"
        "\t\t\t\tuint64_t main_base = 0;\n"
        "\t\t\t\tuint64_t aii = task_get_all_image_info_addr(proc_task(p));\n"
        "\t\t\t\tif (aii && copyin((user_addr_t)aii, &infos, sizeof(infos)) == 0 && infos.infoArray) {\n"
        "\t\t\t\t\t(void)copyin((user_addr_t)infos.infoArray, &main_base, sizeof(main_base));\n"
        "\t\t\t\t}\n"
        "\t\t\t\tprintf(\"CRASH-DYLD[%d:%s]: aii=%#llx main=%#llx sc_base=%#llx sc_slide=%#llx\\n\",\n"
        "\t\t\t\t    proc_getpid(p), p->p_comm,\n"
        "\t\t\t\t    (unsigned long long)aii, (unsigned long long)main_base,\n"
        "\t\t\t\t    (unsigned long long)infos.sharedCacheBaseAddress,\n"
        "\t\t\t\t    (unsigned long long)infos.sharedCacheSlide);\n"
        "\t\t\t\tuint64_t fp = ss->ss_64.fp & 0x00007fffffffffffULL;\n"
        "\t\t\t\tfor (unsigned fi = 0; fi < 16 && fp >= 0x10000ULL && (fp & 7ULL) == 0; fi++) {\n"
        "\t\t\t\t\tuint64_t pair[2] = {0, 0};\n"
        "\t\t\t\t\tif (copyin((user_addr_t)fp, pair, sizeof(pair)) != 0) break;\n"
        "\t\t\t\t\tuint64_t next_fp = pair[0] & 0x00007fffffffffffULL;\n"
        "\t\t\t\t\tuint64_t saved_lr = pair[1] & 0x00007fffffffffffULL;\n"
        "\t\t\t\t\tprintf(\"CRASH-BT[%d:%u]: fp=%#llx lr=%#llx\\n\",\n"
        "\t\t\t\t\t    proc_getpid(p), fi, (unsigned long long)fp, (unsigned long long)saved_lr);\n"
        "\t\t\t\t\tif (next_fp <= fp) break;\n"
        "\t\t\t\t\tfp = next_fp;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n",
        "kern_exit.c va47-exit log",
    )
    kexit_src = XNU_SRC_DIR / "bsd/kern/kern_exit.c"
    kexit_src.parent.mkdir(parents=True, exist_ok=True)
    kexit_src.write_text(kexit_txt)

    # kern_sig.c: trace any SIGABRT/SIGKILL/SIGTRAP/SIGSEGV/SIGBUS posted to PID 1
    ksig_txt = (IPADOS_XNU_SRC / "bsd/kern/kern_sig.c").read_text()
    ksig_txt = replace_once(
        ksig_txt,
        "#include <sys/reason.h>\n",
        "#include <sys/reason.h>\n"
        "#include <mach/arm/thread_status.h>\n"
        "extern struct arm_saved_state *get_user_regs(thread_t);\n",
        "kern_sig.c arm_saved_state include",
    )
    ksig_txt = replace_once(
        ksig_txt,
        "\tif ((sig_task == TASK_NULL) || is_kerneltask(sig_task)) {\n"
        "\t\tos_reason_free(signal_reason);\n"
        "\t\treturn;\n"
        "\t}\n",
        "\tif ((sig_task == TASK_NULL) || is_kerneltask(sig_task)) {\n"
        "\t\tos_reason_free(signal_reason);\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tif (sig_proc == initproc && (signum == SIGABRT || signum == SIGTRAP || signum == SIGSEGV || signum == SIGBUS || signum == SIGSYS)) {\n"
        "\t\tproc_t cp = current_proc();\n"
        "\t\tprintf(\"PID1-PSIG: sig=%d flavor=%#x curpid=%d(%s) caller=%p reason=%u/%llu\\n\",\n"
        "\t\t    signum, flavor, cp ? proc_getpid(cp) : -1, cp ? cp->p_comm : \"?\",\n"
        "\t\t    __builtin_return_address(0),\n"
        "\t\t    signal_reason ? signal_reason->osr_namespace : 0u,\n"
        "\t\t    signal_reason ? (unsigned long long)signal_reason->osr_code : 0ull);\n"
        "\t\tif (cp == initproc && (flavor & PSIG_LOCKED) == 0) {\n"
        "\t\t\tstruct arm_saved_state *ss = get_user_regs(current_thread());\n"
        "\t\t\tif (ss) {\n"
        "\t\t\t\tprintf(\"PID1-PSIG-REGS: pc=%#llx lr=%#llx sp=%#llx fp=%#llx x0=%#llx x1=%#llx x2=%#llx\\n\",\n"
        "\t\t\t\t    (unsigned long long)ss->ss_64.pc, (unsigned long long)ss->ss_64.lr,\n"
        "\t\t\t\t    (unsigned long long)ss->ss_64.sp, (unsigned long long)ss->ss_64.fp,\n"
        "\t\t\t\t    (unsigned long long)ss->ss_64.x[0], (unsigned long long)ss->ss_64.x[1],\n"
        "\t\t\t\t    (unsigned long long)ss->ss_64.x[2]);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n",
        "kern_sig.c PID1 signal trace",
    )
    ksig_src = XNU_SRC_DIR / "bsd/kern/kern_sig.c"
    ksig_src.parent.mkdir(parents=True, exist_ok=True)
    ksig_src.write_text(ksig_txt)

    # lockdown_mode.c: Darwin 26 (24A446) libsystem_darwin os_lockdown_mode_enabled() queries
    # security.mac.lockdown_mode_state_public (oid_kind=0x80e00002, fmt="I") and aborts if absent.
    ldm_txt = (IPADOS_XNU_SRC / "bsd/kern/lockdown_mode.c").read_text()
    ldm_txt = replace_once(
        ldm_txt,
        'SYSCTL_INT(_security_mac, OID_AUTO, lockdown_mode_state, CTLFLAG_RD | CTLFLAG_LOCKED, &lockdown_mode_state, 0, "Lockdown Mode state");\n',
        'SYSCTL_INT(_security_mac, OID_AUTO, lockdown_mode_state, CTLFLAG_RD | CTLFLAG_LOCKED, &lockdown_mode_state, 0, "Lockdown Mode state");\n'
        'SYSCTL_INT(_security_mac, OID_AUTO, lockdown_mode_state_public, CTLFLAG_RD | CTLFLAG_LOCKED, &lockdown_mode_state, 0, "Lockdown Mode state (public)");\n',
        "lockdown_mode.c Darwin 26 security.mac.lockdown_mode_state_public",
    )
    ldm_src = XNU_SRC_DIR / "bsd/kern/lockdown_mode.c"
    ldm_src.parent.mkdir(parents=True, exist_ok=True)
    ldm_src.write_text(ldm_txt)

    # Recompile all va47-patched and va47-header-dependent units in parallel against VA47_INC_DIR
    # Instrument cpu_sleep() so any unexpected cluster/CPU powerdown flushes to CDC immediately
    cpu_txt = (IPADOS_XNU_SRC / "osfmk/arm64/cpu.c").read_text()
    cpu_txt = replace_once(
        cpu_txt,
        "void\ncpu_sleep(void)\n{\n"
        "\tcpu_data_t     *cpu_data_ptr = getCpuDatap();\n",
        "extern void tb375fc_cdc_flush_now(const char *msg);\n"
        "extern int  armcpu_psci_try_idle(uint32_t cpu_num, uint64_t delta_us, void *active_thread_ptr);\n"
        "extern char const_boot_args[];\n"
        "extern uint32_t tb375fc_psci_audit_and_clean(uint64_t *low_reset_pa_out, uint64_t *resume_pa_out, uint32_t *sigp_mask_out);\n"
        "uint32_t\ntb375fc_psci_audit_and_clean(uint64_t *low_reset_pa_out, uint64_t *resume_pa_out, uint32_t *sigp_mask_out)\n{\n"
        "\tuint64_t low_pa = (uint64_t)ml_static_vtop((vm_offset_t)&LowResetVectorBase);\n"
        "\tuint64_t res_pa = (uint64_t)ml_static_vtop((vm_offset_t)&resume_idle_cpu);\n"
        "\tif (low_reset_pa_out) *low_reset_pa_out = low_pa;\n"
        "\tif (resume_pa_out) *resume_pa_out = res_pa;\n"
        "\tclean_dcache((vm_offset_t)&LowResetVectorBase, 0x10000, FALSE);\n"
        "\tclean_dcache((vm_offset_t)&ResetHandlerData, sizeof(ResetHandlerData), FALSE);\n"
        "\tclean_dcache((vm_offset_t)const_boot_args, 0x1000, FALSE);\n"
        "\tclean_dcache((vm_offset_t)CpuDataEntries, sizeof(CpuDataEntries), FALSE);\n"
        "\tuint32_t valid_mask = 0u, sigp_mask = 0u;\n"
        "\tfor (uint32_t i = 0; i < MAX_CPUS && i < 8u; ++i) {\n"
        "\t\tcpu_data_t *cdp = CpuDataEntries[i].cpu_data_vaddr;\n"
        "\t\tif (cdp != NULL && CpuDataEntries[i].cpu_data_paddr != NULL &&\n"
        "\t\t    cdp->cpu_reset_handler == res_pa &&\n"
        "\t\t    cdp->intstack_top != 0 && cdp->excepstack_top != 0) {\n"
        "\t\t\tclean_dcache((vm_offset_t)cdp, sizeof(cpu_data_t), FALSE);\n"
        "\t\t\tvalid_mask |= (1u << i);\n"
        "\t\t\tif (((os_atomic_load(&cdp->cpu_flags, relaxed) & (InitState | StartedState)) == (InitState | StartedState)) &&\n"
        "\t\t\t    ((os_atomic_load(&cdp->cpu_signal, relaxed) & SIGPdisabled) != 0u)) {\n"
        "\t\t\t\tsigp_mask |= (1u << i);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\tif (sigp_mask_out) *sigp_mask_out = sigp_mask;\n"
        "\t__builtin_arm_dsb(DSB_SY);\n"
        "\treturn valid_mask;\n"
        "}\n"
        "void\ncpu_sleep(void)\n{\n"
        "\tcpu_data_t     *cpu_data_ptr = getCpuDatap();\n"
        "\t{\n"
        "\t\tchar cbuf[128];\n"
        '\t\tsnprintf(cbuf, sizeof(cbuf), "[CPU-SLEEP-AUDIT] cpu_sleep cpu=%u flags=0x%x\\n",\n'
        "\t\t    (unsigned)cpu_data_ptr->cpu_number, (unsigned)cpu_data_ptr->cpu_flags);\n"
        "\t\ttb375fc_cdc_flush_now(cbuf);\n"
        "\t}\n",
        "cpu.c cpu_sleep audit flush + tb375fc_psci_audit_and_clean",
    )
    cpu_txt = replace_once(
        cpu_txt,
        "\t\t__builtin_arm_dsb(DSB_SY);\n"
        "#if HAS_RETENTION_STATE\n"
        "\t\tarm64_retention_wfi();\n"
        "#else\n"
        "\t\t__builtin_arm_wfi();\n"
        "#endif\n",
        "\t\t__builtin_arm_dsb(DSB_SY);\n"
        "\t\t{\n"
        "\t\t\tuint64_t psci_delta_us = ~0ULL;\n"
        "\t\t\tif (cpu_data_ptr->rtcPop != EndOfAllTime) {\n"
        "\t\t\t\tuint64_t now_abs = mach_absolute_time();\n"
        "\t\t\t\tif (cpu_data_ptr->rtcPop <= now_abs) {\n"
        "\t\t\t\t\tpsci_delta_us = 0ULL;\n"
        "\t\t\t\t} else {\n"
        "\t\t\t\t\tuint64_t delta_ns = 0ULL;\n"
        "\t\t\t\t\tabsolutetime_to_nanoseconds(cpu_data_ptr->rtcPop - now_abs, &delta_ns);\n"
        "\t\t\t\t\tpsci_delta_us = delta_ns / 1000ULL;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\tif (armcpu_psci_try_idle((uint32_t)cpu_data_ptr->cpu_number, psci_delta_us,\n"
        "\t\t\t    (void *)&cpu_data_ptr->cpu_active_thread) == 0) {\n"
        "#if HAS_RETENTION_STATE\n"
        "\t\t\t\tarm64_retention_wfi();\n"
        "#else\n"
        "\t\t\t\t__builtin_arm_wfi();\n"
        "#endif\n"
        "\t\t\t}\n"
        "\t\t}\n",
        "cpu.c cpu_idle PSCI CPU_SUSPEND hook",
    )
    cpu_src = XNU_SRC_DIR / "osfmk/arm64/cpu.c"
    cpu_src.parent.mkdir(parents=True, exist_ok=True)
    cpu_src.write_text(cpu_txt)

    # 12b. IOBufferMemoryDescriptor.cpp + IOMemoryDescriptor.cpp: MT6897 Hardware Zero-Copy Display (mtk-zerocopy=1)
    #      Back backboardd/kernel_task 2944x1840 BGRA display IOSurfaces (20.66..21.00 MiB) with physically
    #      contiguous < 4 GiB DRAM (KMA_DATA_SHARED + flush_dcache64 + kIOMemoryPersistent _memRef) so Mali-G615
    #      renders directly into DRAM that MT6897 disp0-ovl0/disp1-ovl0 scans out with ZERO CPU/GPU copy.
    #      Falls back cleanly to standard pageable allocation if contiguous allocation ever fails.
    iobmd_txt = (IPADOS_XNU_SRC / "iokit/Kernel/IOBufferMemoryDescriptor.cpp").read_text()
    iobmd_txt = replace_once(
        iobmd_txt,
        "void ipc_port_release_send(ipc_port_t port);\n#include <vm/pmap.h>\n",
        "void ipc_port_release_send(ipc_port_t port);\n"
        "extern int proc_selfpid(void);\n"
        "extern void proc_name(int pid, char *buf, int size);\n"
        "extern void flush_dcache64(addr64_t addr, unsigned count, int phys);\n"
        "extern uint64_t kvtophys(vm_offset_t va);\n"
        "#include <vm/pmap.h>\n",
        "IOBufferMemoryDescriptor.cpp zc extern decls",
    )
    iobmd_txt = replace_once(
        iobmd_txt,
        "\tkInternalFlagAsIfUnmapped  = 0x00000040,\n};",
        "\tkInternalFlagAsIfUnmapped  = 0x00000040,\n"
        "\tkInternalFlagZcContig      = 0x00000080,\n"
        "\tkInternalFlagZcPool        = 0x00000100,\n};\n"
        "struct TbZcPoolSlot {\n"
        "\tvoid *va;\n"
        "\tuint64_t pa;\n"
        "\tmach_vm_size_t size;\n"
        "\tvolatile uint32_t inUse;\n"
        "};\n"
        "static constexpr uint32_t kTbZcPoolCount = 5u;\n"
        "static constexpr mach_vm_size_t kTbZcPoolCap = 21667840ULL; /* exact 2944x1840x4 BGRA */\n"
        "static TbZcPoolSlot gTbZcPool[kTbZcPoolCount] = {};\n"
        "static volatile uint32_t gTbZcPoolInitDone = 0;\n"
        "static volatile uint32_t gTbZcContigActive = 0;\n"
        "static volatile uint32_t gTbZcContigTotal  = 0;\n"
        "static volatile uint32_t gTbZcContigFails  = 0;\n"
        "static void tb375fc_zc_pool_prealloc_once(kalloc_heap_t kheap) {\n"
        "\tif (__atomic_exchange_n(&gTbZcPoolInitDone, 1u, __ATOMIC_ACQ_REL) != 0u) return;\n"
        "\tuint32_t ok = 0;\n"
        "\tfor (uint32_t i = 0; i < kTbZcPoolCount; ++i) {\n"
        "\t\tvoid *va = (void *) IOKernelAllocateWithPhysicalRestrict(\n"
        "\t\t    kheap, kTbZcPoolCap, 0xFFFFFFFFULL, page_size, true, true);\n"
        "\t\tif (!va) break;\n"
        "\t\tuint64_t pa = kvtophys((vm_offset_t) va);\n"
        "\t\tif (pa < 0x40000000ULL || (pa + kTbZcPoolCap) > 0x100000000ULL) {\n"
        "\t\t\tIOKernelFreePhysical(kheap, (mach_vm_address_t) va, kTbZcPoolCap);\n"
        "\t\t\tcontinue;\n"
        "\t\t}\n"
        "\t\tflush_dcache64((addr64_t) va, (unsigned) kTbZcPoolCap, false);\n"
        "\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "\t\tgTbZcPool[i].va = va;\n"
        "\t\tgTbZcPool[i].pa = pa;\n"
        "\t\tgTbZcPool[i].size = kTbZcPoolCap;\n"
        "\t\t__atomic_store_n(&gTbZcPool[i].inUse, 0u, __ATOMIC_RELEASE);\n"
        "\t\tok++;\n"
        "\t}\n"
        "\tprintf(\"[tb375fc-zc] prealloc pool: %u/%u slots (%llu B < 4GiB) pa=[0x%llx,0x%llx,0x%llx,0x%llx,0x%llx]\\n\",\n"
        "\t    ok, kTbZcPoolCount, (unsigned long long) kTbZcPoolCap,\n"
        "\t    (unsigned long long) gTbZcPool[0].pa, (unsigned long long) gTbZcPool[1].pa,\n"
        "\t    (unsigned long long) gTbZcPool[2].pa, (unsigned long long) gTbZcPool[3].pa,\n"
        "\t    (unsigned long long) gTbZcPool[4].pa);\n"
        "}",
        "IOBufferMemoryDescriptor.cpp kInternalFlagZcContig + 5-slot early-boot pool",
    )
    iobmd_txt = replace_once(
        iobmd_txt,
        "\t// set memory entry cache mode, pageable, purgeable\n"
        "\tiomdOptions |= ((options & kIOMapCacheMask) >> kIOMapCacheShift) << kIOMemoryBufferCacheShift;\n"
        "\tif (options & kIOMemoryPageable) {",
        "\tbool zcAllocated = false;\n"
        "\tmach_vm_size_t zcAlignedCap = 0;\n"
        "\t{\n"
        "\t\tstatic int zcEn = -1;\n"
        "\t\tif (zcEn < 0) {\n"
        "\t\t\tunsigned v = 0;\n"
        "\t\t\tPE_parse_boot_argn(\"mtk-zerocopy\", &v, sizeof(v));\n"
        "\t\t\tzcEn = (v == 1) ? 1 : 0;\n"
        "\t\t}\n"
        "\t\tif (zcEn == 1 && !withCopy && !inTask &&\n"
        "\t\t    capacity >= 21667840ULL && capacity <= 22020096ULL &&\n"
        "\t\t    !(_internalFlags & kInternalFlagGuardPages) &&\n"
        "\t\t    __atomic_load_n(&gTbZcContigActive, __ATOMIC_RELAXED) < 8u) {\n"
        "\t\t\tchar pname[32] = {0};\n"
        "\t\t\tint pid = proc_selfpid();\n"
        "\t\t\tproc_name(pid, pname, sizeof(pname));\n"
        "\t\t\tif (strcmp(pname, \"backboardd\") == 0 || strcmp(pname, \"kernel_task\") == 0) {\n"
        "\t\t\t\t/* Pre-reserve all 5 contiguous < 4 GiB slots at t=65s before RAM fragments! */\n"
        "\t\t\t\ttb375fc_zc_pool_prealloc_once(kheap);\n"
        "\t\t\t\tmach_vm_size_t rc = 0;\n"
        "\t\t\t\tif (!round_page_overflow(capacity, &rc)) {\n"
        "\t\t\t\t\tvoid *zbuf = NULL;\n"
        "\t\t\t\t\tuint64_t pa = 0;\n"
        "\t\t\t\t\tint poolIdx = -1;\n"
        "\t\t\t\t\tif (rc <= kTbZcPoolCap) {\n"
        "\t\t\t\t\t\tfor (uint32_t pi = 0; pi < kTbZcPoolCount; ++pi) {\n"
        "\t\t\t\t\t\t\tif (gTbZcPool[pi].va && gTbZcPool[pi].size >= rc &&\n"
        "\t\t\t\t\t\t\t    __atomic_exchange_n(&gTbZcPool[pi].inUse, 1u, __ATOMIC_ACQ_REL) == 0u) {\n"
        "\t\t\t\t\t\t\t\tzbuf = gTbZcPool[pi].va;\n"
        "\t\t\t\t\t\t\t\tpa = gTbZcPool[pi].pa;\n"
        "\t\t\t\t\t\t\t\tpoolIdx = (int) pi;\n"
        "\t\t\t\t\t\t\t\tbreak;\n"
        "\t\t\t\t\t\t\t}\n"
        "\t\t\t\t\t\t}\n"
        "\t\t\t\t\t}\n"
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
        "\t\t\t\t\t}\n"
        "\t\t\t\t\tif (zbuf) {\n"
        "\t\t\t\t\t\tflush_dcache64((addr64_t) zbuf, (unsigned) rc, false);\n"
        "\t\t\t\t\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "\t\t\t\t\t\tIOOptionBits origOpts = options;\n"
        "\t\t\t\t\t\toptions = (options & ~(kIOMemoryPageable | kIOMemoryPurgeable))\n"
        "\t\t\t\t\t\t    | kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone;\n"
        "\t\t\t\t\t\t_options = options;\n"
        "\t\t\t\t\t\t_alignment = page_size;\n"
        "\t\t\t\t\t\talignment = page_size;\n"
        "\t\t\t\t\t\tcapacity = rc;\n"
        "\t\t\t\t\t\t_buffer = zbuf;\n"
        "\t\t\t\t\t\t_internalFlags |= (kInternalFlagPhysical | kInternalFlagPageSized | kInternalFlagZcContig |\n"
        "\t\t\t\t\t\t    (poolIdx >= 0 ? kInternalFlagZcPool : 0));\n"
        "\t\t\t\t\t\tiomdOptions = (iomdOptions & ~kIOBufferDescriptorMemoryFlags) |\n"
        "\t\t\t\t\t\t    (options & kIOBufferDescriptorMemoryFlags) |\n"
        "\t\t\t\t\t\t    kIOMemoryAutoPrepare | kIOMemoryPersistent;\n"
        "\t\t\t\t\t\tzcAllocated = true;\n"
        "\t\t\t\t\t\tzcAlignedCap = rc;\n"
        "\t\t\t\t\t\tuint32_t act = __atomic_add_fetch(&gTbZcContigActive, 1u, __ATOMIC_RELAXED);\n"
        "\t\t\t\t\t\tuint32_t tot = __atomic_add_fetch(&gTbZcContigTotal, 1u, __ATOMIC_RELAXED);\n"
        "\t\t\t\t\t\tif (tot <= 24u) {\n"
        "\t\t\t\t\t\t\tprintf(\"[tb375fc-zc] contig IOBMD #%u pool=%d active=%u proc=%s[%d] cap=%llu origOpts=0x%x pa=0x%llx\\n\",\n"
        "\t\t\t\t\t\t\t    tot, poolIdx, act, pname, pid, (unsigned long long) rc, origOpts, (unsigned long long) pa);\n"
        "\t\t\t\t\t\t}\n"
        "\t\t\t\t\t} else {\n"
        "\t\t\t\t\t\tuint32_t nf = __atomic_add_fetch(&gTbZcContigFails, 1u, __ATOMIC_RELAXED);\n"
        "\t\t\t\t\t\tif (nf <= 8u) printf(\"[tb375fc-zc] contig IOBMD alloc NULL proc=%s[%d] cap=%llu (fallback pageable)\\n\", pname, pid, (unsigned long long) rc);\n"
        "\t\t\t\t\t}\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n\n"
        "\t// set memory entry cache mode, pageable, purgeable\n"
        "\tiomdOptions |= ((options & kIOMapCacheMask) >> kIOMapCacheShift) << kIOMemoryBufferCacheShift;\n"
        "\tif (zcAllocated) {\n"
        "\t\t/* Already allocated physically contiguous < 4 GiB above */\n"
        "\t} else if (options & kIOMemoryPageable) {",
        "IOBufferMemoryDescriptor.cpp contiguous display IOSurface allocator (5-slot pool)",
    )
    iobmd_txt = replace_once(
        iobmd_txt,
        "\t\t\twhile (startAddr < endAddr) {\n"
        "\t\t\t\tUInt8 dummyVar = *startAddr;\n"
        "\t\t\t\t(void) dummyVar;\n"
        "\t\t\t\tstartAddr += page_size;\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n",
        "\t\t\twhile (startAddr < endAddr) {\n"
        "\t\t\t\tUInt8 dummyVar = *startAddr;\n"
        "\t\t\t\t(void) dummyVar;\n"
        "\t\t\t\tstartAddr += page_size;\n"
        "\t\t\t}\n"
        "\t\t\tif (zcAllocated && zcAlignedCap) {\n"
        "\t\t\t\tflush_dcache64((addr64_t) _buffer, (unsigned) zcAlignedCap, false);\n"
        "\t\t\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n",
        "IOBufferMemoryDescriptor.cpp post-prefetch dcache flush for zc",
    )
    iobmd_txt = replace_once(
        iobmd_txt,
        "\t\tif (kInternalFlagPhysical & internalFlags) {\n"
        "\t\t\tIOKernelFreePhysical(kheap, (mach_vm_address_t) buffer, size);\n",
        "\t\tif (kInternalFlagZcContig & internalFlags) {\n"
        "\t\t\t__atomic_sub_fetch(&gTbZcContigActive, 1u, __ATOMIC_RELAXED);\n"
        "\t\t}\n"
        "\t\tif (kInternalFlagZcPool & internalFlags) {\n"
        "\t\t\tbzero(buffer, size);\n"
        "\t\t\tflush_dcache64((addr64_t) buffer, (unsigned) size, false);\n"
        "\t\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "\t\t\tfor (uint32_t pi = 0; pi < kTbZcPoolCount; ++pi) {\n"
        "\t\t\t\tif (gTbZcPool[pi].va == buffer) {\n"
        "\t\t\t\t\t__atomic_store_n(&gTbZcPool[pi].inUse, 0u, __ATOMIC_RELEASE);\n"
        "\t\t\t\t\tbreak;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t} else if (kInternalFlagPhysical & internalFlags) {\n"
        "\t\t\tIOKernelFreePhysical(kheap, (mach_vm_address_t) buffer, size);\n",
        "IOBufferMemoryDescriptor.cpp recycle pooled zc buffer in free",
    )
    iobmd_src = XNU_SRC_DIR / "iokit/Kernel/IOBufferMemoryDescriptor.cpp"
    iobmd_src.parent.mkdir(parents=True, exist_ok=True)
    iobmd_src.write_text(iobmd_txt)

    iomd_txt = (IPADOS_XNU_SRC / "iokit/Kernel/IOMemoryDescriptor.cpp").read_text()
    iomd_txt = replace_once(
        iomd_txt,
        "\tif (_memRef) {\n"
        "\t\terr = super::setPurgeable(newState, oldState);\n"
        "\t} else {\n",
        "\tif (_memRef) {\n"
        "\t\terr = super::setPurgeable(newState, oldState);\n"
        "\t\tif (err != kIOReturnSuccess && !(kIOMemoryBufferPageable & _flags)) {\n"
        "\t\t\tif (oldState) *oldState = kIOMemoryPurgeableNonVolatile;\n"
        "\t\t\terr = kIOReturnSuccess;\n"
        "\t\t}\n"
        "\t} else {\n",
        "IOMemoryDescriptor.cpp non-pageable _memRef setPurgeable compatibility",
    )
    iomd_src = XNU_SRC_DIR / "iokit/Kernel/IOMemoryDescriptor.cpp"
    iomd_src.parent.mkdir(parents=True, exist_ok=True)
    iomd_src.write_text(iomd_txt)

    va47_jobs = [
        ("osfmk/DEVELOPMENT/sleh.o.json", sleh_src, "sleh.o"),
        ("iokit/DEVELOPMENT/IOBufferMemoryDescriptor.cpo.json", iobmd_src, "IOBufferMemoryDescriptor.cpo"),
        ("iokit/DEVELOPMENT/IOMemoryDescriptor.cpo.json", iomd_src, "IOMemoryDescriptor.cpo"),
        ("osfmk/DEVELOPMENT/start.o.json", start_src, "start.o"),
        ("osfmk/DEVELOPMENT/arm_init.o.json", arminit_src, "arm_init.o"),
        ("osfmk/DEVELOPMENT/arm_vm_init.o.json", avmi_src, "arm_vm_init.o"),
        ("osfmk/DEVELOPMENT/pmap.o.json", pmap_src, "pmap.o"),
        ("bsd/DEVELOPMENT/sysctl.o.json", sysctl_src, "sysctl.o"),
        ("bsd/DEVELOPMENT/kern_exit.o.json", kexit_src, "kern_exit.o"),
        ("bsd/DEVELOPMENT/kern_sig.o.json", ksig_src, "kern_sig.o"),
        ("bsd/DEVELOPMENT/lockdown_mode.o.json", ldm_src, "lockdown_mode.o"),
        ("libkern/DEVELOPMENT/OSKext.cpo.json", osk_src, "OSKext.cpo"),
        ("osfmk/DEVELOPMENT/pmap_data.o.json", M2C_DIR / "xnu-src/osfmk/arm/pmap/pmap_data.c", "pmap_data.o"),
        ("osfmk/DEVELOPMENT/vm_kern.o.json", M2C_DIR / "xnu-src/osfmk/vm/vm_kern.c", "vm_kern.o"),
        ("osfmk/DEVELOPMENT/machine_routines.o.json", M2C_DIR / "xnu-src/osfmk/arm64/machine_routines.c", "machine_routines.o"),
        ("osfmk/DEVELOPMENT/machine_routines_common.o.json", M2C_DIR / "xnu-src/osfmk/arm/machine_routines_common.c", "machine_routines_common.o"),
        ("osfmk/DEVELOPMENT/pmap_cs.o.json", None, "pmap_cs.o"),
        ("osfmk/DEVELOPMENT/pmap_iommu.o.json", None, "pmap_iommu.o"),
        ("osfmk/DEVELOPMENT/pmap_misc.o.json", None, "pmap_misc.o"),
        ("osfmk/DEVELOPMENT/pmap_ppl_interface.o.json", None, "pmap_ppl_interface.o"),
        ("osfmk/DEVELOPMENT/vm_map_lock.o.json", None, "vm_map_lock.o"),
        ("osfmk/DEVELOPMENT/copyio.o.json", None, "copyio.o"),
        ("osfmk/DEVELOPMENT/model_dep.o.json", None, "model_dep.o"),
        ("osfmk/DEVELOPMENT/cpu.o.json", cpu_src, "cpu.o"),
        ("osfmk/DEVELOPMENT/kern_stackshot.o.json", None, "kern_stackshot.o"),
        ("osfmk/DEVELOPMENT/printf.o.json", None, "printf.o"),
        ("osfmk/DEVELOPMENT/vm_parameter_validation_kern.o.json", None, "vm_parameter_validation_kern.o"),
        ("bsd/DEVELOPMENT/dtrace.o.json", None, "dtrace.o"),
        ("bsd/DEVELOPMENT/vfs_bio.o.json", None, "vfs_bio.o"),
        ("libkern/DEVELOPMENT/log_encode.o.json", None, "log_encode.o"),
        ("iokit/DEVELOPMENT/IOServicePM.cpo.json", None, "IOServicePM.cpo"),
    ]

    def _run_va47_job(job):
        rec_rel, src_override, obj_name = job
        rec = m2c.load_compile_record(rec_rel)
        src_p = src_override if src_override is not None else Path(rec["file"])
        return obj_name, m2c.compile_from_record(rec, src_p, XNU_OBJS_DIR / obj_name, prepend_flags=va47_inc)

    with ThreadPoolExecutor(max_workers=8) as pool:
        for obj_name, obj_path in pool.map(_run_va47_job, va47_jobs):
            out[obj_name] = obj_path

    # Disassembly sanity check on va47 start.o (MPIDR + 448MiB clamp + TCR_EL1_KVA_ENTRY)
    dis = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-d", str(out["start.o"])], text=True)
    assert "#0x1c000000" in dis and "csel\tx24, x6, x24, hi" in dis, "448 MiB clamp missing from start.o!"
    assert "and\tx0, x15, #0xffff" in dis, "MPIDR Aff1:Aff0 mask missing from start.o!"
    assert "tlbi\tvmalle1" in dis, "va47 TCR_EL1_KVA_ENTRY missing from start.o!"
    return out


def main():
    m2c = load_mod("m2c_builder", M2C_DIR / "build_m2c_kernel.py")
    os_uuid = json.loads((HERE / "policies/OS/verification.json").read_text())["volume_uuid"]
    sysos_uuid = json.loads((HERE / "policies/SystemOS/verification.json").read_text())["volume_uuid"]
    data_uuid = json.loads((HERE / "ipados27-data-seed-64g.json").read_text())["volume_uuid"]
    storage_a = HERE / "storage-build/libTb375fcIpadosStorage.a"
    assert storage_a.is_file(), f"Run build_m2d_storage.py first; missing {storage_a}"

    m2d_objs = compile_m2d_xnu_objects(m2c, os_uuid, sysos_uuid, data_uuid)

    # Reuse non-va47 M2-C objects (all va47/pmap/start/sleh/machine_routines + clean no-QR subr_log.o are compiled in m2d-root!)
    all_objs = dict(m2d_objs)
    for name in ("vm_resident.o", "IOUserClient.cpo", "km.o"):
        p = M2C_DIR / "xnu-objs" / name
        assert p.is_file(), f"Missing M2-C object {p}"
        all_objs[name] = p

    # Build isolated M3 subr_log.o in m2d-root/ with QR overlay completely disabled + clean Retina Apple boot logo!
    m3_usb_dir = HERE / "usb-cdc"
    if m3_usb_dir.exists():
        shutil.rmtree(m3_usb_dir)
    m3_usb_dir.mkdir(parents=True)
    for f in (M2C_DIR / "usb-cdc").iterdir():
        if f.is_file() and f.suffix in (".h", ".inc"):
            shutil.copy2(f, m3_usb_dir / f.name)
    shutil.copy2(MACOS_BASE / "postmmu-diag/m5-gui/apple_boot_logo.h", m3_usb_dir / "apple_boot_logo.h")
    cdc_inc_p = m3_usb_dir / "tb375fc-cdc-xnu.inc"
    cdc_inc = cdc_inc_p.read_text()
    cdc_inc = replace_once(
        cdc_inc,
        "static uint8_t tb375fc_fb_match_idx;\n",
        "static uint8_t tb375fc_fb_match_idx;\n"
        "static size_t tb375fc_rotate_match_idx;\n"
        'static const char tb375fc_rotate_magic[] = "@@TB375FC_ROTATE@@";\n'
        "extern void tb375fc_rotation_request_toggle(void);\n"
        "static volatile uint32_t tb375fc_snap_req;\n"
        "static size_t tb375fc_snap_match_idx;\n"
        'static const char tb375fc_snap_magic[] = "@@TB375FC_SNAP@@";\n'
        "static size_t tb375fc_touch_match_idx;\n"
        'static const char tb375fc_touch_prefix[] = "@@TB375FC_TOUCH:";\n'
        "static uint8_t tb375fc_touch_capturing;\n"
        "static char tb375fc_touch_argbuf[48];\n"
        "static size_t tb375fc_touch_arglen;\n"
        "extern void tb375fc_touch_request_gesture(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1, uint16_t ms);\n"
        "static size_t tb375fc_pen_match_idx;\n"
        'static const char tb375fc_pen_prefix[] = "@@TB375FC_PEN:";\n'
        "static uint8_t tb375fc_pen_capturing;\n"
        "static char tb375fc_pen_argbuf[64];\n"
        "static size_t tb375fc_pen_arglen;\n"
        "extern void tb375fc_stylus_request_stroke(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1, uint16_t pressure, int16_t tilt_x, int16_t tilt_y);\n"
        "static size_t tb375fc_pm_match_idx;\n"
        'static const char tb375fc_pm_prefix[] = "@@TB375FC_PENMODE:";\n'
        "static uint8_t tb375fc_pm_capturing;\n"
        "static char tb375fc_pm_argbuf[16];\n"
        "static size_t tb375fc_pm_arglen;\n"
        "extern void tb375fc_stylus_request_mode(uint8_t mode);\n"
        "static size_t tb375fc_pg_match_idx;\n"
        'static const char tb375fc_pg_prefix[] = "@@TB375FC_PENGEST:";\n'
        "static uint8_t tb375fc_pg_capturing;\n"
        "static char tb375fc_pg_argbuf[16];\n"
        "static size_t tb375fc_pg_arglen;\n"
        "extern void tb375fc_stylus_request_gesture(uint8_t cmd);\n"
        "static size_t tb375fc_pk_match_idx;\n"
        'static const char tb375fc_pk_magic[] = "@@TB375FC_PWRKEY@@";\n'
        "extern void tb375fc_buttons_request_pwrkey(void);\n"
        "static size_t tb375fc_psci_match_idx;\n"
        'static const char tb375fc_psci_prefix[] = "@@TB375FC_PSCI:";\n'
        "static uint8_t tb375fc_psci_capturing;\n"
        "static char tb375fc_psci_argbuf[16];\n"
        "static size_t tb375fc_psci_arglen;\n"
        "extern void armcpu_psci_control(uint32_t cmd);\n"
        "static volatile uint32_t tb375fc_dsi_req;\n"
        "static size_t tb375fc_dsi_match_idx;\n"
        'static const char tb375fc_dsi_prefix[] = "@@TB375FC_DSI:";\n'
        "static uint8_t tb375fc_dsi_capturing;\n"
        "static char tb375fc_dsi_argbuf[16];\n"
        "static size_t tb375fc_dsi_arglen;\n",
        "tb375fc-cdc-xnu.inc orientation + snap + touch control tokens",
    )
    cdc_inc = replace_once(
        cdc_inc,
        "        uint8_t b = bytes[i];\n",
        "        uint8_t b = bytes[i];\n"
        "        if (b == (uint8_t)tb375fc_rotate_magic[tb375fc_rotate_match_idx]) {\n"
        "            if (++tb375fc_rotate_match_idx == sizeof(tb375fc_rotate_magic) - 1u) {\n"
        "                tb375fc_rotate_match_idx = 0u;\n"
        "                tb375fc_rotation_request_toggle();\n"
        "            }\n"
        "        } else {\n"
        "            tb375fc_rotate_match_idx = (b == '@') ? 1u : 0u;\n"
        "        }\n"
        "        if (b == (uint8_t)tb375fc_snap_magic[tb375fc_snap_match_idx]) {\n"
        "            if (++tb375fc_snap_match_idx == sizeof(tb375fc_snap_magic) - 1u) {\n"
        "                tb375fc_snap_match_idx = 0u;\n"
        "                __atomic_store_n(&tb375fc_snap_req, 1u, __ATOMIC_RELEASE);\n"
        "            }\n"
        "        } else {\n"
        "            tb375fc_snap_match_idx = (b == '@') ? 1u : 0u;\n"
        "        }\n"
        "        if (tb375fc_touch_capturing) {\n"
        "            if (b == '@' && tb375fc_touch_arglen > 0u && tb375fc_touch_argbuf[tb375fc_touch_arglen - 1u] == '@') {\n"
        "                tb375fc_touch_argbuf[tb375fc_touch_arglen - 1u] = '\\0';\n"
        "                uint32_t vals[5] = {0, 0, 0, 0, 100};\n"
        "                size_t vi = 0;\n"
        "                const char *p = tb375fc_touch_argbuf;\n"
        "                while (*p && vi < 5u) {\n"
        "                    uint32_t acc = 0;\n"
        "                    while (*p >= '0' && *p <= '9') { acc = acc * 10u + (uint32_t)(*p - '0'); ++p; }\n"
        "                    vals[vi++] = acc;\n"
        "                    if (*p == ',') ++p; else break;\n"
        "                }\n"
        "                if (vi >= 4u) {\n"
        "                    tb375fc_touch_request_gesture((uint16_t)vals[0], (uint16_t)vals[1],\n"
        "                        (uint16_t)vals[2], (uint16_t)vals[3], (uint16_t)(vi >= 5u ? vals[4] : 100u));\n"
        "                }\n"
        "                tb375fc_touch_capturing = 0u;\n"
        "                tb375fc_touch_arglen = 0u;\n"
        "            } else if (tb375fc_touch_arglen + 1u < sizeof(tb375fc_touch_argbuf) &&\n"
        "                       ((b >= '0' && b <= '9') || b == ',' || b == '@')) {\n"
        "                tb375fc_touch_argbuf[tb375fc_touch_arglen++] = (char)b;\n"
        "            } else {\n"
        "                tb375fc_touch_capturing = 0u;\n"
        "                tb375fc_touch_arglen = 0u;\n"
        "            }\n"
        "        } else if (b == (uint8_t)tb375fc_touch_prefix[tb375fc_touch_match_idx]) {\n"
        "            if (++tb375fc_touch_match_idx == sizeof(tb375fc_touch_prefix) - 1u) {\n"
        "                tb375fc_touch_match_idx = 0u;\n"
        "                tb375fc_touch_capturing = 1u;\n"
        "                tb375fc_touch_arglen = 0u;\n"
        "            }\n"
        "        } else {\n"
        "            tb375fc_touch_match_idx = (b == '@') ? 1u : 0u;\n"
        "        }\n"
        "        if (tb375fc_pen_capturing) {\n"
        "            if (b == '@' && tb375fc_pen_arglen > 0u && tb375fc_pen_argbuf[tb375fc_pen_arglen - 1u] == '@') {\n"
        "                tb375fc_pen_argbuf[tb375fc_pen_arglen - 1u] = '\\0';\n"
        "                int32_t vals[7] = {0, 0, 0, 0, 2048, 20, -15};\n"
        "                size_t vi = 0;\n"
        "                const char *p = tb375fc_pen_argbuf;\n"
        "                while (*p && vi < 7u) {\n"
        "                    int32_t sgn = 1, acc = 0;\n"
        "                    if (*p == '-') { sgn = -1; ++p; }\n"
        "                    while (*p >= '0' && *p <= '9') { acc = acc * 10 + (int32_t)(*p - '0'); ++p; }\n"
        "                    vals[vi++] = sgn * acc;\n"
        "                    if (*p == ',') ++p; else break;\n"
        "                }\n"
        "                if (vi >= 4u) {\n"
        "                    tb375fc_stylus_request_stroke((uint16_t)vals[0], (uint16_t)vals[1],\n"
        "                        (uint16_t)vals[2], (uint16_t)vals[3],\n"
        "                        (uint16_t)(vi >= 5u ? vals[4] : 2048),\n"
        "                        (int16_t)(vi >= 6u ? vals[5] : 20),\n"
        "                        (int16_t)(vi >= 7u ? vals[6] : -15));\n"
        "                }\n"
        "                tb375fc_pen_capturing = 0u;\n"
        "                tb375fc_pen_arglen = 0u;\n"
        "            } else if (tb375fc_pen_arglen + 1u < sizeof(tb375fc_pen_argbuf) &&\n"
        "                       ((b >= '0' && b <= '9') || b == ',' || b == '-' || b == '@')) {\n"
        "                tb375fc_pen_argbuf[tb375fc_pen_arglen++] = (char)b;\n"
        "            } else {\n"
        "                tb375fc_pen_capturing = 0u;\n"
        "                tb375fc_pen_arglen = 0u;\n"
        "            }\n"
        "        } else if (b == (uint8_t)tb375fc_pen_prefix[tb375fc_pen_match_idx]) {\n"
        "            if (++tb375fc_pen_match_idx == sizeof(tb375fc_pen_prefix) - 1u) {\n"
        "                tb375fc_pen_match_idx = 0u;\n"
        "                tb375fc_pen_capturing = 1u;\n"
        "                tb375fc_pen_arglen = 0u;\n"
        "            }\n"
        "        } else {\n"
        "            tb375fc_pen_match_idx = (b == '@') ? 1u : 0u;\n"
        "        }\n"
        "        if (tb375fc_pm_capturing) {\n"
        "            if (b == '@' && tb375fc_pm_arglen > 0u && tb375fc_pm_argbuf[tb375fc_pm_arglen - 1u] == '@') {\n"
        "                if (tb375fc_pm_arglen >= 2u && tb375fc_pm_argbuf[0] >= '0' && tb375fc_pm_argbuf[0] <= '3') {\n"
        "                    tb375fc_stylus_request_mode((uint8_t)(tb375fc_pm_argbuf[0] - '0'));\n"
        "                }\n"
        "                tb375fc_pm_capturing = 0u;\n"
        "                tb375fc_pm_arglen = 0u;\n"
        "            } else if (tb375fc_pm_arglen + 1u < sizeof(tb375fc_pm_argbuf) &&\n"
        "                       ((b >= '0' && b <= '9') || b == '@')) {\n"
        "                tb375fc_pm_argbuf[tb375fc_pm_arglen++] = (char)b;\n"
        "            } else {\n"
        "                tb375fc_pm_capturing = 0u;\n"
        "                tb375fc_pm_arglen = 0u;\n"
        "            }\n"
        "        } else if (b == (uint8_t)tb375fc_pm_prefix[tb375fc_pm_match_idx]) {\n"
        "            if (++tb375fc_pm_match_idx == sizeof(tb375fc_pm_prefix) - 1u) {\n"
        "                tb375fc_pm_match_idx = 0u;\n"
        "                tb375fc_pm_capturing = 1u;\n"
        "                tb375fc_pm_arglen = 0u;\n"
        "            }\n"
        "        } else {\n"
        "            tb375fc_pm_match_idx = (b == '@') ? 1u : 0u;\n"
        "        }\n"
        "        if (tb375fc_pg_capturing) {\n"
        "            if (b == '@' && tb375fc_pg_arglen > 0u && tb375fc_pg_argbuf[tb375fc_pg_arglen - 1u] == '@') {\n"
        "                if (tb375fc_pg_arglen >= 2u) {\n"
        "                    tb375fc_stylus_request_gesture((uint8_t)tb375fc_pg_argbuf[0]);\n"
        "                }\n"
        "                tb375fc_pg_capturing = 0u;\n"
        "                tb375fc_pg_arglen = 0u;\n"
        "            } else if (tb375fc_pg_arglen + 1u < sizeof(tb375fc_pg_argbuf) &&\n"
        "                       ((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || b == '@')) {\n"
        "                tb375fc_pg_argbuf[tb375fc_pg_arglen++] = (char)b;\n"
        "            } else {\n"
        "                tb375fc_pg_capturing = 0u;\n"
        "                tb375fc_pg_arglen = 0u;\n"
        "            }\n"
        "        } else if (b == (uint8_t)tb375fc_pg_prefix[tb375fc_pg_match_idx]) {\n"
        "            if (++tb375fc_pg_match_idx == sizeof(tb375fc_pg_prefix) - 1u) {\n"
        "                tb375fc_pg_match_idx = 0u;\n"
        "                tb375fc_pg_capturing = 1u;\n"
        "                tb375fc_pg_arglen = 0u;\n"
        "            }\n"
        "        } else {\n"
        "            tb375fc_pg_match_idx = (b == '@') ? 1u : 0u;\n"
        "        }\n"
        "        if (b == (uint8_t)tb375fc_pk_magic[tb375fc_pk_match_idx]) {\n"
        "            if (++tb375fc_pk_match_idx == sizeof(tb375fc_pk_magic) - 1u) {\n"
        "                tb375fc_pk_match_idx = 0u;\n"
        "                tb375fc_buttons_request_pwrkey();\n"
        "            }\n"
        "        } else {\n"
        "            tb375fc_pk_match_idx = (b == '@') ? 1u : 0u;\n"
        "        }\n"
        "        if (tb375fc_psci_capturing) {\n"
        "            if (b == '@' && tb375fc_psci_arglen > 0u && tb375fc_psci_argbuf[tb375fc_psci_arglen - 1u] == '@') {\n"
        "                if (tb375fc_psci_arglen >= 2u) {\n"
        "                    armcpu_psci_control((uint32_t)(uint8_t)tb375fc_psci_argbuf[0]);\n"
        "                }\n"
        "                tb375fc_psci_capturing = 0u;\n"
        "                tb375fc_psci_arglen = 0u;\n"
        "            } else if (tb375fc_psci_arglen + 1u < sizeof(tb375fc_psci_argbuf) &&\n"
        "                       ((b >= '0' && b <= '9') || b == 'S' || b == 's' || b == '@')) {\n"
        "                tb375fc_psci_argbuf[tb375fc_psci_arglen++] = (char)b;\n"
        "            } else {\n"
        "                tb375fc_psci_capturing = 0u;\n"
        "                tb375fc_psci_arglen = 0u;\n"
        "            }\n"
        "        } else if (b == (uint8_t)tb375fc_psci_prefix[tb375fc_psci_match_idx]) {\n"
        "            if (++tb375fc_psci_match_idx == sizeof(tb375fc_psci_prefix) - 1u) {\n"
        "                tb375fc_psci_match_idx = 0u;\n"
        "                tb375fc_psci_capturing = 1u;\n"
        "                tb375fc_psci_arglen = 0u;\n"
        "            }\n"
        "        } else {\n"
        "            tb375fc_psci_match_idx = (b == '@') ? 1u : 0u;\n"
        "        }\n"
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
        "        }\n",
        "tb375fc-cdc-xnu.inc enqueue orientation + snap + touch",
    )
    cdc_inc = replace_once(
        cdc_inc,
        '#include "qr-screen.h"\n',
        '#include "qr-screen.h"\n#include "apple_boot_logo.h"\n',
        "tb375fc-cdc-xnu.inc apple_boot_logo include",
    )
    cdc_inc = replace_once(
        cdc_inc,
        "static void\n"
        "tb375fc_qr_refresh(int force)\n"
        "{\n"
        "    static uint64_t last_written = ~0ULL;\n"
        "    uint64_t written = tb375fc_cdc_klog.written;\n"
        "    if (!tb375fc_qr_fb_va || (!force && written == last_written)) {\n"
        "        return;\n"
        "    }\n"
        "    if (__atomic_exchange_n(&tb375fc_qr_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {\n"
        "        return;\n"
        "    }\n"
        "    last_written = written;\n"
        "    uint64_t cursor = written > QR_SCREEN_TAIL ? written - QR_SCREEN_TAIL : 0;\n"
        "    struct bootlog_chunk chunk = tb375fc_cdc_in_panic ?\n"
        "        bootlog_read(&tb375fc_cdc_klog, cursor, tb375fc_qr_tail, QR_SCREEN_TAIL) :\n"
        "        tb375fc_cdc_klog_read(cursor, tb375fc_qr_tail, QR_SCREEN_TAIL);\n"
        "    qr_screen_render((uint8_t *)tb375fc_qr_fb_va, tb375fc_qr_rowbytes,\n"
        "        tb375fc_qr_width, tb375fc_qr_height,\n"
        "        tb375fc_qr_diag, strnlen(tb375fc_qr_diag, sizeof(tb375fc_qr_diag)),\n"
        "        tb375fc_qr_tail, chunk.length, chunk.first + chunk.length, ++tb375fc_qr_seq);\n"
        "    __atomic_store_n(&tb375fc_qr_lock, 0u, __ATOMIC_RELEASE);\n"
        "}\n",
        "static void\n"
        "tb375fc_qr_refresh(int force)\n"
        "{\n"
        "    /* QR overlay disabled for live iPadOS 27 GUI display (USB CDC carries full logs). */\n"
        "    (void)force;\n"
        "    (void)tb375fc_qr_lock;\n"
        "    (void)tb375fc_qr_seq;\n"
        "    (void)tb375fc_qr_tail;\n"
        "    return;\n"
        "}\n\n"
        "static void\n"
        "tb375fc_snap_drain_tx(void)\n"
        "{\n"
        "    for (uint32_t w = 0; w < 60u; ++w) {\n"
        "        tb375fc_cdc_flush_inline();\n"
        "        if (!cdc_can_send(&tb375fc_cdc_board.service.control.protocol.acm) ||\n"
        "            (tb375fc_cdc_board.service.tx.cursor >= tb375fc_cdc_klog.written &&\n"
        "             !tb375fc_cdc_board.service.tx.pending)) {\n"
        "            return;\n"
        "        }\n"
        "        tb375fc_wdt_pet();\n"
        "        delay_for_interval(1, NSEC_PER_MSEC);\n"
        "    }\n"
        "}\n\n"
        "static void\n"
        "tb375fc_do_fb_snap(void)\n"
        "{\n"
        "    extern void native_legacy_direct_snapshot(void) __attribute__((weak_import));\n"
        "    if (&native_legacy_direct_snapshot) {\n"
        "        native_legacy_direct_snapshot();\n"
        "    }\n"
        "    static const char b64[] = \"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/\";\n"
        "    static uint8_t raw[2048];\n"
        "    static char line[2800];\n"
        "    if (!tb375fc_qr_fb_va || tb375fc_qr_width < 64u || tb375fc_qr_height < 64u) {\n"
        "        const char *err = \"\\r\\n@@SNAP_ERR no_fb@@\\r\\n\";\n"
        "        tb375fc_cdc_console_write((const uint8_t *)err, strlen(err));\n"
        "        tb375fc_snap_drain_tx();\n"
        "        return;\n"
        "    }\n"
        "    const uint32_t step = 4u;\n"
        "    const uint32_t sw = tb375fc_qr_width / step;\n"
        "    const uint32_t sh = tb375fc_qr_height / step;\n"
        "    if (sw == 0u || sw * 2u > sizeof(raw)) return;\n"
        "    int hn = snprintf(line, sizeof(line), \"\\r\\n@@SNAP_BEGIN %u %u RGB565 %u %u@@\\r\\n\",\n"
        "                      sw, sh, tb375fc_qr_width, tb375fc_qr_height);\n"
        "    if (hn > 0) tb375fc_cdc_console_write((const uint8_t *)line, (size_t)hn);\n"
        "    tb375fc_snap_drain_tx();\n"
        "    const size_t nbytes = (size_t)sw * 2u;\n"
        "    for (uint32_t y = 0; y < sh; ++y) {\n"
        "        if (__atomic_load_n(&tb375fc_fastboot_req, __ATOMIC_ACQUIRE)) break;\n"
        "        if ((y & 7u) == 0u) tb375fc_wdt_pet();\n"
        "        const volatile uint32_t *row = (const volatile uint32_t *)(\n"
        "            tb375fc_qr_fb_va + (size_t)(y * step) * (size_t)tb375fc_qr_rowbytes);\n"
        "        for (uint32_t x = 0; x < sw; ++x) {\n"
        "            uint32_t px = row[x * step];\n"
        "            uint32_t r = (px >> 16) & 0xffu;\n"
        "            uint32_t g = (px >> 8) & 0xffu;\n"
        "            uint32_t b = px & 0xffu;\n"
        "            uint16_t c = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));\n"
        "            raw[x * 2u + 0u] = (uint8_t)(c & 0xffu);\n"
        "            raw[x * 2u + 1u] = (uint8_t)(c >> 8);\n"
        "        }\n"
        "        int p = snprintf(line, sizeof(line), \"@@SNAP_ROW %u \", y);\n"
        "        if (p < 0) continue;\n"
        "        size_t o = (size_t)p;\n"
        "        for (size_t i = 0; i < nbytes; i += 3u) {\n"
        "            uint32_t v = ((uint32_t)raw[i] << 16) |\n"
        "                         ((i + 1u < nbytes ? (uint32_t)raw[i + 1u] : 0u) << 8) |\n"
        "                         (i + 2u < nbytes ? (uint32_t)raw[i + 2u] : 0u);\n"
        "            line[o++] = b64[(v >> 18) & 63u];\n"
        "            line[o++] = b64[(v >> 12) & 63u];\n"
        "            line[o++] = (i + 1u < nbytes) ? b64[(v >> 6) & 63u] : '=';\n"
        "            line[o++] = (i + 2u < nbytes) ? b64[v & 63u] : '=';\n"
        "        }\n"
        "        line[o++] = '@'; line[o++] = '@'; line[o++] = '\\r'; line[o++] = '\\n';\n"
        "        tb375fc_cdc_console_write((const uint8_t *)line, o);\n"
        "        tb375fc_snap_drain_tx();\n"
        "    }\n"
        "    const char *end = \"@@SNAP_END@@\\r\\n\";\n"
        "    tb375fc_cdc_console_write((const uint8_t *)end, strlen(end));\n"
        "    tb375fc_snap_drain_tx();\n"
        "}\n",
        "tb375fc-cdc-xnu.inc disable QR overlay + add framebuffer snapshot",
    )
    cdc_inc = replace_once(
        cdc_inc,
        "        if (__atomic_load_n(&tb375fc_fastboot_req, __ATOMIC_ACQUIRE)) {\n"
        "            tb375fc_do_reboot_bootloader();\n"
        "        }\n",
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
        "        }\n",
        "tb375fc-cdc-xnu.inc dispatch fb snap in poll thread",
    )
    cdc_inc = replace_once(
        cdc_inc,
        "    tb375fc_qr_map();\n",
        "    tb375fc_qr_map();\n"
        "    if (tb375fc_qr_fb_va) {\n"
        "        tb375fc_draw_apple_boot_logo((uint8_t *)tb375fc_qr_fb_va,\n"
        "            tb375fc_qr_width, tb375fc_qr_height, tb375fc_qr_rowbytes);\n"
        "    }\n",
        "tb375fc-cdc-xnu.inc Retina Apple boot logo once",
    )
    cdc_inc = replace_once(
        cdc_inc,
        "void tb375fc_cdc_panic_putc(char c);\n",
        "void tb375fc_cdc_flush_now(const char *msg);\n"
        "void\n"
        "tb375fc_cdc_flush_now(const char *msg)\n"
        "{\n"
        "    if (msg && msg[0]) {\n"
        "        tb375fc_cdc_console_write((const uint8_t *)msg, strnlen(msg, 256u));\n"
        "    }\n"
        "    tb375fc_cdc_flush_inline();\n"
        "}\n\n"
        "void tb375fc_cdc_panic_putc(char c);\n",
        "tb375fc-cdc-xnu.inc export tb375fc_cdc_flush_now",
    )
    cdc_inc = replace_once(
        cdc_inc,
        "        if ((loops++ & 0xffu) == 0u) {\n"
        "            tb375fc_wdt_pet();\n"
        "        }\n",
        "        if ((loops++ & 0xfu) == 0u) {\n"
        "            tb375fc_wdt_pet();\n"
        "        }\n",
        "tb375fc-cdc-xnu.inc pet TOPRGU WDT every 16 loops (~16ms)",
    )
    cdc_inc = replace_once(
        cdc_inc,
        "    tb375fc_cdc_wdt_va = ml_io_map((vm_offset_t)TB375FC_WDT_PA, TB375FC_WDT_SIZE);\n"
        "    tb375fc_wdt_pet();\n",
        "    tb375fc_cdc_wdt_va = ml_io_map((vm_offset_t)TB375FC_WDT_PA, TB375FC_WDT_SIZE);\n"
        "    uint32_t wdt_mode = 0, wdt_len = 0, wdt_sta = 0, wdt_ival = 0;\n"
        "    uint32_t wdt_nr1 = 0, wdt_nr2 = 0, wdt_reqm = 0, wdt_reqi = 0, wdt_dbg = 0;\n"
        "    if (tb375fc_cdc_wdt_va) {\n"
        "        wdt_mode = tb375fc_mmio_read32(tb375fc_cdc_wdt_va, 0x00u);\n"
        "        wdt_len  = tb375fc_mmio_read32(tb375fc_cdc_wdt_va, 0x04u);\n"
        "        wdt_sta  = tb375fc_mmio_read32(tb375fc_cdc_wdt_va, 0x0cu);\n"
        "        wdt_ival = tb375fc_mmio_read32(tb375fc_cdc_wdt_va, 0x10u);\n"
        "        wdt_nr1  = tb375fc_mmio_read32(tb375fc_cdc_wdt_va, 0x20u);\n"
        "        wdt_nr2  = tb375fc_mmio_read32(tb375fc_cdc_wdt_va, 0x24u);\n"
        "        wdt_reqm = tb375fc_mmio_read32(tb375fc_cdc_wdt_va, 0x30u);\n"
        "        wdt_reqi = tb375fc_mmio_read32(tb375fc_cdc_wdt_va, 0x34u);\n"
        "        wdt_dbg  = tb375fc_mmio_read32(tb375fc_cdc_wdt_va, 0x40u);\n"
        "    }\n"
        "    tb375fc_wdt_pet();\n",
        "tb375fc-cdc-xnu.inc snapshot TOPRGU reset regs before pet",
    )
    cdc_inc = replace_once(
        cdc_inc,
        '    printf("[tb375fc-cdc] %s", tb375fc_qr_diag);\n',
        '    printf("[tb375fc-cdc] %s", tb375fc_qr_diag);\n'
        '    printf("[tb375fc-wdt] boot TOPRGU mode=0x%08x len=0x%08x(%us) sta=0x%08x ival=0x%08x nonrst=0x%08x/%08x req=0x%08x/%08x dbg=0x%08x\\n",\n'
        "        wdt_mode, wdt_len, (unsigned)(((wdt_len >> 5) & 0x7ffu) >> 6), wdt_sta, wdt_ival,\n"
        "        wdt_nr1, wdt_nr2, wdt_reqm, wdt_reqi, wdt_dbg);\n",
        "tb375fc-cdc-xnu.inc log TOPRGU boot reset cause",
    )
    cdc_inc_p.write_text(cdc_inc)
    subr_rec = m2c.load_compile_record("bsd/DEVELOPMENT/subr_log.o.json")
    subr_src = XNU_SRC_DIR / "bsd/kern/subr_log.c"
    subr_src.parent.mkdir(parents=True, exist_ok=True)
    subr_txt = (CDC_DIR / "subr_log.c").read_text()
    subr_txt = replace_once(
        subr_txt,
        "\tif (bufsize < 0) {\n\t\treturn EINVAL;\n\t}",
        "\tif (bufsize == 19710003) {\n"
        "\t\textern void tb375fc_request_fastboot_reboot(void);\n"
        "\t\ttb375fc_request_fastboot_reboot();\n"
        "\t\treturn 0;\n"
        "\t}\n"
        "\tif (bufsize < 0) {\n\t\treturn EINVAL;\n\t}",
        "subr_log.c sysctl fastboot trigger",
    )
    subr_src.write_text(subr_txt)
    all_objs["subr_log.o"] = m2c.compile_from_record(
        subr_rec, subr_src, XNU_OBJS_DIR / "subr_log.o", prepend_flags=["-I", str(m3_usb_dir)]
    )

    print("[2/4] Linking native-ipados27-m2d.macho & auditing __mod_init_func...", flush=True)
    orig_list = (OBJ_DIR / "link.filelist").read_text().splitlines()
    for name in all_objs:
        assert sum(Path(s).name == name for s in orig_list) == 1, f"{name} not unique in link.filelist"
    new_lines = [str(all_objs.get(Path(s).name, s)) for s in orig_list]
    pwr_o = M2C_DIR / "drivers/power/Tb375fcPower.o"
    assert pwr_o.is_file()
    new_lines.append(str(pwr_o))
    filelist = HERE / "link.filelist"
    filelist.write_text("\n".join(new_lines) + "\n")

    flags = shlex.split((OBJ_DIR / ".LDFLAGS").read_text().replace("\x00", ""))
    orig_archives = shlex.split((OBJ_DIR / "mach.development.bcm2837.link/mach.development.bcm2837.linkarchives").read_text())

    # Build isolated m2d-root ArmCpu.cpp -> libArmCpu.a with MT6897 PSCI CPU_SUSPEND deep idle
    # + always-on systimer@0x1CC10000 (GIC SPI 362) tick broadcast + warm-resume GICv3/timer restore.
    armcpu_dir = HERE / "drivers/armcpu"
    armcpu_dir.mkdir(parents=True, exist_ok=True)
    armcpu_src = armcpu_dir / "ArmCpu.cpp"
    armcpu_o = armcpu_dir / "ArmCpu.o"
    armcpu_a = armcpu_dir / "libArmCpu.a"

    armcpu_txt = (M2C_DIR / "drivers/armcpu/ArmCpu.cpp").read_text()
    armcpu_txt = replace_once(
        armcpu_txt,
        "#include <pexpert/pexpert.h>\n",
        "#include <pexpert/pexpert.h>\n"
        "#include <IOKit/IOLib.h>\n"
        "extern \"C\" uint32_t tb375fc_psci_audit_and_clean (uint64_t *low_reset_pa_out, uint64_t *resume_pa_out, uint32_t *sigp_mask_out);\n"
        "extern \"C\" volatile uint32_t gTb375fcDisplayOff __attribute__((weak));\n",
        "ArmCpu.cpp PSCI headers",
    )
    armcpu_txt = replace_once(
        armcpu_txt,
        "static uint64_t gBootAffinity = 0;\n",
        "static uint64_t gBootAffinity = 0;\n"
        "static uintptr_t gCoreRedist[ARMCPU_SMP_SLOTS] = {};\n"
        "static uint64_t  gCoreAff[ARMCPU_SMP_SLOTS] = {};\n"
        "static void tb375fcPsciSpawnInit (void);\n",
        "ArmCpu.cpp per-core redist/aff cache",
    )
    armcpu_txt = replace_once(
        armcpu_txt,
        "  if (redist == 0) { return false; }\n",
        "  if (redist == 0) { return false; }\n"
        "  gCoreRedist[logicalId & 7] = redist;\n"
        "  gCoreAff[logicalId & 7] = affinity & 0xff00ffffffULL;\n",
        "ArmCpu.cpp record gCoreRedist/gCoreAff in wakeRedistributor",
    )
    armcpu_txt = replace_once(
        armcpu_txt,
        "  __atomic_store_n (&gBootRegistered, 1U, __ATOMIC_RELEASE);\n"
        "  drainPending ();\n"
        "  return true;\n",
        "  __atomic_store_n (&gBootRegistered, 1U, __ATOMIC_RELEASE);\n"
        "  drainPending ();\n"
        "  tb375fcPsciSpawnInit ();\n"
        "  return true;\n",
        "ArmCpu.cpp spawn PSCI deep-idle initializer after boot CPU start",
    )
    psci_idle_impl = r'''
// ============================================================================
// MT6897 PSCI CPU_SUSPEND Deep Idle + Always-On systimer@0x1CC10000 Broadcast
// ============================================================================
static constexpr uint64_t kSystimerPhys = 0x1CC10000ULL;
static constexpr uint32_t kSystimerSpi  = 362u; // GIC SPI 0x14A (330) + 32
static constexpr uint32_t kSystConOff   = 0x40u;
static constexpr uint32_t kSystValOff   = 0x44u;
static constexpr uint32_t kSystConEn    = (1u << 0);
static constexpr uint32_t kSystConIrqEn = (1u << 1);
static constexpr uint32_t kSystConIrqClr = (1u << 4);

static OSSharedPtr<IOMemoryMap> gSystMap;
static uintptr_t gSystBase = 0;
static volatile uint32_t gSystLock = 0;
static volatile uint32_t gSystimerReady = 0;
static volatile uint64_t gSystArmedDeadline = ~0ULL;
static volatile uint64_t gBroadcastDeadline[ARMCPU_SMP_SLOTS] = {
  ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL
};
static volatile uint64_t gSystIrqs = 0;
static volatile uint64_t gSystSgiWakes = 0;
static volatile uint64_t gSystLastTick = 0;

static uint64_t gPsciLowResetPa = 0;
static uint64_t gPsciResumePa = 0;
static uint64_t gPsciTicksPerUs = 13ULL;
static volatile uint32_t gPsciIdleArmed = 0;
static volatile uint32_t gPsciIdleMode = 0; // 0=off, 1=cpuoff(0x10000), 2=clusteroff(0x1010001), 3=standby(0x0)
static volatile uint32_t gPsciCoreMask = 0;
static volatile uint32_t gPsciMinUs = 4000u;
static volatile uint32_t gPsciDumpReq = 0;
static volatile uint32_t gPsciProbeReq = 0;
static volatile uint64_t gPsciCustomState = 0xFFFFFFFFULL;
static volatile int32_t  gPsciLastErr = 0;
static volatile uint64_t gPsciAbortTotal = 0;
static volatile uint64_t gPsciErrTotal = 0;
static volatile uint64_t gPsciStandbyOk = 0;
static volatile uint64_t gPsciTryTotal = 0;
static volatile uint64_t gPsciSkipShort = 0;
static volatile uint64_t gPsciSkipPend = 0;
static volatile uint64_t gPsciEnterTick[ARMCPU_SMP_SLOTS] = {};
static volatile uint64_t gPsciWarmCnt[ARMCPU_SMP_SLOTS] = {};
static volatile uint64_t gPsciSleepTicks[ARMCPU_SMP_SLOTS] = {};

static inline void systSpinLock (void)
{
  while (__atomic_exchange_n (&gSystLock, 1u, __ATOMIC_ACQUIRE) != 0u) {
    __asm__ volatile ("yield" ::: "memory");
  }
}

static inline void systSpinUnlock (void)
{
  __atomic_store_n (&gSystLock, 0u, __ATOMIC_RELEASE);
}

static inline void systProgramLocked (uint64_t now, uint64_t target)
{
  uint64_t rem = (target > now) ? (target - now) : (100ULL * gPsciTicksPerUs);
  const uint64_t minTicks = 100ULL * gPsciTicksPerUs;
  if (rem < minTicks) rem = minTicks;
  if (rem > 0x7FFFFFFFULL) rem = 0x7FFFFFFFULL;
  write32 (gSystBase, kSystConOff, kSystConIrqClr | kSystConEn);
  write32 (gSystBase, kSystConOff, kSystConEn);
  write32 (gSystBase, kSystValOff, static_cast<uint32_t> (rem));
  write32 (gSystBase, kSystConOff, kSystConEn | kSystConIrqEn);
  __asm__ volatile ("dsb sy" ::: "memory");
  gSystArmedDeadline = target;
}

static inline void sendRawWakeSgi (uint32_t coreIdx)
{
  if (gSpiIpi) {
    spiIpiSend (gDist, coreIdx & 7u);
    return;
  }
  const uint64_t aff = gCoreAff[coreIdx & 7u];
  const uint64_t sgi = ((aff & 0xff00000000ULL) << 16) | ((aff & 0xff0000ULL) << 16) |
                       (static_cast<uint64_t> (gIpiSgiId & 0xfU) << 24) |
                       ((aff & 0xff00ULL) << 8) | (1ULL << (aff & 0xffULL));
  __asm__ volatile ("dsb ishst\n msr icc_sgi1r_el1, %0\n isb" :: "r" (sgi) : "memory");
}

static void systimerIrqHandler (void *)
{
  if (gSystBase == 0) return;
  uint32_t wakeMask = 0;
  systSpinLock ();
  write32 (gSystBase, kSystConOff, kSystConIrqClr | kSystConEn);
  write32 (gSystBase, kSystConOff, 0u);
  __asm__ volatile ("dsb sy" ::: "memory");
  gSystArmedDeadline = ~0ULL;
  const uint64_t now = counter ();
  gSystIrqs = gSystIrqs + 1ULL;
  gSystLastTick = now;
  const uint64_t margin = 500ULL * gPsciTicksPerUs;
  uint64_t nextDl = ~0ULL;
  for (uint32_t c = 0; c < ARMCPU_SMP_SLOTS; ++c) {
    const uint64_t dl = gBroadcastDeadline[c];
    if (dl == ~0ULL) continue;
    if (dl <= now + margin) {
      gBroadcastDeadline[c] = ~0ULL;
      if (c != 0u) wakeMask |= (1u << c);
    } else if (dl < nextDl) {
      nextDl = dl;
    }
  }
  if (nextDl != ~0ULL) {
    systProgramLocked (now, nextDl);
  }
  systSpinUnlock ();
  while (wakeMask != 0u) {
    const uint32_t c = static_cast<uint32_t> (__builtin_ctz (wakeMask));
    wakeMask &= wakeMask - 1u;
    sendRawWakeSgi (c);
    gSystSgiWakes = gSystSgiWakes + 1ULL;
  }
}

extern "C" int armcpu_psci_try_idle (uint32_t cpu_num, uint64_t delta_us, void *active_thread_ptr)
{
  if (cpu_num >= ARMCPU_SMP_SLOTS) return 0;
  __atomic_fetch_add (&gPsciTryTotal, 1ULL, __ATOMIC_RELAXED);
  if (__atomic_load_n (&gPsciIdleArmed, __ATOMIC_ACQUIRE) == 0u) return 0;
  const uint32_t mode = __atomic_load_n (&gPsciIdleMode, __ATOMIC_RELAXED);
  if (mode == 0u) return 0;
  if ((__atomic_load_n (&gPsciCoreMask, __ATOMIC_RELAXED) & (1u << cpu_num)) == 0u) return 0;
  if (delta_us < __atomic_load_n (&gPsciMinUs, __ATOMIC_RELAXED)) {
    __atomic_fetch_add (&gPsciSkipShort, 1ULL, __ATOMIC_RELAXED);
    return 0;
  }
  const bool finite = (delta_us != ~0ULL);
  if (finite && __atomic_load_n (&gSystimerReady, __ATOMIC_ACQUIRE) == 0u) return 0;

  uint64_t hppir = 1023ULL;
  __asm__ volatile ("mrs %0, icc_hppir1_el1" : "=r" (hppir));
  if ((hppir & 0xffffffULL) < 1020ULL) {
    __atomic_fetch_add (&gPsciSkipPend, 1ULL, __ATOMIC_RELAXED);
    return 0;
  }

  const uint64_t now = counter ();
  if (finite) {
    const uint64_t leadUs = 450ULL;
    const uint64_t waitUs = (delta_us > leadUs) ? (delta_us - leadUs) : 100ULL;
    uint64_t ticks = waitUs * gPsciTicksPerUs;
    if (ticks > 0x7FFFFFFFULL) ticks = 0x7FFFFFFFULL;
    const uint64_t target = now + ticks;
    systSpinLock ();
    gBroadcastDeadline[cpu_num] = target;
    if (gSystArmedDeadline == ~0ULL || target < gSystArmedDeadline) {
      systProgramLocked (now, target);
    }
    systSpinUnlock ();
  }

  if (active_thread_ptr != nullptr) {
    __asm__ volatile ("dc cvac, %0\n dsb sy" :: "r" (active_thread_ptr) : "memory");
  }
  gPsciEnterTick[cpu_num] = now;
  const uint64_t customSt = __atomic_load_n (&gPsciCustomState, __ATOMIC_ACQUIRE);
  uint64_t powerState = 0x00010000ULL;
  if (customSt != 0xFFFFFFFFULL) {
    powerState = customSt;
  } else if (mode == 3u) {
    powerState = 0x00000000ULL;
  } else if (mode >= 2u && delta_us >= 10000ULL) {
    powerState = 0x01010001ULL;
  }
  const int64_t rc = psciCall (false, 0xc4000001ULL, powerState, gPsciLowResetPa, 0ULL);

  // If we reach here, BL31 returned without powering down (e.g. standby WFI return, pending IRQ, or error).
  if (finite) {
    systSpinLock ();
    gBroadcastDeadline[cpu_num] = ~0ULL;
    systSpinUnlock ();
  }
  if (rc == 0) {
    if ((powerState & 0x00010000ULL) == 0ULL && (powerState & 0x40000000ULL) == 0ULL) {
      const uint64_t nowAfter = counter ();
      if (nowAfter > now) gPsciSleepTicks[cpu_num] = gPsciSleepTicks[cpu_num] + (nowAfter - now);
      __atomic_fetch_add (&gPsciStandbyOk, 1ULL, __ATOMIC_RELAXED);
    } else {
      __atomic_fetch_add (&gPsciAbortTotal, 1ULL, __ATOMIC_RELAXED);
    }
    return 1;
  }
  __atomic_fetch_add (&gPsciErrTotal, 1ULL, __ATOMIC_RELAXED);
  gPsciLastErr = static_cast<int32_t> (rc);
  if (rc == -1 || rc == -2) {
    __atomic_store_n (&gPsciIdleMode, 0u, __ATOMIC_RELEASE);
  }
  return 0;
}

extern "C" void armcpu_resume_gic_and_timer (uint32_t cpu_num)
{
  const uint32_t idx = cpu_num & 7u;
  const uintptr_t redist = gCoreRedist[idx];
  if (redist != 0) {
    uint32_t waker = read32 (redist, 0x14u);
    if ((waker & 2u) != 0u) {
      write32 (redist, 0x14u, waker & ~2u);
      for (unsigned p = 0; p < 100000u && (read32 (redist, 0x14u) & 4u) != 0u; ++p) {}
    }
    const uintptr_t sgi = redist + 0x10000u;
    if ((read32 (sgi, 0x100u) & kSgiPpiEnable) != kSgiPpiEnable) {
      write32 (sgi, 0x80u, 0xffffffffu);
      write32 (sgi, 0xd00u, 0u);
      for (unsigned off = 0x400u; off < 0x420u; off += 4u) {
        write32 (sgi, off, 0x80808080u);
      }
      write32 (sgi, 0x100u, kSgiPpiEnable);
      __asm__ volatile ("dsb sy" ::: "memory");
      for (unsigned p = 0; p < 100000u && (read32 (redist, 0x0u) & 8u) != 0u; ++p) {}
    }
  }
  uint64_t v = 0;
  __asm__ volatile ("mrs %0, icc_sre_el1" : "=r" (v));
  v |= 1ULL;
  __asm__ volatile ("msr icc_sre_el1, %0\n isb" :: "r" (v) : "memory");
  __asm__ volatile ("mrs %0, icc_ctlr_el1" : "=r" (v));
  v &= ~2ULL;
  __asm__ volatile ("msr icc_ctlr_el1, %0" :: "r" (v) : "memory");
  v = 0xffULL;
  __asm__ volatile ("msr icc_pmr_el1, %0" :: "r" (v) : "memory");
  v = 0ULL;
  __asm__ volatile ("msr icc_bpr1_el1, %0" :: "r" (v) : "memory");
  v = 1ULL;
  __asm__ volatile ("msr icc_igrpen1_el1, %0\n dsb sy\n isb" :: "r" (v) : "memory");

  systSpinLock ();
  gBroadcastDeadline[idx] = ~0ULL;
  systSpinUnlock ();

  const uint64_t now = counter ();
  const uint64_t ent = gPsciEnterTick[idx];
  if (ent != 0ULL && now > ent) {
    gPsciSleepTicks[idx] = gPsciSleepTicks[idx] + (now - ent);
  }
  gPsciWarmCnt[idx] = gPsciWarmCnt[idx] + 1ULL;
}

static void logPsciIdleStats (const char *tag)
{
  const uint64_t hz = (gCounterHz != 0ULL) ? gCounterHz : 13000000ULL;
  uint64_t ms[8] = {};
  for (unsigned c = 0; c < 8; ++c) ms[c] = gPsciSleepTicks[c] * 1000ULL / hz;
  IOLog ("ArmCpu[psci-idle %s]: mode=%u mask=0x%x syst=%u(irqs=%llu,sgi=%llu) try=%llu(sh=%llu,pd=%llu) "
         "warm=%llu/%llu/%llu/%llu|%llu/%llu/%llu/%llu "
         "ms=%llu/%llu/%llu/%llu|%llu/%llu/%llu/%llu stby=%llu abort=%llu err=%llu(%d)\n",
         tag, __atomic_load_n (&gPsciIdleMode, __ATOMIC_RELAXED),
         __atomic_load_n (&gPsciCoreMask, __ATOMIC_RELAXED),
         __atomic_load_n (&gSystimerReady, __ATOMIC_RELAXED),
         (unsigned long long)gSystIrqs, (unsigned long long)gSystSgiWakes,
         (unsigned long long)gPsciTryTotal, (unsigned long long)gPsciSkipShort,
         (unsigned long long)gPsciSkipPend,
         (unsigned long long)gPsciWarmCnt[0], (unsigned long long)gPsciWarmCnt[1],
         (unsigned long long)gPsciWarmCnt[2], (unsigned long long)gPsciWarmCnt[3],
         (unsigned long long)gPsciWarmCnt[4], (unsigned long long)gPsciWarmCnt[5],
         (unsigned long long)gPsciWarmCnt[6], (unsigned long long)gPsciWarmCnt[7],
         (unsigned long long)ms[0], (unsigned long long)ms[1],
         (unsigned long long)ms[2], (unsigned long long)ms[3],
         (unsigned long long)ms[4], (unsigned long long)ms[5],
         (unsigned long long)ms[6], (unsigned long long)ms[7],
         (unsigned long long)gPsciStandbyOk, (unsigned long long)gPsciAbortTotal,
         (unsigned long long)gPsciErrTotal, gPsciLastErr);
}

static void dumpMtkLpmRegs (const char *tag)
{
  auto dumpPhys = [tag] (const char *name, uint64_t phys, uint32_t off, uint32_t words) {
    OSSharedPtr<IOMemoryDescriptor> d (IOMemoryDescriptor::withPhysicalAddress (phys, 0x1000ULL, kIODirectionIn), OSNoRetain);
    if (!d) return;
    OSSharedPtr<IOMemoryMap> m (d->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    if (!m) return;
    const uintptr_t va = static_cast<uintptr_t> (m->getVirtualAddress ());
    uint32_t w[8] = {};
    for (uint32_t i = 0; i < words && i < 8u; ++i) w[i] = read32 (va, off + i * 4u);
    IOLog ("ArmCpu[lpm-%s %s@0x%llx+0x%x]: %08x %08x %08x %08x | %08x %08x %08x %08x\n",
           tag, name, (unsigned long long)phys, off,
           w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
  };
  dumpPhys ("cpupm-sram", 0x0011B000ULL, 0x0u, 8u);
  dumpPhys ("mcupm-mb0", 0x0C0BF000ULL, 0x600u, 8u);
  dumpPhys ("mcupm-mb1", 0x0C0BF000ULL, 0x620u, 8u);
  dumpPhys ("mcupm-mb3a", 0x0C0BF000ULL, 0x660u, 8u);
  dumpPhys ("mcupm-mb3b", 0x0C0BF000ULL, 0x680u, 8u);
  dumpPhys ("mcusys", 0x0C040000ULL, 0x0u, 8u);
  const int64_t sip64 = psciCall (false, 0xC2000507ULL, 0ULL, 0ULL, 0ULL);
  const int64_t sip32 = psciCall (false, 0x82000507ULL, 0ULL, 0ULL, 0ULL);
  IOLog ("ArmCpu[lpm-%s]: cntpct_s=%llu sip_lpm=(0x%llx,0x%llx)\n",
         tag, (unsigned long long)(counter () / (gCounterHz ? gCounterHz : 13000000ULL)),
         (unsigned long long)sip64, (unsigned long long)sip32);
}

static void runPsciStateProbe (uint32_t canaryBit, uint32_t effMask)
{
  dumpMtkLpmRegs ("probe");
  static const uint64_t kCand[] = { 0x00000000ULL, 0x00010000ULL, 0x00010001ULL, 0x01010001ULL, 0x40000000ULL };
  uint32_t bestMode = 0u;
  __atomic_store_n (&gPsciCoreMask, canaryBit, __ATOMIC_RELEASE);
  __atomic_store_n (&gPsciIdleArmed, 1u, __ATOMIC_RELEASE);
  for (unsigned ci = 0; ci < 5u; ++ci) {
    const uint64_t st = kCand[ci];
    const uint64_t w0 = gPsciWarmCnt[__builtin_ctz (canaryBit)];
    const uint64_t sb0 = gPsciStandbyOk;
    const uint64_t ab0 = gPsciAbortTotal;
    const uint64_t e0 = gPsciErrTotal;
    gPsciLastErr = 0;
    __atomic_store_n (&gPsciCustomState, st, __ATOMIC_RELEASE);
    const unsigned tries = (st == 0x00010000ULL) ? 4u : 1u;
    for (unsigned t = 0; t < tries; ++t) {
      __atomic_store_n (&gPsciIdleMode, 1u, __ATOMIC_RELEASE);
      IOSleep (350);
      if (gPsciWarmCnt[__builtin_ctz (canaryBit)] > w0 || gPsciStandbyOk > sb0 || gPsciAbortTotal > ab0) break;
    }
    __atomic_store_n (&gPsciIdleMode, 0u, __ATOMIC_RELEASE);
    const uint64_t dw = gPsciWarmCnt[__builtin_ctz (canaryBit)] - w0;
    const uint64_t dsb = gPsciStandbyOk - sb0;
    const uint64_t dab = gPsciAbortTotal - ab0;
    const uint64_t de = gPsciErrTotal - e0;
    IOLog ("ArmCpu[psci-probe]: state=0x%08llx warm=+%llu stby=+%llu abort=+%llu err=+%llu(%d)\n",
           (unsigned long long)st, (unsigned long long)dw, (unsigned long long)dsb,
           (unsigned long long)dab, (unsigned long long)de, gPsciLastErr);
    if (st == 0x00010000ULL && dw > 0ULL && de == 0ULL) {
      bestMode = 1u;
      break;
    }
    if (st == 0x00000000ULL && dsb > 0ULL && de == 0ULL && bestMode == 0u) {
      bestMode = 3u;
    }
  }
  __atomic_store_n (&gPsciCustomState, 0xFFFFFFFFULL, __ATOMIC_RELEASE);
  if (bestMode != 0u) {
    __atomic_store_n (&gPsciCoreMask, effMask, __ATOMIC_RELEASE);
    __atomic_store_n (&gPsciIdleMode, bestMode, __ATOMIC_RELEASE);
    IOLog ("ArmCpu[psci-probe]: ARMED bestMode=%u on mask=0x%x\n", bestMode, effMask);
  }
}

extern "C" void armcpu_psci_control (uint32_t cmd)
{
  if (cmd == '0') {
    __atomic_store_n (&gPsciIdleMode, 0u, __ATOMIC_RELEASE);
  } else if (cmd == '1') {
    __atomic_store_n (&gPsciIdleMode, 1u, __ATOMIC_RELEASE);
  } else if (cmd == '2') {
    __atomic_store_n (&gPsciIdleMode, 2u, __ATOMIC_RELEASE);
  } else if (cmd == '3') {
    __atomic_store_n (&gPsciIdleMode, 3u, __ATOMIC_RELEASE);
  } else if (cmd == 'P' || cmd == 'p') {
    __atomic_store_n (&gPsciProbeReq, 1u, __ATOMIC_RELEASE);
  }
  __atomic_store_n (&gPsciDumpReq, 1u, __ATOMIC_RELEASE);
}

static void psciIdleInitThread (void *, wait_result_t)
{
  // Wait for SMP secondary bring-up to finish (max 8s), then settle 2s.
  for (unsigned w = 0; w < 80u && armcpu_smp_running < 7u; ++w) {
    IOSleep (100);
  }
  IOSleep (2000);

  if (gCounterHz == 0ULL) {
    __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (gCounterHz));
  }
  if (gCounterHz >= 1000000ULL) {
    gPsciTicksPerUs = gCounterHz / 1000000ULL;
  }

  uint32_t wantMode = 1u;
  (void)PE_parse_boot_argn ("psci-idle", &wantMode, sizeof (wantMode));
  uint32_t wantMask = 0xFFu;
  (void)PE_parse_boot_argn ("psci-mask", &wantMask, sizeof (wantMask));
  uint32_t minUs = 4000u;
  (void)PE_parse_boot_argn ("psci-min-us", &minUs, sizeof (minUs));
  if (minUs < 1000u) minUs = 1000u;
  gPsciMinUs = minUs;

  // Map and self-test MT6897 always-on systimer@0x1CC10000 (GIC SPI 362).
  OSSharedPtr<IOMemoryDescriptor> sdesc (IOMemoryDescriptor::withPhysicalAddress (
      kSystimerPhys, 0x1000ULL, kIODirectionInOut), OSNoRetain);
  if (sdesc) {
    gSystMap = OSSharedPtr<IOMemoryMap> (sdesc->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  }
  if (gSystMap) {
    gSystBase = static_cast<uintptr_t> (gSystMap->getVirtualAddress ());
    const uint32_t conPre = read32 (gSystBase, kSystConOff);
    const uint32_t valPre = read32 (gSystBase, kSystValOff);
    write32 (gSystBase, kSystConOff, kSystConIrqClr | kSystConEn);
    write32 (gSystBase, kSystConOff, 0u);
    __asm__ volatile ("dsb sy" ::: "memory");
    uint32_t rb = 0;
    uint64_t router = 0;
    IOReturn arc = armcpu_spi_attach (kSystimerSpi, false, &systimerIrqHandler, nullptr, &rb, &router);
    if (arc == kIOReturnSuccess) {
      const uint64_t cnt0 = gSystIrqs;
      const uint64_t t0 = counter ();
      systSpinLock ();
      systProgramLocked (t0, t0 + 5000ULL * gPsciTicksPerUs);
      systSpinUnlock ();
      for (unsigned i = 0; i < 30u && gSystIrqs == cnt0; ++i) {
        IOSleep (1);
      }
      const bool ok = (gSystIrqs > cnt0);
      const uint64_t dtUs = ok ? ((gSystLastTick - t0) * 1000000ULL / (gCounterHz ? gCounterHz : 13000000ULL)) : 0ULL;
      IOLog ("ArmCpu[systimer]: base=0x%llx spi=%u pre=(0x%x,0x%x) rb=0x%x rtr=0x%llx selftest ok=%u irqs=%llu dt=%lluus\n",
             (unsigned long long)kSystimerPhys, kSystimerSpi, conPre, valPre, rb,
             (unsigned long long)router, ok ? 1u : 0u, (unsigned long long)gSystIrqs,
             (unsigned long long)dtUs);
      if (ok) {
        __atomic_store_n (&gSystimerReady, 1u, __ATOMIC_RELEASE);
      } else {
        write32 (gSystBase, kSystConOff, kSystConIrqClr | kSystConEn);
        write32 (gSystBase, kSystConOff, 0u);
      }
    } else {
      IOLog ("ArmCpu[systimer]: spi_attach(%u) failed rc=0x%x\n", kSystimerSpi, (unsigned)arc);
    }
  } else {
    IOLog ("ArmCpu[systimer]: map 0x%llx failed\n", (unsigned long long)kSystimerPhys);
  }

  // Audit all 8 cpu_data_t slots, clear SIGPdisabled on all started cores via SGI (fixes 8-core idle spin!),
  // and clean warm-reset memory to PoC.
  syncPacKeysToMemory (false);
  uint32_t sigpBefore = 0u, sigpAfter = 0u;
  uint32_t validMask = tb375fc_psci_audit_and_clean (&gPsciLowResetPa, &gPsciResumePa, &sigpBefore);
  if (sigpBefore != 0u) {
    for (uint32_t c = 0; c < ARMCPU_SMP_SLOTS; ++c) {
      if ((sigpBefore & (1u << c)) != 0u) {
        sendRawWakeSgi (c);
      }
    }
    IOSleep (30);
    validMask = tb375fc_psci_audit_and_clean (&gPsciLowResetPa, &gPsciResumePa, &sigpAfter);
  }
  uint32_t redistMask = 0;
  for (uint32_t c = 0; c < ARMCPU_SMP_SLOTS; ++c) {
    if (gCoreRedist[c] != 0) redistMask |= (1u << c);
  }
  const uint32_t effMask = wantMask & validMask & redistMask;
  const bool psciOk = (armcpu_psci[0] >= 2 && armcpu_psci[1] >= 0x10000 && armcpu_psci[2] >= 0 && gPsciLowResetPa != 0);
  IOLog ("ArmCpu[psci-idle]: sigp=0x%x->0x%x valid=0x%x rd=0x%x eff=0x%x syst=%u min_us=%u reset_pa=0x%llx resume_pa=0x%llx\n",
         sigpBefore, sigpAfter, validMask, redistMask, effMask,
         __atomic_load_n (&gSystimerReady, __ATOMIC_RELAXED),
         gPsciMinUs, (unsigned long long)gPsciLowResetPa, (unsigned long long)gPsciResumePa);

  const uint32_t canaryBit = (effMask & (1u << 7)) ? (1u << 7) : (effMask & (~effMask + 1u));
  /* Run 33d: Run 33c confirmed MT6897 BL31 rejects PSCI CPU_SUSPEND (-2) without MCUPM RV32 FW
   * (mcupm-mb0..3 uninitialized). Keep 8-core hardware WFI (SIGPdisabled=0) + systimer active,
   * and run runPsciStateProbe() only on explicit @@TB375FC_PSCI:P@@ command. */
  logPsciIdleStats ("ready");

  uint32_t secs = 0;
  for (;;) {
    IOSleep (1000);
    ++secs;
    const bool probeNow = (__atomic_exchange_n (&gPsciProbeReq, 0u, __ATOMIC_ACQ_REL) != 0u);
    if (probeNow && psciOk && effMask != 0u) {
      runPsciStateProbe (canaryBit, effMask);
    }
    const bool dumpNow = (__atomic_exchange_n (&gPsciDumpReq, 0u, __ATOMIC_ACQ_REL) != 0u);
    const bool dispOff = (&gTb375fcDisplayOff != nullptr && __atomic_load_n (&gTb375fcDisplayOff, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t period = dispOff ? 60u : 30u;
    if (dumpNow || probeNow || (secs >= period)) {
      secs = 0;
      logPsciIdleStats (dumpNow ? "cmd" : (dispOff ? "sleep" : "stat"));
    }
  }
}

static void tb375fcPsciSpawnInit (void)
{
  bool hvc = false;
  if (psciConduit (&hvc) && !hvc) {
    const int32_t ver = static_cast<int32_t> (psciCall (false, 0x84000000ULL, 0, 0, 0));
    armcpu_psci[1] = ver;
    armcpu_psci[0] = 1;
    if (ver >= 0x10000) {
      armcpu_psci[2] = static_cast<int32_t> (psciCall (false, 0x8400000aULL, 0xc4000001ULL, 0, 0));
      armcpu_psci[3] = static_cast<int32_t> (psciCall (false, 0x8400000aULL, 0x8400000fULL, 0, 0));
      armcpu_psci[0] = 2;
    }
    IOLog ("ArmCpu[psci]: version=0x%x suspend_feat=0x%x set_mode_feat=0x%x\n",
           (unsigned)armcpu_psci[1], (unsigned)armcpu_psci[2], (unsigned)armcpu_psci[3]);
  }
  thread_t th = nullptr;
  if (kernel_thread_start (&psciIdleInitThread, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
    thread_deallocate (th);
  }
}
'''
    armcpu_txt = armcpu_txt + "\n" + psci_idle_impl
    armcpu_src.write_text(armcpu_txt)

    armcpu_cmd = json.loads((M2C_DIR / "drivers/armcpu/ArmCpu.command.json").read_text())
    armcpu_cmd = [
        str(armcpu_src) if tok.endswith("/ArmCpu.cpp") else (str(armcpu_o) if tok.endswith("/ArmCpu.o") else tok)
        for tok in armcpu_cmd
    ]
    armcpu_res = subprocess.run(armcpu_cmd, cwd=OBJ_DIR / "iokit/DEVELOPMENT", capture_output=True, text=True)
    if armcpu_res.returncode != 0:
        raise SystemExit(f"ArmCpu.cpp compile FAILED:\n{armcpu_res.stderr}\n{armcpu_res.stdout}")
    armcpu_a.unlink(missing_ok=True)
    subprocess.run(["ar", "rcs", str(armcpu_a), str(armcpu_o)], check=True)
    print(f"      Built isolated {armcpu_a.name} ({armcpu_a.stat().st_size:,} B) with MT6897 PSCI CPU_SUSPEND + systimer", flush=True)

    cdc_a = M2C_DIR / "usb-cdc/libTB375FCUsbCdcParts.a"

    updated_archives = []
    for tok in orig_archives:
        if tok.endswith("/libArmDTPlatform.a"):
            updated_archives.append("-Wl,-force_load," + str(STAGE4_KEXTS / "ArmDTPlatform/libArmDTPlatform.a"))
        elif tok.endswith("/libArmCpu.a"):
            updated_archives.append("-Wl,-force_load," + str(armcpu_a))
        else:
            updated_archives.append(tok)

    gop_m3_a = HERE / "gop-m3/libGopFramebuffer.m3.a"
    assert gop_m3_a.is_file(), f"Run build_m3_gop.py first; missing {gop_m3_a}"
    touch_m4_a = HERE / "touch-m4/libTb375fcTouch.m4.a"
    assert touch_m4_a.is_file(), f"Run build_m4_touch.py first; missing {touch_m4_a}"
    mali_m5_a = HERE / "gpu-m5/libTb375fcMali.m5.a"
    assert mali_m5_a.is_file(), f"Run build_m5_mali.py first; missing {mali_m5_a}"
    wifi_m6_a = HERE / "wifi-m6/libTb375fcWifi.m6.a"
    assert wifi_m6_a.is_file(), f"Run build_m6_wifi.py first; missing {wifi_m6_a}"
    bl_m7_a = HERE / "backlight-m7/libTb375fcBacklight.m7.a"
    assert bl_m7_a.is_file(), f"Run build_m7_backlight.py first; missing {bl_m7_a}"
    bt_m8_a = HERE / "bt-m8/libTb375fcBluetooth.m8.a"
    assert bt_m8_a.is_file(), f"Run bt-m8/build_m8_bt.py first; missing {bt_m8_a}"
    audio_m9_a = HERE / "audio-m9/libTb375fcAudio.m9.a"
    assert audio_m9_a.is_file(), f"Run audio-m9/build_m9_audio.py first; missing {audio_m9_a}"

    for arc in (
        cdc_a,
        storage_a,
        M2C_DIR / "drivers/stage4-fixes/libAppleKeyStoreState.a",
        M2C_DIR / "drivers/stage4-fixes/libSoftwareAES.a",
        gop_m3_a,
        touch_m4_a,
        mali_m5_a,
        wifi_m6_a,
        bl_m7_a,
        bt_m8_a,
        audio_m9_a,
    ):
        assert arc.is_file(), f"Missing archive {arc}"
        updated_archives.append("-Wl,-force_load," + str(arc))

    out_macho = HERE / "native-ipados27-m2d.macho"
    common = ["version.o", "lastkerneldataconst.o", "lastkernelconstructor.o"]
    cmd = [*flags, "-Wl,-filelist," + str(filelist), *common, "-o", str(out_macho), *updated_archives]
    (HERE / "native-ipados27-m2d-command.json").write_text(json.dumps(cmd, indent=2) + "\n")
    with (HERE / "native-ipados27-m2d-link.log").open("w") as logf:
        res = subprocess.run(cmd, cwd=OBJ_DIR, stdout=logf, stderr=subprocess.STDOUT)
    if res.returncode != 0:
        raise SystemExit("M2-D Link FAILED:\n" + (HERE / "native-ipados27-m2d-link.log").read_text()[-4000:])

    def mod_init_sizes(p: Path) -> list[int]:
        out_h = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-h", str(p)], text=True)
        return [int(l.split()[2], 16) for l in out_h.splitlines() if "__mod_init_func" in l and len(l.split()) >= 3]

    ref_sz = mod_init_sizes(STAGE4_DIR / "native-ipados27-cdc-platform.macho")
    cur_sz = mod_init_sizes(out_macho)
    assert len(cur_sz) == len(ref_sz) and cur_sz[1:] == ref_sz[1:] and cur_sz[0] == ref_sz[0] + 8, (
        f"Unexpected __mod_init_func layout: {ref_sz} -> {cur_sz}"
    )
    print(f"      PASS: {out_macho.name} ({out_macho.stat().st_size:,} B, __mod_init_func={ref_sz}->{cur_sz})", flush=True)

    print("[3/4] Prelinking 31-root 24A446 fileset (AppleARMCPU stripped; com.apple.security.Image4 unmatched per uke) & patching diag...", flush=True)
    profile = tomllib.loads((UPSTREAM / "profiles/os/ipados-27.0.1-24A446/profile.toml").read_text())
    spec = profile["kernel"]["prelink"]
    roots = list(spec["roots"])
    native_img = Image(out_macho.read_bytes())
    dyn_syms = collect_syms(native_img, {"_thread_tid", "_thread_set_allocation_name"})
    assert len(dyn_syms) == 2

    out_fileset = HERE / "ipados27-m2d-fileset.macho"
    out_report = HERE / "ipados27-m2d-fileset.json"
    map_path = HERE / "ipados27-m2d-fileset.map.json"
    tool = CPU_MATCH_PRELINK / "emit_prelink.py"
    pcmd = [
        sys.executable, str(tool),
        "--kernel", str(out_macho),
        "--prelinked", str(KC_PATH),
        f"--slide={spec['slide']}",
    ]
    for r in roots:
        pcmd.extend(["--root", r])
    pcmd.extend([
        "--early-security-init", spec["early_security_init"],
        "--fileset-reference", str(FILESET_REF),
        "--allow-missing",
        "--output", str(out_fileset),
    ])
    for p in (out_fileset, out_report, map_path):
        p.unlink(missing_ok=True)
    with (HERE / "prelink-pass1.log").open("w") as logf:
        subprocess.run(pcmd, cwd=HERE, stdout=logf, stderr=subprocess.STDOUT, check=True)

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
    with (HERE / "prelink.log").open("w") as logf:
        subprocess.run(pcmd, cwd=HERE, stdout=logf, stderr=subprocess.STDOUT, check=True)

    diag_macho = HERE / "ipados27-m2d-diag.macho"
    shutil.copyfile(out_fileset, diag_macho)
    TMP_DIR.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, TMPDIR=str(TMP_DIR))
    res = subprocess.run(
        [sys.executable, str(HERE / "patch-ipados27-diag-nobar.py"), str(diag_macho), "--uefi", str(UEFI_MU_SILICIUM)],
        env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=True,
    )
    (HERE / "patch-diag.log").write_text(res.stdout)

    print("[4/4] Verifying M2-D regression policy, symbols, relocations, and kernel parser...", flush=True)
    report = json.loads(out_report.read_text())
    upstream_policy = json.loads((UPSTREAM / "scripts/policies/ipados-27.0.1-24A446/prelink-regression.json").read_text())
    slide = int(report["collection_slide"], 16)
    exceeded = []
    for kind in ("missing", "stubbed"):
        for owner, targets in report[kind].items():
            for target, count in targets.items():
                original = hex((int(target, 16) - slide) & ((1 << 64) - 1))
                allowed = upstream_policy[kind].get(owner, {}).get(original, 0)
                if count > allowed:
                    exceeded.append((kind, owner, original, count, allowed))
    assert not exceeded, f"Prelink regression policy exceeded: {exceeded}"

    required = {
        "_native_source_storage_start", "_native_source_root_policies_load",
        "_native_verified_block_manifest_sha384", "_native_verified_block_root_authorized",
        "_native_verified_block_volume_device", "_native_owner_publish_boot_manifest",
        "_native_owner_cache_checkpoint", "_native_ram_block_volume_seed",
        "_native_ufs_store_open", "_native_ufs_store_write", "_native_ufs_store_write_cached",
        "_native_ufs_store_sync", "_tb375fc_ufs_set_write_window",
        "__ZN10Tb375fcUfs10gMetaClassE", "__ZN14NativeRamBlock10gMetaClassE",
        "__ZN6ArmCpu10gMetaClassE", "__ZN17AppleSmartBattery10gMetaClassE",
        "_tb375fc_km_try_cinput", "_mtu3_bulk_out_arm",
        "_tb375fc_touch_probe", "__ZTV15Tb375fcTouchHid",
        "__GLOBAL__sub_I_Tb375fcTouchHid.cpp",
        "_tb375fc_buttons_probe", "__ZTV17Tb375fcButtonsHid",
        "__GLOBAL__sub_I_Tb375fcButtonsHid.cpp",
        "_mt6897_spi_xfer", "_nvt_identify", "_nvt_download_firmware",
        "_tb375fc_mali_probe", "_tb375fc_mali_ws_submitted_seq",
        "_tb375fc_mali_wait_ws_seq", "__ZTV14AGXAccelerator",
        "__GLOBAL__sub_I_Tb375fcMaliDriver.cpp",
        "__GLOBAL__sub_I_Tb375fcAgxAccel.cpp",
        "_tb375fc_wifi_probe", "_tb375fc_wifinet_start",
        "__GLOBAL__sub_I_Tb375fcConnSys.cpp",
        "__GLOBAL__sub_I_Tb375fcWifiNet.cpp",
        "_tb375fc_backlight_probe",
        "__GLOBAL__sub_I_Tb375fcBacklight.cpp",
        "_tb375fc_bluetooth_probe",
        "_qbt_transport_init",
        "_tb375fc_audio_probe",
        "_sheng_audio_service_start",
        "__GLOBAL__sub_I_ShengAudioService.cpp",
    }
    linked = collect_syms(native_img, required)
    assert linked.keys() == required, f"Missing required symbols: {sorted(required - linked.keys())}"

    relocs = subprocess.check_output(["xcrun", "otool", "-rv", str(m2d_objs["kern_exec.o"])], text=True)
    for callee in ("_native_owner_publish_boot_manifest", "_native_owner_cache_checkpoint", "_native_ram_block_volume_seed"):
        assert any("BR26" in l and l.endswith(" " + callee) for l in relocs.splitlines()), f"Missing call to {callee}"

    subprocess.run([str(WORKSPACE / ".tools/venv/bin/python"), str(UPSTREAM / "drivers/DarwinBoot/Test/test-kernel-parser.py"), str(diag_macho)], check=True)

    # Static va47 + PAC machine-code verification on final diag_macho
    diag_bytes = diag_macho.read_bytes()
    segs = []
    off = 32
    for _ in range(struct.unpack_from("<I", diag_bytes, 16)[0]):
        cmd_id, sz = struct.unpack_from("<II", diag_bytes, off)
        if cmd_id == 0x19:
            _, vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<16sQQQQ", diag_bytes, off + 8)
            if filesize:
                segs.append((vmaddr, vmsize, fileoff, filesize))
        off += sz

    def va_to_foff(va: int) -> int:
        for vmaddr, vmsize, fileoff, filesize in segs:
            if vmaddr <= va < vmaddr + min(vmsize, filesize):
                return fileoff + (va - vmaddr)
        raise ValueError(f"VA {va:#x} not found")

    dsyms = {}
    for line in subprocess.check_output([str(LLVM_BIN / "llvm-nm"), "-n", str(diag_macho)], text=True).splitlines():
        if line.startswith("Symbols for ") and not line.startswith("Symbols for com.apple.kernel:"):
            break
        parts = line.split()
        if len(parts) == 3 and parts[0] != "Symbols":
            dsyms[parts[2]] = int(parts[0], 16)

    u_insns = struct.unpack_from("<III", diag_bytes, va_to_foff(dsyms["_pmap_user_va_bits"]))
    k_insns = struct.unpack_from("<III", diag_bytes, va_to_foff(dsyms["_pmap_kernel_va_bits"]))
    jop_insns = struct.unpack_from("<III", diag_bytes, va_to_foff(dsyms["_ml_default_jop_pid"]))
    assert u_insns == (0xD503245F, 0x528005E0, 0xD65F03C0), f"user_va_bits!=47: {[hex(x) for x in u_insns]}"
    assert k_insns == (0xD503245F, 0x528004C0, 0xD65F03C0), f"kernel_va_bits!=38: {[hex(x) for x in k_insns]}"
    assert jop_insns == (0xD503245F, 0x52800020, 0xD65F03C0), f"ml_default_jop_pid!=1: {[hex(x) for x in jop_insns]}"
    attr_foff = va_to_foff(dsyms["_pmap_pt_attr_4k_user"])
    root_lvl, comm_lvl, max_lvl = struct.unpack_from("<III", diag_bytes, attr_foff + 64)
    attr_words = struct.unpack_from("<16Q", diag_bytes, attr_foff)
    assert (root_lvl, comm_lvl, max_lvl) == (0, 1, 3), (root_lvl, comm_lvl, max_lvl)
    assert 0x00007FFFFFFFFFFF in attr_words, f"pta_va_valid_mask missing 0x7fffffffffff in {[hex(w) for w in attr_words]}"
    assert "_pmap_apply_user_tcr" in dsyms, "missing _pmap_apply_user_tcr"
    print("      PASS: va47 static binary audit (user_va=47, kern_va=38, L0->L3, jop_pid=1)", flush=True)
    summary = {
        "kernel_path": str(diag_macho),
        "kernel_bytes": diag_macho.stat().st_size,
        "kernel_sha256": sha256_file(diag_macho),
        "os_volume_uuid": os_uuid,
        "systemos_volume_uuid": sysos_uuid,
        "data_volume_uuid": data_uuid,
        "missing_count": sum(len(v) for v in report["missing"].values()),
        "stubbed_count": sum(len(v) for v in report["stubbed"].values()),
        "exceeded": 0,
    }
    (HERE / "kernel-verification.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(f"PASS: M2-D kernel built & verified -> {diag_macho.name} ({diag_macho.stat().st_size:,} B, sha256={summary['kernel_sha256'][:16]}...)", flush=True)


if __name__ == "__main__":
    main()

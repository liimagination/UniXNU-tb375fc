#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Pack M2-D iPadOS 27.0.1 (24A446) vendor_boot_a-ipados27-m2d.img:
  - 7.03 GiB RAM Tier-3 ADT + heterogeneous E/P clusters + PackedRAMDisk + RootPolicies + OS boot-uuid
  - NO pre-set chosen/boot-manifest-hash (published dynamically by native_owner_publish_boot_manifest)
  - M2-D kernel (VerifiedRoot OS + SystemOS at LBA 54,220,288 + bounded 64 GiB Data at [16,350,000..33,128,000))
  - 64.00 GiB iPadOS 27 APFS Data seed (md0-test.dbr) + VROOTB01 RootPolicies (kernel.macho.vroot) + TrustCache
  - Full readback + LzmaDec.c + compiled ram-expansion DarwinBoot.c (keep_packed=TRUE, RootPolicies) verification.
"""
import argparse
import ctypes
import hashlib
import importlib.util
import json
import lzma
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import zlib

HERE = Path(__file__).resolve().parent
BRINGUP = HERE.parent
WORKSPACE = BRINGUP.parents[1]

STAGE1_XNULZ = BRINGUP / "stage1-cdc/xnulz-build"
STAGE2_DIR = BRINGUP / "stage2-ramdisk"

MACOS_BASE = WORKSPACE / "local-artifacts/macos27-firstboot"
UPSTREAM = MACOS_BASE / "upstream"
RAM_EXP = MACOS_BASE / "ram-expansion"
DARWINBOOT_EFI_SRC = HERE / "DarwinBoot-nobar.efi"
DARWINBOOT_DRV = RAM_EXP / "uefi/DarwinBootPkg/Driver"
VERIFY_LZMA_C = MACOS_BASE / "postmmu-diag/m5-gui/cpu-vulkan/verify_lzmadec.c"
ADT_HELPERS_PY = MACOS_BASE / "postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-gate-v1/generate_manifest_adt.py"
STOCK_VENDOR_BOOT = MACOS_BASE / "current-stock/vendor_boot_a.img"
TEST_KERNEL_PARSER = UPSTREAM / "drivers/DarwinBoot/Test/test-kernel-parser.py"

UEFI_TREE = WORKSPACE / "local-artifacts/kernel27-rebuild/uefi-menu-only-20261110"
MT6897_DTS_DIR = WORKSPACE / "local-artifacts/kernel27-rebuild/mt6897/dts"
MTOOLS = WORKSPACE / ".tools/bin"
DTC = WORKSPACE / ".tools/bin/dtc"
VENV_PY = WORKSPACE / ".tools/venv/bin/python"
LLVM_X64_BIN = Path("/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin")

KERNEL_PATH = HERE / "ipados27-m2d-diag.macho"
BASE_TC_PATH = STAGE2_DIR / "kernel.macho.trustcache"
M5_BUNDLE_DIR = HERE / "gpu-m5/bundle-out/NativeAdrenoMetal.bundle"
M5_TRUST_JSON = HERE / "gpu-m5/bundle-out/trust.json"
NATIVE_MALI_BUNDLE_DIR = HERE / "gpu-native-mali/bundle-out/NativeAdrenoMetal.bundle"
NATIVE_MALI_TRUST_JSON = HERE / "gpu-native-mali/bundle-out/trust.json"
DBR_PATH = HERE / "ipados27-data-seed-64g.dbr"
VROOT_PATH = HERE / "ipados27-root-policies.bin"
DTS_SRC = STAGE2_DIR / "tb375fc-ipados27.dts"

WIN_SIZE = 0x1E9600000
EXCLUDED_SLOTS = 64

sys.path.insert(0, str(UPSTREAM / "scripts"))
from unixnu import devicetree  # noqa: E402

_orig_hardware_properties = devicetree.hardware_properties


def _hardware_properties_with_aapl_phandle(entry, handles, base=0):
    props = _orig_hardware_properties(entry, handles, base)
    for key in ("phandle", "linux,phandle"):
        if key in entry.properties:
            handle = entry.scalar(key)
            if handle and not any(k == "AAPL,phandle" for k, _ in props):
                props.append(("AAPL,phandle", struct.pack("<I", handle)))
            break
    return props


devicetree.hardware_properties = _hardware_properties_with_aapl_phandle


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def imported(path: Path, name: str):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def mcopy(img: Path, src, dst):
    subprocess.run([str(MTOOLS / "mcopy"), "-o", "-i", str(img), str(src), str(dst)], check=True)


def mmd(img: Path, path: str):
    subprocess.run([str(MTOOLS / "mmd"), "-i", str(img), path], check=True)


def lzma_compress_explicit(raw: bytes, dict_size: int = 1 << 20) -> bytes:
    stream = lzma.compress(
        raw,
        format=lzma.FORMAT_ALONE,
        filters=[{"id": lzma.FILTER_LZMA1, "dict_size": dict_size, "lc": 3, "lp": 0, "pb": 2}],
    )
    out = stream[:5] + struct.pack("<Q", len(raw)) + stream[13:]
    assert struct.unpack("<BIQ", out[:13]) == (0x5D, dict_size, len(raw))
    assert lzma.decompress(out, format=lzma.FORMAT_ALONE) == raw
    return out


def dump_adt_nodes(buf: bytes, pos: int = 0, path: str = ""):
    nprop, nch = struct.unpack_from("<II", buf, pos)
    pos += 8
    props = {}
    for _ in range(nprop):
        k = buf[pos : pos + 32].split(b"\x00", 1)[0].decode("latin1")
        pos += 32
        plen = struct.unpack_from("<I", buf, pos)[0] & 0x7FFFFFFF
        pos += 4
        v = buf[pos : pos + plen]
        pos += (plen + 3) & ~3
        props[k] = v
    name = props.get("name", b"?").rstrip(b"\x00").decode("latin1")
    cur = f"{path}/{name}" if path else f"/{name}"
    out = {cur: props}
    for _ in range(nch):
        pos, child = dump_adt_nodes(buf, pos, cur)
        out.update(child)
    return pos, out


def compute_owner_boot_manifest_hash() -> bytes:
    """Compute exact 48-byte VerifiedRoot.OwnerBootSet.v1 digest matching IOKitBSDInit.cpp."""
    def env_sha384(role: str) -> bytes:
        h = hashlib.sha384()
        h.update((HERE / "policies" / role / "manifest.header.bin").read_bytes())
        with (HERE / "policies" / role / "hashes.bin").open("rb") as f:
            while chunk := f.read(4 << 20):
                h.update(chunk)
        return h.digest()

    os_env = env_sha384("OS")
    sys_env = env_sha384("SystemOS")
    bmh = hashlib.sha384()
    bmh.update(b"VerifiedRoot.OwnerBootSet.v1\x00")
    bmh.update(b"\x01")
    bmh.update(os_env)
    bmh.update(b"\x02")
    bmh.update(sys_env)
    digest = bmh.digest()
    assert len(digest) == 48
    return digest


def build_m2d_adt(os_uuid: str, boot_manifest_hash: bytes) -> bytes:
    print("[1/5] Building M2-D 7.03 GiB ADT (PackedRAMDisk + RootPolicies + boot-manifest-hash + E/P clusters)...", flush=True)
    dtb = HERE / "tb375fc-ipados27.dtb"
    subprocess.run([str(DTC), "-I", "dts", "-O", "dtb", "-i", str(MT6897_DTS_DIR), "-o", str(dtb), str(DTS_SRC)], check=True)

    profile = tomllib.loads((UPSTREAM / "profiles/os/ipados-27.0.1-24A446/profile.toml").read_text())
    adt_cfg = json.loads(json.dumps(profile["adt"]))
    adt_cfg.setdefault("defaults", {}).setdefault("u32", {})["vmm-present"] = 1
    adt_cfg.setdefault("defaults", {}).setdefault("u32", {})["sleep-disabled"] = 1
    adt_cfg.setdefault("defaults", {}).setdefault("u32", {})["kern.maxvnodes"] = 66560
    adt_cfg.setdefault("chosen", {}).setdefault("u32", {})["kernel-ctrr-to-be-enabled"] = 0
    adt_cfg.setdefault("chosen", {}).setdefault("u32", {})["display-scale"] = 2
    adt_cfg.setdefault("chosen", {}).setdefault("u32", {})["display-rotation"] = 270
    adt_cfg.setdefault("chosen", {}).setdefault("bytes", {})["boot-manifest-hash"] = boot_manifest_hash.hex()
    prod_str = adt_cfg.setdefault("product", {}).setdefault("string", {})
    prod_str.setdefault("product-name", "iPad Pro (13-inch)")
    prod_str.setdefault("product-description", "iPad Pro (13-inch)")
    prod_str.setdefault("artwork-device-idiom", "pad")
    prod_str["artwork-display-gamut"] = "sRGB"
    prod_str["ideal-screen-colorspace"] = "sRGB"
    prod_u32 = adt_cfg.setdefault("product", {}).setdefault("u32", {})
    prod_u32["artwork-scale-factor"] = 2
    prod_u32.pop("artwork-device-subtype", None)
    prod_u32["oled-display"] = 0
    prod_u32["thin-bezel"] = 1
    prod_u32["supports-apple-pencil"] = 1

    config = {
        "adt": adt_cfg,
        "payload": {
            "dram_size": "0x200000000",
            "adt": {
                "chip_id": "0x8142",
                "owned_memory_size": "0x10000000",
                "root_match_volume_uuid": os_uuid,
                "packed_data_ramdisk": True,
                "persistent_data": True,
            },
        },
    }
    base_adt = devicetree.generate(
        dtb, config, unique_chip_id="0x893b0ec13e50", data=True, trust=True, root_policies=True
    )

    adt_helpers = imported(ADT_HELPERS_PY, "adt_helpers")
    tree, end = adt_helpers.parse(base_adt)
    assert end == len(base_adt)

    # Set Tier-3 7.03 GiB memory window + 64 excluded slots + exact OwnerBootSet.v1 boot-manifest-hash
    ch_idx = next(i for i, c in enumerate(tree[1]) if dict(c[0]).get("name", b"").rstrip(b"\0") == b"chosen")
    ch_props = [
        (k, v) for k, v in tree[1][ch_idx][0]
        if k not in ("darwinboot-memory-size", "darwinboot-memory-excluded", "boot-manifest-hash")
    ]
    ch_props.append(("boot-manifest-hash", boot_manifest_hash))
    ch_props.append(("mac-address-wifi0", bytes([0x02, 0x37, 0x5F, 0xC0, 0x00, 0x01])))
    ch_props.append(("mac-address-bluetooth0", bytes([0x02, 0x37, 0x5F, 0xC0, 0x00, 0x02])))
    ch_props.append(("darwinboot-memory-size", struct.pack("<Q", WIN_SIZE)))
    ch_props.append(("darwinboot-memory-excluded", bytes(EXCLUDED_SLOTS * 16)))
    # Ensure PackedRAMDisk, GpuAddon & RootPolicies exist in /chosen/memory-map
    ch_children = list(tree[1][ch_idx][1])
    mm_idx = next(i for i, c in enumerate(ch_children) if dict(c[0]).get("name", b"").rstrip(b"\0") == b"memory-map")
    mm_props = [(k, v) for k, v in ch_children[mm_idx][0] if k not in ("RAMDisk", "PackedRAMDisk", "GpuAddon", "RootPolicies")]
    mm_props.append(("PackedRAMDisk", bytes(16)))
    mm_props.append(("GpuAddon", bytes(16)))
    mm_props.append(("RootPolicies", bytes(16)))
    ch_children[mm_idx] = (mm_props, ch_children[mm_idx][1])
    tree[1][ch_idx] = (ch_props, ch_children)

    # Heterogeneous E/P cluster tags (cpu0..3 = E A510, cpu4..7 = P A715)
    c_idx = next(i for i, c in enumerate(tree[1]) if dict(c[0]).get("name", b"").rstrip(b"\0") == b"cpus")
    new_cpus = []
    for child in tree[1][c_idx][1]:
        cname = dict(child[0]).get("name", b"").rstrip(b"\0").decode()
        cprops = [(k, v) for k, v in child[0] if k != "cluster-type"]
        if cname in ("cpu0", "cpu1", "cpu2", "cpu3"):
            cprops.append(("cluster-type", struct.pack("<I", ord("E"))))
        elif cname in ("cpu4", "cpu5", "cpu6", "cpu7"):
            cprops.append(("cluster-type", struct.pack("<I", ord("P"))))
        new_cpus.append((cprops, child[1]))
    tree[1][c_idx] = (tree[1][c_idx][0], new_cpus)

    # IOMobileFramebuffer.framework (___iomfb_populate_all_display_infos_block_invoke) walks
    # IODeviceTree:/arm-io children and counts device_type=="display-subsystem" into s_number_display_pipes.
    # Without /arm-io/disp0, backboardd enumerates 0 displays and SpringBoard traps on [displays count] > 0!
    armio_idx = next(i for i, c in enumerate(tree[1]) if dict(c[0]).get("name", b"").rstrip(b"\0") == b"arm-io")
    armio_children = list(tree[1][armio_idx][1])
    if not any(dict(ch[0]).get("name", b"").rstrip(b"\0") == b"disp0" for ch in armio_children):
        armio_children.append((
            [
                ("name", b"disp0\x00"),
                ("device_type", b"display-subsystem\x00"),
                ("compatible", b"tb375fc,display\x00"),
            ],
            [],
        ))
    # Stock 24A446 com.apple.wifid.plist gates on _LimitLoadToDeviceTree: ['wlan', ...]
    if not any(dict(ch[0]).get("name", b"").rstrip(b"\0") == b"wlan" for ch in armio_children):
        armio_children.append((
            [
                ("name", b"wlan\x00"),
                ("device_type", b"wlan\x00"),
                ("compatible", b"tb375fc,wlan\x00"),
                ("local-mac-address", bytes([0x02, 0x37, 0x5F, 0xC0, 0x00, 0x01])),
            ],
            [],
        ))
    if not any(dict(ch[0]).get("name", b"").rstrip(b"\0") == b"bluetooth" for ch in armio_children):
        armio_children.append((
            [
                ("name", b"bluetooth\x00"),
                ("device_type", b"bluetooth\x00"),
                ("compatible", b"mediatek,mt6897-bt\x00"),
                ("transport-encoding", struct.pack("<I", 1)),
                ("transport-speed", struct.pack("<I", 3200000)),
                ("local-mac-address", bytes([0x02, 0x37, 0x5F, 0xC0, 0x00, 0x02])),
                ("status", b"okay\x00"),
            ],
            [],
        ))
    tree[1][armio_idx] = (tree[1][armio_idx][0], armio_children)

    # Full-screen gesture iPadOS 27 identity (/buttons without 'menu', home-button-type = 2):
    # SpringBoard reads BSPlatform homeButtonType == 2 to enable bottom Home Indicator bar,
    # bottom-up Home/App Switcher/Stage Manager gestures, top-right Control Center, and side-back!
    if not any(dict(c[0]).get("name", b"").rstrip(b"\0") == b"buttons" for c in tree[1]):
        tree[1].append((
            [
                ("name", b"buttons\x00"),
                ("compatible", b"buttons\x00"),
                ("device_type", b"buttons\x00"),
                ("button-names", b"hold\x00voldown\x00volup\x00"),
                ("home-button-type", struct.pack("<I", 2)),
            ],
            [],
        ))

    adt = adt_helpers.encode(tree)
    assert b"ephemeral-storage" not in adt, "ADT must NOT contain ephemeral-storage (breaks datamigrator & PosterBoard!)"
    adt_path = HERE / "kernel.macho.adt"
    adt_path.write_bytes(adt)
    print(f"      PASS: {adt_path.name} ({len(adt):,} B, sha256={sha256(adt)[:16]}...)", flush=True)
    return adt


def build_xnulz(vol_size: int, kernel_off: int, kernel_size: int, adt_off: int, adt_size: int, boot_args: str) -> Path:
    print("[2/5] Building M2-D XnuLz.efi with measured Layout.h & boot-args...", flush=True)
    build_root = HERE / "xnulz-build"
    if build_root.exists():
        shutil.rmtree(build_root)
    (build_root / "Conf").mkdir(parents=True)
    for cfg in ("build_rule.txt", "target.txt", "tools_def.txt"):
        shutil.copy2(STAGE1_XNULZ / "Conf" / cfg, build_root / "Conf" / cfg)
    shutil.copytree(STAGE1_XNULZ / "XnuLzPkg", build_root / "XnuLzPkg")

    (build_root / "XnuLzPkg/Application/XnuLz/Layout.h").write_text(
        "// FAT layout for the iPadOS 27.0.1 (24A446) TB375FC M2-D full root payload.\n"
        "#ifndef XNULZ_LAYOUT_H_\n"
        "#define XNULZ_LAYOUT_H_\n"
        f"#define KNULZ_VOLUME_SIZE {vol_size}ULL\n"
        f"#define KNULZ_KERNEL_OFF  {kernel_off}ULL\n"
        f"#define KNULZ_KERNEL_SIZE {kernel_size}ULL\n"
        f"#define KNULZ_ADT_OFF     {adt_off}ULL\n"
        f"#define KNULZ_ADT_SIZE    {adt_size}ULL\n"
        "#endif\n"
    )
    xnulz_c = build_root / "XnuLzPkg/Application/XnuLz/XnuLz.c"
    src = xnulz_c.read_text()
    old_args = '#define XNULZ_KERNEL_ARGS    L"-v serial=3 timebase-hz=24000000 keepsyms=1 use_contiguous_hint=0"'
    assert old_args in src
    src = src.replace(old_args, f'#define XNULZ_KERNEL_ARGS    L"{boot_args}"', 1)
    src = src.replace(
        'Print (L"\\nXNULZ: TB375FC iPadOS27 XNU preloader start\\n");',
        'Print (L"\\nXNULZ: TB375FC iPadOS27 M2-D (Verified OS+SystemOS + 64G Persist Data) start\\n");',
        1,
    )
    xnulz_c.write_text(src)

    env = dict(os.environ)
    env["PATH"] = f"{LLVM_X64_BIN}:{UEFI_TREE / 'BaseTools/BinWrappers/PosixLike'}:{env.get('PATH', '')}"
    env["WORKSPACE"] = str(build_root)
    env["PACKAGES_PATH"] = f"{build_root}:{UEFI_TREE}"
    env["EDK_TOOLS_PATH"] = str(UEFI_TREE / "BaseTools")
    env["CONF_PATH"] = str(build_root / "Conf")
    env["PYTHON_COMMAND"] = str(VENV_PY)

    with (build_root / "build-xnulz.log").open("w") as logf:
        subprocess.run(
            ["build", "-a", "AARCH64", "-t", "CLANGPDB", "-b", "RELEASE", "-p", "XnuLzPkg/XnuLzPkg.dsc"],
            cwd=build_root, env=env, stdout=logf, stderr=subprocess.STDOUT, check=True,
        )
    dst = HERE / "XnuLz.efi"
    shutil.copy2(build_root / "Build/XnuLzPkg/RELEASE_CLANGPDB/AARCH64/XnuLz.efi", dst)
    assert (boot_args + "\0").encode("utf-16le") in dst.read_bytes()
    print(f"      PASS: {dst.name} ({dst.stat().st_size:,} B)", flush=True)
    return dst


def verify_all_with_darwinboot_c(kernel: bytes, adt: bytes, tc: bytes, dbr: bytes, gpuaddon: bytes, vroot: bytes) -> dict:
    source = (DARWINBOOT_DRV / "DarwinBoot.c").read_text()
    parse_kernel_src = source[source.index("STATIC\nEFI_STATUS\nParseKernelHeader (") : source.index("STATIC\nEFI_STATUS\nGetMap (")]
    place_image_src = source[source.index("STATIC\nVOID\nPlaceImage (") : source.index("STATIC\nBOOLEAN\nFindOutsideTable (")]

    c_src = (
        """
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "WindowSize.h"
#define DARWIN_INPUT_COUNT 2
#define DARWIN_INPUT_RECORD_SIZE 32
typedef uint8_t UINT8; typedef uint32_t UINT32; typedef uint64_t UINT64;
typedef size_t UINTN; typedef int BOOLEAN; typedef char CHAR8; typedef uint64_t EFI_STATUS;
#define STATIC static
#define CONST const
#define VOID void
#define TRUE 1
#define FALSE 0
#define MAX_UINTN SIZE_MAX
#define MAX_UINT64 UINT64_MAX
#define EFI_SUCCESS 0ULL
#define EFI_LOAD_ERROR 1ULL
#define EFI_UNSUPPORTED 3ULL
#define EFI_ERROR(x) ((x) != 0)
#define EFI_PAGE_SIZE 4096ULL
#define EFI_PAGE_MASK 4095ULL
#define SIZE_16KB (16ULL << 10)
#define SIZE_2MB (2ULL << 20)
#define SIZE_256MB (256ULL << 20)
#define WINDOW_SIZE SIZE_256MB
#define BLOCK_SIZE SIZE_2MB
#define MAX_SEGMENTS 64
#define ALIGN_VALUE(a,b) (((a)+(b)-1)&~((b)-1))
#define MIN(a,b) (((a)<(b))?(a):(b))
#define MAX(a,b) (((a)>(b))?(a):(b))
#define AsciiStrCmp strcmp
#define CompareMem memcmp
#define CopyMem memcpy
#define ZeroMem(p,n) memset((p),0,(n))
static const void *ScanMem8(const void *p, size_t n, int v) { return memchr(p, v, n); }
static BOOLEAN IsZeroBuffer(const void *p, size_t n) { const UINT8 *b = p; while (n--) { if (*b++) return FALSE; } return TRUE; }
static UINT32 ReadUnaligned32(const UINT32 *p) { UINT32 v; memcpy(&v, p, 4); return v; }
static UINT64 ReadUnaligned64(const UINT64 *p) { UINT64 v; memcpy(&v, p, 8); return v; }
static UINT32 U32(const void *p) { UINT32 v; memcpy(&v, p, 4); return v; }
static UINT64 U64(const void *p) { UINT64 v; memcpy(&v, p, 8); return v; }
#include "PackedRamdisk.h"

typedef struct { UINT64 Address, Size, FileOffset, FileSize; UINT32 Protection; } SEGMENT;
typedef struct { SEGMENT Segments[MAX_SEGMENTS]; UINTN Count; UINT64 Base, End, Entry; } KERNEL;
typedef struct { UINT64 Args, Tree, Ramdisk, TrustCache, Addon, Policy, Used; } LAYOUT;
"""
        + parse_kernel_src
        + "\n"
        + place_image_src
        + """
int full_check_m2d(
    const UINT8 *k, UINTN k_sz,
    const UINT8 *adt, UINTN adt_sz,
    const UINT8 *tc, UINTN tc_sz,
    const UINT8 *dbr, UINTN dbr_sz,
    const UINT8 *ad, UINTN ad_sz,
    const UINT8 *pol, UINTN pol_sz,
    UINT64 *out_vals
) {
    KERNEL kern;
    if (ParseKernel(k, k_sz, &kern) != EFI_SUCCESS) return -1;
    UINTN at = 0, rd_off = MAX_UINTN, tc_off = MAX_UINTN, ad_off = MAX_UINTN, pol_off = MAX_UINTN;
    UINTN ex_off = MAX_UINTN, ex_cap = 0, in_off = MAX_UINTN;
    UINT64 win = 0;
    BOOLEAN keep_packed = FALSE;
    if (!AdtNode(adt, adt_sz, &at, 0, 3, &rd_off, &tc_off, &ad_off, &pol_off, &win, &keep_packed, &ex_off, &ex_cap, &in_off) || at != adt_sz) return -2;
    if (win != 0x1E9600000ULL) return -9;
    if (ex_off == MAX_UINTN || ex_cap != 64) return -10;
    if (rd_off == MAX_UINTN || tc_off == MAX_UINTN || ad_off == MAX_UINTN || pol_off == MAX_UINTN || !keep_packed) return -3;
    if (!ValidTrustCaches(tc, tc_sz)) return -4;
    UINTN rd_exp = 0;
    BOOLEAN rd_packed = FALSE;
    if (!RamdiskLayout(dbr, dbr_sz, &rd_exp, &rd_packed) || !rd_packed) return -5;
    if (ad_sz < 24 || memcmp(ad, "NGPUADD2", 8) != 0 || U64(ad + 16) != ad_sz) return -12;
    if (pol_sz < 32 || memcmp(pol, "VROOTB01", 8) != 0) return -11;
    UINTN rd_bytes = ALIGN_VALUE(dbr_sz, EFI_PAGE_SIZE);
    UINTN ad_bytes = ALIGN_VALUE(ad_sz, EFI_PAGE_SIZE);
    UINTN pol_bytes = ALIGN_VALUE(pol_sz, EFI_PAGE_SIZE);
    LAYOUT layout;
    PlaceImage(0x80000000ULL + (kern.Base & (BLOCK_SIZE - 1)), &kern, adt_sz, rd_bytes, tc_sz, ad_bytes, pol_bytes, &layout);
    if (layout.Used > win - BLOCK_SIZE) return -6;
    out_vals[0] = kern.Base;
    out_vals[1] = kern.End;
    out_vals[2] = kern.Entry;
    out_vals[3] = win;
    out_vals[4] = rd_exp;
    out_vals[5] = layout.Used;
    out_vals[6] = rd_off;
    out_vals[7] = tc_off;
    out_vals[8] = pol_off;
    out_vals[9] = ad_off;
    return 1;
}
"""
    )
    with tempfile.TemporaryDirectory(prefix="darwinboot-m2d-check-", dir=str(HERE)) as td:
        work = Path(td)
        (work / "full.c").write_text(c_src)
        subprocess.run(
            ["clang", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-shared", "-fPIC", "-I", str(DARWINBOOT_DRV), str(work / "full.c"), "-o", str(work / "full.dylib")],
            check=True,
        )
        lib = ctypes.CDLL(str(work / "full.dylib"))
        lib.full_check_m2d.argtypes = [
            ctypes.c_char_p, ctypes.c_size_t,
            ctypes.c_char_p, ctypes.c_size_t,
            ctypes.c_char_p, ctypes.c_size_t,
            ctypes.c_char_p, ctypes.c_size_t,
            ctypes.c_char_p, ctypes.c_size_t,
            ctypes.c_char_p, ctypes.c_size_t,
            ctypes.POINTER(ctypes.c_uint64),
        ]
        lib.full_check_m2d.restype = ctypes.c_int
        vals = (ctypes.c_uint64 * 10)()
        rc = lib.full_check_m2d(kernel, len(kernel), adt, len(adt), tc, len(tc), dbr, len(dbr), gpuaddon, len(gpuaddon), vroot, len(vroot), vals)
        assert rc == 1, f"DarwinBoot M2-D C validation failed with rc={rc}"
        return {
            "kernel_base": hex(vals[0]),
            "kernel_end": hex(vals[1]),
            "kernel_entry": hex(vals[2]),
            "window_hex": hex(vals[3]),
            "packed_ramdisk_logical_bytes": vals[4],
            "window_used_bytes": vals[5],
            "adt_packed_ramdisk_offset": vals[6],
            "adt_trustcache_offset": vals[7],
            "adt_root_policies_offset": vals[8],
            "adt_gpu_addon_offset": vals[9],
        }


def build_m5_gpu_addon(gpu_stack: str = "m2v") -> Path:
    bundle_dir = NATIVE_MALI_BUNDLE_DIR if gpu_stack == "native-mali" else M5_BUNDLE_DIR
    assert (bundle_dir / "NativeAdrenoMetal").is_file(), f"Missing {bundle_dir}/NativeAdrenoMetal"
    if gpu_stack == "native-mali":
        assert not (bundle_dir / "libvulkan_panfrost.dylib").exists(), "native-mali must NOT ship libvulkan_panfrost.dylib!"
    else:
        assert (bundle_dir / "libvulkan_panfrost.dylib").is_file(), f"Missing {bundle_dir}/libvulkan_panfrost.dylib"
    files = []
    for p in sorted(x for x in bundle_dir.rglob("*") if x.is_file()):
        rel = p.relative_to(bundle_dir).as_posix()
        mode = 0o755 if p.name in ("NativeAdrenoMetal", "libvulkan_panfrost.dylib") else 0o644
        files.append((f"addons/NativeAdrenoMetal.bundle/{rel}", mode, p.read_bytes()))
    files.append(("addons/NativeAdrenoMetal.publish", 0o644, b"1\n"))
    for src_dir, dst_prefix in (
        (HERE / "gpu-m5/wallpaper-bg", "wallpaper"),
        (HERE / "gpu-m5/wallpaper-floating", "wallpaper-floating"),
    ):
        assert src_dir.is_dir(), f"Missing wallpaper overlay dir {src_dir}"
        for p in sorted(x for x in src_dir.rglob("*") if x.is_file()):
            rel = p.relative_to(src_dir).as_posix()
            files.append((f"{dst_prefix}/{rel}", 0o644, p.read_bytes()))
    ipa_bin = HERE / "ipa-installer/tb375fc-ipa-install"
    if ipa_bin.is_file():
        files.append(("preboot/Cryptexes/App/usr/libexec/webinspectord", 0o755, ipa_bin.read_bytes()))
    aud_hal_dir = HERE / "audio-m9/hal-out/Tb375fcAudio.driver"
    if aud_hal_dir.is_dir():
        for p in sorted(x for x in aud_hal_dir.rglob("*") if x.is_file()):
            rel = p.relative_to(aud_hal_dir).as_posix()
            mode = 0o755 if p.name == "ShengAudio" else 0o644
            files.append((f"audio/ShengAudio.driver/{rel}", mode, p.read_bytes()))
    body = b""
    for name, mode, data in files:
        enc = name.encode() + b"\x00"
        assert len(enc) <= 160 and ".." not in name.split("/") and not name.startswith("/")
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(enc), mode, len(data), len(packed))
        body += enc + bytes(-len(enc) % 8)
        body += packed + bytes(-len(packed) % 8)
    blob = b"NGPUADD2" + struct.pack("<IIQ", len(files), 0, 24 + len(body)) + body
    out = HERE / "kernel.macho.gpuaddon"
    out.write_bytes(blob)
    print(f"      Built {out.name} ({gpu_stack}): {len(files)} files, {len(blob):,} B (compressed NGPUADD2)", flush=True)
    return out


def build_m5_trustcache(gpu_stack: str = "m2v") -> Path:
    trust_json = NATIVE_MALI_TRUST_JSON if gpu_stack == "native-mali" else M5_TRUST_JSON
    trust = json.loads(trust_json.read_text())
    hashes = [trust["bundle_cdhash"]]
    if "panvk_cdhash" in trust:
        hashes.append(trust["panvk_cdhash"])
    ipa_meta = HERE / "ipa-installer/build.json"
    if ipa_meta.is_file():
        hashes.append(json.loads(ipa_meta.read_text())["cdhash"])
    appsync_rep_p = HERE / "appsync-24a446/out/report.json"
    if appsync_rep_p.is_file():
        appsync_rep = json.loads(appsync_rep_p.read_text())
        for info in appsync_rep.get("files", {}).values():
            hashes.append(info["cdhash"])
    appos_tc = HERE / "cryptex-appos-cdhashes.json"
    if appos_tc.is_file():
        hashes.extend(json.loads(appos_tc.read_text()))
    bt_tc = HERE / "bt-m8/bt-trust.json"
    if bt_tc.is_file():
        hashes.extend(json.loads(bt_tc.read_text()).get("cdhashes", []))
    aud_tc = HERE / "audio-m9/hal-out/trust.json"
    if aud_tc.is_file():
        hashes.append(json.loads(aud_tc.read_text())["cdhash"])
    out = HERE / "kernel.macho.trustcache"
    subprocess.run(
        [sys.executable, str(UPSTREAM / "scripts/trust-append-module.py"), str(BASE_TC_PATH), str(out), *hashes],
        check=True,
    )
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data-persist", type=int, choices=(0, 1, 2), default=2)
    parser.add_argument("--rotation-hid", action="store_true", help="enable the TB375FC manual orientation sensor")
    parser.add_argument("--gpu-stack", choices=("m2v", "native-mali"), default="m2v",
                        help="GPU runtime stack: m2v (Run 33h preserved default) or native-mali (NativeMetal-on-Mali-G615)")
    parser.add_argument("--kernel-path", type=Path, default=None, help="optional override path for kernel.macho")
    parser.add_argument("--out-img", type=Path, default=None, help="optional override path for output vendor_boot_a image")
    args = parser.parse_args()

    boot_args = (
        "serial=3 debug=0x14e timebase-hz=24000000 keepsyms=1 wdt=-1 "
        "use_contiguous_hint=0 kt_fixed_zones=120 -no_slto_panic "
        "sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 "
        "validation_disables=0x11040 timeouts_are_fatal=0 "
        f"smp=1 native-aes=1 aks=1 aicr=2500 data-persist={args.data_persist} "
        "owner-dataprotect=1 vm_compressor=2 vm_compression_limit=524288 sheng-no-lc=1 cs_debug=1 "
        "wipe-fb=1 offline-legacy-retire=1 early-retire=0 vsync=120 vsync-fixed=1 ca-triple-buffer=1 mtk-zerocopy=1 backlight=1 "
        "touch=4 touch-log=0 buttons=1 mali=4 connsys=5 bt=1 audio=1 sheng-gpu-addon=1 sheng-fb-bgra=1 sheng-staged-apps=1 "
        "appsync=1 init-orient=3"
    )
    if args.rotation_hid:
        boot_args += " rotation-hid=1"
    assert len(boot_args) < 640, f"boot_args too long: {len(boot_args)}"

    os_uuid = json.loads((HERE / "policies/OS/verification.json").read_text())["volume_uuid"]
    boot_manifest_hash = compute_owner_boot_manifest_hash()
    print(f"      Computed OwnerBootSet.v1 boot-manifest-hash: {boot_manifest_hash.hex()}", flush=True)
    tc_path = build_m5_trustcache(args.gpu_stack)
    addon_path = build_m5_gpu_addon(args.gpu_stack)

    kernel_src = args.kernel_path if args.kernel_path is not None else KERNEL_PATH
    kernel = kernel_src.read_bytes()
    tc = tc_path.read_bytes()
    gpuaddon = addon_path.read_bytes()
    dbr = DBR_PATH.read_bytes()
    vroot = VROOT_PATH.read_bytes()
    adt = build_m2d_adt(os_uuid, boot_manifest_hash)
    adt_path = HERE / "kernel.macho.adt"

    need = len(kernel) + len(adt) + len(tc) + len(gpuaddon) + len(dbr) + len(vroot) + (32 << 20)
    vol_size = max(160 << 20, ((need + (16 << 20) - 1) // (16 << 20)) * (16 << 20))
    inner_path = HERE / "inner.img"
    inner_path.write_bytes(bytes(vol_size))
    subprocess.run([str(MTOOLS / "mformat"), "-i", str(inner_path), "-v", "TB375FCXNU", "::"], check=True)
    mmd(inner_path, "::/EFI")
    mmd(inner_path, "::/EFI/UniXNU")
    mcopy(inner_path, kernel_src, "::/EFI/UniXNU/kernel.macho")
    mcopy(inner_path, adt_path, "::/EFI/UniXNU/kernel.macho.adt")
    mcopy(inner_path, tc_path, "::/EFI/UniXNU/kernel.macho.trustcache")
    mcopy(inner_path, addon_path, "::/EFI/UniXNU/kernel.macho.gpuaddon")
    mcopy(inner_path, DBR_PATH, "::/EFI/UniXNU/md0-test.dbr")
    mcopy(inner_path, VROOT_PATH, "::/EFI/UniXNU/kernel.macho.vroot")

    inner = bytearray(inner_path.read_bytes())
    kernel_off = inner.find(kernel)
    assert kernel_off > 0 and inner.find(kernel, kernel_off + 1) == -1
    adt_off = inner.find(adt)
    assert adt_off > 0 and inner.find(adt, adt_off + 1) == -1

    xnulz_efi = build_xnulz(vol_size, kernel_off, len(kernel), adt_off, len(adt), boot_args)
    xnulz = xnulz_efi.read_bytes()

    darwinboot_local = HERE / "DarwinBoot.efi"
    shutil.copy2(DARWINBOOT_EFI_SRC, darwinboot_local)
    darwinboot = darwinboot_local.read_bytes()

    inner[kernel_off : kernel_off + len(kernel)] = bytes(len(kernel))
    inner_zero_bytes = bytes(inner)

    print("[3/5] Compressing fatpart.lzma & kernel.lzma + verifying with UEFI-identical LzmaDec.c...", flush=True)
    fatpart_lzma = lzma_compress_explicit(inner_zero_bytes, 1 << 20)
    kernel_lzma = lzma_compress_explicit(kernel, 1 << 20)
    (HERE / "fatpart.lzma").write_bytes(fatpart_lzma)
    (HERE / "kernel.lzma").write_bytes(kernel_lzma)

    decoder_dir = HERE / "xnulz-build/XnuLzPkg/Application/XnuLz/Lzma/Sdk/C"
    verifier = HERE / "verify_lzmadec"
    subprocess.run(
        ["xcrun", "clang", "-O2", "-I", str(decoder_dir), str(VERIFY_LZMA_C), str(decoder_dir / "LzmaDec.c"), "-o", str(verifier)],
        check=True,
    )
    for lz_path, expected, label in ((HERE / "kernel.lzma", kernel, "kernel.lzma"), (HERE / "fatpart.lzma", inner_zero_bytes, "fatpart.lzma")):
        dec_out = HERE / f"verify-{label}.raw"
        subprocess.run([str(verifier), str(lz_path), str(dec_out)], check=True, stdout=subprocess.DEVNULL)
        assert dec_out.read_bytes() == expected
        dec_out.unlink()

    print("[4/5] Packing outer FAT16 + vendor_boot_a-ipados27-m2d.img...", flush=True)
    cfg_text = f"""version = 1

[boot]
timeout = 3

[ui]
title = "TB375FC iPadOS 27.0.1 - M2-D Full Verified Root"

[[entry]]
id = "xnu"
title = "iPadOS 27.0.1 (24A446) - Full OS + SystemOS + 64G Persist Data"
type = "efi"
path = "Payloads/XnuLz.efi"

[[entry]]
id = "reset"
title = "Restart"
type = "action"
action = "reset"

[[entry]]
id = "shutdown"
title = "Power off"
type = "action"
action = "shutdown"
"""
    cfg_path = HERE / "unixnu.toml"
    cfg_path.write_text(cfg_text)

    needed_bytes = len(xnulz) + len(darwinboot) + len(fatpart_lzma) + len(kernel_lzma) + len(cfg_text.encode())
    outer_mib = max(24, (needed_bytes + (3 << 20)) >> 20)
    assert outer_mib <= 35, f"outer_mib={outer_mib} MiB exceeds proven MT6897 LK vendor_boot ramdisk limit (<=35 MiB)!"
    outer_path = HERE / "payload.img"
    outer_path.write_bytes(bytes(outer_mib << 20))
    subprocess.run([str(MTOOLS / "mformat"), "-i", str(outer_path), "-v", "TB375FCESP", "::"], check=True)
    mmd(outer_path, "::/EFI")
    mmd(outer_path, "::/EFI/UniXNU")
    mmd(outer_path, "::/EFI/UniXNU/Payloads")
    mcopy(outer_path, cfg_path, "::/EFI/UniXNU/unixnu.toml")
    mcopy(outer_path, xnulz_efi, "::/EFI/UniXNU/Payloads/XnuLz.efi")
    mcopy(outer_path, darwinboot_local, "::/EFI/UniXNU/Payloads/DarwinBoot.efi")
    mcopy(outer_path, HERE / "fatpart.lzma", "::/EFI/UniXNU/Payloads/fatpart.lzma")
    mcopy(outer_path, HERE / "kernel.lzma", "::/EFI/UniXNU/Payloads/kernel.lzma")

    packer = imported(MACOS_BASE / "pack-vendor-fat.py", "pack_vendor")
    stock = STOCK_VENDOR_BOOT.read_bytes()
    fat = outer_path.read_bytes()
    img, report = packer.pack(stock, fat)
    assert len(img) == len(stock) == (64 << 20)
    out_img = args.out_img if args.out_img is not None else (HERE / "vendor_boot_a-ipados27-m2d.img")
    out_img.parent.mkdir(parents=True, exist_ok=True)
    out_img.write_bytes(img)

    print("[5/5] Full end-to-end readback + LzmaDec.c + DarwinBoot.c (keep_packed + RootPolicies) check...", flush=True)
    rb_dir = HERE / "readback"
    if rb_dir.exists():
        shutil.rmtree(rb_dir)
    rb_dir.mkdir()
    parts = packer.vendor_boot.parse(img)
    at = report["fat_offset_in_ramdisk"]
    rb_fat = parts["ramdisk"][at : at + len(fat)]
    assert rb_fat == fat
    rb_outer = rb_dir / "payload.img"
    rb_outer.write_bytes(rb_fat)
    for name in ("XnuLz.efi", "DarwinBoot.efi", "fatpart.lzma", "kernel.lzma"):
        mcopy(rb_outer, f"::/EFI/UniXNU/Payloads/{name}", rb_dir / name)

    rb_iz_p = rb_dir / "inner-zero.img"
    rb_k_p = rb_dir / "kernel-raw.macho"
    subprocess.run([str(verifier), str(rb_dir / "fatpart.lzma"), str(rb_iz_p)], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([str(verifier), str(rb_dir / "kernel.lzma"), str(rb_k_p)], check=True, stdout=subprocess.DEVNULL)
    rb_iz = rb_iz_p.read_bytes()
    rb_k = rb_k_p.read_bytes()
    assert rb_k == kernel
    rb_inner = rb_dir / "inner.img"
    rb_inner.write_bytes(rb_iz[:kernel_off] + rb_k + rb_iz[kernel_off + len(kernel) :])

    for fname in ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache", "kernel.macho.gpuaddon", "md0-test.dbr", "kernel.macho.vroot"):
        mcopy(inner_path if False else rb_inner, f"::/EFI/UniXNU/{fname}", rb_dir / fname)

    rb_adt = (rb_dir / "kernel.macho.adt").read_bytes()
    rb_tc = (rb_dir / "kernel.macho.trustcache").read_bytes()
    rb_ad = (rb_dir / "kernel.macho.gpuaddon").read_bytes()
    rb_dbr = (rb_dir / "md0-test.dbr").read_bytes()
    rb_vroot = (rb_dir / "kernel.macho.vroot").read_bytes()
    assert rb_adt == adt and rb_tc == tc and rb_ad == gpuaddon and rb_dbr == dbr and rb_vroot == vroot

    end_pos, nodes = dump_adt_nodes(rb_adt)
    assert end_pos == len(rb_adt)
    assert nodes["/device-tree/chosen"].get("boot-manifest-hash") == boot_manifest_hash
    assert "PackedRAMDisk" in nodes["/device-tree/chosen/memory-map"]
    assert "RAMDisk" not in nodes["/device-tree/chosen/memory-map"]
    assert "GpuAddon" in nodes["/device-tree/chosen/memory-map"]
    assert "RootPolicies" in nodes["/device-tree/chosen/memory-map"]

    db_layout = verify_all_with_darwinboot_c(rb_k, rb_adt, rb_tc, rb_dbr, rb_ad, rb_vroot)
    subprocess.run([str(VENV_PY), str(TEST_KERNEL_PARSER), str(rb_dir / "kernel.macho")], check=True)

    for p in (rb_iz_p, rb_k_p, rb_inner, rb_dir / "kernel.macho", inner_path):
        p.unlink(missing_ok=True)

    report.update(
        target="ipados-27.0.1-24A446",
        version="m2d-verified-root-64g-persist-v1",
        image_path=str(out_img),
        image_bytes=len(img),
        image_sha256=sha256(img),
        fat_mib=outer_mib,
        kernel_bytes=len(kernel),
        kernel_sha256=sha256(kernel),
        kernel_lzma_bytes=len(kernel_lzma),
        fatpart_lzma_bytes=len(fatpart_lzma),
        xnulz_boot_args=boot_args,
        data_persist_mode=args.data_persist,
        darwinboot_c_verification=db_layout,
        readback_verified=True,
        hardware_tested=False,
    )
    (HERE / "verification.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"PASS: M2-D {out_img.name} ({len(img):,} B, sha256={report['image_sha256'][:16]}...) FULL readback + DarwinBoot.c verified!", flush=True)


if __name__ == "__main__":
    main()

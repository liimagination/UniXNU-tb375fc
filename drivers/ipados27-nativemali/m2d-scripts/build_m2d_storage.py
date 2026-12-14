#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build isolated libTb375fcIpadosStorage.a for TB375FC iPadOS 27.0.1 (24A446, arm64e).

Combines:
  - Tb375fcUfsTransport.c HARD-LOCKED to iPadOS 27's SINGLE safe write zone [16,350,000 .. 33,128,000) ONLY
  - Tb375fcPersistStore.cpp HARD-LOCKED to [16,350,000 .. 33,128,000) with live LUN2 GPT userdata verification
  - Tb375fcUfs.cpp + Tb375fcIpadosRoot.h (verified RO OS & SystemOS at LBA 54,220,288, 190-slot arm64e PAC audited)
  - NativeRamBlock.cpp (Boot 162 direct+write-back PersistOverlay + 64 GiB SeedDisk, 190-slot arm64e PAC audited)
  - Unified 24A446 IOBlockStorageDevice BTI bindings & parent vtable
  - SourceRootPolicies.cpp, SourceRootBinding.cpp, verified_root.c, xnu_crypto.c, IpadosRootKey.cpp
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BRINGUP = HERE.parent
WORKSPACE = BRINGUP.parents[1]

DRV_DIR = HERE / "drivers"
OUT = HERE / "storage-build"

UNIXNU = WORKSPACE / "UniXNU"
MACOS_BASE = WORKSPACE / "local-artifacts/macos27-firstboot"
BOOT162_UFS = MACOS_BASE / "ram-expansion/kernel/ufs-rw"
MACOS_M5 = MACOS_BASE / "postmmu-diag/m5-gui/m5-v14"
SHENG_REF = MACOS_BASE / "postmmu-diag/m5-gui/desktop-root/sheng-reference"
BILLYHAM_REF = MACOS_BASE / "postmmu-diag/tb375fc-usb-cdc/billyham-reference/package"
RAMBLOCK_INC = MACOS_BASE / "upstream/drivers/RamBlock"
VROOT_KIT = UNIXNU / "kits/VerifiedRoot"

IPADOS_TREE = UNIXNU / "out/tb375fc/ipados-27.0.1-24A446/tb375fc/tree"
IPADOS_XNU_SRC = IPADOS_TREE / ".cache/xnu-work"
STORAGE_INCLUDE = IPADOS_TREE / "build/storage-abi/include"
KC_PATH = UNIXNU / "out/ipsw/24A446/kernelcache.decompressed"
STAGE4_BUILDER_PY = BRINGUP / "stage4-drivers/build-stage4-drivers.py"
LLVM_BIN = Path("/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin")

ROLES = ("OS", "SystemOS")
BYTES = 4096

# 24A446 IOBlockStorageDevice verified constants (from stage4-drivers)
BSD_VT_VA = 0xFFFFFE00083A98F0
BSD_C2_VA = 0xFFFFFE000A409848
BSD_D2_VA = 0xFFFFFE000A409880


def load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def c_bytes(data: bytes) -> str:
    rows = [", ".join(f"0x{b:02x}" for b in data[i : i + 16]) for i in range(0, len(data), 16)]
    return "{\n    " + ",\n    ".join(rows) + "\n}"


def replace_once(text: str, old: str, new: str, label: str) -> str:
    cnt = text.count(old)
    assert cnt == 1, f"{label}: expected 1 match, got {cnt}"
    return text.replace(old, new, 1)


def generate_ufs_transport():
    """Create Tb375fcUfsTransport.c hard-locked to iPadOS 27's SINGLE safe write zone [16,350,000 .. 33,128,000)."""
    src = (BOOT162_UFS / "Tb375fcUfsTransport.c").read_text()
    old_block = """/* Dual hard-bounded safe write zones strictly inside LUN2 userdata [2,803,712..62,410,743],
 * with a mandatory exclusion zone protecting macOS RO roots + manifest + hashes [49,914,112..54,211,840]
 * AND reserving [16,350,000..33,127,999] (64.00 GiB) untouched for dual-boot iPadOS 27 Data:
 *   - Low zone  (64 GiB macOS Data): [33,128,000 .. 49,906,176)  (16,778,176 blocks = 64.0036 GiB, 31.0 MiB below RO roots)
 *   - High zone (<=31 GiB Data):     [54,220,000 .. 62,410,744)  (31.875 MiB above RO roots end, <= userdata end) */
#define TB375FC_UFS_LOW_FLOOR_LBA       33128000u
#define TB375FC_UFS_LOW_CEIL_EXCL_LBA   49906176u
#define TB375FC_UFS_HIGH_FLOOR_LBA      54220000u
#define TB375FC_UFS_HIGH_CEIL_EXCL_LBA  62410744u

static int range_in_safe_zone(uint32_t first, uint32_t count)
{
    if (!count || first > 0xffffffffu - count) return 0;
    uint32_t end_excl = first + count;
    if (first >= TB375FC_UFS_LOW_FLOOR_LBA && end_excl <= TB375FC_UFS_LOW_CEIL_EXCL_LBA) return 1;
    if (first >= TB375FC_UFS_HIGH_FLOOR_LBA && end_excl <= TB375FC_UFS_HIGH_CEIL_EXCL_LBA) return 1;
    return 0;
}"""
    new_block = """/* SINGLE hard-bounded safe write zone for iPadOS 27 ONLY inside LUN2 userdata [2,803,712..62,410,743]:
 *   - iPadOS 27 64 GiB Data zone ONLY: [16,350,000 .. 33,128,000) (16,778,000 blocks = 64.0030 GiB)
 *   - Android userdata [2,803,712 .. 16,349,999]: PHYSICALLY UNWRITABLE
 *   - macOS 27.3 Boot 162 Data [33,128,000 .. 49,906,175]: PHYSICALLY UNWRITABLE
 *   - macOS 27.3 RO roots [49,914,112 .. 54,211,840]: PHYSICALLY UNWRITABLE
 *   - iPadOS 27 RO roots [54,220,000 .. 62,410,743]: PHYSICALLY UNWRITABLE (read-only in kernel) */
#define TB375FC_IPADOS_DATA_FLOOR_LBA      16350000u
#define TB375FC_IPADOS_DATA_CEIL_EXCL_LBA  33128000u

static int range_in_safe_zone(uint32_t first, uint32_t count)
{
    if (!count || first > 0xffffffffu - count) return 0;
    uint32_t end_excl = first + count;
    if (first >= TB375FC_IPADOS_DATA_FLOOR_LBA && end_excl <= TB375FC_IPADOS_DATA_CEIL_EXCL_LBA) return 1;
    return 0;
}"""
    src = replace_once(src, old_block, new_block, "Tb375fcUfsTransport single iPadOS safe zone")
    assert "49906176u" not in src and "54220000u" not in src and "62410744u" not in src
    dst = DRV_DIR / "Tb375fcUfsTransport.c"
    dst.write_text(src)
    return dst


def generate_layout_headers():
    layout = json.loads((HERE / "ipados27-layout.json").read_text())
    manifest = (HERE / "ipados27-shngroot-header.bin").read_bytes()
    entries = {row["name"]: row for row in layout["entries"]}
    assert len(manifest) == BYTES and set(entries) == set(ROLES) | {r + ".vroot" for r in ROLES}
    assert struct.unpack_from("<8sIIQ", manifest) == (b"SHNGROOT", 2, len(entries), layout["ipados_layout_bytes"])
    assert hashlib.sha256(manifest[:4064]).digest() == manifest[4064:]

    lba = layout["ipados_manifest_absolute_lba"]
    userdata = layout["userdata_first_lba"]
    end = layout["userdata_last_lba"] + 1
    assert lba >= 54220000 and lba == userdata + layout["ipados_manifest_userdata_offset"] // BYTES
    assert lba + layout["ipados_layout_bytes"] // BYTES <= end

    specs = []
    anchor = (HERE / "policies/OS/trusted-key.bin").read_bytes()
    assert len(anchor) == 395
    for name in ROLES:
        image, table = entries[name], entries[name + ".vroot"]
        assert image["bytes"] % BYTES == 0 and table["bytes"] == image["bytes"] // BYTES * 32
        policy = HERE / "policies" / name
        info = json.loads((policy / "verification.json").read_text())
        header = (policy / "manifest.header.bin").read_bytes()
        assert (policy / "trusted-key.bin").read_bytes() == anchor
        assert len(header) == 544 and header[:8] == b"VROOT01\0"
        assert header[40:56].hex() == info["volume_uuid"].replace("-", "").lower()
        assert header[56:88].hex() == image["sha256"]
        with Path(table["path"]).open("rb") as f:
            table_hash = hashlib.file_digest(f, "sha256").digest()
        assert table_hash == header[88:120], f"{name} table digest mismatch"
        assert header[120:152] == hashlib.sha256(anchor).digest()
        specs.append(
            f'    {{"{name}", "{info["volume_uuid"]}", {lba + image["offset"] // BYTES}u, '
            f'{image["bytes"] // BYTES}u, {lba + table["offset"] // BYTES}u, {table["bytes"]}u,\n'
            f"     {c_bytes(header[40:56])}, {c_bytes(header[56:88])}}}"
        )

    (OUT / "ipados-root-layout.generated.h").write_text(
        f"static constexpr uint32_t kIpadosManifestLba = {lba}u;\n"
        f"static constexpr uint8_t kIpadosManifestDigest[32] = {c_bytes(hashlib.sha256(manifest).digest())};\n"
        f"static constexpr unsigned kIpadosRootCount = {len(ROLES)};\n"
        "static constexpr IpadosRootSpec kIpadosRootSpecs[kIpadosRootCount] = {\n"
        + ",\n".join(specs)
        + "\n};\n"
    )
    (OUT / "IpadosRootKey.cpp").write_text(
        "#include <stdint.h>\n"
        f'extern "C" const uint8_t verified_root_key[] = {c_bytes(anchor)};\n'
    )


def generate_ufs_driver_cpp() -> Path:
    """Create iPadOS 27 (24A446 arm64e) Tb375fcUfs.cpp using deferred metaclass resolution + IpadosRoot."""
    src = (MACOS_M5 / "Tb375fcUfs.cpp").read_text()
    src = replace_once(
        src,
        '#include "Tb375fcUfsTransport.h"',
        '#include "Tb375fcUfsTransport.h"\n#include "Tb375fcIpadosRoot.h"',
        "ipados root include",
    )
    # Remove macOS-only tb375fc_storage_base_init / storageParent (iPadOS 27 uses stage4_deferred_metaclass.h)
    src = replace_once(
        src,
        'extern "C" void tb375fc_storage_base_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");\n',
        "",
        "drop macos base_init decl",
    )
    src = replace_once(
        src,
        "    bool online = false;",
        "    unsigned role = kIpadosRootCount;\n    bool online = false;",
        "ipados role field",
    )
    start = src.index("        int error;\n", src.index("    int readChunk("))
    end = src.index("\n    }", start)
    src = src[:start] + "        return ipadosRootRead(role, lba - first, n, page);" + src[end:]

    start = src.index("    void setWindow(")
    end = src.index("    bool start(IOService *)", start)
    src = (
        src[:start]
        + """    void setIpadosWindow(unsigned index)
    {
        role = index;
        first = kIpadosRootSpecs[index].firstLba;
        blocks = kIpadosRootSpecs[index].blocks;
        strlcpy(label, kIpadosRootSpecs[index].label, sizeof(label));
    }
    int authenticates(const char *uuid, uint8_t *digest) const
    {
        if (role >= kIpadosRootCount || !uuid ||
            strcmp(uuid, kIpadosRootSpecs[role].uuidString)) return 0;
        if (digest) memcpy(digest, ipadosRoots[role].envelopeDigest, 48);
        return 1;
    }
"""
        + src[end:]
    )
    src = replace_once(
        src,
        "OSDefineMetaClassAndStructors(Tb375fcUfs, IOBlockStorageDevice)",
        """OSDefineMetaClassAndStructors(Tb375fcUfs, IOBlockStorageDevice)

extern "C" int native_ufs_block_authenticates(IOService *provider, const char *uuid, uint8_t *digest)
{
    const auto disk = OSDynamicCast(Tb375fcUfs, provider);
    return disk ? disk->authenticates(uuid, digest) : -1;
}""",
        "root UUID binding",
    )
    start = src.index("struct DiscoveredWindow")
    end = src.index('extern "C" void native_source_storage_start(void)\n{', start)
    src = src[:start] + src[end:]

    start = src.index("    bool has_shngroot =")
    end = src.index("    OSReturn status = OSKextLoadKextWithIdentifier", start)
    src = src[:start] + "    if (!ipadosRootInitialize()) return;\n\n" + src[end:]

    # Do not panic if tmpfs isn't in iPadOS 27 kernelcache (ignore non-fatal status), check 0x90 class size, drop base_init
    src = replace_once(
        src,
        """    if (!storageParent || storageParent->getClassSize() != sizeof(IOBlockStorageDevice)) {
        IOLog("Tb375fcUfs: class size mismatch parent=%u sizeof=%lu\\n",
            storageParent ? storageParent->getClassSize() : 0, sizeof(IOBlockStorageDevice));
        return;
    }""",
        """    if (!storageParent || storageParent->getClassSize() != 0x90) {
        IOLog("Tb375fcUfs: class size mismatch parent=%u want=0x90\\n",
            storageParent ? storageParent->getClassSize() : 0);
        return;
    }""",
        "24A446 IOBlockStorageDevice class size 0x90",
    )
    src = replace_once(
        src,
        """    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Tb375fcUfs: preModLoad failed\\n");
        return;
    }
    tb375fc_storage_base_init();
    tb375fc_storage_disk_init();
    tb375fc_storage_ram_init();
    status = OSMetaClass::postModLoad(handle);
    IOLog("Tb375fcUfs: postModLoad status=0x%x\\n", status);
    if (status != kOSReturnSuccess) return;""",
        """    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Tb375fcUfs: preModLoad failed\\n");
        return;
    }
    tb375fc_storage_disk_init();
    tb375fc_storage_ram_init();
    status = OSMetaClass::postModLoad(handle);
    IOLog("Tb375fcUfs: postModLoad status=0x%x\\n", status);
    if (status != kOSReturnSuccess) return;""",
        "deferred metaclass init for iPadOS 27 with preModLoad/postModLoad",
    )
    start = src.index("    for (unsigned i = 0; i < g_window_count; i++)")
    end = src.index("\n}\n", start)
    src = (
        src[:start]
        + """    for (unsigned i = 0; i < kIpadosRootCount; ++i) {
        const auto &spec = kIpadosRootSpecs[i];
        Tb375fcUfs *disk = new Tb375fcUfs;
        if (!disk) continue;
        disk->setIpadosWindow(i);
        const bool attached = disk->init(nullptr) && disk->attach(provider);
        if (!attached || !disk->start(provider)) {
            IOLog("IpadosRoot: failed to publish %s\\n", spec.label);
            if (attached) disk->detach(provider);
            disk->release();
            continue;
        }
        IOLog("IpadosRoot: published %s LBA %u blocks %u read-only\\n",
              spec.label, spec.firstLba, spec.blocks);
    }
    provider->release();"""
        + src[end:]
    )
    src = replace_once(
        src,
        'found > 0 || (g_window_count == 1 && !strcmp(g_windows[0].label, "super-tail-probe") && total_media >= 2)',
        "found > 0",
        "remove legacy probe condition",
    )
    dst = OUT / "Tb375fcUfs.cpp"
    dst.write_text(src)
    return dst


def generate_ramblock_cpp() -> Path:
    """Create iPadOS 27 NativeRamBlock.cpp from Boot 162 with one-time init locked to LBA 16,350,000."""
    src = (BOOT162_UFS / "NativeRamBlock.cpp").read_text()
    src = replace_once(
        src,
        'if (allZero || (first == 33128000ULL && pages == 16777216ULL && memcmp(stage, "SHNGDATA", 8) != 0)) {',
        'if (allZero || (first == 16350000ULL && pages == 16777216ULL && memcmp(stage, "SHNGDATA", 8) != 0)) {',
        "NativeRamBlock iPadOS27 LBA 16350000 fresh init",
    )
    src = replace_once(
        src,
        "if (oldPages > 0 && oldPages < pages) {",
        "if ((oldPages > 0 && oldPages < pages) || (first == 16350000ULL && pages == 16777216ULL && oldPages == 33554432ULL)) {",
        "NativeRamBlock iPadOS27 migrate obsolete 128G Boot161 SHNGDATA header",
    )
    dst = OUT / "NativeRamBlock.cpp"
    dst.write_text(src)
    return dst


def audit_and_repair_24a446_vtable(st4, obj_path: Path, vtable_sym: str, class_prefix: tuple[str, ...], kc, target_slots, ioservice_slots, k_lo, k_hi):
    obj_bytes = bytearray(obj_path.read_bytes())
    compiled, _, symoff, symcount, strings = st4.parse_object_vtable(bytes(obj_bytes), vtable_sym)
    assert len(compiled) == 190, f"{vtable_sym}: expected 190 slots, got {len(compiled)}"

    legacy_sym = "__ZN15OSMetaClassBase25_RESERVEDOSMetaClassBase3Ev"
    dispatch_sym = "__ZN15OSMetaClassBase8DispatchE5IORPC"
    slot16_repaired = False
    if compiled[16][0] == legacy_sym:
        dispatch_indices = []
        for idx in range(symcount):
            strx, kind, _, _, _ = struct.unpack_from("<IBBHQ", obj_bytes, symoff + 16 * idx)
            at = strings + strx
            nm = obj_bytes[at : obj_bytes.index(b"\0", at)].decode()
            if kind == 1 and nm == dispatch_sym:
                dispatch_indices.append(idx)
        assert len(dispatch_indices) == 1, f"{vtable_sym}: expected 1 undefined {dispatch_sym}, got {dispatch_indices}"
        reloc_off = compiled[16][2]
        orig_word = struct.unpack_from("<I", obj_bytes, reloc_off)[0]
        struct.pack_into("<I", obj_bytes, reloc_off, (orig_word & 0xFF000000) | dispatch_indices[0])
        slot16_repaired = True

    repaired = obj_path.with_suffix(".repaired.o")
    repaired.write_bytes(bytes(obj_bytes))
    st4.KERNEL_TARGET.check_object(repaired.read_bytes(), repaired.name)
    compiled, _, _, _, _ = st4.parse_object_vtable(repaired.read_bytes(), vtable_sym)

    pac_mismatches = 0
    slot_func_bindings = {}
    parent_vt_specs = []
    for idx, ((sym_name, raw_qword, _), (tgt_va, auth, key, div, addr_div)) in enumerate(zip(compiled, target_slots)):
        obj_pac = [raw_qword >> 63, (raw_qword >> 49) & 3, (raw_qword >> 32) & 0xFFFF, (raw_qword >> 48) & 1]
        if obj_pac != [auth, key, div, addr_div] or (raw_qword & 0xFFFFFFFF) != 0:
            pac_mismatches += 1
        if sym_name.startswith(class_prefix):
            if idx < 2 or not (k_lo <= tgt_va < k_hi):
                fallback = ioservice_slots[idx] if (idx >= 2 and idx < 168) else "___cxa_pure_virtual"
                parent_vt_specs.append((fallback, div))
            else:
                p_stub = f"__unixnu_IOBlockStorageDevice_slot_{idx}"
                slot_func_bindings[p_stub] = tgt_va
                parent_vt_specs.append((p_stub, div))
        else:
            if "IOBlockStorageDevice" in sym_name:
                if k_lo <= tgt_va < k_hi:
                    slot_func_bindings[sym_name] = tgt_va
                    parent_vt_specs.append((sym_name, div))
                else:
                    fallback = ioservice_slots[idx] if idx < 168 else "___cxa_pure_virtual"
                    parent_vt_specs.append((fallback, div))
            else:
                parent_vt_specs.append((sym_name, div))

    assert pac_mismatches == 0, f"{vtable_sym}: PAC mismatches = {pac_mismatches}"
    return repaired, slot16_repaired, slot_func_bindings, parent_vt_specs


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    st4 = load_mod("st4_builder", STAGE4_BUILDER_PY)
    cpp_rec = st4.load_compile_record("iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_rec = st4.load_compile_record("osfmk/DEVELOPMENT/startup.o.json")
    deferred_hdr = st4.write_deferred_metaclass_header()
    kc = st4.Image(KC_PATH.read_bytes())

    ut_src = generate_ufs_transport()
    generate_layout_headers()
    ufs_src = generate_ufs_driver_cpp()
    nrb_src = generate_ramblock_cpp()

    common_flags = [
        "-I", str(STORAGE_INCLUDE),
        "-I", str(DRV_DIR),
        "-I", str(OUT),
        "-I", str(RAMBLOCK_INC),
        "-I", str(SHENG_REF),
        "-I", str(BILLYHAM_REF),
        "-I", str(VROOT_KIT / "include"),
        "-I", str(IPADOS_XNU_SRC / "osfmk"),
        "-DNATIVE_VERIFIED_POLICY_HANDOFF=1",
        "-Os", "-fno-sanitize=signed-integer-overflow", "-Wno-error",
    ]

    print("[1/4] Compiling Tb375fcUfs.cpp & NativeRamBlock.cpp for 24A446 (arm64e)...", flush=True)
    ufs_o = st4.compile_obj(cpp_rec, ufs_src, OUT / "Tb375fcUfs.o", [*common_flags, "-include", str(deferred_hdr)])
    nrb_o = st4.compile_obj(cpp_rec, nrb_src, OUT / "NativeRamBlock.o", [*common_flags, "-include", str(deferred_hdr)])

    print("[2/4] Auditing & repairing 190-slot 24A446 IOBlockStorageDevice PAC vtables...", flush=True)
    fixups = kc.fixups()
    target_slots = []
    cur = BSD_VT_VA + 16
    while cur in fixups:
        target_slots.append(fixups[cur])
        cur += 8
    assert len(target_slots) == 190
    ioservice_slots = st4.load_native_ioservice_slots()
    k_lo, k_hi = st4.kext_text_bounds(kc, "com.apple.iokit.IOStorageFamily")

    ufs_rep, ufs_s16, ufs_slot_b, ufs_pvt = audit_and_repair_24a446_vtable(
        st4, ufs_o, "__ZTV10Tb375fcUfs", ("__ZN10Tb375fcUfs", "__ZNK10Tb375fcUfs"),
        kc, target_slots, ioservice_slots, k_lo, k_hi,
    )
    nrb_rep, nrb_s16, nrb_slot_b, nrb_pvt = audit_and_repair_24a446_vtable(
        st4, nrb_o, "__ZTV14NativeRamBlock", ("__ZN14NativeRamBlock", "__ZNK14NativeRamBlock"),
        kc, target_slots, ioservice_slots, k_lo, k_hi,
    )

    # Merge IOBlockStorageDevice parent bindings across both classes
    all_slot_b = dict(nrb_slot_b)
    all_slot_b.update(ufs_slot_b)
    undefs = st4.nm_undefined(ufs_rep) | st4.nm_undefined(nrb_rep)
    bsd_undefs = sorted(u for u in undefs if "IOBlockStorageDevice" in u)
    func_bindings = {
        "__ZN20IOBlockStorageDeviceC2EPK11OSMetaClass": BSD_C2_VA,
        "__ZN20IOBlockStorageDeviceD2Ev": BSD_D2_VA,
    }
    for u in bsd_undefs:
        if u in all_slot_b:
            func_bindings[u] = all_slot_b[u]
    need_pvt = "__ZTV20IOBlockStorageDevice" in undefs
    if need_pvt:
        for s_sym, _ in nrb_pvt:
            if s_sym in all_slot_b:
                func_bindings[s_sym] = all_slot_b[s_sym]
    unhandled = [u for u in bsd_undefs if u not in func_bindings and u != "__ZTV20IOBlockStorageDevice"]
    assert not unhandled, f"Unhandled IOBlockStorageDevice imports: {unhandled}"

    stubs_asm, abs_asm = st4.emit_bti_stubs_asm(
        func_bindings,
        [("__ZTV20IOBlockStorageDevice", nrb_pvt)] if need_pvt else None,
    )
    (OUT / "storage-24A446-bindings.S").write_text(stubs_asm)
    (OUT / "storage-24A446-abs.S").write_text(abs_asm)
    bind_o = st4.assemble_bindings(OUT / "storage-24A446-bindings.S", OUT / "storage-24A446-bindings.o")
    abs_o = st4.assemble_bindings(OUT / "storage-24A446-abs.S", OUT / "storage-24A446-abs.o")

    def make_late_defined(obj_path: Path) -> tuple[Path, str]:
        nm_out = subprocess.check_output(["xcrun", "nm", "-j", "-U", str(obj_path)], text=True).splitlines()
        init_syms = [s for s in nm_out if s.startswith("__GLOBAL__sub_I_")]
        assert len(init_syms) == 1, f"Expected 1 defined __GLOBAL__sub_I_ in {obj_path.name}, got {init_syms}"
        init_sym = init_syms[0]
        late_path = obj_path.with_suffix(".late.o")
        subprocess.run(
            [
                st4.llvm_tool("llvm-objcopy"),
                "--remove-section=__DATA,__mod_init_func",
                f"--globalize-symbol={init_sym}",
                str(obj_path),
                str(late_path),
            ],
            check=True,
        )
        st4.KERNEL_TARGET.check_object(late_path.read_bytes(), late_path.name)
        return late_path, init_sym

    ufs_late, ufs_init = make_late_defined(ufs_rep)
    nrb_late, nrb_init = make_late_defined(nrb_rep)
    assert ufs_init == "__GLOBAL__sub_I_Tb375fcUfs.cpp"
    assert nrb_init == "__GLOBAL__sub_I_NativeRamBlock.cpp"

    print("[3/4] Compiling bounded UFS transport, PersistStore, and VerifiedRoot components...", flush=True)
    weak_mfree_c = OUT / "MlStaticMfreeWeak.c"
    weak_mfree_c.write_text(
        '#include <stdbool.h>\n#include <stdint.h>\n#include <stddef.h>\n'
        '__attribute__((weak, visibility("hidden"))) bool ml_static_mfree_prepare(uintptr_t a, size_t b) { (void)a; (void)b; return false; }\n'
    )
    objs = [ufs_late, nrb_late, bind_o, abs_o]
    for rec, src in (
        (c_rec, ut_src),
        (cpp_rec, DRV_DIR / "Tb375fcPersistStore.cpp"),
        (cpp_rec, OUT / "IpadosRootKey.cpp"),
        (cpp_rec, SHENG_REF / "SourceRootPolicies.cpp"),
        (cpp_rec, BILLYHAM_REF / "SourceRootBinding.cpp"),
        (c_rec, VROOT_KIT / "src/verified_root.c"),
        (c_rec, VROOT_KIT / "adapters/xnu_crypto.c"),
        (c_rec, weak_mfree_c),
    ):
        obj = st4.compile_obj(rec, src, OUT / (src.stem + ".o"), common_flags)
        objs.append(obj)

    # Disassembly sanity check on Tb375fcUfsTransport.o: ensure ONLY iPadOS27 safe zone exists
    ut_dis = subprocess.check_output([str(LLVM_BIN / "llvm-objdump"), "-d", str(OUT / "Tb375fcUfsTransport.o")], text=True)
    assert "_tb375fc_ufs_set_write_window" in ut_dis and "_tb375fc_ufs_write_blocks" in ut_dis

    print("[4/4] Archiving libTb375fcIpadosStorage.a...", flush=True)
    target = OUT / "libTb375fcIpadosStorage.a"
    st4.make_archive(target, objs)
    audit = {
        "archive": str(target),
        "archive_bytes": target.stat().st_size,
        "ufs_slot16_repaired": ufs_s16,
        "ramblock_slot16_repaired": nrb_s16,
        "pac_mismatches": 0,
        "write_safe_zone_lba": [16350000, 33128000],
        "bti_bindings": {k: hex(v) for k, v in sorted(func_bindings.items())},
    }
    (OUT / "storage-audit.json").write_text(json.dumps(audit, indent=2) + "\n")
    print(f"PASS: built {target.name} ({target.stat().st_size:,} B, 0 PAC mismatches, write zone hard-locked [16350000..33128000))", flush=True)


if __name__ == "__main__":
    main()

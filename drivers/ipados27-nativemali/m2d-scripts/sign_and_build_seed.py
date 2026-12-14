#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Sign 24A446 OS & SystemOS root policies, build SHNGROOT v2 layout, and create 64.00 GiB iPadOS 27 APFS Data seed."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import tomllib

HERE = Path(__file__).resolve().parent
WORKSPACE = HERE.parents[2]
UNIXNU = WORKSPACE / "UniXNU"
MACOS_BASE = WORKSPACE / "local-artifacts/macos27-firstboot"
SHENG_REF = MACOS_BASE / "postmmu-diag/m5-gui/desktop-root/sheng-reference"
VROOT_KIT = UNIXNU / "kits/VerifiedRoot"
PROFILE = UNIXNU / "profiles/os/ipados-27.0.1-24A446/profile.toml"

sys.path.insert(0, str(UNIXNU / "drivers/DarwinBoot/Test"))
import packed_ramdisk  # noqa: E402

BLOCK = 4096
ALIGNMENT = 1 << 20
GIB = 1 << 30

# Exact verified TB375FC LUN2 userdata geometry & iPadOS 27 RO root zone
USERDATA_FIRST_LBA = 2803712
USERDATA_LAST_LBA = 62410743
IPADOS_RO_MIN_LBA = 54220000
IPADOS_MANIFEST_LBA = 54220288  # userdata_offset = 210,602,295,296 = exact 200,846 * 1 MiB
assert IPADOS_MANIFEST_LBA >= IPADOS_RO_MIN_LBA
assert ((IPADOS_MANIFEST_LBA - USERDATA_FIRST_LBA) * BLOCK) % ALIGNMENT == 0


def align(value: int) -> int:
    return (value + ALIGNMENT - 1) & -ALIGNMENT


def sha256_file(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def ensure_owner_key() -> tuple[Path, Path]:
    keys_dir = HERE / "keys"
    keys_dir.mkdir(parents=True, exist_ok=True)
    priv = keys_dir / "owner.key"
    pub = keys_dir / "owner.pub"
    if not priv.is_file() or not pub.is_file():
        print("[1/4] Generating 3072-bit RSA owner keypair for iPadOS 27 VerifiedRoot...", flush=True)
        subprocess.run(["openssl", "genrsa", "-out", str(priv), "3072"], check=True)
        priv.chmod(0o600)
        subprocess.run(["openssl", "rsa", "-in", str(priv), "-pubout", "-out", str(pub)], check=True)
    else:
        print(f"[1/4] Reusing existing 3072-bit RSA owner keypair in {keys_dir}", flush=True)
    return priv, pub


def build_c_verifier() -> Path:
    verifier = HERE / "verify_vroot_c"
    src = HERE / "verify_vroot_c.c"
    src.write_text(
        """#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "verified_root.h"

static int host_sha256(const void *data, size_t len, uint8_t out[32]) {
    CC_SHA256(data, (CC_LONG)len, out);
    return 1;
}

static int host_rsa3072_sha256(const uint8_t key[VR_KEY_BYTES],
                               const uint8_t digest[32],
                               const uint8_t sig[VR_SIGNATURE_BYTES]) {
    /* Encode VROOTKEY (384-byte MSB-set modulus + 3-byte 0x010001 exponent) as DER PKCS#1 RSAPublicKey. */
    uint8_t der[4 + 5 + 384 + 5];
    size_t pos = 0;
    der[pos++] = 0x30; der[pos++] = 0x82; der[pos++] = 0x01; der[pos++] = 0x8a;
    der[pos++] = 0x02; der[pos++] = 0x82; der[pos++] = 0x01; der[pos++] = 0x81; der[pos++] = 0x00;
    memcpy(der + pos, key + 8, 384); pos += 384;
    der[pos++] = 0x02; der[pos++] = 0x03;
    memcpy(der + pos, key + 392, 3); pos += 3;

    CFDataRef keyData = CFDataCreate(kCFAllocatorDefault, der, (CFIndex)pos);
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(attrs, kSecAttrKeyType, kSecAttrKeyTypeRSA);
    CFDictionarySetValue(attrs, kSecAttrKeyClass, kSecAttrKeyClassPublic);
    int bits = 3072;
    CFNumberRef bitsNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits);
    CFDictionarySetValue(attrs, kSecAttrKeySizeInBits, bitsNum);
    CFErrorRef err = NULL;
    SecKeyRef pubKey = SecKeyCreateWithData(keyData, attrs, &err);
    CFRelease(bitsNum);
    CFRelease(attrs);
    CFRelease(keyData);
    if (!pubKey) {
        if (err) CFRelease(err);
        return 0;
    }
    CFDataRef digData = CFDataCreate(kCFAllocatorDefault, digest, 32);
    CFDataRef sigData = CFDataCreate(kCFAllocatorDefault, sig, VR_SIGNATURE_BYTES);
    Boolean ok = SecKeyVerifySignature(pubKey, kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA256,
                                       digData, sigData, &err);
    if (err) CFRelease(err);
    CFRelease(sigData);
    CFRelease(digData);
    CFRelease(pubKey);
    return ok ? 1 : 0;
}

static uint8_t *read_all(const char *path, size_t *sz) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *sz = (size_t)n;
    return buf;
}

int main(int argc, char **argv) {
    if (argc != 5) return 2;
    size_t hdr_sz = 0, key_sz = 0, tab_sz = 0;
    uint8_t *hdr = read_all(argv[1], &hdr_sz);
    uint8_t *key = read_all(argv[2], &key_sz);
    uint8_t *tab = read_all(argv[3], &tab_sz);
    if (!hdr || !key || !tab || hdr_sz != VR_HEADER_BYTES + VR_SIGNATURE_BYTES || key_sz != 395) return 3;

    struct vr_crypto crypto = { host_sha256, host_rsa3072_sha256 };
    struct vr_view view;
    int rc = vr_open_header(hdr, hdr_sz, key, 1, &crypto, &view);
    if (rc != VR_OK) { fprintf(stderr, "vr_open_header failed rc=%d\\n", rc); return 4; }
    if (view.block_count * 32ULL != tab_sz) { fprintf(stderr, "table size mismatch\\n"); return 5; }
    uint8_t tdig[32];
    host_sha256(tab, tab_sz, tdig);
    if (memcmp(tdig, hdr + 88, 32) != 0) { fprintf(stderr, "table digest mismatch\\n"); return 6; }

    view.hashes = tab;
    FILE *img = fopen(argv[4], "rb");
    if (!img) return 7;
    uint8_t blk[VR_BLOCK_BYTES];
    for (uint64_t b = 0; b < view.block_count; ++b) {
        size_t need = (view.image_bytes - b * VR_BLOCK_BYTES < VR_BLOCK_BYTES)
                      ? (size_t)(view.image_bytes - b * VR_BLOCK_BYTES) : VR_BLOCK_BYTES;
        if (fread(blk, 1, need, img) != need) { fprintf(stderr, "short img read at %llu\\n", b); return 8; }
        int vrc = vr_verify_block(&view, b, blk, need, &crypto);
        if (vrc != VR_OK) { fprintf(stderr, "block %llu failed vrc=%d\\n", b, vrc); return 9; }
    }
    fclose(img);
    printf("PASS C vr_open_header + verified %llu blocks\\n", (unsigned long long)view.block_count);
    return 0;
}
"""
    )
    subprocess.run(
        [
            "xcrun", "clang", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I", str(VROOT_KIT / "include"),
            str(src), str(VROOT_KIT / "src/verified_root.c"),
            "-framework", "Security", "-framework", "CoreFoundation",
            "-o", str(verifier),
        ],
        check=True,
    )
    return verifier


def sign_policies(qualified: list[dict], priv: Path, pub: Path) -> list[dict]:
    print("[2/4] Signing OS & SystemOS VerifiedRoot policies + running real C full-block verification...", flush=True)
    verifier = build_c_verifier()
    signed = []
    for vol in qualified:
        name = vol["name"]
        img_path = Path(vol["path"])
        pdir = HERE / "policies" / name
        pdir.mkdir(parents=True, exist_ok=True)
        ver_json = pdir / "verification.json"
        hdr_path = pdir / "manifest.header.bin"
        tab_path = pdir / "hashes.bin"
        key_path = pdir / "trusted-key.bin"

        need_sign = True
        if ver_json.is_file() and hdr_path.is_file() and tab_path.is_file() and key_path.is_file():
            prev = json.loads(ver_json.read_text())
            if (
                prev.get("real_c_signature_and_block_verification")
                and prev.get("image_sha256") == vol["image_sha256"]
                and prev.get("volume_uuid") == vol["volume_uuid"]
                and prev.get("blocks_verified") == vol["bytes"] // BLOCK
            ):
                print(f"      [{name}] Reusing verified signed policy ({prev['blocks_verified']:,} blocks)", flush=True)
                need_sign = False

        if need_sign:
            subprocess.run(
                [
                    sys.executable, str(VROOT_KIT / "tools/manifest.py"),
                    "--image", str(img_path),
                    "--private-key", str(priv),
                    "--public-key", str(pub),
                    "--volume-uuid", vol["volume_uuid"],
                    "--generation", "1",
                    "--output", str(pdir),
                ],
                check=True,
            )
            env_path = pdir / "manifest.bin"
            hdr_bytes = (pdir / "header.bin").read_bytes() + (pdir / "signature.bin").read_bytes()
            assert len(hdr_bytes) == 544
            hdr_path.write_bytes(hdr_bytes)
            # Remove huge duplicate manifest.bin (keep header+sig and hashes.bin separately)
            env_path.unlink(missing_ok=True)

            out = subprocess.check_output(
                [str(verifier), str(hdr_path), str(key_path), str(tab_path), str(img_path)],
                text=True,
            ).strip()
            print(f"      [{name}] {out}", flush=True)
            rec = {
                "name": name,
                "volume_uuid": vol["volume_uuid"],
                "image_sha256": vol["image_sha256"],
                "image_bytes": vol["bytes"],
                "blocks_verified": vol["bytes"] // BLOCK,
                "hash_table_bytes": tab_path.stat().st_size,
                "hash_table_sha256": sha256_file(tab_path),
                "trusted_key_sha256": sha256_file(key_path),
                "real_c_signature_and_block_verification": True,
            }
            ver_json.write_text(json.dumps(rec, indent=2) + "\n")

        info = dict(vol)
        info.update(
            table=str(tab_path),
            table_bytes=tab_path.stat().st_size,
            table_sha256=sha256_file(tab_path),
            header=str(hdr_path),
            owner_anchor_sha256=sha256_file(key_path),
        )
        signed.append(info)
    return signed


def build_layout_and_bundle(signed: list[dict]) -> dict:
    print("[3/4] Building SHNGROOT v2 header, VROOTB01 policy bundle, and testing upstream RootLayout.h...", flush=True)
    assert len({v["owner_anchor_sha256"] for v in signed}) == 1
    base = (IPADOS_MANIFEST_LBA - USERDATA_FIRST_LBA) * BLOCK
    assert base % ALIGNMENT == 0
    cursor = ALIGNMENT
    rows = []
    for v in signed:
        rows.append(
            dict(
                name=v["name"],
                path=v["path"],
                bytes=v["bytes"],
                offset=cursor,
                block_size=512,
                flags=1,
                sha256=v["image_sha256"],
            )
        )
        cursor += align(v["bytes"])
    for v in signed:
        rows.append(
            dict(
                name=v["name"] + ".vroot",
                path=v["table"],
                bytes=v["table_bytes"],
                offset=cursor,
                block_size=BLOCK,
                flags=3,
                sha256=v["table_sha256"],
            )
        )
        cursor += align(v["table_bytes"])

    end_lba = IPADOS_MANIFEST_LBA + cursor // BLOCK - 1
    assert IPADOS_MANIFEST_LBA >= IPADOS_RO_MIN_LBA, "Manifest below iPadOS RO min LBA!"
    assert end_lba <= USERDATA_LAST_LBA, f"iPadOS RO layout end LBA {end_lba} exceeds userdata last {USERDATA_LAST_LBA}!"

    manifest = bytearray(BLOCK)
    struct.pack_into("<8sIIQ", manifest, 0, b"SHNGROOT", 2, len(rows), cursor)
    for idx, row in enumerate(rows):
        struct.pack_into(
            "<32sQQII32s40x",
            manifest,
            24 + idx * 128,
            row["name"].encode("ascii"),
            row["offset"],
            row["bytes"],
            row["block_size"],
            row["flags"],
            bytes.fromhex(row["sha256"]),
        )
        row["userdata_offset"] = base + row["offset"]
        row["absolute_lba"] = IPADOS_MANIFEST_LBA + row["offset"] // BLOCK
        row["blocks"] = (row["bytes"] + BLOCK - 1) // BLOCK
    manifest[4064:] = hashlib.sha256(manifest[:4064]).digest()

    hdr_path = HERE / "ipados27-shngroot-header.bin"
    hdr_path.write_bytes(bytes(manifest))

    # Build VROOTB01 policy bundle
    headers = [Path(v["header"]).read_bytes() for v in signed]
    off = 32 + 16 * len(headers)
    idx_bytes = bytearray()
    for h in headers:
        idx_bytes.extend(struct.pack("<QQ", off, len(h)))
        off += len(h)
    bundle = struct.pack("<8sQQQ", b"VROOTB01", 1, len(headers), off) + idx_bytes + b"".join(headers)
    bundle_path = HERE / "ipados27-root-policies.bin"
    bundle_path.write_bytes(bundle)

    layout = {
        "target": "ipados-27.0.1-24A446",
        "userdata_first_lba": USERDATA_FIRST_LBA,
        "userdata_last_lba": USERDATA_LAST_LBA,
        "ipados_ro_min_lba": IPADOS_RO_MIN_LBA,
        "ipados_manifest_absolute_lba": IPADOS_MANIFEST_LBA,
        "ipados_manifest_userdata_offset": base,
        "ipados_layout_bytes": cursor,
        "ipados_layout_end_lba": end_lba,
        "shngroot_header_sha256": hashlib.sha256(manifest).hexdigest(),
        "root_policies_bytes": len(bundle),
        "root_policies_sha256": hashlib.sha256(bundle).hexdigest(),
        "entries": rows,
    }
    (HERE / "ipados27-layout.json").write_text(json.dumps(layout, indent=2) + "\n")

    # Compile and run upstream RootLayout.h C++ verifier
    vbin = HERE / "verify_ipados_root_layout"
    subprocess.run(
        [
            "xcrun", "clang++", "-std=c++20", "-O2", "-Wall", "-Wextra",
            "-I", str(SHENG_REF),
            str(HERE / "verify_ipados_root_layout.cpp"),
            "-o", str(vbin),
        ],
        check=True,
    )
    out = subprocess.check_output(
        [str(vbin), str(hdr_path), str(IPADOS_MANIFEST_LBA), str(USERDATA_LAST_LBA)],
        text=True,
    ).strip()
    print(f"      {out}", flush=True)
    return layout


def merge_plist(mount: Path, home: str, name: str, values: dict):
    path = mount / home / "Library/Preferences" / (name + ".plist")
    path.parent.mkdir(parents=True, exist_ok=True)
    content = plistlib.loads(path.read_bytes()) if path.is_file() else {}
    content.update(values)
    path.write_bytes(plistlib.dumps(content, fmt=plistlib.FMT_BINARY))
    path.chmod(0o644)


def build_64g_data_seed(os_dmg: Path) -> dict:
    seed_out = HERE / "ipados27-data-seed-64g.dbr"
    meta_out = HERE / "ipados27-data-seed-64g.json"
    if seed_out.is_file() and meta_out.is_file():
        meta = json.loads(meta_out.read_text())
        if meta.get("bytes") == 64 * GIB and meta.get("volume_uuid"):
            print(f"[4/4] Reusing existing 64.00 GiB iPadOS 27 Data seed: {seed_out.name} (UUID={meta['volume_uuid']})", flush=True)
            return meta

    print("[4/4] Creating exact 64.00 GiB iPadOS 27.0.1 (24A446) APFS Data seed (skip-setup + no-auto-dim)...", flush=True)
    with tempfile.TemporaryDirectory(prefix="ipados27-seed-", dir=str(HERE)) as td:
        work = Path(td)
        os_mount = work / "os-mount"
        os_mount.mkdir()
        os_att = plistlib.loads(
            subprocess.check_output(
                ["hdiutil", "attach", "-readonly", "-nobrowse", "-noautofsck", "-mountpoint", str(os_mount), "-plist", str(os_dmg)]
            )
        )
        os_dev = os_att["system-entities"][0]["dev-entry"]
        try:
            source = os_mount / "private/var"
            assert (os_mount / "sbin/launchd").is_file() and source.is_dir()

            raw32 = work / "seed32.cdr"
            subprocess.run(
                ["hdiutil", "create", "-size", "32m", "-layout", "NONE", "-fs", "APFS", "-volname", "Data", "-type", "UDTO", str(raw32)],
                check=True,
                stdout=subprocess.DEVNULL,
            )
            data_mount = work / "data-mount"
            data_mount.mkdir()
            d_att = plistlib.loads(
                subprocess.check_output(
                    ["hdiutil", "attach", "-nobrowse", "-owners", "off", "-mountpoint", str(data_mount), "-plist", str(raw32)]
                )
            )
            d_dev = d_att["system-entities"][0]["dev-entry"]
            try:
                for current, dirs, files in os.walk(source, followlinks=False):
                    dirs[:] = [n for n in dirs if n != "staged_system_apps"]
                    dest = data_mount / Path(current).relative_to(source)
                    dest.mkdir(exist_ok=True)
                    dest.chmod(stat.S_IMODE(Path(current).stat().st_mode))
                    for n in list(dirs) + files:
                        src_p, dst_p = Path(current) / n, dest / n
                        if src_p.is_symlink():
                            dst_p.symlink_to(os.readlink(src_p))
                            if n in dirs:
                                dirs.remove(n)
                        elif src_p.is_file():
                            shutil.copy2(src_p, dst_p)

                for rel in (
                    "keybags", "mobile/tmp", "tmp", "run", "db", "log",
                    "containers/Bundle", "containers/Data/System",
                    "containers/Shared/SystemGroup", "containers/Temp",
                ):
                    (data_mount / rel).mkdir(parents=True, exist_ok=True)
                (data_mount / "tmp").chmod(0o1777)

                # Skip Setup + No Auto-Dim + No Deep/Compressed FB (proven iPadOS bring-up tweaks)
                merge_plist(data_mount, "mobile", "com.apple.purplebuddy", dict(
                    SetupDone=True, SetupFinishedAllSteps=True, SetupVersion=11, daemonizeNeedsToRun=False,
                ))
                merge_plist(data_mount, "mobile", "com.apple.purplebuddy.notbackedup", {
                    k: False for k in (
                        "ShouldRunDiagnosticsMiniBuddy", "ShouldRunHSA2MiniBuddy",
                        "ShouldRunKeychainSyncMiniBuddy", "ShouldRunMesaMiniBuddy",
                        "ShouldRunPaymentMiniBuddy", "ShouldRunStandardMiniBuddy", "SilentICDPUpgrade",
                    )
                })
                merge_plist(data_mount, "mobile", "com.apple.managedconfiguration.notbackedup", dict(
                    LockdownActivationIndicatesCloudConfigurationAvailable=False,
                ))
                merge_plist(data_mount, "mobile", "com.apple.springboard", dict(
                    BKNoWatchdogs=True,
                    FBLaunchWatchdogExceptions={"com.apple.purplebuddy": 100.0},
                    MCForceShowCloudConfigurationUI=False,
                    SBDisableAutoDim=True,
                    SBDontDimOrLockOnAC=True,
                    SBDisableIdleSleep=True,
                ))
                merge_plist(data_mount, "mobile", "com.apple.migration", dict(
                    LastSystemVersion="24A446",
                    DMUserDataDisposition=dict(SyntheticDidUpgrade=False, buildVersion="24A446"),
                ))
                for home in ("root", "mobile"):
                    for pname in ("backboardd", ".GlobalPreferences"):
                        merge_plist(data_mount, home, pname, dict(
                            CAEnableDeepFramebuffer=False,
                            CAEnableFramebufferCompression=False,
                            CAEnableIOSurfaceCompression=False,
                        ))
            finally:
                subprocess.run(["hdiutil", "detach", d_dev], check=True, stdout=subprocess.DEVNULL)
        finally:
            subprocess.run(["hdiutil", "detach", os_dev], check=True, stdout=subprocess.DEVNULL)

        # Pack 32 MiB seed, then grow in sparse 64.00 GiB raw file via diskutil apfs resizeContainer
        base_dbr = work / "base32.dbr"
        packed_ramdisk.pack(raw32, base_dbr)
        _, extents = packed_ramdisk.regions(base_dbr.read_bytes())

        target = 64 * GIB
        raw64 = work / "seed64.raw"
        with raw64.open("wb") as f:
            f.truncate(target)
            for off, data in extents:
                f.seek(off)
                f.write(data)

        g_att = plistlib.loads(
            subprocess.check_output(
                ["hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage", "-nomount", "-nobrowse", "-plist", str(raw64)]
            )
        )
        stores = [e["dev-entry"] for e in g_att["system-entities"] if re.fullmatch(r"/dev/disk\d+", e.get("dev-entry", ""))]
        store = stores[0]
        try:
            listing = plistlib.loads(subprocess.check_output(["diskutil", "apfs", "list", "-plist"]))
            matches = [
                c for c in listing["Containers"]
                if any(s["DeviceIdentifier"] == Path(store).name for s in c.get("PhysicalStores", []))
            ]
            assert len(matches) == 1
            container = matches[0]["ContainerReference"]
            vol_uuid = matches[0]["Volumes"][0]["APFSVolumeUUID"].upper()
            subprocess.run(["diskutil", "apfs", "resizeContainer", container, "0"], check=True, stdout=subprocess.DEVNULL)
            # Verify fsck_apfs cleanly!
            container_dev = container if container.startswith("/dev/") else f"/dev/{container}"
            fsck = subprocess.run(["/sbin/fsck_apfs", "-n", "-l", container_dev], capture_output=True, text=True)
            assert fsck.returncode == 0, f"fsck_apfs failed: {fsck.stdout}\n{fsck.stderr}"
            after = plistlib.loads(subprocess.check_output(["diskutil", "apfs", "list", container, "-plist"]))["Containers"][0]
            assert after["Volumes"][0]["APFSVolumeUUID"].upper() == vol_uuid
        finally:
            subprocess.run(["hdiutil", "detach", store, "-force"], check=True, stdout=subprocess.DEVNULL)

        with raw64.open("rb") as f:
            hdr = f.read(4096)
        assert hdr[32:36] == b"NXSB"
        bsize = int.from_bytes(hdr[36:40], "little")
        blocks = int.from_bytes(hdr[40:48], "little")
        assert bsize == 4096 and blocks == target // 4096, f"Expected exact 64 GiB ({target//4096} blocks), got {blocks}"

        staged = work / "ipados27-data-seed-64g.dbr"
        meta = packed_ramdisk.pack(raw64, staged)
        check_meta, _ = packed_ramdisk.inspect(staged)
        assert check_meta["sha256"] == meta["sha256"]
        staged.replace(seed_out)
        meta.update(
            volume_uuid=vol_uuid,
            build="24A446",
            apfs_blocks=blocks,
            apfs_bytes=blocks * bsize,
            fsck_apfs_passed=True,
            skip_setup=True,
            no_auto_dim=True,
            output=str(seed_out),
        )
        meta_out.write_text(json.dumps(meta, indent=2) + "\n")
        print(
            f"      PASS: {seed_out.name} ({blocks * bsize / GIB:.2f} GiB logical, "
            f"{seed_out.stat().st_size / (1<<20):.2f} MiB packed, UUID={vol_uuid}, fsck_apfs OK)",
            flush=True,
        )
        return meta


def main():
    qpath = HERE / "qualified-inputs.json"
    assert qpath.is_file(), f"Run fetch_24a446_roots.py first; missing {qpath}"
    qualified = json.loads(qpath.read_text())["volumes"]
    priv, pub = ensure_owner_key()
    signed = sign_policies(qualified, priv, pub)
    layout = build_layout_and_bundle(signed)
    os_vol = next(v for v in signed if v["name"] == "OS")
    seed_meta = build_64g_data_seed(Path(os_vol["path"]))
    print("PASS: All 24A446 root policies, SHNGROOT v2 layout, and 64.00 GiB Data seed ready!", flush=True)
    print(json.dumps({"manifest_lba": layout["ipados_manifest_absolute_lba"], "end_lba": layout["ipados_layout_end_lba"], "data_uuid": seed_meta["volume_uuid"]}, indent=2))


if __name__ == "__main__":
    main()

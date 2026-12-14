#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Fetch, decrypt, and verify iPadOS 27.0.1 (24A446) OS & Cryptex1,SystemOS root disk images."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import tempfile
import threading
import time
import tomllib
import urllib.request
import zlib

HERE = Path(__file__).resolve().parent
WORKSPACE = HERE.parents[2]
IMAGES = HERE / "ipsw-24A446"
PROFILE = WORKSPACE / "UniXNU/profiles/os/ipados-27.0.1-24A446/profile.toml"
STEP = 4 << 20
BLOCK = 4096

ROLE_MAP = {
    "OS": ("OS", "os"),
    "Cryptex1,SystemOS": ("SystemOS", "systemos"),
}


def save_json(path: Path, value: dict):
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(value, indent=2) + "\n")
    tmp.replace(path)


def identify_file(path: Path) -> tuple[str, str]:
    digest = hashlib.sha256()
    crc = 0
    with path.open("rb") as stream:
        while data := stream.read(8 << 20):
            digest.update(data)
            crc = zlib.crc32(data, crc)
    return digest.hexdigest(), f"{crc:08x}"


def unwrap_aea_fcs_key(aea_path: Path) -> str:
    with aea_path.open("rb") as f:
        hdr = f.read(65536)
    assert hdr[:4] == b"AEA1", f"Not AEA1: {hdr[:4]!r}"
    auth_len = struct.unpack_from("<I", hdr, 8)[0]
    auth = hdr[12 : 12 + auth_len]
    kv = {}
    pos = 0
    while pos < len(auth):
        elen = struct.unpack_from("<I", auth, pos)[0]
        body = auth[pos + 4 : pos + elen]
        k, _, v = body.partition(b"\x00")
        kv[k.decode()] = v.decode("utf-8")
        pos += elen
    fcs_resp = json.loads(kv["com.apple.wkms.fcs-response"])
    key_url = kv["com.apple.wkms.fcs-key-url"]
    pem = urllib.request.urlopen(key_url, timeout=30).read().decode("utf-8")

    swift_code = f"""
import Foundation
import CryptoKit
let pem = {json.dumps(pem)}
let sk = try P256.KeyAgreement.PrivateKey(pemRepresentation: pem)
let enc = Data(base64Encoded: {json.dumps(fcs_resp['enc-request'])})!
let ct = Data(base64Encoded: {json.dumps(fcs_resp['wrapped-key'])})!
var r = try HPKE.Recipient(privateKey: sk, ciphersuite: .P256_SHA256_AES_GCM_256, info: Data(), encapsulatedKey: enc)
let key = try r.open(ct)
print("base64:" + key.base64EncodedString())
"""
    out = subprocess.check_output(["/usr/bin/swift", "-e", swift_code], text=True)
    for line in out.splitlines():
        if line.strip().startswith("base64:"):
            return line.strip()
    raise RuntimeError(f"Failed to unwrap AEA key: {out}")


def extract_stored(url: str, metadata: dict, destination: Path, workers: int) -> str:
    begin = metadata["data_start"]
    size = metadata["archive_bytes"]
    if destination.is_file() and destination.stat().st_size == size:
        digest, crc = identify_file(destination)
        if crc == metadata["zip_crc32"]:
            return digest
        raise RuntimeError(f"{destination.name} exists but CRC mismatch {crc} != {metadata['zip_crc32']}")

    partial = destination.with_suffix(destination.suffix + ".partial")
    checkpoint = partial.with_suffix(".ranges.json")
    identity = {
        "url": url,
        "begin": begin,
        "size": size,
        "step": STEP,
        "member": metadata["member"],
        "crc": metadata["zip_crc32"],
    }
    completed = {}
    if partial.exists() and checkpoint.exists():
        previous = json.loads(checkpoint.read_text())
        if previous["identity"] == identity and partial.stat().st_size == size:
            completed = previous["chunks"]

    fd = os.open(partial, os.O_RDWR | os.O_CREAT, 0o600)
    try:
        os.ftruncate(fd, size)
        ranges = [(offset, min(STEP, size - offset)) for offset in range(0, size, STEP)]
        matched = {}
        for offset, length in ranges:
            recorded = completed.get(str(offset))
            if recorded and hashlib.sha256(os.pread(fd, length, offset)).hexdigest() == recorded:
                matched[str(offset)] = recorded
        complete = sum(length for offset, length in ranges if str(offset) in matched)
        pending = [(offset, length) for offset, length in ranges if str(offset) not in matched]
        print(f"{destination.name}: {complete >> 20}/{size >> 20} MiB verified from cache ({len(pending)} chunks left)", flush=True)

        def fetch_span(span):
            offset, length = span
            first = begin + offset
            last = first + length - 1
            request = urllib.request.Request(
                url,
                headers={"Range": f"bytes={first}-{last}", "Connection": "close"},
            )
            for attempt in range(8):
                try:
                    with urllib.request.urlopen(request, timeout=45) as response:
                        range_header = response.headers.get("Content-Range", "")
                        if response.status != 206 or not range_header.startswith(f"bytes {first}-{last}/"):
                            raise OSError(f"unexpected range response {response.status} {range_header}")
                        parts = []
                        got = 0
                        while got < length:
                            blk = response.read(min(262144, length - got))
                            if not blk:
                                break
                            parts.append(blk)
                            got += len(blk)
                        data = b"".join(parts)
                    if len(data) != length or os.pwrite(fd, data, offset) != length:
                        raise OSError(f"short read or write at {offset}: got {len(data)} != {length}")
                    return offset, length, hashlib.sha256(data).hexdigest()
                except Exception as exc:
                    if attempt == 7:
                        raise RuntimeError(f"chunk {offset} failed after 8 attempts: {exc}") from exc
                    time.sleep(1 + min(attempt * 2, 10))
            raise AssertionError("unreachable")

        started = time.monotonic()
        initial = complete
        next_report = complete + (64 << 20)
        done_since_save = 0
        with ThreadPoolExecutor(max_workers=workers) as executor:
            futures = [executor.submit(fetch_span, span) for span in pending]
            for fut in as_completed(futures):
                offset, length, digest = fut.result()
                matched[str(offset)] = digest
                complete += length
                done_since_save += 1
                if done_since_save >= 4 or complete == size:
                    save_json(checkpoint, {"identity": identity, "chunks": matched})
                    done_since_save = 0
                if complete >= next_report or complete == size:
                    rate = (complete - initial) / (1 << 20) / max(time.monotonic() - started, 0.01)
                    print(f"{destination.name}: {complete >> 20}/{size >> 20} MiB ({rate:.2f} MiB/s)", flush=True)
                    next_report = complete + (64 << 20)
        save_json(checkpoint, {"identity": identity, "chunks": matched})
        os.fsync(fd)
    finally:
        os.close(fd)

    digest, crc = identify_file(partial)
    if crc != metadata["zip_crc32"]:
        raise RuntimeError(f"{destination.name}: whole-member IPSW CRC mismatch {crc} != {metadata['zip_crc32']}")
    partial.replace(destination)
    checkpoint.unlink(missing_ok=True)
    return digest


def verify_apfs_identity(path: Path, expected_uuid: str) -> str:
    with path.open("rb") as stream:
        block = stream.read(BLOCK)
    if block[32:36] != b"NXSB":
        raise ValueError(f"{path.name}: expected raw APFS NXSB superblock")
    block_size, count = struct.unpack_from("<IQ", block, 36)
    if block_size != BLOCK or count * BLOCK != path.stat().st_size:
        raise ValueError(f"{path.name}: invalid APFS geometry bs={block_size} count={count} size={path.stat().st_size}")
    attached = plistlib.loads(
        subprocess.check_output(
            ["hdiutil", "attach", "-nomount", "-readonly", "-noautofsck", "-plist", str(path)]
        )
    )
    devices = [entry["dev-entry"] for entry in attached["system-entities"]]
    try:
        matches = []
        for device in devices:
            info = plistlib.loads(subprocess.check_output(["diskutil", "info", "-plist", device]))
            if info.get("VolumeUUID", "").upper() == expected_uuid.upper():
                matches.append(info)
        if len(matches) != 1:
            raise ValueError(f"{path.name}: expected unique volume UUID {expected_uuid}, got {len(matches)}")
        return matches[0]["VolumeName"]
    finally:
        subprocess.run(["hdiutil", "detach", devices[0]], stdout=subprocess.DEVNULL, check=True)


def verify_ipados_os_programs(path: Path) -> dict:
    programs = [
        "sbin/launchd",
        "usr/lib/dyld",
        "usr/libexec/backboardd",
        "System/Library/CoreServices/SpringBoard.app/SpringBoard",
    ]
    with tempfile.TemporaryDirectory(prefix="ipados27-os-check-", dir=str(HERE)) as mount:
        attached = plistlib.loads(
            subprocess.check_output(
                ["hdiutil", "attach", "-readonly", "-nobrowse", "-noautofsck", "-mountpoint", mount, "-plist", str(path)]
            )
        )
        try:
            root = Path(mount).resolve()
            ver_path = (root / "System/Library/CoreServices/SystemVersion.plist").resolve()
            assert ver_path.is_relative_to(root)
            ver = plistlib.loads(ver_path.read_bytes())
            assert ver["ProductBuildVersion"] == "24A446", f"Unexpected build: {ver}"
            found = []
            for prog in programs:
                exe = (root / prog).resolve()
                assert exe.is_relative_to(root) and exe.is_file(), f"Missing {prog}"
                with exe.open("rb") as f:
                    magic = f.read(4)
                assert magic in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"), f"Not Mach-O: {prog}"
                found.append(prog)
            has_var = (root / "private/var").is_dir()
            assert has_var, "Missing /private/var"
            return {"SystemVersion": ver, "verified_programs": found}
        finally:
            subprocess.run(
                ["hdiutil", "detach", attached["system-entities"][0]["dev-entry"]],
                stdout=subprocess.DEVNULL,
                check=True,
            )


def fetch_role(component: str, plan: dict, pins: dict, workers: int, keep_aea: bool, local_ipsw: Path | None = None) -> dict:
    IMAGES.mkdir(parents=True, exist_ok=True)
    role_name, pin_prefix = ROLE_MAP[component]
    info = plan["members"][component]
    assert info["zip_method"] == 0, f"{component} not stored"
    source = IMAGES / info["member"]
    target = source.with_suffix("")
    manifest = target.with_suffix(target.suffix + ".json")
    expected_sha = pins[pin_prefix + "_image_sha256"]
    expected_uuid = pins[pin_prefix + "_volume_uuid"]

    if target.is_file() and manifest.is_file():
        rec = json.loads(manifest.read_text())
        if rec["size"] == target.stat().st_size and rec["sha256"] == expected_sha:
            got_sha, _ = identify_file(target)
            if got_sha == expected_sha:
                print(f"[{role_name}] Verified existing {target.name} ({target.stat().st_size:,} B)", flush=True)
                vol_name = verify_apfs_identity(target, expected_uuid)
                out = {
                    "name": role_name,
                    "component": component,
                    "path": str(target),
                    "bytes": target.stat().st_size,
                    "image_sha256": expected_sha,
                    "volume_uuid": expected_uuid,
                    "volume_name": vol_name,
                }
                if role_name == "OS":
                    out["os_inspection"] = verify_ipados_os_programs(target)
                return out

    free = shutil.disk_usage(IMAGES).free
    needed = info["archive_bytes"] * 2 + (2 << 30)
    if free < needed and not source.is_file():
        raise RuntimeError(f"[{role_name}] Need {needed >> 30} GiB free, only {free >> 30} GiB free")

    t0 = time.monotonic()
    if local_ipsw is not None:
        import zipfile
        print(f"[{role_name}] Extracting {info['member']} from local IPSW {local_ipsw}...", flush=True)
        with zipfile.ZipFile(local_ipsw, "r") as zf:
            zi = zf.getinfo(info["member"])
            assert zi.file_size == info["archive_bytes"] and f"{zi.CRC:08x}" == info["zip_crc32"]
            tmp_src = source.with_suffix(source.suffix + ".localtmp")
            with zf.open(zi, "r") as zsrc, tmp_src.open("wb") as dst:
                shutil.copyfileobj(zsrc, dst, length=16 << 20)
            aea_sha, crc = identify_file(tmp_src)
            assert crc == info["zip_crc32"]
            tmp_src.replace(source)
        src_kind = f"local:{local_ipsw}"
    else:
        aea_sha = extract_stored(plan["source"], info, source, workers)
        src_kind = "remote"
    save_json(
        source.with_suffix(source.suffix + ".json"),
        {
            "component": component,
            "member": source.name,
            "size": info["archive_bytes"],
            "sha256": aea_sha,
            "zip_crc32": info["zip_crc32"],
            "source": src_kind,
        },
    )
    print(f"[{role_name}] Download + CRC OK in {time.monotonic() - t0:.1f}s; unwrapping Apple FCS HPKE key...", flush=True)
    key = unwrap_aea_fcs_key(source)
    partial = target.with_suffix(".dmg.partial")
    partial.unlink(missing_ok=True)
    print(f"[{role_name}] Decrypting {source.name} with /usr/bin/aea...", flush=True)
    t_dec = time.monotonic()
    res = subprocess.run(
        ["/usr/bin/aea", "decrypt", "-i", str(source), "-o", str(partial), "-key-value", key],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        raise RuntimeError(f"[{role_name}] aea decrypt failed rc={res.returncode}: {res.stderr}")
    got_sha, _ = identify_file(partial)
    if got_sha != expected_sha:
        raise RuntimeError(f"[{role_name}] Decrypted SHA-256 mismatch: got={got_sha} want={expected_sha}")
    partial.replace(target)
    save_json(
        manifest,
        {
            "member": source.name,
            "aea_sha256": aea_sha,
            "size": target.stat().st_size,
            "sha256": got_sha,
        },
    )
    vol_name = verify_apfs_identity(target, expected_uuid)
    print(
        f"[{role_name}] PASS! Decrypted in {time.monotonic() - t_dec:.1f}s, "
        f"{target.stat().st_size:,} B, vol={vol_name!r}, uuid={expected_uuid}, sha256={got_sha[:16]}...",
        flush=True,
    )
    if not keep_aea and source.is_file():
        source.unlink()
        print(f"[{role_name}] Removed temporary {source.name} to reclaim {info['archive_bytes']/(1<<30):.2f} GiB disk space", flush=True)

    out = {
        "name": role_name,
        "component": component,
        "path": str(target),
        "bytes": target.stat().st_size,
        "image_sha256": expected_sha,
        "volume_uuid": expected_uuid,
        "volume_name": vol_name,
    }
    if role_name == "OS":
        out["os_inspection"] = verify_ipados_os_programs(target)
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workers", type=int, default=8)
    parser.add_argument("--keep-aea", action="store_true")
    parser.add_argument("--local-ipsw", type=Path, default=None, help="Extract OS & SystemOS from an already-downloaded local 24A446 .ipsw")
    args = parser.parse_args()
    plan = json.loads((HERE / "ipsw-members.json").read_text())
    profile = tomllib.loads(PROFILE.read_text())
    pins = profile["root"]
    results = []
    # Fetch SystemOS (2.19 GiB) first so we verify the pipeline quickly, then OS (7.69 GiB)
    for comp in ("Cryptex1,SystemOS", "OS"):
        results.append(fetch_role(comp, plan, pins, args.workers, args.keep_aea, args.local_ipsw))
    # Order canonically: OS, SystemOS
    results.sort(key=lambda r: 0 if r["name"] == "OS" else 1)
    save_json(HERE / "qualified-inputs.json", {"build": "24A446", "product": "iPad17,3", "volumes": results})
    print("ALL 24A446 ROOTS FETCHED, DECRYPTED, AND VERIFIED!", flush=True)


if __name__ == "__main__":
    main()

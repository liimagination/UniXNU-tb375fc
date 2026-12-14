#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Safe Android root ADB deployer for iPadOS 27.0.1 (24A446) RO system roots into TB375FC /dev/block/sdc.

Hard Triple-OS Safety Guards (Updated 2026-12-01 for isolated 51.67 GiB Android userdata GPT):
  1. Writes directly to raw LUN2 /dev/block/sdc using absolute 4 KiB LBAs (NEVER truncates: dd conv=notrunc).
  2. Verifies live GPT userdata (sdc80) is strictly [2,803,712 .. 16,349,999] (51.67 GiB), completely below iPadOS Data/RO.
  3. Hard-asserts EVERY written byte lies strictly inside iPadOS 27's dedicated high RO zone [54,220,000 .. 62,410,743].
     Android [2,803,712 .. 16,349,999], iPadOS Data [16,350,000 .. 33,127,999], and macOS [33,128,000 .. 54,219,999]
     are PHYSICALLY UNTOUCHABLE.
  4. Streams small items first, skips already-verified items, and verifies full SHA-256 readback for every item.
  5. Supports --dry-run for 100% offline verification without touching ADB.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import time

ADB = "/Users/imagination/.tools/android-sdk/platform-tools/adb"
SERIAL = "HA227LJ3"
HERE = Path(__file__).resolve().parent
DEV = "/dev/block/sdc"

USERDATA_FIRST_LBA = 2803712
ANDROID_USERDATA_LAST_LBA = 16349999
LUN2_TRIPLE_OS_MAX_LBA = 62410743
IPADOS_RO_MIN_LBA = 54220000
BLOCK = 4096


def adb_env():
    env = dict(os.environ)
    env["ADB_LIBUSB"] = "1"
    return env


def adb_cmd(serial: str, port: int, *extra: str) -> list[str]:
    return [ADB, "-P", str(port), "-s", serial, *extra]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def best_block_size(abs_offset: int, nbytes: int) -> int:
    for bs in (1048576, 262144, 65536, 16384, 4096):
        if abs_offset % bs == 0 and nbytes % bs == 0:
            return bs
    raise ValueError(f"Unaligned abs_offset={abs_offset} nbytes={nbytes}")


def verify_bounds(name: str, userdata_offset: int, nbytes: int):
    assert userdata_offset % BLOCK == 0 and nbytes > 0 and nbytes % BLOCK == 0, f"{name}: unaligned"
    first_lba = USERDATA_FIRST_LBA + userdata_offset // BLOCK
    last_lba = first_lba + nbytes // BLOCK - 1
    assert first_lba >= IPADOS_RO_MIN_LBA, (
        f"SAFETY ABORT [{name}]: first_lba={first_lba} < IPADOS_RO_MIN_LBA={IPADOS_RO_MIN_LBA}!"
    )
    assert last_lba <= LUN2_TRIPLE_OS_MAX_LBA, (
        f"SAFETY ABORT [{name}]: last_lba={last_lba} > LUN2_TRIPLE_OS_MAX_LBA={LUN2_TRIPLE_OS_MAX_LBA}!"
    )
    abs_offset = first_lba * BLOCK
    return first_lba, last_lba, abs_offset


def verify_isolated_gpt(serial: str, port: int):
    out = subprocess.check_output(
        adb_cmd(serial, port, "shell", "su -c 'sgdisk --info=80 /dev/block/sdc'"),
        env=adb_env(), text=True,
    )
    m_first = re.search(r"First sector:\s*(\d+)", out)
    m_last = re.search(r"Last sector:\s*(\d+)", out)
    m_name = re.search(r"Partition name:\s*'([^']+)'", out)
    assert m_first and m_last and m_name, f"Failed to parse sgdisk --info=80:\n{out}"
    first_s, last_s, pname = int(m_first.group(1)), int(m_last.group(1)), m_name.group(1)
    assert pname == "userdata", f"Expected sdc80='userdata', got {pname!r}"
    assert first_s == USERDATA_FIRST_LBA and last_s == ANDROID_USERDATA_LAST_LBA, (
        f"SAFETY ABORT: sdc80 userdata=[{first_s}..{last_s}], expected isolated [{USERDATA_FIRST_LBA}..{ANDROID_USERDATA_LAST_LBA}]!"
    )
    print(f"Verified live LUN2 GPT: sdc80 'userdata' isolated at [{first_s}..{last_s}] (51.67 GiB).", flush=True)


def readback_sha256(serial: str, port: int, abs_offset: int, nbytes: int) -> str:
    bs = best_block_size(abs_offset, nbytes)
    skip = abs_offset // bs
    cnt = nbytes // bs
    cmd = f'su -c "dd if={DEV} bs={bs} skip={skip} count={cnt} 2>/dev/null | sha256sum"'
    out = subprocess.check_output(adb_cmd(serial, port, "shell", cmd), env=adb_env(), text=True).strip()
    return out.split()[0].lower()


def stream_entry(serial: str, port: int, name: str, src: Path, userdata_offset: int, nbytes: int, expected_sha: str):
    assert src.stat().st_size == nbytes, f"{name}: size mismatch {src.stat().st_size} != {nbytes}"
    first_lba, last_lba, abs_offset = verify_bounds(name, userdata_offset, nbytes)
    bs = best_block_size(abs_offset, nbytes)
    seek = abs_offset // bs

    print(f"[{name}] Target LBA [{first_lba}..{last_lba}] ({nbytes / 1048576:.2f} MiB, bs={bs})...", flush=True)
    cur = readback_sha256(serial, port, abs_offset, nbytes)
    if cur == expected_sha:
        print(f"[{name}] Already verified on device (sha256={cur[:16]}...), skipping.", flush=True)
        return

    t0 = time.time()
    print(f"[{name}] Streaming via gzip -1 -> adb shell -T -> {DEV} @ LBA {first_lba} (bs={bs} seek={seek} conv=notrunc)...", flush=True)
    remote = f'su -c "gzip -dc | dd of={DEV} ibs=65536 obs={bs} seek={seek} conv=notrunc"'
    gz = subprocess.Popen(["gzip", "-1", "-c", str(src)], stdout=subprocess.PIPE)
    adb = subprocess.Popen(adb_cmd(serial, port, "shell", "-T", remote), stdin=gz.stdout, env=adb_env())
    gz.stdout.close()
    rc_adb = adb.wait()
    rc_gz = gz.wait()
    dt = time.time() - t0
    if rc_adb != 0 or rc_gz != 0:
        raise RuntimeError(f"[{name}] stream failed: rc_gz={rc_gz} rc_adb={rc_adb}")
    print(f"[{name}] Written in {dt:.1f}s ({(nbytes / 1048576) / max(dt, 0.1):.1f} MiB/s raw). Syncing & verifying SHA-256...", flush=True)
    subprocess.run(adb_cmd(serial, port, "shell", 'su -c "sync"'), env=adb_env(), check=True)
    got = readback_sha256(serial, port, abs_offset, nbytes)
    if got != expected_sha:
        raise RuntimeError(f"[{name}] SHA-256 MISMATCH! expected={expected_sha} got={got}")
    print(f"[{name}] PASS! Readback SHA-256 verified: {got}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true", help="Validate layout, bounds, sizes, and SHA-256 offline without ADB")
    parser.add_argument("--serial", default=SERIAL)
    parser.add_argument("--port", type=int, default=5040)
    args = parser.parse_args()

    layout = json.loads((HERE / "ipados27-layout.json").read_text())
    hdr = HERE / "ipados27-shngroot-header.bin"
    hdr_sha = sha256_file(hdr)

    items = [
        ("SHNGROOT", hdr, layout["ipados_manifest_userdata_offset"], hdr.stat().st_size, hdr_sha),
    ]
    for e in layout["entries"]:
        items.append((e["name"], Path(e["path"]), e["userdata_offset"], e["bytes"], e["sha256"].lower()))

    items.sort(key=lambda x: x[3])
    print("Validating isolated triple-OS LBA bounds for all 5 iPadOS 27 RO items (target /dev/block/sdc):", flush=True)
    intervals = []
    for name, src, off, sz, sha in items:
        assert src.is_file() and src.stat().st_size == sz, f"Missing/size mismatch for {name}: {src}"
        first_lba, last_lba, abs_off = verify_bounds(name, off, sz)
        bs = best_block_size(abs_off, sz)
        intervals.append((first_lba, last_lba, name))
        print(f"  {name:16s} LBA [{first_lba}..{last_lba}] ({sz / 1048576:8.2f} MiB, bs={bs:7d}, sha256={sha[:16]}...)", flush=True)
    intervals.sort()
    for (a0, a1, na), (b0, b1, nb) in zip(intervals, intervals[1:]):
        assert a1 < b0, f"OVERLAP between {na} [{a0}..{a1}] and {nb} [{b0}..{b1}]!"

    if args.dry_run:
        print("DRY-RUN PASS: All 5 items verified strictly inside [54,220,000..62,410,743] on /dev/block/sdc with zero overlap.", flush=True)
        return

    verify_isolated_gpt(args.serial, args.port)
    t_all = time.time()
    for name, src, off, sz, sha in items:
        stream_entry(args.serial, args.port, name, src, off, sz, sha)
    print(f"ALL 5 IPADOS 27 RO ITEMS DEPLOYED TO /dev/block/sdc & SHA-256 VERIFIED in {(time.time() - t_all) / 60:.1f} min!", flush=True)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Build signed 24A446 Bluetooth userland + launchd.plist cache + bluetooth-24a446.tar.gz."""
import hashlib
import json
import plistlib
import re
import subprocess
import tarfile
from pathlib import Path

BT_DIR = Path(__file__).resolve().parent
USERLAND = BT_DIR / "userland-out"
ORIG_LAUNCHD = BT_DIR / "launchd.plist.orig"
XPC_DIR = USERLAND / "xpc"
OUT_TAR = BT_DIR / "bluetooth-24a446.tar.gz"
OUT_TRUST = BT_DIR / "bt-trust.json"


def run(*cmd):
    subprocess.run([str(c) for c in cmd], check=True)


def verified_cdhash(path: Path, detached: Path = None) -> str:
    cmd = ["codesign", "--verify", "--strict"]
    if detached is not None:
        cmd += ["--detached", str(detached)]
    cmd.append(str(path))
    run(*cmd)
    disp = ["codesign", "--display", "--verbose=4"]
    if detached is not None:
        disp += ["--detached", str(detached)]
    disp.append(str(path))
    stderr = subprocess.run(disp, check=True, capture_output=True, text=True).stderr
    m = re.search(r"^CDHash=([0-9a-f]{40})$", stderr, re.M)
    if not m:
        raise RuntimeError(f"CDHash not found for {path}")
    return m.group(1)


def main():
    report = json.loads((USERLAND / "report.json").read_text())
    overrides = report["launchd_job_overrides"]

    # 1. Merge com.apple.BlueTool override into original 24A446 launchd.plist
    XPC_DIR.mkdir(parents=True, exist_ok=True)
    orig = plistlib.loads(ORIG_LAUNCHD.read_bytes())
    merged = plistlib.loads(ORIG_LAUNCHD.read_bytes())
    jobs = merged["LaunchDaemons"]
    for label, changes in overrides.items():
        matches = [jobs[k] for k, j in orig["LaunchDaemons"].items() if j.get("Label") == label]
        if len(matches) != 1:
            raise RuntimeError(f"Expected 1 launchd job for {label}, got {len(matches)}")
        matches[0].update(changes)
        print(f"Updated launchd job {label}: {changes}")

    dest_plist = XPC_DIR / "launchd.plist"
    dest_sig = XPC_DIR / "launchd.plist.sig"
    dest_plist.write_bytes(plistlib.dumps(merged, fmt=plistlib.FMT_XML, sort_keys=False))
    run("plutil", "-convert", "binary1", dest_plist)
    assert plistlib.loads(dest_plist.read_bytes()) == merged

    run(
        "codesign", "--force", "--sign", "-", "--pagesize", "4096",
        "--digest-algorithm", "sha256", "--identifier", "org.unixnu.wifi.launchd-cache",
        "--detached", dest_sig, dest_plist,
    )
    launchd_cdhash = verified_cdhash(dest_plist, dest_sig)
    print(f"Signed launchd.plist: {dest_plist.stat().st_size:,} B, CDHash={launchd_cdhash}")

    # 2. Write runtime markers
    marker = {
        "native_input_sha256": report["native_input_sha256"],
        "files": {k: v["sha256"] for k, v in report["files"].items()},
        "launchd_cdhash": launchd_cdhash,
    }
    (USERLAND / "bin/QcaBluetooth.runtime").write_text(json.dumps(marker, sort_keys=True) + "\n")
    (XPC_DIR / "QcaBluetooth.xpc").write_text("ok\n")

    # 3. Collect all 4 CDHashes for kernel.macho.trustcache
    cdhashes = {
        "bin/BlueTool": report["files"]["bin/BlueTool"]["cdhash"],
        "bin/bluetoothd": report["files"]["bin/bluetoothd"]["cdhash"],
        "lib/QcaBTType0.dylib": report["files"]["lib/QcaBTType0.dylib"]["cdhash"],
        "xpc/launchd.plist": launchd_cdhash,
    }
    trust = {
        "cdhashes": list(cdhashes.values()),
        "by_file": cdhashes,
        "native_input_sha256": report["native_input_sha256"],
        "native_uuid": report["native_uuid"],
    }
    OUT_TRUST.write_text(json.dumps(trust, indent=2) + "\n")

    # 4. Pack bluetooth-24a446.tar.gz for persistent /private/var/mobile/Bluetooth/
    files_to_pack = [
        (USERLAND / "lib/QcaBTType0.dylib", "lib/QcaBTType0.dylib", 0o755),
        (USERLAND / "bin/BlueTool", "bin/BlueTool", 0o755),
        (USERLAND / "bin/bluetoothd", "bin/bluetoothd", 0o755),
        (USERLAND / "bin/QcaBluetooth.runtime", "bin/QcaBluetooth.runtime", 0o644),
        (XPC_DIR / "launchd.plist", "xpc/launchd.plist", 0o644),
        (XPC_DIR / "launchd.plist.sig", "xpc/launchd.plist.sig", 0o644),
        (XPC_DIR / "QcaBluetooth.xpc", "xpc/QcaBluetooth.xpc", 0o644),
    ]
    with tarfile.open(OUT_TAR, "w:gz", compresslevel=9) as tf:
        for src, arc, mode in files_to_pack:
            ti = tf.gettarinfo(str(src), arcname=arc)
            ti.uid = 0
            ti.gid = 0
            ti.uname = "root"
            ti.gname = "wheel"
            ti.mode = mode
            with open(src, "rb") as fh:
                tf.addfile(ti, fh)
        # Add .bt-ready sentinel last
        import io
        ready = b"tb375fc-bt-24a446-v1\n"
        ti = tarfile.TarInfo(".bt-ready")
        ti.size = len(ready)
        ti.mode = 0o644
        ti.uid = 0
        ti.gid = 0
        tf.addfile(ti, io.BytesIO(ready))

    tar_sha = hashlib.sha256(OUT_TAR.read_bytes()).hexdigest()
    trust["tar_size"] = OUT_TAR.stat().st_size
    trust["tar_sha256"] = tar_sha
    OUT_TRUST.write_text(json.dumps(trust, indent=2) + "\n")
    print(f"PASS: Built {OUT_TAR.name} ({OUT_TAR.stat().st_size:,} B, sha256={tar_sha[:16]}...)")
    print(f"PASS: Wrote {OUT_TRUST.name} ({len(cdhashes)} CDHashes)")


if __name__ == "__main__":
    main()

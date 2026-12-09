#!/usr/bin/env python3
"""Build, ad-hoc 4K-sign, and package MaliBench.ipa (arm64 iPadOS Metal GPU Benchmark)."""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import zipfile


def main() -> int:
    here = Path(__file__).resolve().parent
    sources = sorted((here / "Sources").rglob("*.swift"))
    sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()

    build_dir = here / "build"
    app_dir = build_dir / "MaliBench.app"
    ipa_path = build_dir / "MaliBench.ipa"
    if app_dir.exists():
        shutil.rmtree(app_dir)
    app_dir.mkdir(parents=True, exist_ok=True)

    # First verify MSL shader source compiles cleanly with host macOS Metal runtime!
    print("[1/3] Validating MSL shaders with host macOS Metal compiler...", flush=True)
    msl_check = here / "build/check_msl.swift"
    msl_check.write_text(
        'import Foundation\nimport Metal\n'
        'let dev = MTLCreateSystemDefaultDevice()!\n'
        'let opts = MTLCompileOptions()\nopts.fastMathEnabled = true\n'
        'let lib = try dev.makeLibrary(source: BenchShaders.mslSource, options: opts)\n'
        'print("MSL OK! functions =", lib.functionNames.sorted())\n'
    )
    subprocess.run(
        ["xcrun", "swift", str(here / "Sources/BenchShaders.swift"), str(msl_check)],
        check=True,
    )

    print(f"[2/3] Compiling MaliBench ({len(sources)} Swift files + CpuBench.c, arm64-apple-ios18.0)...", flush=True)
    cpu_obj = build_dir / "CpuBench.o"
    subprocess.run(
        [
            "xcrun", "--sdk", "iphoneos", "clang",
            "-O2", "-arch", "arm64", "-miphoneos-version-min=18.0",
            "-isysroot", sdk,
            "-c", str(here / "Sources/CpuBench.c"),
            "-o", str(cpu_obj),
        ],
        check=True,
    )
    bin_path = app_dir / "MaliBench"
    subprocess.run(
        [
            "xcrun", "--sdk", "iphoneos", "swiftc",
            "-O",
            "-target", "arm64-apple-ios18.0",
            "-sdk", sdk,
            "-swift-version", "5",
            "-parse-as-library",
            "-module-name", "MaliBench",
            "-import-objc-header", str(here / "Sources/CpuBench.h"),
            "-framework", "SwiftUI",
            "-framework", "UIKit",
            "-framework", "Foundation",
            "-framework", "Metal",
            "-framework", "IOSurface",
            "-framework", "QuartzCore",
            "-o", str(bin_path),
            str(cpu_obj),
            *[str(p) for p in sources],
        ],
        check=True,
    )
    subprocess.run(["xcrun", "strip", "-x", str(bin_path)], check=True)
    shutil.copy2(here / "Info.plist", app_dir / "Info.plist")
    (app_dir / "PkgInfo").write_bytes(b"APPL????")

    print("[3/3] 4K ad-hoc signing and packaging MaliBench.ipa...", flush=True)
    subprocess.run(
        [
            "codesign", "--force", "--sign", "-",
            "--pagesize", "4096",
            "--identifier", "dev.tb375fc.malibench",
            "--entitlements", str(here / "Entitlements.plist"),
            str(app_dir),
        ],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", "--deep", str(app_dir)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(app_dir)],
        capture_output=True, text=True, check=True,
    ).stderr
    cdhash = re.search(r"^CDHash=([a-f0-9]+)$", detail, re.M).group(1)
    pagesize = int(re.search(r"^Page size=(\d+)$", detail, re.M).group(1))

    if ipa_path.exists():
        ipa_path.unlink()
    with zipfile.ZipFile(ipa_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for item in sorted(app_dir.rglob("*")):
            if item.is_dir():
                continue
            rel = item.relative_to(app_dir.parent)
            zf.write(item, f"Payload/{rel.as_posix()}")

    sha256 = hashlib.sha256(ipa_path.read_bytes()).hexdigest()
    meta = {
        "bundle_id": "dev.tb375fc.malibench",
        "ipa": str(ipa_path),
        "ipa_bytes": ipa_path.stat().st_size,
        "ipa_sha256": sha256,
        "cdhash": cdhash,
        "pagesize": pagesize,
    }
    (build_dir / "build.json").write_text(json.dumps(meta, indent=2) + "\n")
    print(f"PASS: MaliBench.ipa ({meta['ipa_bytes']:,} B, sha256={sha256}, CDHash={cdhash}, pagesize={pagesize})")
    return 0


if __name__ == "__main__":
    sys.exit(main())

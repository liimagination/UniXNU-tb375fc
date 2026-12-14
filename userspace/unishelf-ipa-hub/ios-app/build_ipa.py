#!/usr/bin/env python3
"""Build, ad-hoc 4K-sign, and package UniShelf.ipa using Xcode's iPhoneOS SDK.

Works without requiring `xcodegen` or a paid signing profile.
Outputs:
  - ios-app/build/UniShelf.app
  - ios-app/build/UniShelf.ipa
  - ios-app/build/build.json
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import zipfile


def detect_sdk() -> tuple[Path, str]:
    sdk_path = subprocess.check_output(
        ["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True
    ).strip()
    sdk_ver = subprocess.check_output(
        ["xcrun", "--sdk", "iphoneos", "--show-sdk-version"], text=True
    ).strip()
    return Path(sdk_path), sdk_ver


def collect_swift_sources(sources_dir: Path) -> list[Path]:
    files = sorted(sources_dir.rglob("*.swift"))
    if not files:
        raise RuntimeError(f"No .swift sources found under {sources_dir}")
    return files


def compile_assets(xcassets: Path, app_dir: Path, min_os: str, tmp_dir: Path) -> bool:
    if not xcassets.is_dir():
        return False
    find_res = subprocess.run(["xcrun", "--find", "actool"], capture_output=True, text=True)
    if find_res.returncode != 0 or not find_res.stdout.strip():
        return False
    partial_plist = tmp_dir / "assetcatalog_generated_info.plist"
    cmd = [
        "xcrun", "--sdk", "iphoneos", "actool",
        str(xcassets),
        "--compile", str(app_dir),
        "--platform", "iphoneos",
        "--minimum-deployment-target", min_os,
        "--app-icon", "AppIcon",
        "--accent-color", "AccentColor",
        "--target-device", "ipad",
        "--output-partial-info-plist", str(partial_plist),
        "--errors", "--warnings",
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print(f"[warn] actool failed ({res.returncode}); falling back to direct icon PNG copies.\n{res.stdout}\n{res.stderr}")
        return False
    return True


def pack_ipa(app_dir: Path, ipa_path: Path) -> None:
    if ipa_path.exists():
        ipa_path.unlink()
    with zipfile.ZipFile(ipa_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for item in sorted(app_dir.rglob("*")):
            if item.is_dir():
                continue
            rel = item.relative_to(app_dir.parent)
            arcname = f"Payload/{rel.as_posix()}"
            zf.write(item, arcname)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Build & 4K-sign UniShelf.ipa")
    parser.add_argument(
        "--arch",
        default="arm64",
        choices=["arm64", "arm64e"],
        help="Target CPU architecture (default: arm64 for third-party iOS/iPadOS apps)",
    )
    parser.add_argument(
        "--min-ios",
        default="18.0",
        help="Minimum iOS/iPadOS deployment target for swiftc (default: 18.0)",
    )
    parser.add_argument(
        "--swift-version",
        default="6",
        choices=["5", "6"],
        help="Swift language mode (default: 6)",
    )
    parser.add_argument(
        "--pagesize",
        default="4096",
        help="codesign page size in bytes (default: 4096 for TB375FC 4K signing)",
    )
    parser.add_argument(
        "--no-strip",
        action="store_true",
        help="Keep local symbols in UniShelf Mach-O binary",
    )
    parser.add_argument(
        "--typecheck-only",
        action="store_true",
        help="Only run swiftc -typecheck without linking or packaging",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    here = Path(__file__).resolve().parent
    sources_dir = here / "Sources"
    resources_dir = here / "Resources"
    xcassets = resources_dir / "Assets.xcassets"
    info_plist = here / "Info.plist"
    entitlements = here / "Entitlements.plist"

    build_dir = here / "build"
    app_dir = build_dir / "UniShelf.app"
    ipa_path = build_dir / "UniShelf.ipa"
    meta_path = build_dir / "build.json"
    tmp_dir = build_dir / "tmp"

    sdk_path, sdk_ver = detect_sdk()
    swift_files = collect_swift_sources(sources_dir)
    target_triple = f"{args.arch}-apple-ios{args.min_ios}"

    print(f"Building UniShelf ({len(swift_files)} Swift files)")
    print(f"  SDK   : {sdk_path} ({sdk_ver})")
    print(f"  Target: {target_triple} (Swift {args.swift_version})")

    if args.typecheck_only:
        cmd = [
            "xcrun", "--sdk", "iphoneos", "swiftc",
            "-typecheck",
            "-target", target_triple,
            "-sdk", str(sdk_path),
            "-swift-version", args.swift_version,
            "-parse-as-library",
            "-module-name", "UniShelf",
            *[str(p) for p in swift_files],
        ]
        subprocess.run(cmd, check=True)
        print("Typecheck passed with 0 errors.")
        return 0

    if app_dir.exists():
        shutil.rmtree(app_dir)
    if tmp_dir.exists():
        shutil.rmtree(tmp_dir)
    app_dir.mkdir(parents=True, exist_ok=True)
    tmp_dir.mkdir(parents=True, exist_ok=True)

    binary_path = app_dir / "UniShelf"
    compile_cmd = [
        "xcrun", "--sdk", "iphoneos", "swiftc",
        "-O",
        "-target", target_triple,
        "-sdk", str(sdk_path),
        "-swift-version", args.swift_version,
        "-parse-as-library",
        "-module-name", "UniShelf",
        "-framework", "SwiftUI",
        "-framework", "UIKit",
        "-framework", "Foundation",
        "-framework", "CryptoKit",
        "-framework", "Network",
        "-framework", "UniformTypeIdentifiers",
        "-lz",
        "-Xlinker", "-rpath", "-Xlinker", "@executable_path/Frameworks",
        "-o", str(binary_path),
        *[str(p) for p in swift_files],
    ]
    subprocess.run(compile_cmd, check=True)

    if not args.no_strip:
        subprocess.run(["xcrun", "strip", "-x", str(binary_path)], check=True)

    # Bundle metadata & icons
    shutil.copy2(info_plist, app_dir / "Info.plist")
    (app_dir / "PkgInfo").write_bytes(b"APPL????")

    compiled_car = compile_assets(xcassets, app_dir, args.min_ios, tmp_dir)
    appiconset = xcassets / "AppIcon.appiconset"
    if appiconset.is_dir():
        for png in sorted(appiconset.glob("AppIcon-*.png")):
            shutil.copy2(png, app_dir / png.name)
    icon_512 = resources_dir / "AppIcon-512.png"
    if icon_512.is_file():
        shutil.copy2(icon_512, app_dir / icon_512.name)

    # Ad-hoc 4K page-size codesign
    codesign_cmd = [
        "codesign", "--force", "--sign", "-",
        "--pagesize", str(args.pagesize),
        "--identifier", "dev.unishelf.hub",
        "--entitlements", str(entitlements),
        str(app_dir),
    ]
    subprocess.run(codesign_cmd, check=True)
    subprocess.run(["codesign", "--verify", "--strict", "--deep", str(app_dir)], check=True)

    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(app_dir)],
        capture_output=True, text=True, check=True,
    ).stderr
    cdhash_match = re.search(r"^CDHash=([a-f0-9]+)$", detail, re.M)
    pagesize_match = re.search(r"^Page size=(\d+)$", detail, re.M)
    cdhash = cdhash_match.group(1) if cdhash_match else "unknown"
    page_size = int(pagesize_match.group(1)) if pagesize_match else 0

    pack_ipa(app_dir, ipa_path)
    ipa_sha256 = hashlib.sha256(ipa_path.read_bytes()).hexdigest()

    meta = {
        "app": str(app_dir),
        "ipa": str(ipa_path),
        "binarySizeBytes": binary_path.stat().st_size,
        "ipaSizeBytes": ipa_path.stat().st_size,
        "ipaSHA256": ipa_sha256,
        "target": target_triple,
        "sdkVersion": sdk_ver,
        "swiftVersion": args.swift_version,
        "codesignPageSize": page_size,
        "cdhash": cdhash,
        "compiledAssetsCar": compiled_car,
    }
    meta_path.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")

    print("\nBuild succeeded!")
    print(f"  Mach-O : {binary_path} ({meta['binarySizeBytes']:,} B)")
    print(f"  IPA    : {ipa_path} ({meta['ipaSizeBytes']:,} B)")
    print(f"  SHA-256: {ipa_sha256}")
    print(f"  Sign   : ad-hoc, Page size={page_size}, CDHash={cdhash}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

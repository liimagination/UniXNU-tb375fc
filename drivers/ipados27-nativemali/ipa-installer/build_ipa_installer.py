#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build & 4K-sign TB375FC arm64e iPadOS 27.0.1 on-device IPA installer daemon."""
import json
from pathlib import Path
import re
import subprocess

HERE = Path(__file__).resolve().parent
SRC = HERE / "tb375fc-ipa-install.mm"
ENT = HERE / "entitlements.plist"
PLIST = HERE / "com.tb375fc.ipainstall.plist"
OUT = HERE / "tb375fc-ipa-install"
META = HERE / "build.json"

TC_BIN = Path("/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin")
SDK = Path("/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS26.5.sdk")


def main():
    clangxx = str(TC_BIN / "clang++")
    strip = str(TC_BIN / "strip")
    subprocess.run([
        clangxx,
        "-target", "arm64e-apple-ios27.0",
        "-isysroot", str(SDK),
        "-O2", "-DNDEBUG", "-std=gnu++17", "-fobjc-arc", "-fstack-protector-strong",
        "-Wno-deprecated-declarations",
        "-x", "objective-c++", str(SRC),
        "-lobjc",
        "-lz",
        "-framework", "Foundation",
        "-framework", "CoreFoundation",
        "-o", str(OUT),
    ], check=True)
    subprocess.run([strip, "-x", str(OUT)], check=True)
    subprocess.run([
        "codesign", "--force", "--sign", "-", "--pagesize", "4096",
        "--identifier", "com.tb375fc.ipainstall",
        "--entitlements", str(ENT),
        str(OUT),
    ], check=True)
    subprocess.run(["codesign", "--verify", "--strict", str(OUT)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(OUT)],
        capture_output=True, text=True, check=True,
    ).stderr
    cdhash = re.search(r"^CDHash=([a-f0-9]{40})$", detail, re.M)[1]
    assert re.search(r"^Page size=4096$", detail, re.M), detail
    meta = {
        "binary": str(OUT),
        "size": OUT.stat().st_size,
        "cdhash": cdhash,
        "plist": str(PLIST),
    }
    META.write_text(json.dumps(meta, indent=2) + "\n")
    print(f"Built {OUT.name}: {OUT.stat().st_size:,} B, 4K signed, CDHash={cdhash}")


if __name__ == "__main__":
    main()

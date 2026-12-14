#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build TB375FC iPadOS 27.0.1 (24A446) CoreAudio AudioServerPlugIn bundle (arm64e, 4K signed)."""
import json
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

AUDIO_DIR = Path(__file__).resolve().parent
REF = AUDIO_DIR / "ref"
OUT = AUDIO_DIR / "hal-out"


def main():
    ios = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    mac = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    bundle = OUT / "Tb375fcAudio.driver"
    shutil.rmtree(bundle, ignore_errors=True)
    bundle.mkdir(parents=True)

    with tempfile.TemporaryDirectory() as tmp:
        headers = Path(tmp) / "CoreAudio"
        headers.mkdir()
        for name in ("AudioServerPlugIn.h", "AudioHardwareBase.h", "AudioHardware.h"):
            (headers / name).symlink_to(Path(mac) / "System/Library/Frameworks/CoreAudio.framework/Headers" / name)
        executable = bundle / "ShengAudio"
        subprocess.run(
            [
                "xcrun", "clang",
                "-target", "arm64e-apple-ios27.0",
                "-isysroot", ios,
                "-I", tmp,
                "-I", str(REF),
                "-O2", "-g0",
                "-Wall", "-Wextra", "-Werror",
                "-bundle", "-fvisibility=hidden",
                "-framework", "CoreFoundation",
                "-framework", "IOKit",
                str(REF / "ShengAudioPlugIn.c"),
                "-o", str(executable),
            ],
            check=True,
        )

    shutil.copy(REF / "Info.plist", bundle / "Info.plist")
    subprocess.run(
        ["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.unixnu.sheng.audio", str(bundle)],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(bundle)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(bundle)],
        capture_output=True, text=True, check=True,
    ).stderr
    cdhash = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M).group(1)
    (OUT / "trust.json").write_text(json.dumps({"cdhash": cdhash}, indent=2) + "\n")
    print(f"PASS: Built {bundle} ({(bundle / 'ShengAudio').stat().st_size:,} B, CDHash={cdhash})")


if __name__ == "__main__":
    main()

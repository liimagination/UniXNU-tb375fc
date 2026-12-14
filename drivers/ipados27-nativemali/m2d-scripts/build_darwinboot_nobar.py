#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build isolated no-green-bar DarwinBoot.efi inside ipados27-bringup/m2d-root/darwinboot-build/.

Copies ram-expansion/uefi/{Conf,DarwinBootPkg} strictly read-only, removes the top-1/16 green
handoff bar from Entry.S (keeping the black framebuffer clear, cache flush, MMU shutdown, and
kernel jump 100% intact), builds RELEASE_CLANGPDB/AARCH64/DarwinBoot.efi, and verifies that
the green color constant 0xFF00FF00 is absent while GpuAddon/RootPolicies/PackedRAMDisk remain.
"""
import os
from pathlib import Path
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
WORKSPACE = HERE.parents[2]
RAM_UEFI = WORKSPACE / "local-artifacts/macos27-firstboot/ram-expansion/uefi"
UEFI_TREE = WORKSPACE / "local-artifacts/kernel27-rebuild/uefi-menu-only-20261110"
LLVM_X64_BIN = Path("/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin")
VENV_PY = WORKSPACE / ".tools/venv/bin/python"

BUILD_ROOT = HERE / "darwinboot-build"


def main():
    if BUILD_ROOT.exists():
        shutil.rmtree(BUILD_ROOT)
    (BUILD_ROOT / "Conf").mkdir(parents=True)
    for cfg in ("build_rule.txt", "target.txt", "tools_def.txt"):
        shutil.copy2(RAM_UEFI / "Conf" / cfg, BUILD_ROOT / "Conf" / cfg)
    shutil.copytree(RAM_UEFI / "DarwinBootPkg", BUILD_ROOT / "DarwinBootPkg")

    entry_s = BUILD_ROOT / "DarwinBootPkg/Driver/Entry.S"
    txt = entry_s.read_text()
    old_bar = """  // Paint the top 1/16 of the framebuffer green (BGRA 0xFF00FF00)
  // before cache maintenance, MMU shutdown and the branch to the kernel.
  cbz x4, 2f
  lsr x9, x5, #4
  bic x9, x9, #7
  mov w10, #0xFF00
  movk w10, #0xFF00, lsl #16
  mov x11, x4
3:
  stp w10, w10, [x11], #8
  subs x9, x9, #8
  b.hi 3b
  dsb sy
2:"""
    assert txt.count(old_bar) == 1, "Expected exact green bar block in Entry.S"
    txt = txt.replace(old_bar, "  // Green handoff bar disabled for clean boot display.\n2:", 1)
    assert "0xFF00" not in txt
    entry_s.write_text(txt)

    db_c = BUILD_ROOT / "DarwinBootPkg/Driver/DarwinBoot.c"
    ct = db_c.read_text()
    old_msg = 'DEBUG ((DEBUG_ERROR, "\\nExiting boot services. A green bar across the top\\nmarks the loader handoff before the kernel branch.\\n"));'
    assert ct.count(old_msg) == 1
    ct = ct.replace(old_msg, 'DEBUG ((DEBUG_ERROR, "\\nExiting boot services; jumping to XNU.\\n"));', 1)
    old_vsync = '" offline-legacy-cpu-present=1 vsync=60";'
    assert ct.count(old_vsync) == 1, "Expected trailing vsync=60 in DarwinBoot.c DisplayArgs"
    ct = ct.replace(old_vsync, '" offline-legacy-cpu-present=1";', 1)
    db_c.write_text(ct)

    env = dict(os.environ)
    env["PATH"] = f"{LLVM_X64_BIN}:{UEFI_TREE / 'BaseTools/BinWrappers/PosixLike'}:{env.get('PATH', '')}"
    env["WORKSPACE"] = str(BUILD_ROOT)
    env["PACKAGES_PATH"] = f"{BUILD_ROOT}:{UEFI_TREE}"
    env["EDK_TOOLS_PATH"] = str(UEFI_TREE / "BaseTools")
    env["CONF_PATH"] = str(BUILD_ROOT / "Conf")
    env["PYTHON_COMMAND"] = str(VENV_PY)

    log_p = BUILD_ROOT / "build-darwinboot.log"
    with log_p.open("w") as logf:
        r = subprocess.run(
            ["build", "-a", "AARCH64", "-t", "CLANGPDB", "-b", "RELEASE", "-p", "DarwinBootPkg/DarwinBoot.dsc"],
            cwd=BUILD_ROOT, env=env, stdout=logf, stderr=subprocess.STDOUT,
        )
    if r.returncode != 0:
        raise SystemExit("DarwinBoot build FAILED:\n" + log_p.read_text()[-4000:])

    built = BUILD_ROOT / "build/DarwinBoot/RELEASE_CLANGPDB/AARCH64/DarwinBoot.efi"
    assert built.is_file(), f"Missing {built}"
    dst = HERE / "DarwinBoot-nobar.efi"
    shutil.copy2(built, dst)
    raw = dst.read_bytes()
    assert b"GpuAddon\x00" in raw and b"RootPolicies\x00" in raw and b"PackedRAMDisk\x00" in raw
    assert b"green bar" not in raw
    print(f"PASS: built clean no-bar {dst.name} ({dst.stat().st_size:,} B)", flush=True)


if __name__ == "__main__":
    main()

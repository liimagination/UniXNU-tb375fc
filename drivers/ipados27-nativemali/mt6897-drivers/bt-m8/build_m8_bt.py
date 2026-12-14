#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build TB375FC iPadOS 27.0.1 (24A446) M8 Native MT6897 CONNSYS Bluetooth Archive.

Compiles:
  - bt-m8/qca-ref/src/qbt_transport.c  -> qbt_transport.o (XNU Skywalk UART.SK + kern.qbt_* sysctls)
  - bt-m8/Tb375fcBluetooth.cpp         -> Tb375fcBluetooth.o (MT6897 BGFSYS + BEIF H4 ring + IOService("bluetooth"))
into bt-m8/libTb375fcBluetooth.m8.a with ZERO __mod_init_func sections.
"""
import importlib.util
import json
import subprocess
from pathlib import Path

BT_DIR = Path(__file__).resolve().parent
HERE = BT_DIR.parent
WORKSPACE = HERE.parents[2]
STAGE4_PY = WORKSPACE / "local-artifacts/ipados27-bringup/stage4-drivers/build-stage4-drivers.py"
QCA_REF = BT_DIR / "qca-ref"


def load_stage4():
    spec = importlib.util.spec_from_file_location("stage4_mod", STAGE4_PY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def build_compile_cmd(crec_path: Path, src: Path, obj: Path, extra_flags: list[str]) -> tuple[list[str], str]:
    crec = json.JSONDecoder().raw_decode(crec_path.read_text())[0]
    cmd = []
    skip_next = False
    for tok in crec["arguments"]:
        if skip_next:
            skip_next = False
            continue
        if tok in ("-MF", "-MJ"):
            skip_next = True
            continue
        if tok in ("-MD", "-MP"):
            continue
        if tok == crec["file"]:
            cmd.append(str(src))
        elif tok == crec["output"]:
            cmd.append(str(obj))
        else:
            cmd.append(tok)
    cmd.extend(extra_flags)
    return cmd, crec["directory"]


def main():
    s4 = load_stage4()

    # 1. Compile qbt_transport.c with exact BSD/Skywalk kernel C flags
    qbt_c = QCA_REF / "src/qbt_transport.c"
    qbt_o = BT_DIR / "qbt_transport.o"
    c_cmd, c_cwd = build_compile_cmd(
        s4.OBJ_DIR / "bsd/DEVELOPMENT/kern_control.o.json",
        qbt_c,
        qbt_o,
        [
            f"-I{QCA_REF / 'include'}",
            "-Wno-unused-parameter",
            "-Wno-unused-function",
            "-Wno-sign-conversion",
            "-Wno-implicit-int-conversion",
            "-Wno-shorten-64-to-32",
            "-Wno-incompatible-pointer-types-discards-qualifiers",
        ],
    )
    print("[bt-m8] Compiling qbt_transport.c (UART.SK Skywalk pipe)...", flush=True)
    subprocess.run(c_cmd, cwd=c_cwd, check=True)
    print(f"        OK: {qbt_o.name} ({qbt_o.stat().st_size:,} B)", flush=True)

    # 2. Compile Tb375fcBluetooth.cpp with exact IOKit C++ kernel flags
    bt_cpp = BT_DIR / "Tb375fcBluetooth.cpp"
    bt_o = BT_DIR / "Tb375fcBluetooth.o"
    cpp_cmd, cpp_cwd = build_compile_cmd(
        s4.OBJ_DIR / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json",
        bt_cpp,
        bt_o,
        [
            f"-I{QCA_REF / 'include'}",
            "-Wno-unused-parameter",
            "-Wno-unused-function",
            "-Wno-deprecated-declarations",
            "-Wno-sign-conversion",
        ],
    )
    print("[bt-m8] Compiling Tb375fcBluetooth.cpp (MT6897 BGFSYS + BEIF H4)...", flush=True)
    subprocess.run(cpp_cmd, cwd=cpp_cwd, check=True)
    print(f"        OK: {bt_o.name} ({bt_o.stat().st_size:,} B)", flush=True)

    # 3. ABI check both objects (arm64e ptrauth/BTI)
    s4.KERNEL_TARGET.check_object(qbt_o.read_bytes(), qbt_o.name)
    s4.KERNEL_TARGET.check_object(bt_o.read_bytes(), bt_o.name)

    # 4. Archive and verify ZERO __mod_init_func
    arc = BT_DIR / "libTb375fcBluetooth.m8.a"
    if arc.exists():
        arc.unlink()
    subprocess.run(
        ["/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin/llvm-ar", "rcs", str(arc), str(qbt_o), str(bt_o)],
        check=True,
    )
    oh = subprocess.check_output(
        ["/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin/llvm-objdump", "-h", str(arc)],
        text=True,
    )
    assert "__mod_init_func" not in oh, f"Archive must have ZERO __mod_init_func sections!\n{oh}"
    print(f"PASS: {arc} ({arc.stat().st_size:,} B, 0 __mod_init_func)", flush=True)


if __name__ == "__main__":
    main()

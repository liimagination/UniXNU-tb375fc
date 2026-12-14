#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build TB375FC iPadOS 27.0.1 (24A446) M6 Native MT6897 Wi-Fi 6 + Apple80211 en0 Archive.

Compiles:
  - wifi-m6/Tb375fcConnSys.cpp  -> .late.o (MT6897 soc7_0 + MT6637 + WFDMA0 + WPA2-PSK CCMP)
  - wifi-m6/Tb375fcWifiNet.cpp  -> .late.o (BSD en0 IFNET_SUBFAMILY_WIFI + 24A446 Apple80211 + IO80211Interface + IONetworkStack)
  - wifi-m6/Tb375fcWifiProbeGlue.cpp -> .o (preModLoad/postModLoad bootstrap)
into wifi-m6/libTb375fcWifi.m6.a.
"""
import importlib.util
import json
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORKSPACE = HERE.parents[2]
STAGE4_PY = WORKSPACE / "local-artifacts/ipados27-bringup/stage4-drivers/build-stage4-drivers.py"
WIFI_DIR = HERE / "wifi-m6"


def load_stage4():
    spec = importlib.util.spec_from_file_location("stage4_mod", STAGE4_PY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def build_compile_cmd(s4, src: Path, obj: Path, extra_flags: list[str]) -> list[str]:
    crec = json.JSONDecoder().raw_decode((s4.OBJ_DIR / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text())[0]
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
    cmd.extend([
        f"-I{WIFI_DIR}",
        "-Wno-unused-parameter",
        "-Wno-unused-function",
        "-Wno-deprecated-declarations",
        "-Wno-sign-conversion",
        *extra_flags,
    ])
    return cmd


def main():
    s4 = load_stage4()
    crec = json.JSONDecoder().raw_decode((s4.OBJ_DIR / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text())[0]
    cwd = crec["directory"]

    cs_src = WIFI_DIR / "Tb375fcConnSys.cpp"
    cs_o = WIFI_DIR / "Tb375fcConnSys.o"
    cs_late = WIFI_DIR / "Tb375fcConnSys.late.o"

    wn_src = WIFI_DIR / "Tb375fcWifiNet.cpp"
    wn_o = WIFI_DIR / "Tb375fcWifiNet.o"
    wn_late = WIFI_DIR / "Tb375fcWifiNet.late.o"

    gl_src = WIFI_DIR / "Tb375fcWifiProbeGlue.cpp"
    gl_o = WIFI_DIR / "Tb375fcWifiProbeGlue.o"

    for label, src, obj in [
        ("Tb375fcConnSys.cpp", cs_src, cs_o),
        ("Tb375fcWifiNet.cpp", wn_src, wn_o),
        ("Tb375fcWifiProbeGlue.cpp", gl_src, gl_o),
    ]:
        print(f"[wifi-m6] Compiling {label}...", flush=True)
        cmd = build_compile_cmd(s4, src, obj, [])
        subprocess.run(cmd, cwd=cwd, check=True)
        print(f"          OK: {obj.name} ({obj.stat().st_size:,} B)", flush=True)

    s4.KERNEL_TARGET.check_object(cs_o.read_bytes(), cs_o.name)
    s4.KERNEL_TARGET.check_object(wn_o.read_bytes(), wn_o.name)
    s4.KERNEL_TARGET.check_object(gl_o.read_bytes(), gl_o.name)
    cs_late, _ = s4.make_late_object(cs_o, "Tb375fcConnSys.cpp")
    wn_late, _ = s4.make_late_object(wn_o, "Tb375fcWifiNet.cpp")
    print(f"[wifi-m6] Stripped __mod_init_func -> {cs_late.name}, {wn_late.name}", flush=True)

    arc = WIFI_DIR / "libTb375fcWifi.m6.a"
    if arc.exists():
        arc.unlink()
    subprocess.run(
        ["/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin/llvm-ar", "rcs", str(arc),
         str(cs_late), str(wn_late), str(gl_o)],
        check=True,
    )
    oh = subprocess.check_output(
        ["/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin/llvm-objdump", "-h", str(arc)],
        text=True,
    )
    assert "__mod_init_func" not in oh, "Archive must have ZERO __mod_init_func sections!"
    print(f"PASS: {arc} ({arc.stat().st_size:,} B, 0 __mod_init_func)", flush=True)


if __name__ == "__main__":
    main()

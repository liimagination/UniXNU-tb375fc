#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build TB375FC iPadOS 27.0.1 (24A446) M9 Native MT6897 Quad-Speaker Audio Archive.

Compiles:
  - audio-m9/ShengAudioService.cpp -> .late.o (ShengAudio / ShengAudioUserClient IOService)
  - audio-m9/Tb375fcAudio.cpp      -> .o (MT6897 AFE + ETDM_OUT4 + DL2 + 4x AW883xx SmartPA)
  - audio-m9/Tb375fcAudioProbeGlue.cpp -> .o (preModLoad/postModLoad class registration)
into audio-m9/libTb375fcAudio.m9.a with ZERO __mod_init_func sections.
"""
import importlib.util
import json
import subprocess
from pathlib import Path

AUD_DIR = Path(__file__).resolve().parent
HERE = AUD_DIR.parent
WORKSPACE = HERE.parents[2]
STAGE4_PY = WORKSPACE / "local-artifacts/ipados27-bringup/stage4-drivers/build-stage4-drivers.py"


def load_stage4():
    spec = importlib.util.spec_from_file_location("stage4_mod", STAGE4_PY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def build_compile_cmd(s4, src: Path, obj: Path) -> tuple[list[str], str]:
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
        f"-I{AUD_DIR}",
        "-Wno-unused-parameter",
        "-Wno-unused-function",
        "-Wno-deprecated-declarations",
        "-Wno-sign-conversion",
    ])
    return cmd, crec["directory"]


def main():
    s4 = load_stage4()

    svc_src = AUD_DIR / "ShengAudioService.cpp"
    svc_o = AUD_DIR / "ShengAudioService.o"
    aud_src = AUD_DIR / "Tb375fcAudio.cpp"
    aud_o = AUD_DIR / "Tb375fcAudio.o"
    glue_src = AUD_DIR / "Tb375fcAudioProbeGlue.cpp"
    glue_o = AUD_DIR / "Tb375fcAudioProbeGlue.o"

    for label, src, obj in [
        ("ShengAudioService.cpp", svc_src, svc_o),
        ("Tb375fcAudio.cpp", aud_src, aud_o),
        ("Tb375fcAudioProbeGlue.cpp", glue_src, glue_o),
    ]:
        print(f"[audio-m9] Compiling {label}...", flush=True)
        cmd, cwd = build_compile_cmd(s4, src, obj)
        subprocess.run(cmd, cwd=cwd, check=True)
        print(f"           OK: {obj.name} ({obj.stat().st_size:,} B)", flush=True)

    s4.KERNEL_TARGET.check_object(svc_o.read_bytes(), svc_o.name)
    s4.KERNEL_TARGET.check_object(aud_o.read_bytes(), aud_o.name)
    s4.KERNEL_TARGET.check_object(glue_o.read_bytes(), glue_o.name)

    svc_late, _ = s4.make_late_object(svc_o, "ShengAudioService.cpp")
    print(f"[audio-m9] Stripped __mod_init_func -> {svc_late.name}", flush=True)

    arc = AUD_DIR / "libTb375fcAudio.m9.a"
    if arc.exists():
        arc.unlink()
    subprocess.run(
        ["/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin/llvm-ar", "rcs", str(arc),
         str(svc_late), str(aud_o), str(glue_o)],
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

#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build standalone pure NativeMetal-on-Mali-G615 arm64e-apple-ios27.0 NativeAdrenoMetal.bundle.

Zero metal2vulkan (m2v), zero PanVK, zero libvulkan_panfrost.dylib, zero libLLVM!
Pipeline: Apple AIR/metallib -> air-to-valhall (Mesa NIR -> Valhall v11 ISA)
          -> metal-plan + backend-xnu-mali + csf-mali-v11 -> Tb375fcMali IOUserClient.
"""
import json
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
M2D = HERE.parent
WORKSPACE = M2D.parents[2]
MACOS_BASE = WORKSPACE / "local-artifacts/macos27-firstboot"
RAM_DIR = MACOS_BASE / "ram-expansion"
UPSTREAM = MACOS_BASE / "upstream"
ADRENO_SRC = UPSTREAM / "drivers/AdrenoMetal"
MALI_ABI_DIR = RAM_DIR / "mali-panvk"
VULKAN_INCLUDE = RAM_DIR / "mali-panvk/mesa-src/include"
MESA_IOS_BUILD = M2D / "gpu-m5/panvk-ios27-build"
OBJCOPY = WORKSPACE / ".tools/clang21/bin/llvm-objcopy"

RUST_FFI_A = HERE / "target/arm64e-apple-ios/release/libnative_metal_mali_ffi.a"
AIR_VALHALL_A = HERE / "air-to-valhall/build-ios27/libair_to_valhall_ios27.a"
CSF_MALI_A = HERE / "csf-mali-v11/build-ios27/libcsf_mali_v11_ios27.a"

OUT_DIR = HERE / "bundle-out"
OBJ_DIR = HERE / "build-ios27-objs"

MESA_IOS_LIBS = [
    MESA_IOS_BUILD / "src/panfrost/lib/libpanfrost_lib.a",
    MESA_IOS_BUILD / "src/panfrost/lib/libpan-arch-v11.a",
    MESA_IOS_BUILD / "src/panfrost/lib/libpan-format-v11.a",
    MESA_IOS_BUILD / "src/panfrost/model/libpanfrost_model_lib.a",
    MESA_IOS_BUILD / "src/panfrost/compiler/libpanfrost_compiler.a",
    MESA_IOS_BUILD / "src/panfrost/compiler/bifrost/libpanfrost_bifrost.a",
    MESA_IOS_BUILD / "src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a",
    MESA_IOS_BUILD / "src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a",
    MESA_IOS_BUILD / "src/panfrost/compiler/midgard/libpanfrost_midgard.a",
    MESA_IOS_BUILD / "src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a",
    MESA_IOS_BUILD / "src/compiler/nir/libnir.a",
    MESA_IOS_BUILD / "src/compiler/libcompiler.a",
    MESA_IOS_BUILD / "src/util/libmesa_util.a",
    MESA_IOS_BUILD / "src/util/libmesa_util_simd.a",
    MESA_IOS_BUILD / "src/util/blake3/libblake3.a",
    MESA_IOS_BUILD / "src/c11/impl/libmesa_util_c11.a",
]


def main():
    for req in (RUST_FFI_A, AIR_VALHALL_A, CSF_MALI_A, OBJCOPY, *MESA_IOS_LIBS):
        assert req.is_file(), f"Missing required build input: {req}"

    OBJ_DIR.mkdir(parents=True, exist_ok=True)
    if OUT_DIR.exists():
        shutil.rmtree(OUT_DIR)
    bundle = OUT_DIR / "NativeAdrenoMetal.bundle"
    bundle.mkdir(parents=True)

    tc_bin = Path("/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin")
    sdk_dir = Path("/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS26.5.sdk")
    sdk = str(sdk_dir) if sdk_dir.is_dir() else subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    clang_bin = str(tc_bin / "clang") if (tc_bin / "clang").is_file() else "clang"
    clangxx_bin = str(tc_bin / "clang++") if (tc_bin / "clang++").is_file() else "clang++"
    strip_bin = str(tc_bin / "strip") if (tc_bin / "strip").is_file() else "strip"

    # 1. PAC-rename Rust staticlib libc callback registration symbols
    pac_renames = {
        "_pthread_create": "_nmb_pac_pthread_create",
        "__tlv_atexit": "_nmb_pac_tlv_atexit",
        "_atexit": "_nmb_pac_atexit",
        "___cxa_atexit": "_nmb_pac_cxa_atexit",
        "__dyld_register_func_for_add_image": "_nmb_pac_dyld_register_func_for_add_image",
        "__Unwind_Backtrace": "_nmb_pac_Unwind_Backtrace",
        "_dlsym": "_nmb_pac_dlsym",
    }
    pac_rust_a = OBJ_DIR / "libnative_metal_mali_ffi_pac.a"
    subprocess.run([
        str(OBJCOPY),
        *[f"--redefine-sym={a}={b}" for a, b in pac_renames.items()],
        str(RUST_FFI_A), str(pac_rust_a),
    ], check=True)

    # 2. Compile arm64e RustPacBoundary.c
    boundary_o = OBJ_DIR / "RustPacBoundary.o"
    print("CC[arm64e-ios27] RustPacBoundary.c", flush=True)
    subprocess.run([
        clang_bin,
        "-target", "arm64e-apple-ios27.0", "-isysroot", sdk,
        "-O2", "-g", "-std=c11", "-fstack-protector-strong",
        f"-I{VULKAN_INCLUDE}",
        "-c", str(ADRENO_SRC / "bridge/RustPacBoundary.c"),
        "-o", str(boundary_o),
    ], check=True)

    # 3. Compile ObjC++ NativeMaliMetalV2.mm & Tb375fcIos27Tunings.mm
    common_objc_flags = [
        clangxx_bin,
        "-target", "arm64e-apple-ios27.0", "-isysroot", sdk,
        "-O2", "-DNDEBUG", "-std=gnu++20", "-fobjc-arc", "-fstack-protector-strong",
        "-Wno-deprecated-declarations", "-Wno-unused-parameter", "-Wno-unused-function",
        "-Wno-missing-field-initializers",
        '-DNATIVE_METAL_BUILD_ID="tb375fc-ipados27-nativemetal-mali-v11-r1"',
        f"-I{HERE / 'objc'}",
        f"-I{HERE / 'schema/include'}",
        f"-I{HERE / 'air-to-valhall/include'}",
        f"-I{HERE / 'csf-mali-v11/include'}",
        f"-I{HERE / 'vdec'}",
        f"-I{MALI_ABI_DIR}",
    ]

    v2_mm = HERE / "objc/NativeMaliMetalV2.mm"
    v2_o = OBJ_DIR / "NativeMaliMetalV2.o"
    force_clean = "--clean" in sys.argv
    v2_deps = [v2_mm, HERE / "objc/NativeMaliMetalV2FFI.h", HERE / "objc/mali_a740_desc_compat.h"]
    if force_clean or not v2_o.exists() or any(d.stat().st_mtime > v2_o.stat().st_mtime for d in v2_deps):
        print("OBJCXX[arm64e-ios27] NativeMaliMetalV2.mm", flush=True)
        subprocess.run([*common_objc_flags, "-x", "objective-c++", "-c", str(v2_mm), "-o", str(v2_o)], check=True)
    else:
        print("OBJCXX[arm64e-ios27] NativeMaliMetalV2.mm (cached)", flush=True)

    tune_mm = HERE / "objc/Tb375fcIos27Tunings.mm"
    tune_o = OBJ_DIR / "Tb375fcIos27Tunings.o"
    if force_clean or not tune_o.exists() or tune_mm.stat().st_mtime > tune_o.stat().st_mtime:
        print("OBJCXX[arm64e-ios27] Tb375fcIos27Tunings.mm", flush=True)
        subprocess.run([*common_objc_flags, "-x", "objective-c++", "-c", str(tune_mm), "-o", str(tune_o)], check=True)
    else:
        print("OBJCXX[arm64e-ios27] Tb375fcIos27Tunings.mm (cached)", flush=True)

    vt_mm = HERE / "vdec/Tb375fcVideoToolbox.mm"
    vt_o = OBJ_DIR / "Tb375fcVideoToolbox.o"
    vt_deps = [vt_mm, HERE / "vdec/Tb375fcVdecAbi.h", HERE / "vdec/mm21_detile.h"]
    if force_clean or not vt_o.exists() or any(d.stat().st_mtime > vt_o.stat().st_mtime for d in vt_deps):
        print("OBJCXX[arm64e-ios27] vdec/Tb375fcVideoToolbox.mm", flush=True)
        subprocess.run([*common_objc_flags, "-x", "objective-c++", "-c", str(vt_mm), "-o", str(vt_o)], check=True)
    else:
        print("OBJCXX[arm64e-ios27] vdec/Tb375fcVideoToolbox.mm (cached)", flush=True)

    # 4. Link single pure-NativeMetal-on-Mali bundle (ZERO Vulkan, ZERO m2v, ZERO LLVM!)
    exe = bundle / "NativeAdrenoMetal"
    link_map = OBJ_DIR / "NativeAdrenoMetal.map"
    print("LINK[arm64e-ios27] NativeAdrenoMetal.bundle", flush=True)
    subprocess.run([
        clangxx_bin,
        "-target", "arm64e-apple-ios27.0", "-isysroot", sdk,
        "-bundle",
        str(v2_o), str(tune_o), str(vt_o), str(boundary_o),
        str(pac_rust_a), str(CSF_MALI_A), str(AIR_VALHALL_A),
        *[str(a) for a in MESA_IOS_LIBS],
        f"-Wl,-map,{link_map}",
        "-Wl,-dead_strip",
        "-lz", "-lm", "-lpthread", "-lobjc",
        "-framework", "Foundation", "-framework", "Metal", "-framework", "IOSurface",
        "-framework", "IOKit", "-framework", "CoreFoundation",
        "-o", str(exe),
    ], check=True)

    # 5. Rewrite arm64e PAC instructions inside the Rust staticlib code sections
    subprocess.run([
        sys.executable, str(UPSTREAM / "scripts/rust-pac-rewrite.py"),
        str(exe), str(link_map), "libnative_metal_mali_ffi_pac.a",
    ], check=True)
    subprocess.run([strip_bin, "-x", str(exe)], check=True)
    subprocess.run([
        sys.executable, str(UPSTREAM / "scripts/macho-self-bind-weak-imports.py"),
        str(exe),
    ], check=True)

    import tempfile

    # 5b. v20k: Build isolated native Built-In Speaker ShengAudio HAL plugin (audio-hal/ShengAudioPlugIn.c)
    #     with DeviceUID="Speaker", TransportType='bltn', kInStream 'taps'=1 -> VirtualAudio Device_Speaker_Aspen
    #     (VAD_BuiltInSpeaker: native Apple speaker icon + Bluetooth A2DP auto-routing priority!).
    #     Staged inside NativeAdrenoMetal.bundle/audio/ and CDHash published via trust.json["panvk_cdhash"]
    #     so pack_m2d.py & audio-m9/ stay 100% untouched.
    audio_src = HERE / "audio-hal/ShengAudioPlugIn.c"
    audio_ref = M2D / "audio-m9/ref"
    audio_cdhash = None
    if audio_src.is_file():
        mac_sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        with tempfile.TemporaryDirectory() as atmp:
            atmp_p = Path(atmp)
            ca_hdrs = atmp_p / "CoreAudio"
            ca_hdrs.mkdir()
            for hname in ("AudioServerPlugIn.h", "AudioHardwareBase.h", "AudioHardware.h"):
                (ca_hdrs / hname).symlink_to(Path(mac_sdk) / "System/Library/Frameworks/CoreAudio.framework/Headers" / hname)
            drv_dir = atmp_p / "ShengAudio.driver"
            drv_dir.mkdir()
            drv_exe = drv_dir / "ShengAudio"
            print("CC[arm64e-ios27] audio-hal/ShengAudioPlugIn.c (UID=Speaker, bltn, taps=1)", flush=True)
            subprocess.run([
                clang_bin,
                "-target", "arm64e-apple-ios27.0",
                "-isysroot", sdk,
                "-I", str(atmp_p),
                "-I", str(audio_ref),
                "-O2", "-g0",
                "-Wall", "-Wextra", "-Werror",
                "-bundle", "-fvisibility=hidden",
                "-framework", "CoreFoundation",
                "-framework", "IOKit",
                str(audio_src),
                "-o", str(drv_exe),
            ], check=True)
            shutil.copy(audio_ref / "Info.plist", drv_dir / "Info.plist")
            subprocess.run([
                "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                "--identifier", "org.unixnu.sheng.audio", str(drv_dir),
            ], check=True)
            subprocess.run(["codesign", "--verify", "--strict", str(drv_dir)], check=True)
            adet = subprocess.run(
                ["codesign", "--display", "--verbose=4", str(drv_dir)],
                capture_output=True, text=True, check=True,
            ).stderr
            audio_cdhash = re.search(r"^CDHash=([a-f0-9]{40})$", adet, re.M)[1]
            assert re.search(r"^Page size=4096$", adet, re.M), adet
            stage_audio = bundle / "audio"
            stage_audio.mkdir()
            shutil.copy(drv_exe, stage_audio / "ShengAudio.bin")
            shutil.copy(drv_dir / "_CodeSignature/CodeResources", stage_audio / "CodeResources")
            print(f"PASS[audio-hal]: ShengAudio.bin ({drv_exe.stat().st_size:,} B, CDHash={audio_cdhash})", flush=True)

    # 6. Bundle metadata & 4K ad-hoc codesign (zero libvulkan_panfrost.dylib!)
    (bundle / "gpu-build.json").write_text(json.dumps({
        "target": "ipados-27.0.1-24A446",
        "runtime": "nativemetal-v2-mali-g615-v11",
        "compiler": "air-to-valhall-mesa-nir-85fda3b3",
        "emitter": "csf-mali-v11-direct",
        "vulkan": False,
        "m2v": False,
    }, indent=2) + "\n")
    (bundle / "Info.plist").write_bytes(plistlib.dumps(dict(
        CFBundleIdentifier="org.blu-sharky.NativeAdrenoMetal",
        CFBundleExecutable="NativeAdrenoMetal",
        CFBundlePackageType="BNDL",
        CFBundleVersion="1",
        CFBundleShortVersionString="1",
        NSPrincipalClass="NativeAdrenoMetalDevice",
        MinimumOSVersion="27.0",
        CFBundleSupportedPlatforms=["iPhoneOS"],
    ), fmt=plistlib.FMT_XML))

    subprocess.run([
        "codesign", "--force", "--sign", "-", "--pagesize", "4096",
        "--identifier", "org.blu-sharky.NativeAdrenoMetal", str(bundle),
    ], check=True)
    subprocess.run(["codesign", "--verify", "--strict", str(bundle)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(bundle)],
        capture_output=True, text=True, check=True,
    ).stderr
    cdhash = re.search(r"^CDHash=([a-f0-9]{40})$", detail, re.M)[1]
    assert re.search(r"^Page size=4096$", detail, re.M), detail

    # 7. Strict Mach-O ABI verification (arm64e, PLATFORM_IOS, zero macOS/Vulkan dylibs)
    hdr = exe.read_bytes()[:16]
    magic = int.from_bytes(hdr[0:4], "little")
    cputype = int.from_bytes(hdr[4:8], "little")
    subtype = int.from_bytes(hdr[8:12], "little") & 0xFFFFFF
    assert (magic, cputype, subtype) == (0xFEEDFACF, 0x100000C, 2), f"Not arm64e: {exe}"
    ol = subprocess.check_output(["otool", "-l", str(exe)], text=True)
    assert re.search(r"cmd LC_BUILD_VERSION\s+cmdsize \d+\s+platform 2\b", ol), "Not PLATFORM_IOS"
    oL = subprocess.check_output(["otool", "-L", str(exe)], text=True)
    for bad in ("CoreFoundation.framework/Versions/", "Foundation.framework/Versions/",
                "Metal.framework/Versions/", "IOSurface.framework/Versions/",
                "AppKit.framework", "IOGPU.framework", "libvulkan", "libLLVM"):
        assert bad not in oL, f"Forbidden dependency {bad} in {exe}:\n{oL}"

    trust = {
        "bundle_cdhash": cdhash,
        "exe_bytes": exe.stat().st_size,
        "stack": "native-mali-v11",
    }
    if audio_cdhash:
        trust["panvk_cdhash"] = audio_cdhash
        trust["audio_hal_cdhash"] = audio_cdhash
    (OUT_DIR / "trust.json").write_text(json.dumps(trust, indent=2) + "\n")
    print(oL)
    print("PASS:", json.dumps(trust, indent=2))


if __name__ == "__main__":
    main()

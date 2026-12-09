#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Cross-compile csf-mali-v11 static library for arm64e-apple-ios27.0 (iPadOS 27.0.1 24A446)."""
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
NATIVE_ROOT = HERE.parent
WORKSPACE = NATIVE_ROOT.parents[3]
MESA_SRC = WORKSPACE / "local-artifacts/macos27-firstboot/ram-expansion/mali-panvk/mesa-src"
MESA_IOS_BUILD = NATIVE_ROOT.parent / "gpu-m5/panvk-ios27-build"
AIR_ROOT = NATIVE_ROOT / "air-to-valhall"
SCHEMA_INC = NATIVE_ROOT / "schema/include"

_SDK_DIR = Path("/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS26.5.sdk")
_TC_BIN = Path("/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin")
SDK = str(_SDK_DIR) if _SDK_DIR.is_dir() else subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
CC = str(_TC_BIN / "clang") if (_TC_BIN / "clang").is_file() else subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--find", "clang"], text=True).strip()
AR = str(_TC_BIN / "ar") if (_TC_BIN / "ar").is_file() else subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--find", "ar"], text=True).strip()

BUILD_DIR = HERE / "build-ios27"
BUILD_DIR.mkdir(parents=True, exist_ok=True)

INCS = [
    f"-I{HERE / 'include'}",
    f"-I{HERE / 'src'}",
    f"-I{AIR_ROOT / 'include'}",
    f"-I{SCHEMA_INC}",
    f"-I{MESA_SRC.parent / 'darwin-drm'}",
    f"-I{MESA_SRC / 'include'}",
    f"-I{MESA_SRC / 'src'}",
    f"-I{MESA_SRC / 'src/compiler'}",
    f"-I{MESA_SRC / 'src/compiler/nir'}",
    f"-I{MESA_SRC / 'src/panfrost'}",
    f"-I{MESA_SRC / 'src/panfrost/lib'}",
    f"-I{MESA_SRC / 'src/panfrost/compiler'}",
    f"-I{MESA_SRC / 'src/panfrost/model'}",
    f"-I{MESA_IOS_BUILD / 'src'}",
    f"-I{MESA_IOS_BUILD / 'src/compiler'}",
    f"-I{MESA_IOS_BUILD / 'src/compiler/nir'}",
    f"-I{MESA_IOS_BUILD / 'src/panfrost'}",
    f"-I{MESA_IOS_BUILD / 'src/panfrost/genxml'}",
    f"-I{MESA_IOS_BUILD / 'src/util/format'}",
]

C_SRCS = [
    HERE / "src/descriptors_mali_v11.c",
    HERE / "src/csf_mali_v11_shaders.c",
    HERE / "src/csf_mali_v11.c",
]

MESA_ABI_DEFINES = [
    "-DPAN_ARCH=11",
    "-DHAVE_FUNC_ATTRIBUTE_PACKED=1",
    "-DHAVE_FUNC_ATTRIBUTE_UNUSED=1",
    "-DHAVE_FUNC_ATTRIBUTE_FORMAT=1",
    "-DHAVE_FUNC_ATTRIBUTE_CONST=1",
    "-DHAVE_FUNC_ATTRIBUTE_FLATTEN=1",
    "-DHAVE_FUNC_ATTRIBUTE_PURE=1",
    "-DHAVE_FUNC_ATTRIBUTE_NORETURN=1",
    "-DHAVE___BUILTIN_UNREACHABLE=1",
    "-DHAVE___BUILTIN_EXPECT=1",
    "-DHAVE___BUILTIN_CLZ=1",
    "-DHAVE___BUILTIN_CLZLL=1",
    "-DHAVE___BUILTIN_CTZ=1",
    "-DHAVE___BUILTIN_FFS=1",
    "-DHAVE___BUILTIN_FFSLL=1",
    "-DHAVE___BUILTIN_POPCOUNT=1",
    "-DHAVE___BUILTIN_POPCOUNTLL=1",
    "-DHAVE___BUILTIN_BSWAP32=1",
    "-DHAVE___BUILTIN_BSWAP64=1",
    "-DHAVE_PTHREAD=1",
    "-DHAVE_STRUCT_TIMESPEC=1",
    "-DHAVE_TIMESPEC_GET=1",
    "-DUSE_GCC_ATOMIC_BUILTINS=1",
]

objs = []
for src in C_SRCS:
    obj = BUILD_DIR / (src.stem + ".o")
    cmd = [
        CC, "-target", "arm64e-apple-ios27.0", "-isysroot", SDK,
        "-std=gnu11", "-O2", "-DNDEBUG",
        *MESA_ABI_DEFINES,
        "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-Wno-unused-function", "-Wno-padded",
        *INCS, "-c", str(src), "-o", str(obj),
    ]
    print("CC (arm64e-ios27):", src.name, flush=True)
    subprocess.run(cmd, check=True)
    objs.append(obj)

out_a = BUILD_DIR / "libcsf_mali_v11_ios27.a"
if out_a.exists():
    out_a.unlink()
subprocess.run([AR, "rcs", str(out_a), *[str(o) for o in objs]], check=True)
print(f"PASS: built {out_a} ({out_a.stat().st_size:,} B)", flush=True)

#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Cross-compile libair_to_valhall_ios27.a for arm64e-apple-ios27.0 (TB375FC iPadOS 27.0.1)."""
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
BASE = HERE.parent
M2D = BASE.parent

MESA_SRC = M2D / "gpu-m5/mesa-src-ios27"
MESA_IOS_BUILD = M2D / "gpu-m5/panvk-ios27-build"
OUT = HERE / "build-ios27"
OUT.mkdir(parents=True, exist_ok=True)

TC_BIN = Path("/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin")
SDK_DIR = Path("/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS26.5.sdk")
SDK = str(SDK_DIR) if SDK_DIR.is_dir() else subprocess.check_output(
    ["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True
).strip()
CLANGXX = str(TC_BIN / "clang++") if (TC_BIN / "clang++").is_file() else "clang++"
AR = str(TC_BIN / "ar") if (TC_BIN / "ar").is_file() else "ar"

INCLUDES = [
    HERE / "include",
    HERE / "src",
    MESA_SRC / "include",
    MESA_SRC / "src",
    MESA_SRC / "src/compiler",
    MESA_SRC / "src/compiler/nir",
    MESA_SRC / "src/panfrost",
    MESA_SRC / "src/panfrost/compiler",
    MESA_SRC / "src/panfrost/lib",
    MESA_SRC / "src/panfrost/model",
    MESA_IOS_BUILD / "src",
    MESA_IOS_BUILD / "src/compiler",
    MESA_IOS_BUILD / "src/compiler/nir",
    MESA_IOS_BUILD / "src/panfrost/compiler/bifrost",
    MESA_IOS_BUILD / "src/panfrost/genxml",
    MESA_IOS_BUILD / "src/util/format",
]

CXXFLAGS = [
    "-target", "arm64e-apple-ios27.0",
    "-isysroot", SDK,
    "-std=c++20",
    "-O2",
    "-DNDEBUG",
    "-fstack-protector-strong",
    "-DNM_AIR_HAS_MESA=1",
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
    "-Wno-unused-parameter",
    "-Wno-missing-field-initializers",
    "-Wno-deprecated-declarations",
    "-Wno-c99-designator",
    "-Wno-reorder-init-list",
] + [f"-I{p}" for p in INCLUDES]

SRCS = [
    HERE / "src/bitcode_reader.cpp",
    HERE / "src/mtlb_parser.cpp",
    HERE / "src/air_metadata.cpp",
    HERE / "src/air_to_nir.cpp",
    HERE / "src/valhall_pipeline.cpp",
    HERE / "src/air_to_nir_cabi.cpp",
    HERE / "src/air_cache.cpp",
]


def main():
    hdr_mtime = max(
        [p.stat().st_mtime for p in (HERE / "include/air_to_nir").iterdir()]
        + [(HERE / "src/air_to_nir_internal.hpp").stat().st_mtime]
    )
    objs = []
    for s in SRCS:
        o = OUT / (s.stem + ".o")
        if not o.exists() or o.stat().st_mtime < max(s.stat().st_mtime, hdr_mtime):
            print(f"CXX[arm64e-ios27] {s.name}", flush=True)
            subprocess.run([CLANGXX, *CXXFLAGS, "-c", str(s), "-o", str(o)], check=True)
        objs.append(o)
    lib_a = OUT / "libair_to_valhall_ios27.a"
    subprocess.run([AR, "rcs", str(lib_a), *[str(o) for o in objs]], check=True)
    print(f"PASS: {lib_a} ({lib_a.stat().st_size} bytes)", flush=True)


if __name__ == "__main__":
    main()

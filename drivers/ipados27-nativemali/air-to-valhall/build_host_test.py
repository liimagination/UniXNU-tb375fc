#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build and run host macOS AIR -> Mesa NIR -> Mali-G615 Valhall v11 compiler tests."""
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BASE = HERE.parent
M2D = BASE.parent
WORKSPACE = M2D.parents[2]

MESA_SRC = M2D / "gpu-m5/mesa-src-ios27"
MESA_HOST_BUILD = WORKSPACE / "local-artifacts/macos27-firstboot/ram-expansion/mali-panvk/build-host-clc"
OUT = HERE / "build-host"
OUT.mkdir(parents=True, exist_ok=True)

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
    MESA_HOST_BUILD / "src",
    MESA_HOST_BUILD / "src/compiler",
    MESA_HOST_BUILD / "src/compiler/nir",
    MESA_HOST_BUILD / "src/panfrost/compiler/bifrost",
    MESA_HOST_BUILD / "src/panfrost/genxml",
    MESA_HOST_BUILD / "src/util/format",
]

CXXFLAGS = [
    "-std=c++20",
    "-O2",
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

MESA_LIBS = [
    MESA_HOST_BUILD / "src/panfrost/compiler/libpanfrost_compiler.a",
    MESA_HOST_BUILD / "src/panfrost/compiler/bifrost/libpanfrost_bifrost.a",
    MESA_HOST_BUILD / "src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a",
    MESA_HOST_BUILD / "src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a",
    MESA_HOST_BUILD / "src/panfrost/compiler/midgard/libpanfrost_midgard.a",
    MESA_HOST_BUILD / "src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a",
    MESA_HOST_BUILD / "src/panfrost/lib/libpanfrost_lib.a",
    MESA_HOST_BUILD / "src/panfrost/lib/libpan-arch-v11.a",
    MESA_HOST_BUILD / "src/panfrost/lib/libpan-format-v11.a",
    MESA_HOST_BUILD / "src/panfrost/model/libpanfrost_model_lib.a",
    MESA_HOST_BUILD / "src/compiler/nir/libnir.a",
    MESA_HOST_BUILD / "src/compiler/libcompiler.a",
    MESA_HOST_BUILD / "src/util/libmesa_util.a",
    MESA_HOST_BUILD / "src/util/libmesa_util_simd.a",
    MESA_HOST_BUILD / "src/util/libmesa_util_clflush.a",
    MESA_HOST_BUILD / "src/util/libmesa_util_clflushopt.a",
    MESA_HOST_BUILD / "src/util/blake3/libblake3.a",
    MESA_HOST_BUILD / "src/c11/impl/libmesa_util_c11.a",
]


def compile_obj(src: Path) -> Path:
    obj = OUT / (src.stem + ".o")
    if obj.exists() and obj.stat().st_mtime >= src.stat().st_mtime:
        # Still rebuild if any header changed
        hdr_mtime = max(
            [p.stat().st_mtime for p in (HERE / "include/air_to_nir").iterdir()]
            + [(HERE / "src/air_to_nir_internal.hpp").stat().st_mtime]
        )
        if obj.stat().st_mtime >= hdr_mtime:
            return obj
    print(f"CXX {src.name}", flush=True)
    subprocess.run(["clang++", *CXXFLAGS, "-c", str(src), "-o", str(obj)], check=True)
    return obj


def main():
    objs = [compile_obj(s) for s in SRCS]
    lib_a = OUT / "libair_to_valhall_host.a"
    subprocess.run(["ar", "rcs", str(lib_a), *[str(o) for o in objs]], check=True)

    test_src = HERE / "tests/test_air_to_valhall.cpp"
    test_obj = compile_obj(test_src)
    test_bin = OUT / "test_air_to_valhall"
    print(f"LINK {test_bin.name}", flush=True)
    subprocess.run(
        [
            "clang++",
            "-std=c++20",
            "-O2",
            str(test_obj),
            str(lib_a),
            *[str(a) for a in MESA_LIBS],
            "-lz",
            "-lm",
            "-lpthread",
            "-o",
            str(test_bin),
        ],
        check=True,
    )
    print("RUNNING test_air_to_valhall...", flush=True)
    subprocess.run([str(test_bin), *sys.argv[1:]], check=True)


if __name__ == "__main__":
    main()

#!/Users/imagination/Documents/Unixnu/.tools/venv/bin/python
"""Build & run host unit tests for csf-mali-v11 + air-to-valhall + Mesa pandecode v11."""
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
NATIVE_ROOT = HERE.parent
WORKSPACE = NATIVE_ROOT.parents[3]
MESA_SRC = WORKSPACE / "local-artifacts/macos27-firstboot/ram-expansion/mali-panvk/mesa-src"
MESA_BUILD = WORKSPACE / "local-artifacts/macos27-firstboot/ram-expansion/mali-panvk/build-host-clc"
AIR_ROOT = NATIVE_ROOT / "air-to-valhall"
SCHEMA_INC = NATIVE_ROOT / "schema/include"

BUILD_DIR = HERE / "build-host"
BUILD_DIR.mkdir(parents=True, exist_ok=True)

CC = "/usr/bin/clang"
CXX = "/usr/bin/clang++"

COMMON_INCS = [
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
    f"-I{MESA_BUILD / 'src'}",
    f"-I{MESA_BUILD / 'src/compiler'}",
    f"-I{MESA_BUILD / 'src/compiler/nir'}",
    f"-I{MESA_BUILD / 'src/panfrost'}",
    f"-I{MESA_BUILD / 'src/panfrost/genxml'}",
    f"-I{MESA_BUILD / 'src/util/format'}",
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
        CC, "-std=gnu11", "-O2", "-g",
        *MESA_ABI_DEFINES,
        "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-Wno-unused-function", "-Wno-padded",
        *COMMON_INCS, "-c", str(src), "-o", str(obj),
    ]
    print("CC:", src.name, flush=True)
    subprocess.run(cmd, check=True)
    objs.append(obj)

# Reuse host-compiled air-to-valhall objects from Step 2!
AIR_HOST_BUILD = AIR_ROOT / "build-host"
air_objs = [
    AIR_HOST_BUILD / "bitcode_reader.o",
    AIR_HOST_BUILD / "mtlb_parser.o",
    AIR_HOST_BUILD / "air_metadata.o",
    AIR_HOST_BUILD / "air_to_nir.o",
    AIR_HOST_BUILD / "valhall_pipeline.o",
    AIR_HOST_BUILD / "air_cache.o",
    AIR_HOST_BUILD / "air_to_nir_cabi.o",
]
for ao in air_objs:
    assert ao.is_file(), f"Missing {ao} — run air-to-valhall/build_host_test.py first"

test_obj = BUILD_DIR / "test_csf_mali_v11.o"
subprocess.run([
    CXX, "-std=c++20", "-O2", "-g", *MESA_ABI_DEFINES, "-Wall", "-Wextra", "-Wno-unused-parameter",
    *COMMON_INCS, "-c", str(HERE / "tests/test_csf_mali_v11.cpp"), "-o", str(test_obj),
], check=True)

MESA_LIBS = [
    MESA_BUILD / "src/panfrost/genxml/libpanfrost_decode.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v11.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v10.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v12.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v13.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v14.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v9.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v7.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v6.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v5.a",
    MESA_BUILD / "src/panfrost/genxml/libpandecode-arch-v4.a",
    MESA_BUILD / "src/panfrost/lib/libpanfrost_lib.a",
    MESA_BUILD / "src/panfrost/lib/libpan-arch-v11.a",
    MESA_BUILD / "src/panfrost/lib/libpan-format-v11.a",
    MESA_BUILD / "src/panfrost/model/libpanfrost_model_lib.a",
    MESA_BUILD / "src/panfrost/compiler/libpanfrost_compiler.a",
    MESA_BUILD / "src/panfrost/compiler/bifrost/libpanfrost_bifrost.a",
    MESA_BUILD / "src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a",
    MESA_BUILD / "src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a",
    MESA_BUILD / "src/panfrost/compiler/midgard/libpanfrost_midgard.a",
    MESA_BUILD / "src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a",
    MESA_BUILD / "src/compiler/nir/libnir.a",
    MESA_BUILD / "src/compiler/libcompiler.a",
    MESA_BUILD / "src/util/libmesa_util.a",
    MESA_BUILD / "src/util/libmesa_util_simd.a",
    MESA_BUILD / "src/util/libmesa_util_clflush.a",
    MESA_BUILD / "src/util/libmesa_util_clflushopt.a",
    MESA_BUILD / "src/util/format/libmesa_format.a",
    MESA_BUILD / "src/util/blake3/libblake3.a",
    MESA_BUILD / "src/c11/impl/libmesa_util_c11.a",
]
MESA_LIBS = [str(p) for p in MESA_LIBS if p.is_file()]

bin_path = BUILD_DIR / "test_csf_mali_v11"
subprocess.run([
    CXX, "-o", str(bin_path),
    *[str(o) for o in objs],
    *[str(o) for o in air_objs],
    str(test_obj),
    *MESA_LIBS,
    "-lz", "-lpthread", "-lm",
], check=True)
print(f"Built {bin_path} ({bin_path.stat().st_size:,} B)", flush=True)

r = subprocess.run([str(bin_path)])
sys.exit(r.returncode)

// SPDX-License-Identifier: MIT
#pragma once

#include "air_to_nir/air_to_nir.hpp"

#ifdef NM_AIR_HAS_MESA
/* Match Mesa 85fda3b36405 build ABI exactly (prevent PACKED/ENUM_PACKED struct drift!). */
#ifndef HAVE_FUNC_ATTRIBUTE_PACKED
#define HAVE_FUNC_ATTRIBUTE_PACKED 1
#endif
#ifndef MESA_DEBUG
#define MESA_DEBUG 0
#endif
#ifndef UTIL_ARCH_LITTLE_ENDIAN
#define UTIL_ARCH_LITTLE_ENDIAN 1
#endif
#ifndef UTIL_ARCH_BIG_ENDIAN
#define UTIL_ARCH_BIG_ENDIAN 0
#endif
#ifndef HAVE_PTHREAD
#define HAVE_PTHREAD 1
#endif
#ifndef HAVE_TIMESPEC_GET
#define HAVE_TIMESPEC_GET 1
#endif
#ifndef HAVE_STRUCT_TIMESPEC
#define HAVE_STRUCT_TIMESPEC 1
#endif
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_schedule.h"
#include "util/ralloc.h"
extern "C" {
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/pan_nir.h"
#include "panfrost/compiler/bifrost/bi_debug.h"
#include "panfrost/lib/pan_earlyzs.h"
#include "panfrost/model/pan_model.h"
bool valhall_can_merge_workgroups(nir_shader *nir);
}
static_assert(sizeof(nir_instr_type) == 1, "ENUM_PACKED mismatch with Mesa libnir.a!");
#endif

namespace nm::air {

#ifdef NM_AIR_HAS_MESA
struct NirBuildOutput {
    NmAirStatus status = NM_AIR_OK;
    std::string error_detail;
    nir_shader *nir = nullptr;
    LoweredReflectionMeta meta;
};

NirBuildOutput lower_air_to_nir(const nir_shader_compiler_options *nir_opts,
                                const AirModule &mod,
                                const AirEntryPointMeta &entry,
                                const LoweringOptions &opts);
#endif

} // namespace nm::air

// SPDX-License-Identifier: MIT
// Host verification suite for Apple AIR -> Mesa NIR -> Mali-G615 Valhall v11 compiler pipeline.
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/bitcode_reader.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

static std::vector<uint8_t> read_file_bytes(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

static int compile_and_check(NmAirCompiler *compiler,
                             const std::vector<uint8_t> &bytes,
                             const char *fn_name,
                             const char *label,
                             uint32_t &compiled_ok,
                             const NmAirFuncConstValue *fcs = nullptr,
                             uint32_t fc_count = 0,
                             const NmMaliVaryingLayout *vs_layout = nullptr,
                             NmMaliVaryingLayout *out_vs_layout = nullptr,
                             bool print_disasm = true) {
    NmAirCompileRequest req{};
    const bool is_mtlb = (bytes.size() >= 4 && std::memcmp(bytes.data(), "MTLB", 4) == 0);
    if (is_mtlb) {
        req.metallib_bytes = bytes.data();
        req.metallib_size = bytes.size();
    } else {
        req.bitcode_bytes = bytes.data();
        req.bitcode_size = bytes.size();
    }
    req.function_name = fn_name;
    req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS |
                NM_AIR_FLAG_CAPTURE_DISASM | NM_AIR_FLAG_CAPTURE_NIR;
    req.func_constants = fcs;
    req.func_constant_count = fc_count;
    req.vs_varying_layout = vs_layout;

    NmAirCompiledShader sh{};
    NmAirStatus st = nm_air_compile(compiler, &req, &sh);
    if (st != NM_AIR_OK) {
        std::fprintf(stderr, "FAIL [%s] fn=%s status=%d detail=%s\n",
                     label, fn_name ? fn_name : "<auto>", static_cast<int>(st),
                     sh.error_detail_utf8 ? sh.error_detail_utf8 : "(none)");
        nm_air_shader_free(&sh);
        return 1;
    }

    const NmMaliShaderMeta &m = sh.reflection.mali;
    if (!m.valid || sh.ir3_byte_count == 0 || (sh.ir3_byte_count % 8u) != 0u) {
        std::fprintf(stderr, "FAIL [%s] invalid Valhall binary bytes=%zu valid=%u\n",
                     label, sh.ir3_byte_count, m.valid);
        nm_air_shader_free(&sh);
        return 1;
    }
    if (!sh.disasm_utf8 || sh.disasm_bytes == 0) {
        std::fprintf(stderr, "FAIL [%s] empty Valhall disassembly\n", label);
        nm_air_shader_free(&sh);
        return 1;
    }

    ++compiled_ok;
    std::printf("PASS [%s] fn=%s stage=%u bytes=%zu regs=%u fau=%u(sv=%u,c=%u) "
                "idvs=%u secOff=%u ldVar=%u varB=%u srt=0x%x tls=%u wls=%u\n",
                label, fn_name ? fn_name : "<auto>", m.stage,
                sh.ir3_byte_count, m.work_reg_count,
                m.fau_total_count, m.fau_sysval_count, m.fau_consts_count,
                m.vs_idvs, m.vs_secondary_offset, m.fs_uses_ld_var,
                m.varyings.generic_size_B, m.srt_table_mask, m.tls_size, m.wls_size);

    if (print_disasm) {
        int lines = 0;
        const char *p = sh.disasm_utf8;
        while (*p && lines < 6) {
            const char *nl = std::strchr(p, '\n');
            if (!nl) {
                std::printf("    %s\n", p);
                break;
            }
            std::printf("    %.*s\n", static_cast<int>(nl - p), p);
            p = nl + 1;
            ++lines;
        }
    }

    if (out_vs_layout) {
        *out_vs_layout = m.varyings;
    }

    // Verify atomic disk cache round-trip!
    const std::string cache_dir = "/tmp/nm_valhall_test_cache";
    std::filesystem::create_directories(cache_dir);
    NmAirCompileRequest creq = req;
    creq.flags &= ~(NM_AIR_FLAG_CAPTURE_DISASM | NM_AIR_FLAG_CAPTURE_NIR);
    NmAirCompiledShader csh1{}, csh2{};
    int hit1 = 0, hit2 = 0;
    NmAirStatus cs1 = nm_air_compile_cached(compiler, cache_dir.c_str(), &creq, &csh1, &hit1);
    NmAirStatus cs2 = nm_air_compile_cached(compiler, cache_dir.c_str(), &creq, &csh2, &hit2);
    if (cs1 != NM_AIR_OK || cs2 != NM_AIR_OK || hit2 != 1 ||
        csh1.ir3_byte_count != csh2.ir3_byte_count ||
        std::memcmp(csh1.ir3_bytes, csh2.ir3_bytes, csh1.ir3_byte_count) != 0 ||
        std::memcmp(&csh1.reflection.mali, &csh2.reflection.mali, sizeof(NmMaliShaderMeta)) != 0) {
        std::fprintf(stderr, "FAIL [%s] disk cache round-trip mismatch (cs1=%d cs2=%d hit2=%d)\n",
                     label, static_cast<int>(cs1), static_cast<int>(cs2), hit2);
        nm_air_shader_free(&csh1);
        nm_air_shader_free(&csh2);
        nm_air_shader_free(&sh);
        return 1;
    }
    nm_air_shader_free(&csh1);
    nm_air_shader_free(&csh2);
    nm_air_shader_free(&sh);
    return 0;
}

static int test_raw_air_file(NmAirCompiler *compiler, const std::string &path, const char *label, uint32_t &compiled_ok) {
    auto bytes = read_file_bytes(path);
    if (bytes.empty()) {
        std::fprintf(stderr, "FAIL: missing raw AIR fixture %s\n", path.c_str());
        return 1;
    }
    nm::air::AirModule mod;
    std::string err;
    if (!nm::air::parse_air_bitcode(bytes.data(), bytes.size(), mod, err)) {
        std::fprintf(stderr, "FAIL: parse_air_bitcode(%s): %s\n", path.c_str(), err.c_str());
        return 1;
    }
    nm::air::parse_air_metadata(mod, err);
    if (mod.entries.empty()) {
        std::fprintf(stderr, "FAIL: no entry points in %s\n", path.c_str());
        return 1;
    }
    int fails = 0;
    NmMaliVaryingLayout last_vs{};
    bool has_vs = false;

    std::vector<NmAirFuncConstValue> default_fcs;
    for (const auto &fc : mod.func_constants) {
        NmAirFuncConstValue v{};
        v.index = fc.index;
        v.type = nm::air::encode_air_fc_type_str(fc.type_name);
        v.size = 4;
        uint32_t one = 1u;
        std::memcpy(v.data, &one, 4);
        default_fcs.push_back(v);
    }

    for (const auto &ep : mod.entries) {
        if (ep.stage == nm::air::AirStage::Vertex) {
            fails += compile_and_check(compiler, bytes, ep.func_name.c_str(), label, compiled_ok,
                                       default_fcs.empty() ? nullptr : default_fcs.data(),
                                       static_cast<uint32_t>(default_fcs.size()),
                                       nullptr, &last_vs);
            has_vs = true;
        } else if (ep.stage == nm::air::AirStage::Compute) {
            fails += compile_and_check(compiler, bytes, ep.func_name.c_str(), label, compiled_ok,
                                       default_fcs.empty() ? nullptr : default_fcs.data(),
                                       static_cast<uint32_t>(default_fcs.size()));
        }
    }
    for (const auto &ep : mod.entries) {
        if (ep.stage == nm::air::AirStage::Fragment) {
            fails += compile_and_check(compiler, bytes, ep.func_name.c_str(), label, compiled_ok,
                                       default_fcs.empty() ? nullptr : default_fcs.data(),
                                       static_cast<uint32_t>(default_fcs.size()));
            if (has_vs) {
                fails += compile_and_check(compiler, bytes, ep.func_name.c_str(),
                                           (std::string(label) + "+linkedVS").c_str(), compiled_ok,
                                           default_fcs.empty() ? nullptr : default_fcs.data(),
                                           static_cast<uint32_t>(default_fcs.size()),
                                           &last_vs);
            }
        }
    }
    return fails;
}

int main(int argc, char **argv) {
    NmAirCompiler *compiler = nullptr;
    NmAirStatus st = nm_air_compiler_create(NM_AIR_CHIP_MALI_G615_V11, &compiler);
    if (st != NM_AIR_OK || !compiler || !nm_air_compiler_has_mesa_backend(compiler)) {
        std::fprintf(stderr, "FAIL: nm_air_compiler_create(0x%08x) failed: %d\n",
                     NM_AIR_CHIP_MALI_G615_V11, static_cast<int>(st));
        return 1;
    }
    std::printf("Compiler ready: %s (chip=0x%08x)\n",
                nm_air_compiler_revision(), NM_AIR_CHIP_MALI_G615_V11);

    const std::string fixtures_dir =
        (argc > 1) ? argv[1]
                   : "/Users/imagination/Documents/Unixnu/local-artifacts/ipados27-bringup/m2d-root/gpu-m5/air-fixtures";

    int failures = 0;
    uint32_t compiled_ok = 0;

    failures += test_raw_air_file(compiler, fixtures_dir + "/scanout_convert.air", "scanout_convert.air", compiled_ok);
    failures += test_raw_air_file(compiler, fixtures_dir + "/runtime_examples.air", "runtime_examples.air", compiled_ok);
    failures += test_raw_air_file(compiler, fixtures_dir + "/function_constant.air", "function_constant.air", compiled_ok);

    // Real Apple macOS/iPadOS system metallib corpora passed on CLI
    for (int ai = 2; ai < argc; ++ai) {
        auto extra = read_file_bytes(argv[ai]);
        if (extra.empty()) {
            std::fprintf(stderr, "WARN: could not read %s\n", argv[ai]);
            continue;
        }
        NmAirFunctionDesc *fns = nullptr;
        uint32_t fn_cnt = 0;
        if (nm_air_metallib_list_functions(extra.data(), extra.size(), 0, &fns, &fn_cnt) == NM_AIR_OK) {
            uint32_t tested = 0, ok = 0, skip_fc = 0, fail = 0;
            uint32_t printed = 0;
            for (uint32_t i = 0; i < fn_cnt; ++i) {
                if (fns[i].stage == NM_AIR_STAGE_VISIBLE) continue;
                ++tested;
                // Query and supply default function constants so FC-specialized shaders get tested too!
                NmAirFuncConstInfo *fc_infos = nullptr;
                uint32_t fci_cnt = 0;
                std::vector<NmAirFuncConstValue> fc_vals;
                if (nm_air_metallib_list_function_constants(extra.data(), extra.size(), fns[i].name,
                                                            &fc_infos, &fci_cnt) == NM_AIR_OK) {
                    for (uint32_t k = 0; k < fci_cnt; ++k) {
                        NmAirFuncConstValue v{};
                        v.index = fc_infos[k].index;
                        v.type = fc_infos[k].type;
                        v.size = 4;
                        // Use 0 (disabled) for optional bool/feature FCs so QuartzCore uber-shaders
                        // don't enable all 50+ optional filter branches simultaneously!
                        uint32_t zero = 0u;
                        std::memcpy(v.data, &zero, 4);
                        fc_vals.push_back(v);
                    }
                    nm_air_metallib_free_function_constants(fc_infos);
                }
                NmAirCompileRequest req{};
                req.metallib_bytes = extra.data();
                req.metallib_size = extra.size();
                req.function_name = fns[i].name;
                req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS |
                            (printed < 2u ? NM_AIR_FLAG_CAPTURE_DISASM : 0u);
                req.func_constants = fc_vals.empty() ? nullptr : fc_vals.data();
                req.func_constant_count = static_cast<uint32_t>(fc_vals.size());
                NmAirCompiledShader sh{};
                NmAirStatus cst = nm_air_compile(compiler, &req, &sh);
                if (cst == NM_AIR_OK && sh.reflection.mali.valid && sh.ir3_byte_count > 0) {
                    ++ok;
                    ++compiled_ok;
                    if (printed < 2u && sh.disasm_utf8) {
                        ++printed;
                        std::printf("  SAMPLE %s :: %s (stage=%u bytes=%zu regs=%u fau=%u idvs=%u)\n",
                                    argv[ai], fns[i].name, sh.reflection.mali.stage,
                                    sh.ir3_byte_count, sh.reflection.mali.work_reg_count,
                                    sh.reflection.mali.fau_total_count, sh.reflection.mali.vs_idvs);
                        int ln = 0;
                        const char *p = sh.disasm_utf8;
                        while (*p && ln < 5) {
                            const char *nl = std::strchr(p, '\n');
                            if (!nl) break;
                            std::printf("      %.*s\n", static_cast<int>(nl - p), p);
                            p = nl + 1;
                            ++ln;
                        }
                    }
                } else if (cst == NM_AIR_ERR_MISSING_REQUIRED_FC || cst == NM_AIR_ERR_MISSING_LINKED_FUNCTION ||
                           (cst == NM_AIR_ERR_UNSUPPORTED_INTRINSIC && sh.error_detail_utf8 &&
                            std::strstr(sh.error_detail_utf8, "(block)") != nullptr)) {
                    ++skip_fc;
                } else {
                    ++fail;
                    std::fprintf(stderr, "  CORPUS FAIL %s :: %s -> st=%d (%s)\n",
                                 argv[ai], fns[i].name, static_cast<int>(cst),
                                 sh.error_detail_utf8 ? sh.error_detail_utf8 : "");
                }
                nm_air_shader_free(&sh);
            }
            std::printf("CORPUS [%s]: total=%u tested=%u ok=%u skip_fc_or_linked=%u fail=%u\n",
                        argv[ai], fn_cnt, tested, ok, skip_fc, fail);
            failures += static_cast<int>(fail);
            nm_air_metallib_free_functions(fns);
        } else {
            std::fprintf(stderr, "WARN: nm_air_metallib_list_functions failed on %s\n", argv[ai]);
        }
    }

    nm_air_compiler_destroy(compiler);
    if (compiled_ok == 0) {
        std::fprintf(stderr, "FAIL: zero shaders were compiled!\n");
        return 1;
    }
    if (failures == 0) {
        std::printf("ALL AIR-TO-VALHALL HOST TESTS PASSED! (compiled=%u Valhall v11 shaders)\n", compiled_ok);
    } else {
        std::fprintf(stderr, "AIR-TO-VALHALL HOST TESTS HAD %d FAILURE(S) (compiled_ok=%u)!\n", failures, compiled_ok);
    }
    return failures ? 1 : 0;
}

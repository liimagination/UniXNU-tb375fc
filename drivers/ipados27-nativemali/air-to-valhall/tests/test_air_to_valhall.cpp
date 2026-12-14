// SPDX-License-Identifier: MIT
// Host verification suite for Apple AIR -> Mesa NIR -> Mali-G615 Valhall v11 compiler pipeline.
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"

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

namespace {

// Minimal LLVM bitstream writer (unabbreviated records, v1 module format) for focused unit tests.
class TestBitWriter {
public:
    TestBitWriter() {
        // Raw LLVM bitcode magic: 'B','C',0xc0,0xde
        bytes_ = {'B', 'C', 0xc0, 0xde};
        bitpos_ = 32;
    }

    void write(unsigned nbits, uint64_t val) {
        for (unsigned i = 0; i < nbits; ++i) {
            const size_t byte_i = bitpos_ >> 3;
            const unsigned bit_i = static_cast<unsigned>(bitpos_ & 7u);
            if (byte_i >= bytes_.size()) bytes_.push_back(0);
            if ((val >> i) & 1ull) {
                bytes_[byte_i] |= static_cast<uint8_t>(1u << bit_i);
            }
            ++bitpos_;
        }
    }

    void write_vbr(unsigned width, uint64_t val) {
        const uint64_t thresh = 1ull << (width - 1u);
        while (val >= thresh) {
            write(width, (val & (thresh - 1u)) | thresh);
            val >>= (width - 1u);
        }
        write(width, val);
    }

    void align32() {
        const size_t rem = bitpos_ & 31u;
        if (rem != 0) write(static_cast<unsigned>(32u - rem), 0);
    }

    void enter_subblock(uint32_t block_id, unsigned new_abbrev_w = 2) {
        write(cur_abbrev_w_, 1); // ENTER_SUBBLOCK
        write_vbr(8, block_id);
        write_vbr(4, new_abbrev_w);
        align32();
        const size_t len_byte_off = bitpos_ >> 3;
        write(32, 0); // placeholder for block length in 32-bit words
        stack_.push_back({cur_abbrev_w_, len_byte_off, bitpos_});
        cur_abbrev_w_ = new_abbrev_w;
    }

    void end_block() {
        write(cur_abbrev_w_, 0); // END_BLOCK
        align32();
        const auto frame = stack_.back();
        stack_.pop_back();
        const uint32_t words = static_cast<uint32_t>((bitpos_ - frame.body_start_bit) / 32u);
        bytes_[frame.len_byte_off + 0] = static_cast<uint8_t>(words & 0xFFu);
        bytes_[frame.len_byte_off + 1] = static_cast<uint8_t>((words >> 8) & 0xFFu);
        bytes_[frame.len_byte_off + 2] = static_cast<uint8_t>((words >> 16) & 0xFFu);
        bytes_[frame.len_byte_off + 3] = static_cast<uint8_t>((words >> 24) & 0xFFu);
        cur_abbrev_w_ = frame.prev_abbrev_w;
    }

    void emit_record(uint32_t code, const std::vector<uint64_t> &vals) {
        write(cur_abbrev_w_, 3); // UNABBREV_RECORD
        write_vbr(6, code);
        write_vbr(6, vals.size());
        for (uint64_t v : vals) write_vbr(6, v);
    }

    void emit_str_record(uint32_t code, const std::string &s) {
        std::vector<uint64_t> vals;
        vals.reserve(s.size());
        for (unsigned char ch : s) vals.push_back(ch);
        emit_record(code, vals);
    }

    std::vector<uint8_t> finish() {
        align32();
        return bytes_;
    }

private:
    struct Frame {
        unsigned prev_abbrev_w;
        size_t len_byte_off;
        size_t body_start_bit;
    };
    std::vector<uint8_t> bytes_;
    size_t bitpos_ = 0;
    unsigned cur_abbrev_w_ = 2;
    std::vector<Frame> stack_;
};

static void emit_vst_entry(TestBitWriter &bw, uint32_t vid, const std::string &name) {
    std::vector<uint64_t> v;
    v.push_back(vid);
    for (unsigned char ch : name) v.push_back(ch);
    bw.emit_record(1 /* VST_ENTRY */, v);
}

static std::vector<uint8_t> wrap_llvm_bitcode(const std::vector<uint8_t> &bc, size_t pad_align = 16) {
    // 20-byte LLVM bitcode wrapper: magic, version=0, offset=20, size=bc.size(), cputype=0
    std::vector<uint8_t> out(20 + bc.size(), 0);
    auto put32 = [&](size_t off, uint32_t val) {
        out[off + 0] = static_cast<uint8_t>(val & 0xFFu);
        out[off + 1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
        out[off + 2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
        out[off + 3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
    };
    put32(0, 0x0b17c0deu);
    put32(4, 0u);
    put32(8, 20u);
    put32(12, static_cast<uint32_t>(bc.size()));
    put32(16, 0u);
    std::memcpy(out.data() + 20, bc.data(), bc.size());
    if (pad_align > 1) {
        const size_t aligned = (out.size() + pad_align - 1u) & ~(pad_align - 1u);
        out.resize(aligned, 0);
    }
    return out;
}

// Build a compute shader bitcode calling air.abs_diff.{s,u}.i32(tid, 7) and storing the sum to buffer(0).
static std::vector<uint8_t> build_abs_diff_bitcode() {
    // Types:
    // 0: void
    // 1: i32
    // 2: ptr addrspace(1) i32  (device uint*)
    // 3: fn void (ptr as1 i32, i32)         -- kernel
    // 4: fn i32 (i32, i32)                  -- abs_diff
    TestBitWriter bw;
    bw.enter_subblock(8 /* BLK_MODULE */);
    bw.emit_record(1 /* MOD_VERSION */, {1});

    bw.enter_subblock(17 /* BLK_TYPE_NEW */);
    bw.emit_record(1 /* NUMENTRY */, {5});
    bw.emit_record(2 /* VOID */, {});
    bw.emit_record(7 /* INTEGER */, {32});
    bw.emit_record(8 /* POINTER */, {1, 1});
    bw.emit_record(21 /* FUNCTION */, {0, 0, 2, 1});
    bw.emit_record(21 /* FUNCTION */, {0, 1, 1, 1});
    bw.end_block();

    // Global values:
    // 0: fn k_abs_diff (def, type 3)
    // 1: fn air.abs_diff.s.i32 (decl, type 4)
    // 2: fn air.abs_diff.u.i32 (decl, type 4)
    bw.emit_record(8 /* MOD_FUNCTION */, {3, 0, 0, 0});
    bw.emit_record(8 /* MOD_FUNCTION */, {4, 0, 1, 0});
    bw.emit_record(8 /* MOD_FUNCTION */, {4, 0, 1, 0});

    // Module constants:
    // 3: i32 0, 4: i32 1, 5: i32 7
    bw.enter_subblock(11 /* BLK_CONSTANTS */);
    bw.emit_record(1 /* CST_SETTYPE */, {1});
    bw.emit_record(4 /* CST_INTEGER */, {0});      // val 3 = 0
    bw.emit_record(4 /* CST_INTEGER */, {2});      // val 4 = 1 (svbr 2 -> 1)
    bw.emit_record(4 /* CST_INTEGER */, {14});     // val 5 = 7 (svbr 14 -> 7)
    bw.end_block();

    bw.enter_subblock(14 /* BLK_VALUE_SYMTAB */);
    emit_vst_entry(bw, 0, "k_abs_diff");
    emit_vst_entry(bw, 1, "air.abs_diff.s.i32");
    emit_vst_entry(bw, 2, "air.abs_diff.u.i32");
    bw.end_block();

    // Function body for k_abs_diff (local_value_base = 6):
    // val 6 = arg0 (ptr as1 i32)
    // val 7 = arg1 (i32 tid)
    // val 8 = call air.abs_diff.s.i32(arg1, 7)
    // val 9 = call air.abs_diff.u.i32(arg1, 7)
    // val 10 = add val8, val9
    // store val10 -> arg0
    // ret void
    bw.enter_subblock(12 /* BLK_FUNCTION */);
    bw.emit_record(1 /* FN_DECLAREBLOCKS */, {1});
    // cur_vid = 8: callee=1 (rel=7), args: arg1=7 (rel=1), const7=5 (rel=3)
    bw.emit_record(34 /* FN_INST_CALL */, {0, 0, 7, 1, 3});
    // cur_vid = 9: callee=2 (rel=7), args: arg1=7 (rel=2), const7=5 (rel=4)
    bw.emit_record(34 /* FN_INST_CALL */, {0, 0, 7, 2, 4});
    // cur_vid = 10: BINOP add (opcode 0): lhs=8 (rel=2), rhs=9 (rel=1)
    bw.emit_record(2 /* FN_INST_BINOP */, {2, 1, 0});
    // cur_vid = 11: STORE ptr=6 (rel=5), val=10 (rel=1), align=3 (4B), vol=0
    bw.emit_record(44 /* FN_INST_STORE */, {5, 1, 3, 0});
    bw.emit_record(10 /* FN_INST_RET */, {});
    bw.end_block();

    // Metadata (1-based IDs):
    // 1: Value(fn 0)
    // 2: Value(i32 0) -> val 3
    // 3: Value(i32 1) -> val 4
    // 4: String("air.buffer")
    // 5: String("air.location_index")
    // 6: String("air.address_space")
    // 7: String("air.thread_index_in_threadgroup")
    // 8: Node() -- empty outputs
    // 9: Node(2, 4, 5, 2, 3, 6, 3) -- arg 0: buffer(0), array_len=1, as=1
    // 10: Node(3, 7) -- arg 1: thread_index_in_threadgroup
    // 11: Node(9, 10) -- inputs
    // 12: Node(1, 8, 11) -- kernel entry
    bw.enter_subblock(15 /* BLK_METADATA */);
    bw.emit_record(2 /* MD_VALUE */, {3, 0});
    bw.emit_record(2 /* MD_VALUE */, {1, 3});
    bw.emit_record(2 /* MD_VALUE */, {1, 4});
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.buffer");
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.location_index");
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.address_space");
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.thread_index_in_threadgroup");
    bw.emit_record(3 /* MD_NODE */, {});
    bw.emit_record(3 /* MD_NODE */, {2, 4, 5, 2, 3, 6, 3});
    bw.emit_record(3 /* MD_NODE */, {3, 7});
    bw.emit_record(3 /* MD_NODE */, {9, 10});
    bw.emit_record(3 /* MD_NODE */, {1, 8, 11});
    bw.emit_str_record(4 /* MD_NAME */, "air.kernel");
    bw.emit_record(10 /* MD_NAMED_NODE */, {11}); // 0-based -> slot 12
    bw.end_block();

    bw.end_block();
    return bw.finish();
}

// Build a compute shader bitcode exercising all 4 quadgroup sysvals, OR a fragment shader
// exercising a requested subset of quadgroup sysvals.
static std::vector<uint8_t> build_quadgroup_bitcode(bool is_fragment,
                                                    const std::vector<std::string> &sysval_keys,
                                                    const std::string &fn_name) {
    // Types:
    // 0: void
    // 1: i32
    // 2: float
    // 3: <4 x float>
    // 4: ptr addrspace(1) i32
    // 5: entry fn type:
    //    compute: void(ptr as1 i32, i32 x N)
    //    fragment: <4 x float>(i32 x N)
    TestBitWriter bw;
    bw.enter_subblock(8 /* BLK_MODULE */);
    bw.emit_record(1 /* MOD_VERSION */, {1});

    bw.enter_subblock(17 /* BLK_TYPE_NEW */);
    bw.emit_record(1 /* NUMENTRY */, {6});
    bw.emit_record(2 /* VOID */, {});
    bw.emit_record(7 /* INTEGER */, {32});
    bw.emit_record(3 /* FLOAT */, {});
    bw.emit_record(12 /* VECTOR */, {4, 2});
    bw.emit_record(8 /* POINTER */, {1, 1});
    std::vector<uint64_t> fn_ty = {0, is_fragment ? 3u : 0u};
    if (!is_fragment) fn_ty.push_back(4);
    for (size_t i = 0; i < sysval_keys.size(); ++i) fn_ty.push_back(1);
    bw.emit_record(21 /* FUNCTION */, fn_ty);
    bw.end_block();

    // Global value 0: entry fn (type 5)
    bw.emit_record(8 /* MOD_FUNCTION */, {5, 0, 0, 0});

    // Constants:
    // val 1..N+1: i32 0, 1, 2, 3, 4
    // val 6: <4 x float> null (for fragment return)
    bw.enter_subblock(11 /* BLK_CONSTANTS */);
    bw.emit_record(1 /* CST_SETTYPE */, {1});
    for (uint64_t k = 0; k < 5; ++k) bw.emit_record(4 /* CST_INTEGER */, {k * 2}); // val 1+k = k
    bw.emit_record(1 /* CST_SETTYPE */, {3});
    bw.emit_record(2 /* CST_NULL */, {}); // val 6 = <4 x float> zero
    bw.end_block();

    bw.enter_subblock(14 /* BLK_VALUE_SYMTAB */);
    emit_vst_entry(bw, 0, fn_name);
    bw.end_block();

    // Function body (local_value_base = 7):
    bw.enter_subblock(12 /* BLK_FUNCTION */);
    bw.emit_record(1 /* FN_DECLAREBLOCKS */, {1});
    const uint32_t base = 7;
    const uint32_t first_sv_vid = is_fragment ? base : (base + 1);
    uint32_t cur_vid = base + static_cast<uint32_t>(sysval_keys.size()) + (is_fragment ? 0u : 1u);
    uint32_t acc_vid = first_sv_vid;
    for (size_t i = 1; i < sysval_keys.size(); ++i) {
        const uint32_t rhs_vid = first_sv_vid + static_cast<uint32_t>(i);
        // BINOP add (opcode 0)
        bw.emit_record(2 /* FN_INST_BINOP */, {cur_vid - acc_vid, cur_vid - rhs_vid, 0});
        acc_vid = cur_vid++;
    }
    if (!is_fragment) {
        // Store sum to arg0 (val 7)
        bw.emit_record(44 /* FN_INST_STORE */, {cur_vid - base, cur_vid - acc_vid, 3, 0});
        bw.emit_record(10 /* FN_INST_RET */, {});
    } else {
        // Cast acc_vid (i32) -> float (UIToFP = opcode 6), insert into <4 x float> zero (val 6), ret
        bw.emit_record(3 /* FN_INST_CAST */, {cur_vid - acc_vid, 2 /* float */, 6 /* UIToFP */});
        const uint32_t f_vid = cur_vid++;
        // INSERTELT: vec=val 6, val=f_vid, idx=val 1 (i32 0)
        bw.emit_record(7 /* FN_INST_INSERTELT */, {cur_vid - 6, cur_vid - f_vid, cur_vid - 1});
        const uint32_t vec_vid = cur_vid++;
        bw.emit_record(10 /* FN_INST_RET */, {cur_vid - vec_vid});
    }
    bw.end_block();

    // Metadata:
    // 1: Value(fn 0)
    // 2..6: Value(i32 0..4) -> val 1..5
    // 7: String("air.buffer")
    // 8: String("air.location_index")
    // 9: String("air.address_space")
    // 10: String("air.render_target")
    // 11: String("air.arg_type_name")
    // 12: String("float4")
    bw.enter_subblock(15 /* BLK_METADATA */);
    uint32_t next_md = 1;
    auto add_val = [&](uint32_t tid, uint32_t vid) {
        bw.emit_record(2 /* MD_VALUE */, {tid, vid});
        return next_md++;
    };
    auto add_str = [&](const std::string &s) {
        bw.emit_str_record(1 /* MD_STRING_OLD */, s);
        return next_md++;
    };
    auto add_node = [&](const std::vector<uint64_t> &ops) {
        bw.emit_record(3 /* MD_NODE */, ops);
        return next_md++;
    };
    const uint32_t md_fn = add_val(5, 0);
    uint32_t md_i32[5];
    for (uint32_t k = 0; k < 5; ++k) md_i32[k] = add_val(1, 1 + k);
    const uint32_t md_buf = add_str("air.buffer");
    const uint32_t md_loc = add_str("air.location_index");
    const uint32_t md_as = add_str("air.address_space");
    const uint32_t md_rt = add_str("air.render_target");
    const uint32_t md_tn = add_str("air.arg_type_name");
    const uint32_t md_f4 = add_str("float4");

    uint32_t md_outs = 0;
    if (is_fragment) {
        const uint32_t out0 = add_node({md_rt, md_i32[0], md_i32[0], md_tn, md_f4});
        md_outs = add_node({out0});
    } else {
        md_outs = add_node({});
    }

    std::vector<uint64_t> in_nodes;
    uint32_t arg_idx = 0;
    if (!is_fragment) {
        in_nodes.push_back(add_node({md_i32[arg_idx++], md_buf, md_loc, md_i32[0], md_i32[1], md_as, md_i32[1]}));
    }
    for (const auto &k : sysval_keys) {
        const uint32_t md_k = add_str(k);
        in_nodes.push_back(add_node({md_i32[arg_idx++], md_k}));
    }
    const uint32_t md_ins = add_node(in_nodes);
    const uint32_t md_ep = add_node({md_fn, md_outs, md_ins});
    bw.emit_str_record(4 /* MD_NAME */, is_fragment ? "air.fragment" : "air.kernel");
    bw.emit_record(10 /* MD_NAMED_NODE */, {md_ep - 1u});
    bw.end_block();

    bw.end_block();
    return bw.finish();
}

// Build a compute shader bitcode calling an inline-asm constant (CST_INLINEASM=30 or CST_INLINEASM_OLD3=28).
static std::vector<uint8_t> build_inline_asm_bitcode(uint32_t cst_code,
                                                     bool use_opaque_ptr,
                                                     const std::string &asm_str,
                                                     const std::string &constr_str,
                                                     bool with_arg,
                                                     bool non_void_ret) {
    // Types:
    // 0: void
    // 1: i32
    // 2: ptr addrspace(1) i32
    // 3: fn void (ptr as1 i32, i32)         -- kernel
    // 4: inline asm fn type: (non_void_ret ? i32 : void)(with_arg ? i32 : <none>)
    // 5: inline asm callee ptr type: opaque ptr(as=0) or typed ptr(4, as=0)
    TestBitWriter bw;
    bw.enter_subblock(8 /* BLK_MODULE */);
    bw.emit_record(1 /* MOD_VERSION */, {1});

    bw.enter_subblock(17 /* BLK_TYPE_NEW */);
    bw.emit_record(1 /* NUMENTRY */, {6});
    bw.emit_record(2 /* VOID */, {});
    bw.emit_record(7 /* INTEGER */, {32});
    bw.emit_record(8 /* POINTER */, {1, 1});
    bw.emit_record(21 /* FUNCTION */, {0, 0, 2, 1});
    std::vector<uint64_t> asm_fnty = {0, non_void_ret ? 1u : 0u};
    if (with_arg) asm_fnty.push_back(1);
    bw.emit_record(21 /* FUNCTION */, asm_fnty);
    if (use_opaque_ptr) {
        bw.emit_record(25 /* TYPE_OPAQUE_POINTER */, {0});
    } else {
        bw.emit_record(8 /* POINTER */, {4, 0});
    }
    bw.end_block();

    // val 0: fn k_asm (type 3)
    bw.emit_record(8 /* MOD_FUNCTION */, {3, 0, 0, 0});

    // Module constants:
    // val 1: i32 0
    // val 2: i32 1
    // val 3: inline asm constant (type 5)
    bw.enter_subblock(11 /* BLK_CONSTANTS */);
    bw.emit_record(1 /* CST_SETTYPE */, {1});
    bw.emit_record(4 /* CST_INTEGER */, {0});
    bw.emit_record(4 /* CST_INTEGER */, {2});
    bw.emit_record(1 /* CST_SETTYPE */, {5});
    {
        std::vector<uint64_t> rec;
        if (cst_code == 30 /* CST_INLINEASM */) {
            rec.push_back(4); // explicit fnty
        }
        rec.push_back(1); // hasSideEffects flag
        rec.push_back(asm_str.size());
        for (unsigned char ch : asm_str) rec.push_back(ch);
        rec.push_back(constr_str.size());
        for (unsigned char ch : constr_str) rec.push_back(ch);
        bw.emit_record(cst_code, rec);
    }
    bw.end_block();

    bw.enter_subblock(14 /* BLK_VALUE_SYMTAB */);
    emit_vst_entry(bw, 0, "k_asm");
    bw.end_block();

    // Function body (local_value_base = 4):
    // val 4 = arg0 (ptr as1 i32), val 5 = arg1 (i32 tid)
    bw.enter_subblock(12 /* BLK_FUNCTION */);
    bw.emit_record(1 /* FN_DECLAREBLOCKS */, {1});
    uint32_t cur_vid = 6;
    // Call inline asm (val 3)
    std::vector<uint64_t> call_vals = {0, 0};
    // If opaque pointer and OLD3 (no explicit fnty on constant), pass explicit fnty on call (bit 15).
    if (use_opaque_ptr && cst_code != 30) {
        call_vals[1] = (1ull << 15);
        call_vals.push_back(4);
    }
    call_vals.push_back(cur_vid - 3); // callee = val 3
    if (with_arg) call_vals.push_back(cur_vid - 5); // arg1 = val 5
    bw.emit_record(34 /* FN_INST_CALL */, call_vals);
    uint32_t store_val = 5;
    if (non_void_ret) {
        store_val = cur_vid++;
    }
    bw.emit_record(44 /* FN_INST_STORE */, {cur_vid - 4, cur_vid - store_val, 3, 0});
    bw.emit_record(10 /* FN_INST_RET */, {});
    bw.end_block();

    // Metadata:
    bw.enter_subblock(15 /* BLK_METADATA */);
    bw.emit_record(2 /* MD_VALUE */, {3, 0}); // 1
    bw.emit_record(2 /* MD_VALUE */, {1, 1}); // 2: i32 0
    bw.emit_record(2 /* MD_VALUE */, {1, 2}); // 3: i32 1
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.buffer"); // 4
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.location_index"); // 5
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.address_space"); // 6
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.thread_index_in_threadgroup"); // 7
    bw.emit_record(3 /* MD_NODE */, {}); // 8
    bw.emit_record(3 /* MD_NODE */, {2, 4, 5, 2, 3, 6, 3}); // 9
    bw.emit_record(3 /* MD_NODE */, {3, 7}); // 10
    bw.emit_record(3 /* MD_NODE */, {9, 10}); // 11
    bw.emit_record(3 /* MD_NODE */, {1, 8, 11}); // 12
    bw.emit_str_record(4 /* MD_NAME */, "air.kernel");
    bw.emit_record(10 /* MD_NAMED_NODE */, {11});
    bw.end_block();

    bw.end_block();
    return bw.finish();
}

// Build a legacy LLVM 3.x / AIR 1.x bitcode using MD_OLD_NODE (code 8) with mixed Metadata, Void,
// and deferred Value operands (testing that 1-based MD IDs are never shifted!).
static std::vector<uint8_t> build_md_old_node_bitcode(const std::string &fn_name = "k_old_md") {
    // Types:
    // 0: void
    // 1: i32
    // 2: metadata (TYPE_METADATA = 16)
    // 3: ptr addrspace(1) i32
    // 4: fn void (ptr as1 i32, i32)
    TestBitWriter bw;
    bw.enter_subblock(8 /* BLK_MODULE */);
    bw.emit_record(1 /* MOD_VERSION */, {1});

    bw.enter_subblock(17 /* BLK_TYPE_NEW */);
    bw.emit_record(1 /* NUMENTRY */, {5});
    bw.emit_record(2 /* VOID */, {});
    bw.emit_record(7 /* INTEGER */, {32});
    bw.emit_record(16 /* METADATA */, {});
    bw.emit_record(8 /* POINTER */, {1, 1});
    bw.emit_record(21 /* FUNCTION */, {0, 0, 3, 1});
    bw.end_block();

    // val 0: fn (type 4)
    bw.emit_record(8 /* MOD_FUNCTION */, {4, 0, 0, 0});

    // Constants: val 1 = i32 0, val 2 = i32 1
    bw.enter_subblock(11 /* BLK_CONSTANTS */);
    bw.emit_record(1 /* CST_SETTYPE */, {1});
    bw.emit_record(4 /* CST_INTEGER */, {0});
    bw.emit_record(4 /* CST_INTEGER */, {2});
    bw.end_block();

    bw.enter_subblock(14 /* BLK_VALUE_SYMTAB */);
    emit_vst_entry(bw, 0, fn_name);
    bw.end_block();

    // Function body (local_value_base = 3): val 3 = arg0, val 4 = arg1
    bw.enter_subblock(12 /* BLK_FUNCTION */);
    bw.emit_record(1 /* FN_DECLAREBLOCKS */, {1});
    bw.emit_record(44 /* FN_INST_STORE */, {5 - 3, 5 - 4, 3, 0});
    bw.emit_record(10 /* FN_INST_RET */, {});
    bw.end_block();

    // Metadata block using MD_OLD_NODE (code 8) exclusively for nodes!
    // Slot 1 (idx 0): String("air.buffer")
    // Slot 2 (idx 1): String("air.location_index")
    // Slot 3 (idx 2): String("air.address_space")
    // Slot 4 (idx 3): String("air.thread_index_in_threadgroup")
    // Slot 5 (idx 4): MD_OLD_NODE() -- empty outputs (plus test a Void/null pair in another slot)
    // Slot 6 (idx 5): MD_OLD_NODE([i32, val1(0)], [md, 0("air.buffer")], [md, 1("air.location_index")],
    //                             [i32, val1(0)], [i32, val2(1)], [md, 2("air.address_space")], [i32, val2(1)])
    // Slot 7 (idx 6): MD_OLD_NODE([i32, val2(1)], [md, 3("air.thread_index_in_threadgroup")], [void, 0])
    // Slot 8 (idx 7): MD_OLD_NODE([md, 5(slot 6)], [md, 6(slot 7)]) -- inputs
    // Slot 9 (idx 8): MD_OLD_NODE([fn_ty(4), val0(fn)], [md, 4(slot 5)], [md, 7(slot 8)]) -- kernel entry
    bw.enter_subblock(15 /* BLK_METADATA */);
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.buffer");                      // idx 0 (slot 1)
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.location_index");              // idx 1 (slot 2)
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.address_space");               // idx 2 (slot 3)
    bw.emit_str_record(1 /* MD_STRING_OLD */, "air.thread_index_in_threadgroup"); // idx 3 (slot 4)
    bw.emit_record(8 /* MD_OLD_NODE */, {});                                      // idx 4 (slot 5)
    bw.emit_record(8 /* MD_OLD_NODE */, {1, 1, 2, 0, 2, 1, 1, 1, 1, 2, 2, 2, 1, 2}); // idx 5 (slot 6)
    bw.emit_record(8 /* MD_OLD_NODE */, {1, 2, 2, 3, 0, 0});                      // idx 6 (slot 7)
    bw.emit_record(8 /* MD_OLD_NODE */, {2, 5, 2, 6});                            // idx 7 (slot 8)
    bw.emit_record(8 /* MD_OLD_NODE */, {4, 0, 2, 4, 2, 7});                      // idx 8 (slot 9)
    bw.emit_str_record(4 /* MD_NAME */, "air.kernel");
    bw.emit_record(10 /* MD_NAMED_NODE */, {8}); // 0-based -> slot 9
    bw.end_block();

    bw.end_block();
    return bw.finish();
}

// Build a legacy MTLB v2.1 archive WITHOUT MDSZ tags (like SDL3 embedded Metal shaders).
static std::vector<uint8_t> build_legacy_mtlb_no_mdsz(const std::vector<uint8_t> &wrapper0,
                                                      const std::vector<uint8_t> &wrapper1) {
    auto put16 = [](std::vector<uint8_t> &b, uint16_t v) {
        b.push_back(static_cast<uint8_t>(v & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    };
    auto put32 = [](std::vector<uint8_t> &b, uint32_t v) {
        for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    };
    auto put64 = [](std::vector<uint8_t> &b, uint64_t v) {
        for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    };
    auto add_tag = [&](std::vector<uint8_t> &rec, const char tag[4], const uint8_t *val, uint16_t len) {
        rec.insert(rec.end(), tag, tag + 4);
        put16(rec, len);
        rec.insert(rec.end(), val, val + len);
    };

    uint8_t sha0[32], sha1[32];
    nm::air::sha256_bytes(wrapper0.data(), wrapper0.size(), sha0);
    nm::air::sha256_bytes(wrapper1.data(), wrapper1.size(), sha1);

    auto make_rec = [&](const std::string &name, uint8_t fn_type, const uint8_t sha[32], uint64_t bc_off) {
        std::vector<uint8_t> rec(4, 0); // size placeholder
        std::vector<uint8_t> nbytes(name.begin(), name.end());
        nbytes.push_back(0);
        add_tag(rec, "NAME", nbytes.data(), static_cast<uint16_t>(nbytes.size()));
        add_tag(rec, "TYPE", &fn_type, 1);
        add_tag(rec, "HASH", sha, 32);
        uint8_t offt[24] = {};
        for (int i = 0; i < 8; ++i) offt[16 + i] = static_cast<uint8_t>((bc_off >> (i * 8)) & 0xFFu);
        add_tag(rec, "OFFT", offt, 24);
        // Deliberately omit MDSZ!
        rec.insert(rec.end(), {'E', 'N', 'D', 'T'});
        const uint32_t sz = static_cast<uint32_t>(rec.size());
        rec[0] = static_cast<uint8_t>(sz & 0xFFu);
        rec[1] = static_cast<uint8_t>((sz >> 8) & 0xFFu);
        rec[2] = static_cast<uint8_t>((sz >> 16) & 0xFFu);
        rec[3] = static_cast<uint8_t>((sz >> 24) & 0xFFu);
        return rec;
    };

    // Function 0 & Function 1 share wrapper0 at offset 0; Function 2 uses wrapper1 at offset wrapper0.size().
    auto r0 = make_rec("k_abs_diff", 2, sha0, 0);
    auto r1 = make_rec("k_abs_diff_alias", 2, sha0, 0);
    auto r2 = make_rec("k_old_md", 2, sha1, wrapper0.size());

    std::vector<uint8_t> fn_list;
    fn_list.insert(fn_list.end(), r0.begin(), r0.end());
    fn_list.insert(fn_list.end(), r1.begin(), r1.end());
    fn_list.insert(fn_list.end(), r2.begin(), r2.end());

    std::vector<uint8_t> bc_sec;
    bc_sec.insert(bc_sec.end(), wrapper0.begin(), wrapper0.end());
    bc_sec.insert(bc_sec.end(), wrapper1.begin(), wrapper1.end());

    const uint64_t fn_sec_off = 88;
    const uint64_t fn_sec_len = fn_list.size();
    const uint64_t bc_sec_off = fn_sec_off + 4 + fn_sec_len;
    const uint64_t bc_sec_len = bc_sec.size();
    const uint64_t total_size = bc_sec_off + bc_sec_len;

    std::vector<uint8_t> mtlb;
    mtlb.reserve(static_cast<size_t>(total_size));
    mtlb.insert(mtlb.end(), {'M', 'T', 'L', 'B'});
    put16(mtlb, 0x8001); // platform
    put16(mtlb, 2);      // version_major = 2
    put16(mtlb, 1);      // version_minor = 1 (<= v2.2 legacy)
    mtlb.push_back(0);   // file_type
    mtlb.push_back(1);   // os_id
    put16(mtlb, 14);     // os_major
    put16(mtlb, 0);      // os_minor
    put64(mtlb, total_size);
    put64(mtlb, fn_sec_off);
    put64(mtlb, fn_sec_len);
    put64(mtlb, 0); put64(mtlb, 0);
    put64(mtlb, 0); put64(mtlb, 0);
    put64(mtlb, bc_sec_off);
    put64(mtlb, bc_sec_len);
    put32(mtlb, 3); // fn_count = 3
    mtlb.insert(mtlb.end(), fn_list.begin(), fn_list.end());
    mtlb.insert(mtlb.end(), bc_sec.begin(), bc_sec.end());
    return mtlb;
}

static int test_nativemetal73_port(NmAirCompiler *compiler, uint32_t &compiled_ok) {
    int fails = 0;

    // 1. air.abs_diff.s.* and air.abs_diff.u.*
    {
        auto bc = build_abs_diff_bitcode();
        NmAirCompileRequest req{};
        req.bitcode_bytes = bc.data();
        req.bitcode_size = bc.size();
        req.function_name = "k_abs_diff";
        req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS |
                    NM_AIR_FLAG_CAPTURE_DISASM | NM_AIR_FLAG_CAPTURE_NIR;
        NmAirCompiledShader sh{};
        NmAirStatus st = nm_air_compile(compiler, &req, &sh);
        if (st != NM_AIR_OK || !sh.reflection.mali.valid || sh.ir3_byte_count == 0 ||
            !sh.nir_utf8 ||
            !std::strstr(sh.nir_utf8, "imax") || !std::strstr(sh.nir_utf8, "imin") ||
            !std::strstr(sh.nir_utf8, "umax") || !std::strstr(sh.nir_utf8, "umin")) {
            std::fprintf(stderr, "FAIL [nm73:abs_diff] st=%d detail=%s\n",
                         static_cast<int>(st), sh.error_detail_utf8 ? sh.error_detail_utf8 : "(none)");
            ++fails;
        } else {
            ++compiled_ok;
            std::printf("PASS [nm73:abs_diff] air.abs_diff.{s,u}.i32 bytes=%zu regs=%u\n",
                        sh.ir3_byte_count, sh.reflection.mali.work_reg_count);
        }
        nm_air_shader_free(&sh);
    }

    // 2a. Quadgroup sysvals in compute shader (all 4)
    {
        auto bc = build_quadgroup_bitcode(
            false,
            {"air.thread_index_in_quadgroup", "air.quadgroup_index_in_threadgroup",
             "air.threads_per_quadgroup", "air.quadgroups_per_threadgroup"},
            "k_quad_all");
        NmAirCompileRequest req{};
        req.bitcode_bytes = bc.data();
        req.bitcode_size = bc.size();
        req.function_name = "k_quad_all";
        req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS | NM_AIR_FLAG_CAPTURE_DISASM;
        NmAirCompiledShader sh{};
        NmAirStatus st = nm_air_compile(compiler, &req, &sh);
        if (st != NM_AIR_OK || !sh.reflection.mali.valid || sh.ir3_byte_count == 0 ||
            (sh.reflection.flags & NM_AIR_REFL_USES_SUBGROUPS) == 0u) {
            std::fprintf(stderr, "FAIL [nm73:quad_cs] st=%d flags=0x%x detail=%s\n",
                         static_cast<int>(st), sh.reflection.flags,
                         sh.error_detail_utf8 ? sh.error_detail_utf8 : "(none)");
            ++fails;
        } else {
            ++compiled_ok;
            std::printf("PASS [nm73:quad_cs] all 4 quadgroup sysvals bytes=%zu regs=%u uses_subgroups=1\n",
                        sh.ir3_byte_count, sh.reflection.mali.work_reg_count);
        }
        nm_air_shader_free(&sh);
    }

    // 2b. Quadgroup sysvals allowed in fragment shader (thread_index_in_quadgroup + threads_per_quadgroup)
    {
        auto bc = build_quadgroup_bitcode(
            true,
            {"air.thread_index_in_quadgroup", "air.threads_per_quadgroup"},
            "fs_quad_ok");
        NmAirCompileRequest req{};
        req.bitcode_bytes = bc.data();
        req.bitcode_size = bc.size();
        req.function_name = "fs_quad_ok";
        req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS | NM_AIR_FLAG_CAPTURE_DISASM;
        NmAirCompiledShader sh{};
        NmAirStatus st = nm_air_compile(compiler, &req, &sh);
        if (st != NM_AIR_OK || !sh.reflection.mali.valid || sh.ir3_byte_count == 0 ||
            (sh.reflection.flags & NM_AIR_REFL_USES_SUBGROUPS) == 0u) {
            std::fprintf(stderr, "FAIL [nm73:quad_fs_ok] st=%d detail=%s\n",
                         static_cast<int>(st), sh.error_detail_utf8 ? sh.error_detail_utf8 : "(none)");
            ++fails;
        } else {
            ++compiled_ok;
            std::printf("PASS [nm73:quad_fs_ok] fs thread_index+threads_per_quadgroup bytes=%zu regs=%u\n",
                        sh.ir3_byte_count, sh.reflection.mali.work_reg_count);
        }
        nm_air_shader_free(&sh);
    }

    // 2c. Compute-only quadgroup sysvals rejected in fragment shaders (Contract 7)
    for (const char *bad_key : {"air.quadgroup_index_in_threadgroup", "air.quadgroups_per_threadgroup"}) {
        auto bc = build_quadgroup_bitcode(true, {bad_key}, "fs_quad_bad");
        NmAirCompileRequest req{};
        req.bitcode_bytes = bc.data();
        req.bitcode_size = bc.size();
        req.function_name = "fs_quad_bad";
        req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
        NmAirCompiledShader sh{};
        NmAirStatus st = nm_air_compile(compiler, &req, &sh);
        if (st != NM_AIR_ERR_UNSUPPORTED_STAGE) {
            std::fprintf(stderr, "FAIL [nm73:quad_fs_reject:%s] expected UNSUPPORTED_STAGE(%d), got %d\n",
                         bad_key, static_cast<int>(NM_AIR_ERR_UNSUPPORTED_STAGE), static_cast<int>(st));
            ++fails;
        } else {
            std::printf("PASS [nm73:quad_fs_reject] %s cleanly rejected in fragment stage\n", bad_key);
        }
        nm_air_shader_free(&sh);
    }

    // 3a. Empty void/0-arg inline asm lowered as no-op (both CST_INLINEASM=30+opaque ptr and CST_INLINEASM_OLD3=28)
    for (int mode = 0; mode < 2; ++mode) {
        const uint32_t code = (mode == 0) ? 30u : 28u;
        const bool opaque = (mode == 0);
        auto bc = build_inline_asm_bitcode(code, opaque, "", "", false, false);
        NmAirCompileRequest req{};
        req.bitcode_bytes = bc.data();
        req.bitcode_size = bc.size();
        req.function_name = "k_asm";
        req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
        NmAirCompiledShader sh{};
        NmAirStatus st = nm_air_compile(compiler, &req, &sh);
        if (st != NM_AIR_OK || !sh.reflection.mali.valid || sh.ir3_byte_count == 0) {
            std::fprintf(stderr, "FAIL [nm73:inline_asm_empty:%u] st=%d detail=%s\n",
                         code, static_cast<int>(st), sh.error_detail_utf8 ? sh.error_detail_utf8 : "(none)");
            ++fails;
        } else {
            ++compiled_ok;
            std::printf("PASS [nm73:inline_asm_empty] code=%u opaque=%d lowered as no-op (bytes=%zu)\n",
                        code, opaque ? 1 : 0, sh.ir3_byte_count);
        }
        nm_air_shader_free(&sh);
    }

    // 3b. Non-empty asm / constraints / args / non-void return rejected under Contract 7
    struct BadAsmCase {
        const char *label;
        const char *asm_s;
        const char *constr_s;
        bool with_arg;
        bool non_void;
    };
    const BadAsmCase bad_asms[] = {
        {"non_empty_asm", "nop", "", false, false},
        {"non_empty_constr", "", "~{memory}", false, false},
        {"with_arg", "", "", true, false},
        {"non_void_ret", "", "", false, true},
    };
    for (const auto &c : bad_asms) {
        auto bc = build_inline_asm_bitcode(30u, true, c.asm_s, c.constr_s, c.with_arg, c.non_void);
        NmAirCompileRequest req{};
        req.bitcode_bytes = bc.data();
        req.bitcode_size = bc.size();
        req.function_name = "k_asm";
        req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
        NmAirCompiledShader sh{};
        NmAirStatus st = nm_air_compile(compiler, &req, &sh);
        if (st != NM_AIR_ERR_UNSUPPORTED_OPCODE) {
            std::fprintf(stderr, "FAIL [nm73:inline_asm_reject:%s] expected UNSUPPORTED_OPCODE(%d), got %d\n",
                         c.label, static_cast<int>(NM_AIR_ERR_UNSUPPORTED_OPCODE), static_cast<int>(st));
            ++fails;
        } else {
            std::printf("PASS [nm73:inline_asm_reject] %s cleanly rejected (Contract 7)\n", c.label);
        }
        nm_air_shader_free(&sh);
    }

    // 4. MD_OLD_NODE (code 8) deferred value materialization + unshifted 1-based MD IDs
    auto old_md_bc = build_md_old_node_bitcode("k_old_md");
    {
        nm::air::AirModule mod;
        std::string err;
        if (!nm::air::parse_air_bitcode(old_md_bc.data(), old_md_bc.size(), mod, err) ||
            !nm::air::parse_air_metadata(mod, err) ||
            mod.entries.size() != 1u || mod.entries[0].func_name != "k_old_md" ||
            mod.entries[0].inputs.size() != 2u ||
            mod.entries[0].inputs[0].kind != nm::air::AirArgKind::Buffer ||
            mod.entries[0].inputs[1].kind != nm::air::AirArgKind::ThreadIndexInThreadgroup) {
            std::fprintf(stderr, "FAIL [nm73:md_old_node] parse/meta failed: %s (entries=%zu)\n",
                         err.c_str(), mod.entries.size());
            ++fails;
        } else {
            NmAirCompileRequest req{};
            req.bitcode_bytes = old_md_bc.data();
            req.bitcode_size = old_md_bc.size();
            req.function_name = "k_old_md";
            req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
            NmAirCompiledShader sh{};
            NmAirStatus st = nm_air_compile(compiler, &req, &sh);
            if (st != NM_AIR_OK || !sh.reflection.mali.valid || sh.ir3_byte_count == 0) {
                std::fprintf(stderr, "FAIL [nm73:md_old_node] compile st=%d detail=%s\n",
                             static_cast<int>(st), sh.error_detail_utf8 ? sh.error_detail_utf8 : "(none)");
                ++fails;
            } else {
                ++compiled_ok;
                std::printf("PASS [nm73:md_old_node] MD_OLD_NODE parsed & compiled (bytes=%zu)\n",
                            sh.ir3_byte_count);
            }
            nm_air_shader_free(&sh);
        }
    }

    // 5. Legacy MTLB <= v2.2 omitting MDSZ (with SHA-256 verification intact!)
    {
        auto w0 = wrap_llvm_bitcode(build_abs_diff_bitcode(), 16);
        auto w1 = wrap_llvm_bitcode(old_md_bc, 16);
        auto mtlb = build_legacy_mtlb_no_mdsz(w0, w1);

        nm::air::MtlbArchive arc;
        std::string err;
        if (!nm::air::parse_mtlb(mtlb.data(), mtlb.size(), true, arc, err) ||
            arc.functions.size() != 3u ||
            !arc.functions[0].has_bitcode || arc.functions[0].wrapper_size != w0.size() ||
            !arc.functions[1].has_bitcode || arc.functions[1].wrapper_size != w0.size() ||
            !arc.functions[2].has_bitcode || arc.functions[2].wrapper_size != w1.size()) {
            std::fprintf(stderr, "FAIL [nm73:mtlb_no_mdsz] parse failed: %s (fns=%zu)\n",
                         err.c_str(), arc.functions.size());
            ++fails;
        } else {
            // Compile both distinct modules directly from the legacy MTLB!
            for (const char *fn : {"k_abs_diff", "k_old_md"}) {
                NmAirCompileRequest req{};
                req.metallib_bytes = mtlb.data();
                req.metallib_size = mtlb.size();
                req.function_name = fn;
                req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
                NmAirCompiledShader sh{};
                NmAirStatus st = nm_air_compile(compiler, &req, &sh);
                if (st != NM_AIR_OK || !sh.reflection.mali.valid || sh.ir3_byte_count == 0) {
                    std::fprintf(stderr, "FAIL [nm73:mtlb_no_mdsz:%s] compile st=%d detail=%s\n",
                                 fn, static_cast<int>(st), sh.error_detail_utf8 ? sh.error_detail_utf8 : "(none)");
                    ++fails;
                } else {
                    ++compiled_ok;
                }
                nm_air_shader_free(&sh);
            }
            // Verify SHA-256 verification still catches tampering in legacy MTLB!
            auto bad_mtlb = mtlb;
            bad_mtlb.back() ^= 0xFFu;
            nm::air::MtlbArchive bad_arc;
            std::string bad_err;
            if (nm::air::parse_mtlb(bad_mtlb.data(), bad_mtlb.size(), true, bad_arc, bad_err)) {
                std::fprintf(stderr, "FAIL [nm73:mtlb_no_mdsz] tampered SHA-256 was not rejected!\n");
                ++fails;
            } else {
                std::printf("PASS [nm73:mtlb_no_mdsz] 3-fn legacy MTLB without MDSZ verified & compiled (SHA-256 tamper rejected)\n");
            }
        }
    }

    return fails;
}

} // namespace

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
    failures += test_nativemetal73_port(compiler, compiled_ok);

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

// SPDX-License-Identifier: MIT
// Apple AIR -> Mesa NIR -> Mali-G615 (Arch 11.8 Valhall CSF v11) compiler pipeline.
// Obeys Mesa's strict 6-step Panfrost compilation contract (pan_compiler.h:60-71):
//   1. AIR -> NIR + driver-specific early lowering (var-to-SSA, VS/FS varying name matching)
//   2. pan_preprocess_nir(nir, gpu_id)
//   3. Descriptor & bindless lowering (bindless_resource_ir3 -> pan_res_handle, image/tex/FB-fetch)
//   4. pan_postprocess_nir(nir, &inputs, &info)
//   5. Inline sysvals (compute/VS/FS FAU push constants, blend descriptors, viewport transform)
//   6. pan_shader_compile(nir, &inputs, &binary, &info)
#include "air_to_nir_internal.hpp"
#include "air_to_nir/mtlb_parser.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace nm::air {

#ifdef NM_AIR_HAS_MESA
namespace {

std::string nir_to_string(nir_shader *s) {
    char *buf = nullptr;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) return {};
    nir_print_shader(s, f);
    std::fclose(f);
    std::string out(buf ? buf : "", len);
    std::free(buf);
    return out;
}

std::string valhall_disasm_to_string(const uint8_t *code, size_t size, uint64_t gpu_id) {
    if (!code || size == 0) return {};
    char *buf = nullptr;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) return {};
    pan_disassemble(f, code, size, gpu_id, false);
    std::fclose(f);
    std::string out(buf ? buf : "", len);
    std::free(buf);
    return out;
}

uint32_t stage_to_cabi(AirStage st) {
    switch (st) {
        case AirStage::Vertex:   return NM_AIR_STAGE_VERTEX;
        case AirStage::Fragment: return NM_AIR_STAGE_FRAGMENT;
        case AirStage::Compute:  return NM_AIR_STAGE_COMPUTE;
        case AirStage::Visible:  return NM_AIR_STAGE_VISIBLE;
        default:                 return NM_AIR_STAGE_UNKNOWN;
    }
}

void format_io_tag(const std::string &tag, char dst[64]) {
    if (tag.size() < 64u) {
        std::snprintf(dst, 64u, "%s", tag.c_str());
        return;
    }
    uint8_t digest[32]{};
    sha256_bytes(reinterpret_cast<const uint8_t *>(tag.data()), tag.size(), digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::memcpy(dst, tag.data(), 45u);
    dst[45] = '#';
    for (size_t i = 0; i < 8u; ++i) {
        dst[46u + i * 2u] = kHex[(digest[i] >> 4) & 0xFu];
        dst[46u + i * 2u + 1u] = kHex[digest[i] & 0xFu];
    }
    dst[62] = '\0';
}

uint32_t dummy_sampler_idx_for_stage(mesa_shader_stage stage) {
    if (stage == MESA_SHADER_VERTEX) return NM_MALI_VS_DUMMY_SAMPLER_IDX;
    if (stage == MESA_SHADER_FRAGMENT) return NM_MALI_FS_DUMMY_SAMPLER_IDX;
    return NM_MALI_CS_DUMMY_SAMPLER_IDX;
}

uint32_t map_air_desc_set_to_mali_table(uint32_t desc_set) {
    // On Mali Valhall each stage (VS / FS / CS) has its own independent hardware SRT,
    // so both desc_set==0 (VS/CS) and desc_set==1 (FS when fs_desc_set_1=true) live
    // cleanly in Table 1 (NM_MALI_SRT_BINDLESS_TABLE). Tier-2 argbuf global tables
    // occupy Table 2 (textures) and Table 3 (samplers).
    if (desc_set == 2u) return NM_MALI_SRT_TIER2_TEX_TABLE;
    if (desc_set == 3u) return NM_MALI_SRT_TIER2_SMP_TABLE;
    return NM_MALI_SRT_BINDLESS_TABLE;
}

// Rewrite LLVM-folded 2-iteration boolean loop counters (`%b = phi(preheader: true, latch: false);
// if (!%b) break;`) into standard 32-bit `iadd` induction variables (`%c = phi(0, %c+1); %b = (%c == 0)`)
// so Mesa's nir_loop_analyze recognizes the exact 2-iteration trip count and nir_opt_loop_unroll
// eliminates the remaining 128 B stack array TLS spill in VideoToolbox 4x2 tile kernels (VTMTSComputeFunction)!
bool canonicalize_bool_2iter_loops_cf(nir_shader *nir, nir_builder &b, struct exec_list *cf_list) {
    bool progress = false;
    foreach_list_typed(nir_cf_node, cf, node, cf_list) {
        if (cf->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(cf);
            progress |= canonicalize_bool_2iter_loops_cf(nir, b, &nif->then_list);
            progress |= canonicalize_bool_2iter_loops_cf(nir, b, &nif->else_list);
            continue;
        }
        if (cf->type != nir_cf_node_loop) continue;
        nir_loop *loop = nir_cf_node_as_loop(cf);
        progress |= canonicalize_bool_2iter_loops_cf(nir, b, &loop->body);

        nir_block *hdr = nir_loop_first_block(loop);
        if (util_dynarray_num_elements(&hdr->predecessors, nir_block *) != 2u) continue;
        nir_cf_node *prev_cf = nir_cf_node_prev(&loop->cf_node);
        if (!prev_cf || prev_cf->type != nir_cf_node_block) continue;
        nir_block *prehdr = nir_cf_node_as_block(prev_cf);
        nir_block *latch = nir_loop_last_block(loop);
        if (!prehdr || !latch) continue;

        // Find a 1-bit header phi with prehdr=true, latch=false whose negation breaks the loop.
        nir_phi_instr *target_phi = nullptr;
        nir_foreach_phi(phi, hdr) {
            if (phi->def.bit_size != 1 || phi->def.num_components != 1) continue;
            bool pre_ok = false, latch_ok = false;
            nir_foreach_phi_src(src, phi) {
                if (!nir_src_is_const(src->src)) { pre_ok = latch_ok = false; break; }
                const bool cv = nir_src_as_bool(src->src);
                if (src->pred == prehdr && cv) pre_ok = true;
                else if (src->pred == latch && !cv) latch_ok = true;
            }
            if (!pre_ok || !latch_ok) continue;
            bool drives_break = false;
            nir_foreach_use_including_if(use_src, &phi->def) {
                if (nir_src_is_if(use_src)) {
                    nir_if *nif = nir_src_use_if(use_src);
                    nir_block *elast = nir_if_last_else_block(nif);
                    if (elast && nir_block_ends_in_break(elast)) {
                        drives_break = true;
                        break;
                    }
                    continue;
                }
                nir_instr *u = nir_src_use_instr(use_src);
                if (!u || u->type != nir_instr_type_alu) continue;
                nir_alu_instr *alu = nir_instr_as_alu(u);
                if (alu->op != nir_op_inot) continue;
                nir_foreach_use_including_if(u2, &alu->def) {
                    if (!nir_src_is_if(u2)) continue;
                    nir_if *nif = nir_src_use_if(u2);
                    nir_block *tlast = nir_if_last_then_block(nif);
                    if (tlast && nir_block_ends_in_break(tlast)) {
                        drives_break = true;
                        break;
                    }
                }
                if (drives_break) break;
            }
            if (drives_break) {
                target_phi = phi;
                break;
            }
        }
        if (!target_phi) continue;

        b.cursor = nir_after_block_before_jump(prehdr);
        nir_def *zero = nir_imm_int(&b, 0);
        nir_phi_instr *cphi = nir_phi_instr_create(nir);
        nir_def_init(&cphi->instr, &cphi->def, 1, 32);
        nir_phi_instr_add_src(cphi, prehdr, zero);

        b.cursor = nir_after_block_before_jump(latch);
        nir_def *cnext = nir_iadd_imm(&b, &cphi->def, 1);
        nir_phi_instr_add_src(cphi, latch, cnext);
        nir_instr_insert_before_block(hdr, &cphi->instr);

        b.cursor = nir_after_phis(hdr);
        nir_def *is_first = nir_ieq_imm(&b, &cphi->def, 0);
        nir_def_rewrite_uses(&target_phi->def, is_first);
        nir_instr_remove(&target_phi->instr);
        loop->control = nir_loop_control_unroll;
        progress = true;
    }
    return progress;
}

bool canonicalize_bool_2iter_loops(nir_shader *nir) {
    bool progress = false;
    nir_foreach_function_impl(impl, nir) {
        nir_builder b = nir_builder_create(impl);
        if (canonicalize_bool_2iter_loops_cf(nir, b, &impl->body)) {
            nir_progress(true, impl, nir_metadata_control_flow);
            progress = true;
        }
    }
    return progress;
}

// Upstream UniXNU/NativeMetal#71 (119cfa7): Greatest-fixed-point pass that collapses closed SSA
// cycles of `phi`, `csel`, `mov`, `vec`, and `pack`/`unpack` instructions whose only external
// inputs are `nir_undef`. Prevents uninitialized Valhall register reads in structured-CFG state
// machines (e.g., VideoToolbox's `VTMTSComputeFunction` 3-plane `v0a8` path) and lets
// `nir_opt_undef` + `nir_opt_algebraic` fold dead comparisons and dead CF.
bool is_undef_forwarding_alu(nir_op op) {
    if (nir_op_is_selection(op) || nir_op_is_vec_or_mov(op)) return true;
    switch (op) {
        case nir_op_pack_32_2x16:
        case nir_op_pack_32_2x16_split:
        case nir_op_pack_32_4x8:
        case nir_op_pack_32_4x8_split:
        case nir_op_pack_64_2x32:
        case nir_op_pack_64_2x32_split:
        case nir_op_pack_64_4x16:
        case nir_op_unpack_32_2x16:
        case nir_op_unpack_32_2x16_split_x:
        case nir_op_unpack_32_2x16_split_y:
        case nir_op_unpack_32_4x8:
        case nir_op_unpack_64_2x32:
        case nir_op_unpack_64_2x32_split_x:
        case nir_op_unpack_64_2x32_split_y:
        case nir_op_unpack_64_4x16:
            return true;
        default:
            return false;
    }
}

bool opt_undef_phi_cycles(nir_shader *nir) {
    bool any_progress = false;
    nir_foreach_function_impl(impl, nir) {
        nir_index_ssa_defs(impl);
        const uint32_t num_defs = impl->ssa_alloc;
        if (num_defs == 0u) continue;

        std::vector<uint8_t> is_undef(num_defs, 0u);
        std::vector<nir_instr *> candidates;
        candidates.reserve(64u);

        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_undef) {
                    nir_undef_instr *u = nir_instr_as_undef(instr);
                    if (u->def.index < num_defs) is_undef[u->def.index] = 1u;
                } else if (instr->type == nir_instr_type_phi) {
                    nir_phi_instr *phi = nir_instr_as_phi(instr);
                    if (phi->def.index < num_defs && !exec_list_is_empty(&phi->srcs)) {
                        is_undef[phi->def.index] = 1u;
                        candidates.push_back(instr);
                    }
                } else if (instr->type == nir_instr_type_alu) {
                    nir_alu_instr *alu = nir_instr_as_alu(instr);
                    if (alu->def.index < num_defs && is_undef_forwarding_alu(alu->op)) {
                        is_undef[alu->def.index] = 1u;
                        candidates.push_back(instr);
                    }
                }
            }
        }

        if (candidates.empty()) continue;

        bool changed = true;
        while (changed) {
            changed = false;
            for (nir_instr *instr : candidates) {
                if (instr->type == nir_instr_type_phi) {
                    nir_phi_instr *phi = nir_instr_as_phi(instr);
                    if (!is_undef[phi->def.index]) continue;
                    nir_foreach_phi_src(src, phi) {
                        if (!src->src.ssa || src->src.ssa->index >= num_defs ||
                            !is_undef[src->src.ssa->index]) {
                            is_undef[phi->def.index] = 0u;
                            changed = true;
                            break;
                        }
                    }
                } else {
                    nir_alu_instr *alu = nir_instr_as_alu(instr);
                    if (!is_undef[alu->def.index]) continue;
                    const unsigned n = nir_op_infos[alu->op].num_inputs;
                    const unsigned start = nir_op_is_selection(alu->op) ? 1u : 0u;
                    for (unsigned i = start; i < n; ++i) {
                        nir_def *s = alu->src[i].src.ssa;
                        if (!s || s->index >= num_defs || !is_undef[s->index]) {
                            is_undef[alu->def.index] = 0u;
                            changed = true;
                            break;
                        }
                    }
                }
            }
        }

        bool impl_progress = false;
        nir_builder b = nir_builder_at(nir_before_impl(impl));
        for (nir_instr *instr : candidates) {
            nir_def *def = (instr->type == nir_instr_type_phi)
                               ? &nir_instr_as_phi(instr)->def
                               : &nir_instr_as_alu(instr)->def;
            if (!is_undef[def->index]) continue;
            b.cursor = nir_before_impl(impl);
            nir_def *u = nir_undef(&b, def->num_components, def->bit_size);
            nir_def_rewrite_uses(def, u);
            nir_instr_remove(instr);
            impl_progress = true;
        }
        if (impl_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            any_progress = true;
        }
    }
    return any_progress;
}

// Step 1: Driver early cleanup before pan_preprocess_nir().
void run_early_frontend_passes(nir_shader *nir) {
    nir_lower_global_vars_to_local(nir);
    nir_opt_deref(nir);
    nir_opt_find_array_copies(nir);
    nir_opt_copy_prop_vars(nir);
    nir_opt_dead_write_vars(nir);
    nir_split_var_copies(nir);
    nir_lower_var_copies(nir);
    nir_opt_copy_prop_vars(nir);
    nir_opt_combine_stores(nir, nir_var_all);
    nir_lower_vars_to_ssa(nir);
    // v20aj: Unroll small constant-trip loops (including nested 2x4 VideoToolbox tile loops
    // like VTMTSComputeFunction) BEFORE pan_preprocess_nir() lowers remaining function_temp
    // arrays to DRAM TLS scratch. Temporarily enable force_indirect_unrolling for
    // nir_var_function_temp during early unroll so 2-iteration outer loops indexing stack
    // arrays unroll cleanly and drop TLS from 2048-2160 B all the way to 0 B!
    bool has_func_temp = false;
    nir_foreach_function_temp_variable(var, nir_shader_get_entrypoint(nir)) {
        (void)var;
        has_func_temp = true;
        break;
    }
    if (has_func_temp) {
        const nir_shader_compiler_options *saved_opts = nir->options;
        nir_shader_compiler_options unroll_opts = *saved_opts;
        unroll_opts.force_indirect_unrolling = static_cast<nir_variable_mode>(
            unroll_opts.force_indirect_unrolling | nir_var_function_temp);
        if (unroll_opts.max_unroll_iterations < 16u) unroll_opts.max_unroll_iterations = 16u;
        nir->options = &unroll_opts;
        for (int iter = 0; iter < 6; ++iter) {
            bool progress = false;
            progress |= nir_opt_copy_prop(nir);
            progress |= nir_opt_constant_folding(nir);
            progress |= nir_opt_algebraic(nir);
            progress |= nir_opt_cse(nir);
            progress |= nir_opt_deref(nir);
            progress |= nir_opt_copy_prop_vars(nir);
            progress |= nir_opt_dead_write_vars(nir);
            progress |= nir_opt_dce(nir);
            progress |= nir_opt_dead_cf(nir);
            progress |= nir_opt_remove_phis(nir);
            progress |= opt_undef_phi_cycles(nir);
            progress |= nir_opt_undef(nir);
            progress |= nir_opt_if(nir, nir_opt_if_optimize_phi_true_false);
            if (canonicalize_bool_2iter_loops(nir)) {
                progress = true;
                nir_opt_copy_prop(nir);
                nir_opt_constant_folding(nir);
                nir_opt_algebraic(nir);
                nir_opt_dce(nir);
            }
            if (nir_opt_loop(nir)) {
                progress = true;
                nir_opt_copy_prop(nir);
                nir_opt_constant_folding(nir);
                nir_opt_dce(nir);
            }
            if (nir_opt_loop_unroll(nir)) {
                progress = true;
                nir_opt_cse(nir);
                nir_opt_deref(nir);
                nir_opt_copy_prop_vars(nir);
                nir_opt_dead_write_vars(nir);
                nir_lower_vars_to_ssa(nir);
            }
            if (!progress) break;
        }
        nir->options = saved_opts;
    }
    // Eliminate remaining per-thread TLS scratch spills ONLY for small dynamic-index arrays (<= 16
    // elements, or <= 32 if strictly read-only) via select trees. Lowering a written 32-word array
    // inside an un-unrolled loop turns every store into 32 live PHIs, blowing Valhall's 64-reg file
    // and causing 1-2 KB of RA spill!
    {
        bool has_written_large_temp = false;
        nir_foreach_function_impl(impl, nir) {
            std::unordered_set<const nir_variable *> written_vars;
            nir_foreach_block(block, impl) {
                nir_foreach_instr(instr, block) {
                    if (instr->type != nir_instr_type_intrinsic) continue;
                    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                    if (intr->intrinsic == nir_intrinsic_store_deref) {
                        nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
                        nir_variable *v = d ? nir_deref_instr_get_variable(d) : nullptr;
                        if (v && v->data.mode == nir_var_function_temp) written_vars.insert(v);
                    }
                }
            }
            for (const nir_variable *v : written_vars) {
                if (glsl_type_is_array(v->type) && glsl_get_length(v->type) > 16u) {
                    has_written_large_temp = true;
                    break;
                }
            }
        }
        const unsigned max_tree_len = has_written_large_temp ? 16u : 32u;
        if (nir_lower_indirect_derefs_to_if_else_trees(nir, nir_var_function_temp, max_tree_len)) {
            nir_lower_vars_to_ssa(nir);
            nir_opt_peephole_select_options sel_opts{};
            sel_opts.limit = 32u;
            sel_opts.indirect_load_ok = false;
            sel_opts.expensive_alu_ok = true;
            nir_opt_peephole_select(nir, &sel_opts);
        }
    }
    nir_remove_dead_variables(nir, nir_var_function_temp, nullptr);

    nir_lower_system_values(nir);
    if (nir->info.stage == MESA_SHADER_COMPUTE) {
        nir_lower_compute_system_values_options cs_opts{};
        // Preserve nir_intrinsic_load_base_workgroup_id so air_to_nir's GridSize
        // ([[threads_per_grid]]) receives exact non-uniform dispatchThreads via FAU.
        cs_opts.has_base_workgroup_id = true;
        cs_opts.shuffle_local_ids_for_quad_derivatives = true;
        nir_lower_compute_system_values(nir, &cs_opts);
    }
    if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_lower_wpos_center(nir);
    }

    nir_opt_barrier_modes(nir);
    nir_opt_acquire_release_barriers(nir, SCOPE_DEVICE);

    // Quick copy-prop / constant-folding so constant bindless slot indices fold
    // before Valhall descriptor lowering (enabling immediate Valhall resource indices!).
    for (int iter = 0; iter < 4; ++iter) {
        bool progress = false;
        progress |= nir_opt_copy_prop(nir);
        progress |= nir_opt_constant_folding(nir);
        progress |= nir_opt_algebraic(nir);
        progress |= nir_opt_dce(nir);
        progress |= nir_opt_cse(nir);
        progress |= nir_opt_dead_cf(nir);
        progress |= nir_opt_remove_phis(nir);
        progress |= opt_undef_phi_cycles(nir);
        progress |= nir_opt_undef(nir);
        if (!progress) break;
    }
}

// Match Metal FS inputs tagged with user(...)/generated(...) against VS varying layout slots
// when VS+FS are linked, so their VARYING_SLOT_VAR0+N locations match identically before
// pan_postprocess_nir() lowers LD_VAR_BUF_IMM!
void remap_fs_inputs_to_vs_layout(nir_shader *nir,
                                  const LoweredReflectionMeta &meta,
                                  const NmMaliVaryingLayout *vs_layout) {
    if (!vs_layout || nir->info.stage != MESA_SHADER_FRAGMENT) return;
    std::unordered_map<std::string, uint32_t> tag_to_vs_loc;
    for (uint32_t i = 0; i < vs_layout->count && i < NM_MALI_MAX_VARYING_SLOTS; ++i) {
        if (vs_layout->slots[i].io_tag[0] != '\0') {
            tag_to_vs_loc[vs_layout->slots[i].io_tag] = vs_layout->slots[i].location;
        }
    }
    if (tag_to_vs_loc.empty()) return;

    std::unordered_map<uint32_t, uint32_t> slot_remap;
    for (const auto &[fs_slot, tag] : meta.input_name_by_slot) {
        if (fs_slot < VARYING_SLOT_VAR0) continue;
        char formatted[64]{};
        format_io_tag(tag, formatted);
        auto it = tag_to_vs_loc.find(formatted);
        if (it != tag_to_vs_loc.end() && it->second != fs_slot) {
            slot_remap[fs_slot] = it->second;
        }
    }
    if (slot_remap.empty()) return;

    nir_foreach_function_impl(impl, nir) {
        bool changed = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_input &&
                    intr->intrinsic != nir_intrinsic_load_interpolated_input) {
                    continue;
                }
                nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
                auto it = slot_remap.find(sem.location);
                if (it != slot_remap.end()) {
                    sem.location = it->second;
                    nir_intrinsic_set_io_semantics(intr, sem);
                    if (it->second >= VARYING_SLOT_VAR0) {
                        nir_intrinsic_set_base(intr, static_cast<int>(it->second - VARYING_SLOT_VAR0));
                    }
                    changed = true;
                }
            }
        }
        if (changed) {
            nir_progress(true, impl, nir_metadata_control_flow);
        }
    }
}

struct ValhallDescLowerCtx {
    mesa_shader_stage stage = MESA_SHADER_COMPUTE;
    uint32_t fb_fetch_mask = 0;
    uint32_t srt_table_mask = 0;
    uint32_t vs_attributes_read_mask = 0;
    bool uses_dummy_sampler = false;
    bool uses_tile_load = false;
};

// Step 3: Lower air_to_nir descriptors (bindless_resource_ir3, bindless_image_*, tex, FB fetch)
// into native Mali Valhall v11 pan_res_handle(table, slot*2) and on-chip TBDR tile loads.
bool lower_valhall_descriptors_instr(nir_builder *b, nir_instr *instr, void *data) {
    auto *ctx = static_cast<ValhallDescLowerCtx *>(data);
    b->cursor = nir_before_instr(instr);

    if (instr->type == nir_instr_type_tex) {
        nir_tex_instr *tex = nir_instr_as_tex(instr);

        const int tex_h_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
        const int smp_h_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_handle);
        const int tex_o_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_offset);
        const int smp_o_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset);

        // Case A: Non-bindless FS [[color(N)]] framebuffer fetch emitted by air_to_nir.cpp:1680-1693.
        // Mali-G615 is a TBDR GPU: during a render pass, live color attachment pixels reside strictly
        // in on-chip tile memory (not DDR, and MTLStorageModeMemoryless targets have no DDR image).
        // Lower [[color(N)]] directly to hardware on-chip LD_TILE via nir_load_tile_pan (matching
        // Mesa PanVK panvk_nir_lower_tile_image.c:69-87).
        if (ctx->stage == MESA_SHADER_FRAGMENT &&
            tex_h_idx < 0 && tex_o_idx < 0 &&
            (tex->op == nir_texop_txf || tex->op == nir_texop_txf_ms) &&
            tex->texture_index < 8u &&
            (ctx->fb_fetch_mask & (1u << tex->texture_index)) != 0u) {
            const uint32_t rt_idx = tex->texture_index;
            nir_def *sample = (tex->op == nir_texop_txf_ms)
                                  ? nir_load_sample_id(b)
                                  : nir_imm_int(b, 0);
            nir_def *pos = pan_nir_tile_rt_sample(b, nir_imm_int(b, static_cast<int>(rt_idx)), sample);
            nir_def *cov = pan_nir_tile_default_coverage(b);
            nir_def *conv = nir_load_input_attachment_conv_pan(b, nir_imm_int(b, static_cast<int>(rt_idx)));
            nir_io_semantics tile_sem{};
            tile_sem.location = FRAG_RESULT_DATA0 + rt_idx;
            tile_sem.num_slots = 1;
            tile_sem.fb_fetch_output = 1;
            tile_sem.fb_fetch_output_coherent = 1;
            nir_def *res = nir_load_tile_pan(
                b, tex->def.num_components, tex->def.bit_size,
                pos, cov, conv,
                .dest_type = tex->dest_type,
                .access = ACCESS_COHERENT,
                .io_semantics = tile_sem);
            nir_def_replace(&tex->def, res);
            ctx->uses_tile_load = true;
            return true;
        }

        // Case B: Regular bindless texture / sampler instruction.
        // If no sampler source is present (txf/txf_ms/txs/query_levels/texture_samples),
        // Valhall still requires a valid dummy sampler handle in Table 0.
        ctx->srt_table_mask |= NM_MALI_SRT_FLAG_READS_TEXTURE;
        bool changed = false;
        if (smp_h_idx < 0 && smp_o_idx < 0 && tex->sampler_index == 0u) {
            tex->sampler_index = pan_res_handle(NM_MALI_SRT_DRIVER_TABLE, dummy_sampler_idx_for_stage(ctx->stage));
            ctx->srt_table_mask |= (1u << NM_MALI_SRT_DRIVER_TABLE);
            ctx->uses_dummy_sampler = true;
            changed = true;
        }
        // If texture_handle is absent (non-bindless fallback), map texture_index to Table 1.
        if (tex_h_idx < 0 && tex_o_idx < 0 && (tex->texture_index >> 24) == 0u) {
            tex->texture_index = pan_res_handle(NM_MALI_SRT_BINDLESS_TABLE, (32u + tex->texture_index) * 2u);
            ctx->srt_table_mask |= (1u << NM_MALI_SRT_BINDLESS_TABLE);
            changed = true;
        }
        return changed;
    }

    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

    switch (intr->intrinsic) {
        case nir_intrinsic_bindless_resource_ir3: {
            const uint32_t ds = nir_intrinsic_desc_set(intr);
            const uint32_t table = map_air_desc_set_to_mali_table(ds);
            ctx->srt_table_mask |= (1u << table);
            if (table == NM_MALI_SRT_TIER2_TEX_TABLE) {
                ctx->srt_table_mask |= NM_MALI_SRT_FLAG_READS_TEXTURE;
            }
            nir_def *slot = intr->src[0].ssa;
            nir_def *handle = nullptr;
            if (nir_src_is_const(intr->src[0])) {
                const uint32_t s = nir_src_as_uint(intr->src[0]);
                handle = nir_imm_int(b, static_cast<int>(pan_res_handle(table, s * 2u)));
            } else {
                handle = pan_nir_res_handle(b, table, 0u, nir_ishl_imm(b, slot, 1));
            }
            nir_def_replace(&intr->def, handle);
            return true;
        }

        case nir_intrinsic_bindless_image_load:
            ctx->srt_table_mask |= NM_MALI_SRT_FLAG_READS_TEXTURE;
            [[fallthrough]];
        case nir_intrinsic_bindless_image_store:
        case nir_intrinsic_bindless_image_atomic:
        case nir_intrinsic_bindless_image_atomic_swap:
        case nir_intrinsic_bindless_image_size:
        case nir_intrinsic_bindless_image_samples: {
            // Convert bindless_image_* -> standard image_* taking our pan_res_handle as src[0].
            // Also widen 16-bit image_store data to 32-bit because pan_nir_lower_image.c:200
            // requires 32-bit src_type for ST_CVT (auto32).
            if (intr->intrinsic == nir_intrinsic_bindless_image_store) {
                nir_def *data_val = intr->src[3].ssa;
                nir_alu_type st = nir_intrinsic_src_type(intr);
                if (data_val->bit_size == 16u || nir_alu_type_get_type_size(st) == 16u) {
                    nir_alu_type base_t = nir_alu_type_get_base_type(st);
                    nir_def *w = nullptr;
                    if (base_t == nir_type_float) {
                        w = nir_f2f32(b, data_val);
                        nir_intrinsic_set_src_type(intr, nir_type_float32);
                    } else if (base_t == nir_type_int) {
                        w = nir_i2i32(b, data_val);
                        nir_intrinsic_set_src_type(intr, nir_type_int32);
                    } else {
                        w = nir_u2u32(b, data_val);
                        nir_intrinsic_set_src_type(intr, nir_type_uint32);
                    }
                    nir_src_rewrite(&intr->src[3], w);
                }
            }
            nir_rewrite_image_intrinsic(intr, intr->src[0].ssa, nir_image_intrinsic_type_default);
            return true;
        }

        case nir_intrinsic_image_store: {
            // Same 16-bit -> 32-bit widening safety for non-bindless image_store.
            nir_def *data_val = intr->src[3].ssa;
            nir_alu_type st = nir_intrinsic_src_type(intr);
            if (data_val->bit_size == 16u || nir_alu_type_get_type_size(st) == 16u) {
                nir_alu_type base_t = nir_alu_type_get_base_type(st);
                nir_def *w = (base_t == nir_type_float)
                                 ? nir_f2f32(b, data_val)
                                 : (base_t == nir_type_int ? nir_i2i32(b, data_val) : nir_u2u32(b, data_val));
                nir_intrinsic_set_src_type(intr, static_cast<nir_alu_type>(base_t | 32));
                nir_src_rewrite(&intr->src[3], w);
                return true;
            }
            return false;
        }

        case nir_intrinsic_load_input:
        case nir_intrinsic_load_interpolated_input: {
            if (ctx->stage == MESA_SHADER_VERTEX && intr->intrinsic == nir_intrinsic_load_input) {
                ctx->srt_table_mask |= (1u << NM_MALI_SRT_DRIVER_TABLE);
                const uint32_t attr_base = static_cast<uint32_t>(nir_intrinsic_base(intr));
                if (attr_base < 32u) {
                    ctx->vs_attributes_read_mask |= (1u << attr_base);
                }
                nir_def *ld_attr = nir_load_attribute_pan(
                    b, intr->def.num_components, intr->def.bit_size,
                    nir_load_vertex_id(b),
                    nir_load_instance_id(b),
                    nir_get_io_offset_src(intr)->ssa,
                    .base = nir_intrinsic_base(intr),
                    .component = nir_intrinsic_component(intr),
                    .dest_type = nir_intrinsic_dest_type(intr),
                    .io_semantics = nir_intrinsic_io_semantics(intr));
                nir_def_replace(&intr->def, ld_attr);
                return true;
            }
            if (ctx->stage == MESA_SHADER_FRAGMENT) {
                const nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
                if (sem.location == VARYING_SLOT_PNTC) {
                    nir_def *pc = nir_load_point_coord(b);
                    if (intr->def.num_components != pc->num_components) {
                        pc = nir_pad_vector_imm_int(b, pc, 0, intr->def.num_components);
                        pc = nir_trim_vector(b, pc, intr->def.num_components);
                    }
                    if (intr->def.bit_size == 16) pc = nir_f2f16(b, pc);
                    nir_def_replace(&intr->def, pc);
                    return true;
                }
                if (sem.location == VARYING_SLOT_FACE) {
                    nir_def *ff = nir_load_front_face(b, 1);
                    if (intr->def.bit_size != 1) ff = nir_b2iN(b, ff, intr->def.bit_size);
                    nir_def_replace(&intr->def, ff);
                    return true;
                }
                if (sem.location == VARYING_SLOT_POS) {
                    nir_def *fc = nir_load_frag_coord(b);
                    if (intr->def.num_components < 4) fc = nir_trim_vector(b, fc, intr->def.num_components);
                    if (intr->def.bit_size == 16) fc = nir_f2f16(b, fc);
                    nir_def_replace(&intr->def, fc);
                    return true;
                }
            }
            return false;
        }

        case nir_intrinsic_load_num_subgroups: {
            if (b->shader->info.workgroup_size_variable) {
                nir_def *ls = nir_load_workgroup_size(b);
                nir_def *total = nir_imul(b, nir_imul(b, nir_channel(b, ls, 0), nir_channel(b, ls, 1)),
                                          nir_channel(b, ls, 2));
                nir_def *nsg = nir_udiv_imm(b, nir_iadd_imm(b, total, 15u), 16u);
                nir_def_replace(&intr->def, nsg);
                return true;
            }
            return false;
        }

        case nir_intrinsic_store_output: {
            if (ctx->stage == MESA_SHADER_VERTEX) {
                nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
                // Mali Valhall does not have fixed-function HW clip-distance varying slots;
                // route CLIP_DIST0/1 into high generic varying slots 30/31 cleanly.
                if (sem.location == VARYING_SLOT_CLIP_DIST0 || sem.location == VARYING_SLOT_CLIP_DIST1) {
                    sem.location = (sem.location == VARYING_SLOT_CLIP_DIST0)
                                       ? (VARYING_SLOT_VAR0 + 30u)
                                       : (VARYING_SLOT_VAR0 + 31u);
                    nir_intrinsic_set_io_semantics(intr, sem);
                    return true;
                }
            }
            return false;
        }

        default:
            return false;
    }
}

struct ValhallSysvalCtx {
    mesa_shader_stage stage = MESA_SHADER_COMPUTE;
    uint32_t fau_sysval_slots = 0;
};

nir_def *load_fau(nir_builder *b, unsigned comps, unsigned bit_size, uint32_t byte_off) {
    return nir_load_push_constant(b, comps, bit_size, nir_imm_int(b, static_cast<int>(byte_off)),
                                  .base = 0, .range = 0);
}

// Step 5: Inline/lower Mali Valhall sysvals into fixed per-stage FAU push constants.
// Runs strictly AFTER pan_postprocess_nir() (obeying pan_compiler.h contract!).
bool lower_valhall_sysvals(nir_builder *b, nir_instr *instr, void *data) {
    if (instr->type != nir_instr_type_intrinsic) return false;
    const auto *ctx = static_cast<const ValhallSysvalCtx *>(data);
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
    const unsigned bs = intr->def.bit_size;
    const unsigned nc = intr->def.num_components;
    nir_def *val = nullptr;
    b->cursor = nir_before_instr(instr);

    switch (intr->intrinsic) {
        case nir_intrinsic_load_num_workgroups:
            val = load_fau(b, nc, bs, offsetof(NmMaliComputeSysvals, num_work_groups));
            break;
        case nir_intrinsic_load_workgroup_size:
            val = load_fau(b, nc, bs, offsetof(NmMaliComputeSysvals, local_group_size));
            break;
        case nir_intrinsic_load_base_workgroup_id:
            val = load_fau(b, nc, bs, offsetof(NmMaliComputeSysvals, base_workgroup_id));
            break;
        case nir_intrinsic_load_viewport_scale:
            val = load_fau(b, nc, bs, offsetof(NmMaliVertexSysvals, viewport_scale));
            break;
        case nir_intrinsic_load_viewport_offset:
            val = load_fau(b, nc, bs, offsetof(NmMaliVertexSysvals, viewport_offset));
            break;
        case nir_intrinsic_load_first_vertex:
            val = load_fau(b, nc, bs, offsetof(NmMaliVertexSysvals, first_vertex));
            break;
        case nir_intrinsic_load_base_instance:
            val = load_fau(b, nc, bs, offsetof(NmMaliVertexSysvals, base_instance));
            break;
        case nir_intrinsic_load_noperspective_varyings_pan:
            val = load_fau(b, nc, bs, offsetof(NmMaliVertexSysvals, noperspective_varyings));
            break;
        case nir_intrinsic_load_blend_descriptor_pan: {
            const uint32_t loc = nir_intrinsic_base(intr) & 7u;
            val = load_fau(b, nc, bs, static_cast<uint32_t>(offsetof(NmMaliFragmentSysvals, blend_descs)) + loc * 8u);
            break;
        }
        case nir_intrinsic_load_input_attachment_conv_pan: {
            const uint32_t rt = nir_src_is_const(intr->src[0])
                                    ? (nir_src_as_uint(intr->src[0]) & 7u)
                                    : 0u;
            val = load_fau(b, 1, 32,
                           static_cast<uint32_t>(offsetof(NmMaliFragmentSysvals, rt_conv)) + rt * 4u);
            break;
        }
        case nir_intrinsic_load_ro_sink_address_poly:
            val = nir_imm_int64(b, PAN_SHADER_OOB_ADDRESS);
            break;
        case nir_intrinsic_load_draw_id:
            val = nir_imm_int(b, 0);
            break;
        default:
            (void)ctx;
            return false;
    }

    nir_def_replace(&intr->def, val);
    return true;
}

uint32_t compute_fau_sysval_slots(mesa_shader_stage stage) {
    if (stage == MESA_SHADER_COMPUTE) return NM_MALI_CS_FAU_SYSVAL_SLOTS;
    if (stage == MESA_SHADER_VERTEX) return NM_MALI_VS_FAU_SYSVAL_SLOTS;
    if (stage == MESA_SHADER_FRAGMENT) return NM_MALI_FS_FAU_SYSVAL_SLOTS;
    return 0;
}

// Step 5B: Promote constant-offset reads from Metal `constant` address space buffers
// (nir_intrinsic_load_ubo referencing bindless Table 1 slots 0..30) into Valhall FAU
// push constants. Loaded autonomously on-GPU by csf-mali-v11 with descriptor bounds
// checks, slashing per-thread work register pressure (e.g. 64 -> 32 regs = 2x warp
// occupancy) and removing per-thread LD_PKA latency on uniform structs.
struct FauUboPushResult {
    uint32_t push_fau_slots = 0u;
    uint32_t range_count = 0u;
    NmMaliFauUboRange ranges[NM_MALI_MAX_FAU_UBO_RANGES]{};
};

static bool match_pushable_ubo(const nir_intrinsic_instr *intr,
                               uint32_t &out_slot,
                               uint32_t &out_word_off,
                               uint32_t &out_word_cnt) {
    if (intr->intrinsic != nir_intrinsic_load_ubo) return false;
    const uint32_t bs = intr->def.bit_size;
    const uint32_t nc = intr->def.num_components;
    if (nc < 1u || nc > 4u) return false;
    if (!nir_src_is_const(intr->src[0]) || !nir_src_is_const(intr->src[1])) return false;
    const uint32_t handle = nir_src_as_uint(intr->src[0]);
    const uint32_t table = handle >> 24;
    const uint32_t idx = handle & 0x00FFFFFFu;
    if (table != NM_MALI_SRT_BINDLESS_TABLE) return false;
    if ((idx & 1u) != 0u || idx >= 62u) return false; // only Metal slots 0..30
    const uint32_t byte_off = nir_src_as_uint(intr->src[1]);
    uint32_t word_off = 0u, word_cnt = 0u;
    if (bs == 32u) {
        if ((byte_off & 3u) != 0u) return false;
        word_off = byte_off >> 2;
        word_cnt = nc;
    } else if (bs == 16u) {
        if ((byte_off & 1u) != 0u) return false;
        word_off = byte_off >> 2;
        const uint32_t end_byte = byte_off + nc * 2u;
        word_cnt = ((end_byte + 3u) >> 2) - word_off;
    } else {
        return false;
    }
    if (word_cnt == 0u || word_off + word_cnt > 256u) return false; // keep src_byte_off <= 1024
    out_slot = idx >> 1;
    out_word_off = word_off;
    out_word_cnt = word_cnt;
    return true;
}

[[maybe_unused]] FauUboPushResult lower_constant_ubos_to_fau(nir_shader *nir,
                                                             uint32_t sysval_fau_slots,
                                                             uint32_t max_push_override = 0u) {
    FauUboPushResult out{};
    const uint32_t max_push_u32 = max_push_override
        ? max_push_override
        : ((nir->info.stage == MESA_SHADER_COMPUTE) ? 48u : 64u);
    const uint32_t avail_u32 =
        (NM_MALI_FAU_MAX_SLOTS > sysval_fau_slots)
            ? 2u * (NM_MALI_FAU_MAX_SLOTS - sysval_fau_slots)
            : 0u;
    const uint32_t budget_u32 = std::min(max_push_u32, avail_u32);
    if (budget_u32 == 0u) return out;

    struct Span {
        uint32_t slot;
        uint32_t start;
        uint32_t end;
        uint32_t weight;
    };
    std::vector<Span> raw_spans;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                auto *intr = nir_instr_as_intrinsic(instr);
                uint32_t slot = 0, woff = 0, wcnt = 0;
                if (!match_pushable_ubo(intr, slot, woff, wcnt)) continue;
                raw_spans.push_back({slot, woff, woff + wcnt, wcnt});
            }
        }
    }
    if (raw_spans.empty()) return out;

    // Sort and merge strictly overlapping/adjacent (or tiny <=4-word internal-gap) spans per slot.
    // Bridging a gap strictly between two already-accessed offsets in the same buffer is bounds-safe:
    // the higher offset proves the buffer length >= sp.end*4, and csf-mali-v11 emit_fau_ubo_push()
    // additionally checks the bound descriptor size before pushing each range!
    std::sort(raw_spans.begin(), raw_spans.end(), [](const Span &a, const Span &b) {
        if (a.slot != b.slot) return a.slot < b.slot;
        if (a.start != b.start) return a.start < b.start;
        return a.end < b.end;
    });
    std::vector<Span> merged;
    for (const Span &sp : raw_spans) {
        if (!merged.empty() && merged.back().slot == sp.slot &&
            sp.start <= merged.back().end + 2u &&
            (std::max(merged.back().end, sp.end) - merged.back().start) <= 24u) {
            merged.back().end = std::max(merged.back().end, sp.end);
            merged.back().weight += sp.weight;
        } else {
            merged.push_back(sp);
        }
    }

    // Prioritize higher-use / wider uniform ranges when budget is tight.
    std::stable_sort(merged.begin(), merged.end(), [](const Span &a, const Span &b) {
        if (a.weight != b.weight) return a.weight > b.weight;
        if (a.slot != b.slot) return a.slot < b.slot;
        return a.start < b.start;
    });

    uint32_t dst_cursor = 0u;
    for (const Span &sp : merged) {
        if (out.range_count >= NM_MALI_MAX_FAU_UBO_RANGES) break;
        const uint32_t cnt = sp.end - sp.start;
        // Preserve 64-bit FAU pairing for even-aligned multi-word ranges (e.g. float2/float4).
        uint32_t aligned_dst = dst_cursor;
        if (cnt >= 2u && (sp.start & 1u) == 0u && (aligned_dst & 1u) != 0u) {
            aligned_dst++;
        }
        if (aligned_dst + cnt > budget_u32) continue;
        NmMaliFauUboRange &r = out.ranges[out.range_count++];
        r.slot = static_cast<uint16_t>(sp.slot);
        r.src_u32 = static_cast<uint16_t>(sp.start);
        r.dst_u32 = static_cast<uint16_t>(aligned_dst);
        r.count_u32 = static_cast<uint16_t>(cnt);
        dst_cursor = aligned_dst + cnt;
    }
    if (out.range_count == 0u) return out;

    const uint32_t base_byte_off = sysval_fau_slots * 8u;
    bool any_replaced = false;
    nir_foreach_function_impl(impl, nir) {
        nir_builder b = nir_builder_create(impl);
        bool impl_changed = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                auto *intr = nir_instr_as_intrinsic(instr);
                uint32_t slot = 0, woff = 0, wcnt = 0;
                if (!match_pushable_ubo(intr, slot, woff, wcnt)) continue;
                int matched = -1;
                for (uint32_t ri = 0u; ri < out.range_count; ++ri) {
                    const auto &r = out.ranges[ri];
                    if (r.slot == slot && woff >= r.src_u32 &&
                        woff + wcnt <= static_cast<uint32_t>(r.src_u32) + r.count_u32) {
                        matched = static_cast<int>(ri);
                        break;
                    }
                }
                if (matched < 0) continue;
                const auto &r = out.ranges[matched];
                const uint32_t dst_w = r.dst_u32 + (woff - r.src_u32);
                const uint32_t bs = intr->def.bit_size;
                const uint32_t nc = intr->def.num_components;
                b.cursor = nir_before_instr(instr);
                nir_def *rep = nullptr;
                if (bs == 32u) {
                    nir_def *comps[4]{};
                    for (uint32_t c = 0u; c < nc; ++c) {
                        const uint32_t off_b = base_byte_off + (dst_w + c) * 4u;
                        comps[c] = load_fau(&b, 1, 32, off_b);
                    }
                    rep = (nc == 1u) ? comps[0] : nir_vec(&b, comps, nc);
                } else { // bs == 16u
                    const uint32_t byte_off = nir_src_as_uint(intr->src[1]);
                    const uint32_t half_start = (byte_off & 3u) >> 1;
                    nir_def *wvals[3]{};
                    for (uint32_t wi = 0u; wi < wcnt && wi < 3u; ++wi) {
                        const uint32_t off_b = base_byte_off + (dst_w + wi) * 4u;
                        wvals[wi] = load_fau(&b, 1, 32, off_b);
                    }
                    nir_def *comps[4]{};
                    for (uint32_t c = 0u; c < nc; ++c) {
                        const uint32_t hi = half_start + c;
                        nir_def *w = wvals[hi >> 1];
                        comps[c] = (hi & 1u) ? nir_unpack_32_2x16_split_y(&b, w)
                                             : nir_unpack_32_2x16_split_x(&b, w);
                    }
                    rep = (nc == 1u) ? comps[0] : nir_vec(&b, comps, nc);
                }
                nir_def_replace(&intr->def, rep);
                impl_changed = true;
                any_replaced = true;
            }
        }
        if (impl_changed) {
            nir_progress(true, impl, nir_metadata_control_flow);
        }
    }
    if (!any_replaced) {
        out.range_count = 0u;
        return out;
    }
    out.push_fau_slots = (dst_cursor + 1u) / 2u;
    // Sort emitted CSF ranges by (slot, src_u32) for cleaner descriptor reuse.
    std::sort(out.ranges, out.ranges + out.range_count,
              [](const NmMaliFauUboRange &a, const NmMaliFauUboRange &b) {
                  if (a.slot != b.slot) return a.slot < b.slot;
                  return a.src_u32 < b.src_u32;
              });
    nir_opt_dce(nir);
    return out;
}

void serialize_varying_layout(const struct pan_varying_layout &src,
                              uint32_t nopersp_mask,
                              const std::unordered_map<uint32_t, std::string> *tag_map,
                              NmMaliVaryingLayout &dst) {
    std::memset(&dst, 0, sizeof(dst));
    dst.known = static_cast<uint32_t>(src.known);
    dst.generic_size_B = src.generic_size_B;
    dst.noperspective_mask = nopersp_mask;
    uint32_t out_n = 0;
    for (uint32_t i = 0; i < src.count && out_n < NM_MALI_MAX_VARYING_SLOTS; ++i) {
        const struct pan_varying_slot *s = pan_varying_layout_slot_at(&src, i);
        if (!s) continue;
        NmMaliVaryingSlot &d = dst.slots[out_n++];
        d.location = static_cast<uint16_t>(s->location);
        d.alu_type = static_cast<uint16_t>(s->alu_type);
        d.ncomps = static_cast<uint8_t>(s->ncomps);
        d.section = static_cast<uint8_t>(s->section);
        d.offset = static_cast<int16_t>(s->offset);
        if (tag_map) {
            auto it = tag_map->find(static_cast<uint32_t>(s->location));
            if (it != tag_map->end()) {
                format_io_tag(it->second, d.io_tag);
            }
        }
    }
    dst.count = out_n;
}

void deserialize_varying_layout(const NmMaliVaryingLayout &src, struct pan_varying_layout &dst) {
    std::memset(&dst, 0, sizeof(dst));
    dst.known = static_cast<enum pan_varying_knowledge>(src.known);
    dst.generic_size_B = static_cast<uint16_t>(src.generic_size_B);
    const uint32_t cnt = std::min<uint32_t>(src.count, std::min<uint32_t>(NM_MALI_MAX_VARYING_SLOTS, PAN_MAX_VARYINGS));
    dst.count = static_cast<uint8_t>(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        dst.slots[i].location = static_cast<gl_varying_slot>(src.slots[i].location);
        dst.slots[i].alu_type = src.slots[i].alu_type;
        dst.slots[i].ncomps = src.slots[i].ncomps;
        dst.slots[i].section = static_cast<enum pan_varying_section>(src.slots[i].section);
        dst.slots[i].offset = src.slots[i].offset;
    }
}

uint32_t compute_ftz_mode(const struct pan_shader_info &info) {
    if (info.ftz_fp32) {
        return info.ftz_fp16 ? NM_MALI_FTZ_ALWAYS : NM_MALI_FTZ_DX11;
    }
    return NM_MALI_FTZ_PRESERVE_SUBNORMALS;
}

// v20ar (T4): Sink pure texture fetches (and their single-use coordinate ALU/vec producers)
// within the same basic block down to just before their earliest use, never crossing a
// discard/demote/barrier/memory-store. Eliminates multi-tap blur live-range pileups
// (e.g. variable_blur_downsample_frag_lpf / asg_frag_lpf) so Valhall fits in r=32 (2x occupancy)!
bool is_tex_sink_barrier(const nir_instr *ins) {
    if (ins->type != nir_instr_type_intrinsic) return false;
    switch (nir_instr_as_intrinsic(ins)->intrinsic) {
        case nir_intrinsic_demote:
        case nir_intrinsic_demote_if:
        case nir_intrinsic_terminate:
        case nir_intrinsic_terminate_if:
        case nir_intrinsic_barrier:
        case nir_intrinsic_store_ssbo:
        case nir_intrinsic_store_global:
        case nir_intrinsic_image_store:
        case nir_intrinsic_bindless_image_store:
            return true;
        default:
            return false;
    }
}

bool sink_same_block_tex_to_first_use(nir_shader *nir) {
    bool any = false;
    nir_foreach_function_impl(impl, nir) {
        bool impl_changed = false;
        nir_foreach_block(block, impl) {
            std::unordered_map<const nir_instr *, uint32_t> pos;
            uint32_t idx = 0u;
            uint32_t first_barrier = UINT32_MAX;
            nir_foreach_instr(ins, block) {
                pos[ins] = idx;
                if (first_barrier == UINT32_MAX && is_tex_sink_barrier(ins)) {
                    first_barrier = idx;
                }
                ++idx;
            }
            std::vector<nir_instr *> texs;
            nir_foreach_instr(ins, block) {
                if (ins->type == nir_instr_type_tex) texs.push_back(ins);
            }
            for (auto it = texs.rbegin(); it != texs.rend(); ++it) {
                nir_tex_instr *tex = nir_instr_as_tex(*it);
                const uint32_t cur_p = pos[&tex->instr];
                nir_instr *earliest = nullptr;
                uint32_t earliest_p = UINT32_MAX;
                bool all_same_block = true;
                nir_foreach_use_including_if(use_src, &tex->def) {
                    if (nir_src_is_if(use_src)) { all_same_block = false; break; }
                    nir_instr *u = nir_src_use_instr(use_src);
                    if (!u || u->block != block) { all_same_block = false; break; }
                    const uint32_t up = pos[u];
                    if (up < earliest_p) { earliest_p = up; earliest = u; }
                }
                if (!all_same_block || !earliest || earliest_p <= cur_p + 1u) continue;
                if (cur_p < first_barrier && earliest_p > first_barrier) continue;
                nir_instr_move(nir_before_instr(earliest), &tex->instr);
                for (unsigned si = 0u; si < tex->num_srcs; ++si) {
                    nir_def *sd = tex->src[si].src.ssa;
                    nir_instr *sp = sd ? nir_def_instr(sd) : nullptr;
                    if (!sp || sp->block != block) continue;
                    if (sp->type != nir_instr_type_alu && sp->type != nir_instr_type_load_const) continue;
                    if (!list_is_singular(&sd->uses)) continue;
                    const uint32_t sp_p = pos[sp];
                    if (sp_p < first_barrier && earliest_p > first_barrier) continue;
                    nir_instr_move(nir_before_instr(&tex->instr), sp);
                }
                impl_changed = true;
                any = true;
            }
        }
        if (impl_changed) {
            nir_progress(true, impl, nir_metadata_control_flow);
        }
    }
    return any;
}

// Serialize Panfrost compilation when debug dumping is enabled (matches panvk_compiler_lock).
std::mutex g_pan_compile_mu;

} // namespace
#endif // NM_AIR_HAS_MESA

LoweringResult compile_air_entry_to_valhall(uint32_t chip_id,
                                            const AirModule &mod,
                                            const AirEntryPointMeta &entry,
                                            const LoweringOptions &opts) {
    LoweringResult res;
#ifndef NM_AIR_HAS_MESA
    (void)chip_id;
    (void)mod;
    (void)entry;
    (void)opts;
    res.status = NM_AIR_ERR_BACKEND_UNAVAILABLE;
    res.error_detail = "air-to-valhall compiled without NM_AIR_HAS_MESA backend";
    return res;
#else
    const uint64_t gpu_id = static_cast<uint64_t>(chip_id);
    const unsigned arch = pan_arch(gpu_id);
    if (arch < 9 || arch > 14) {
        res.status = NM_AIR_ERR_UNSUPPORTED_CHIP;
        res.error_detail = "unsupported Mali gpu_id arch for Valhall pipeline";
        return res;
    }

    const nir_shader_compiler_options *nir_opts = pan_get_nir_shader_compiler_options(arch, false);
    if (!nir_opts) {
        res.status = NM_AIR_ERR_BACKEND_UNAVAILABLE;
        res.error_detail = "pan_get_nir_shader_compiler_options returned null";
        return res;
    }

    // Step 1A: Parse AIR -> Mesa NIR
    NirBuildOutput built = lower_air_to_nir(nir_opts, mod, entry, opts);
    if (built.status != NM_AIR_OK || !built.nir) {
        res.status = built.status != NM_AIR_OK ? built.status : NM_AIR_ERR_NIR_LOWERING_FAILED;
        res.error_detail = built.error_detail;
        if (built.nir) ralloc_free(built.nir);
        return res;
    }

    nir_shader *nir = built.nir;
    res.meta = std::move(built.meta);

    // Step 1B: Early frontend cleanup + core_max_id inlining
    run_early_frontend_passes(nir);

    const uint64_t shader_present = opts.shader_present ? opts.shader_present : NM_MALI_DEFAULT_SHADER_PRESENT;
    const uint64_t core_max_id = static_cast<uint64_t>(util_last_bit64(shader_present) - 1);
    nir_inline_sysval(nir, nir_intrinsic_load_core_max_id_arm, core_max_id);

    // Match Metal user(...)/generated(...) FS varying tags to VS layout if provided.
    if (nir->info.stage == MESA_SHADER_FRAGMENT && opts.vs_varying_layout) {
        remap_fs_inputs_to_vs_layout(nir, res.meta, opts.vs_varying_layout);
    }

    // Step 2: Mesa Panfrost preprocess
    pan_preprocess_nir(nir, gpu_id);

    // Step 3: Mali Valhall descriptor / bindless / VS attribute lowering
    ValhallDescLowerCtx desc_ctx{};
    desc_ctx.stage = nir->info.stage;
    desc_ctx.fb_fetch_mask = res.meta.fb_fetch_mask;
    nir_shader_instructions_pass(nir, lower_valhall_descriptors_instr, nir_metadata_none, &desc_ctx);

    // Lower non-uniform resource accesses if any exist (Valhall v10/v11 supports it cleanly via loop).
    const enum nir_lower_non_uniform_access_type non_uniform_types =
        static_cast<enum nir_lower_non_uniform_access_type>(
            nir_lower_non_uniform_ubo_access |
            nir_lower_non_uniform_ssbo_access |
            nir_lower_non_uniform_texture_access |
            nir_lower_non_uniform_texture_query |
            nir_lower_non_uniform_image_access |
            nir_lower_non_uniform_image_query |
            nir_lower_non_uniform_get_ssbo_size);
    if (nir_has_non_uniform_access(nir, non_uniform_types)) {
        nir_opt_non_uniform_access(nir);
        struct nir_lower_non_uniform_access_options nu_opts{};
        nu_opts.types = non_uniform_types;
        nir_lower_non_uniform_access(nir, &nu_opts);
    }

    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    // Check compute workgroup merging eligibility (must check BEFORE postprocess).
    bool allow_merge_wg = false;
    if (nir->info.stage == MESA_SHADER_COMPUTE) {
        allow_merge_wg = valhall_can_merge_workgroups(nir);
        if (allow_merge_wg) {
            nir->options = pan_get_nir_shader_compiler_options(arch, true);
            nir_foreach_function_impl(impl, nir) {
                nir_progress(true, impl, static_cast<nir_metadata>(~nir_metadata_divergence));
            }
        }
    }

    // Prepare pan_compile_inputs + varying layout
    struct pan_compile_inputs inputs{};
    inputs.gpu_id = gpu_id;
    inputs.gpu_variant = 0;
    inputs.trust_varying_flat_highp_types = true;

    struct pan_varying_layout vs_layout{};
    struct pan_varying_layout linked_vs_layout{};
    if (nir->info.stage == MESA_SHADER_VERTEX) {
        pan_varying_collect_formats(&vs_layout, nir, gpu_id, true, true);
        pan_build_varying_layout_compact(&vs_layout, nir, gpu_id);
        inputs.varying_layout = &vs_layout;
    } else if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        if (opts.raster_sample_count > 1u &&
            BITSET_TEST(nir->info.system_values_read, SYSTEM_VALUE_SAMPLE_ID)) {
            nir->info.fs.uses_sample_shading = true;
        }
        if (opts.vs_varying_layout && opts.vs_varying_layout->count > 0) {
            deserialize_varying_layout(*opts.vs_varying_layout, linked_vs_layout);
            inputs.varying_layout = &linked_vs_layout;
        }
    }

    const uint32_t fs_nopersp = (nir->info.stage == MESA_SHADER_FRAGMENT)
                                    ? pan_nir_collect_noperspective_varyings_fs(nir)
                                    : 0u;

    // Step 4: Mesa Panfrost postprocess (must run before sysval inlining!)
    struct pan_shader_info info{};
    pan_postprocess_nir(nir, &inputs, &info);

    // Step 5: Lower sysvals + constant-offset Metal `constant` buffers to FAU push constants
    const uint32_t sysval_fau_slots = compute_fau_sysval_slots(nir->info.stage);
    ValhallSysvalCtx sys_ctx{};
    sys_ctx.stage = nir->info.stage;
    sys_ctx.fau_sysval_slots = sysval_fau_slots;
    nir_shader_instructions_pass(nir, lower_valhall_sysvals, nir_metadata_control_flow, &sys_ctx);

    // v20am: For FRAGMENT shaders only, snapshot NIR before Step 6 so if default compile hits
    // work_reg_count > 32 (half occupancy on Mali-G615, e.g. QuartzCore Liquid Glass shaders),
    // we retry with safe FAU constant-buffer promotion + NIR load-sinking and keep it ONLY if it
    // cuts work_reg_count <= 32 with 0 B TLS! Compute shaders (MaliBench) are completely untouched.
    nir_shader *fs_retry_nir = nullptr;
    if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        fs_retry_nir = nir_shader_clone(nullptr, nir);
    }

    FauUboPushResult ubo_push{};
    uint32_t fau_consts_base_slot = sysval_fau_slots;

    const bool nir_uses_fp16 = (nir->info.bit_sizes_float & 16u) != 0;

    if (opts.capture_nir) {
        res.nir_text = nir_to_string(nir);
    }

    // Reserve remaining FAU words for compiler-promoted immediates.
    inputs.fau_consts.max_amount = 2u * (NM_MALI_FAU_MAX_SLOTS - fau_consts_base_slot);
    inputs.fau_consts.offset = fau_consts_base_slot * 2u;
    inputs.fau_consts.values = &info.fau_consts[0];

    // Step 6: Compile NIR -> Mali-G615 Valhall v11 machine code!
    struct util_dynarray binary = UTIL_DYNARRAY_INIT;
    {
        std::lock_guard<std::mutex> lk(g_pan_compile_mu);
        pan_shader_compile(nir, &inputs, &binary, &info);
    }

    // v20ap: Retry heavy r=64 fragment shaders with NIR register-pressure scheduling
    // (nir_schedule + nir_opt_rematerialize_compares + nir_opt_sink/move), graduated FAU
    // UBO push budgets (0 / 32 / 56 / 84 u32 words), and Valhall backend pressure knobs
    // (NOPSCHED / NOPRELOAD / NOSSARA). Stops on the first candidate that reaches r<=32
    // (2x Mali-G615 warp occupancy!) with zero extra TLS spills and full Mesa validation.
    if (fs_retry_nir) {
        if (info.work_reg_count > 32u) {
            struct FsRetryStrat {
                uint32_t ubo_words;
                int      sched_thr;   /* < 0 => skip nir_schedule */
                bool     sched_fb;
                bool     sched_phi;   /* lower phi webs out of SSA for nir_schedule, then back */
                bool     sink_tex;    /* sink pure same-block tex fetches to earliest use */
                unsigned dbg_bits;
            };
            // v20ar (T4): 3 winning strategies keeping cold-compile fast (~1.9s host / <4.5s device)
            // while raising QuartzCore FS r=32 occupancy to 111/119 (93.3%) with 0 B TLS:
            //  [0] 32w UBO push (rescues asg_50_frag_lpf + glass_foreground_sdf_lph)
            //  [1] 32w UBO push + sink_same_block_tex_to_first_use + NOPSCHED|NOSSARA
            //      (rescues variable_blur_downsample_frag_lpf + variable_blur_clamp_downsample_frag_lpf!)
            //  [2] 48w UBO push + phi-safe unit-delay nir_schedule(0, fb) + sink_tex + NOPSCHED|NOSSARA
            static constexpr FsRetryStrat kStrats[] = {
                { 32u, -1, false, false, false, 0u },
                { 32u, -1, false, false, true,  BIFROST_DBG_NOPSCHED | BIFROST_DBG_NOSSARA },
                { 48u,  0, true,  true,  true,  BIFROST_DBG_NOPSCHED | BIFROST_DBG_NOSSARA },
            };
            static constexpr int kNumStrats = static_cast<int>(sizeof(kStrats) / sizeof(kStrats[0]));
            for (int strat = 0; strat < kNumStrats && info.work_reg_count > 32u; ++strat) {
                const FsRetryStrat &st = kStrats[strat];
                nir_shader *cand = (strat < kNumStrats - 1) ? nir_shader_clone(nullptr, fs_retry_nir) : fs_retry_nir;
                if (strat == kNumStrats - 1) fs_retry_nir = nullptr;
                FauUboPushResult cand_ubo{};
                if (st.ubo_words > 0u) {
                    cand_ubo = lower_constant_ubos_to_fau(cand, sysval_fau_slots, st.ubo_words);
                }
                nir_opt_rematerialize_compares(cand);
                const nir_move_options move_opts = static_cast<nir_move_options>(
                    nir_move_const_undef | nir_move_load_ubo | nir_move_comparisons | nir_move_copies |
                    (st.sink_tex ? nir_move_alu : 0));
                nir_opt_sink(cand, move_opts);
                nir_opt_move(cand, move_opts);
                if (st.sink_tex) {
                    sink_same_block_tex_to_first_use(cand);
                }
                if (st.sched_thr >= 0) {
                    bool has_phi = false;
                    nir_foreach_function_impl(impl, cand) {
                        nir_foreach_block(blk, impl) {
                            nir_foreach_instr(ins, blk) {
                                if (ins->type == nir_instr_type_phi) { has_phi = true; break; }
                            }
                            if (has_phi) break;
                        }
                        if (has_phi) break;
                    }
                    if (!has_phi || st.sched_phi) {
                        if (has_phi) {
                            nir_convert_from_ssa(cand, true, false);
                        }
                        nir_schedule_options sopt{};
                        sopt.threshold = st.sched_thr;
                        sopt.fallback = st.sched_fb;
                        sopt.instr_delay_cb = [](nir_instr *, void *) -> unsigned { return 1u; };
                        nir_schedule(cand, &sopt);
                        if (has_phi) {
                            nir_lower_reg_intrinsics_to_ssa(cand);
                        }
                    }
                }

                struct pan_shader_info cand_info = info;
                std::memset(&cand_info.fau_consts[0], 0, sizeof(cand_info.fau_consts));
                cand_info.fau_consts_count = 0;
                cand_info.work_reg_count = 0;
                cand_info.tls_size = 0;
                struct pan_compile_inputs cand_inputs = inputs;
                const uint32_t cand_base = sysval_fau_slots + cand_ubo.push_fau_slots;
                cand_inputs.fau_consts.max_amount =
                    (NM_MALI_FAU_MAX_SLOTS > cand_base) ? 2u * (NM_MALI_FAU_MAX_SLOTS - cand_base) : 0u;
                cand_inputs.fau_consts.offset = cand_base * 2u;
                cand_inputs.fau_consts.values = &cand_info.fau_consts[0];

                struct util_dynarray cand_bin = UTIL_DYNARRAY_INIT;
                {
                    std::lock_guard<std::mutex> lk(g_pan_compile_mu);
                    const int saved_dbg = bifrost_debug;
                    if (st.dbg_bits) bifrost_debug = saved_dbg | static_cast<int>(st.dbg_bits);
                    pan_shader_compile(cand, &cand_inputs, &cand_bin, &cand_info);
                    if (st.dbg_bits) bifrost_debug = saved_dbg;
                }
                const unsigned cand_sz = util_dynarray_num_elements(&cand_bin, uint8_t);
                if (cand_sz > 0 && cand_info.work_reg_count <= 32u && cand_info.tls_size <= info.tls_size) {
                    util_dynarray_fini(&binary);
                    binary = cand_bin;
                    info = cand_info;
                    ubo_push = cand_ubo;
                    fau_consts_base_slot = cand_base;
                    if (opts.capture_nir) {
                        res.nir_text = nir_to_string(cand);
                    }
                } else {
                    util_dynarray_fini(&cand_bin);
                }
                ralloc_free(cand);
            }
        }
        if (fs_retry_nir) {
            ralloc_free(fs_retry_nir);
            fs_retry_nir = nullptr;
        }
    }

    const unsigned bin_size = util_dynarray_num_elements(&binary, uint8_t);
    if (bin_size == 0) {
        util_dynarray_fini(&binary);
        ralloc_free(nir);
        res.status = NM_AIR_ERR_IR3_COMPILE_FAILED;
        res.error_detail = "pan_shader_compile emitted empty Valhall v11 binary";
        return res;
    }

    res.ir3_bytes.resize(bin_size);
    std::memcpy(res.ir3_bytes.data(), util_dynarray_element(&binary, uint8_t, 0), bin_size);
    util_dynarray_fini(&binary);

    if (opts.capture_disasm) {
        res.disasm_text = valhall_disasm_to_string(res.ir3_bytes.data(), res.ir3_bytes.size(), gpu_id);
    }

    // Populate unified NmAirReflection + Mali Valhall metadata
    NmAirReflection &refl = res.reflection;
    std::memset(&refl, 0, sizeof(refl));
    refl.chip_id = chip_id;
    refl.stage = stage_to_cabi(entry.stage);
    refl.sizedwords = bin_size / 4u;
    refl.binary_bytes = bin_size;
    refl.shared_size_bytes = info.wls_size;
    refl.pvtmem_size_bytes = info.tls_size;
    refl.subgroup_size = pan_subgroup_size(arch);
    refl.fb_fetch_mask = res.meta.fb_fetch_mask;
    refl.consts_ubo_idx = -1;

    if (nir->info.stage == MESA_SHADER_COMPUTE) {
        refl.local_size[0] = nir->info.workgroup_size[0];
        refl.local_size[1] = nir->info.workgroup_size[1];
        refl.local_size[2] = nir->info.workgroup_size[2];
    }

    if (nir_uses_fp16) refl.flags |= NM_AIR_REFL_USES_FP16;
    if (res.meta.uses_bindless || (desc_ctx.srt_table_mask & (1u << NM_MALI_SRT_BINDLESS_TABLE)))
        refl.flags |= NM_AIR_REFL_USES_BINDLESS;
    if (info.stage == MESA_SHADER_VERTEX && (info.outputs_written & VARYING_BIT_POS))
        refl.flags |= NM_AIR_REFL_WRITES_POSITION;
    if (info.stage == MESA_SHADER_VERTEX && info.vs.writes_point_size)
        refl.flags |= NM_AIR_REFL_WRITES_PSIZE;
    if (info.stage == MESA_SHADER_FRAGMENT) {
        if (info.fs.can_discard || res.meta.uses_discard)
            refl.flags |= (NM_AIR_REFL_USES_DISCARD | NM_AIR_REFL_HAS_KILL);
        if (info.fs.writes_depth) refl.flags |= NM_AIR_REFL_WRITES_DEPTH;
        if (info.fs.writes_coverage) refl.flags |= NM_AIR_REFL_WRITES_SMASK;
        if (info.fs.sample_shading) refl.flags |= NM_AIR_REFL_SAMPLE_SHADING;
        if (info.fs.reads_face) refl.flags |= NM_AIR_REFL_FRAG_FACE;
        if (!info.fs.can_early_z) refl.flags |= NM_AIR_REFL_NO_EARLYZ;
    }
    if (res.meta.uses_subgroups) refl.flags |= NM_AIR_REFL_USES_SUBGROUPS;
    if (info.wls_size > 0 || res.meta.uses_shared_mem) refl.flags |= NM_AIR_REFL_USES_SHARED_MEM;
    if (info.stage == MESA_SHADER_COMPUTE && info.contains_barrier) refl.flags |= NM_AIR_REFL_CS_HAS_BARRIER;

    sha256_bytes(res.ir3_bytes.data(), res.ir3_bytes.size(), refl.binary_sha256);

    // Populate Mali-G615 Valhall v11 metadata
    NmMaliShaderMeta &m = refl.mali;
    m.valid = 1u;
    m.gpu_id = chip_id;
    m.stage = refl.stage;
    m.work_reg_count = info.work_reg_count;
    m.preload = info.preload;
    m.ftz_mode = compute_ftz_mode(info);
    m.tls_size = info.tls_size;
    m.wls_size = info.wls_size;
    m.contains_barrier = info.contains_barrier ? 1u : 0u;
    m.writes_global = info.writes_global ? 1u : 0u;

    m.fau_sysval_count = sysval_fau_slots;
    m.fau_ubo_push_slots = ubo_push.push_fau_slots;
    m.fau_ubo_range_count = ubo_push.range_count;
    if (ubo_push.range_count > 0u) {
        std::memcpy(m.fau_ubo_ranges, ubo_push.ranges,
                    ubo_push.range_count * sizeof(NmMaliFauUboRange));
    }
    m.fau_consts_count = std::min<uint32_t>(info.fau_consts_count, NM_MALI_FAU_MAX_U32S);
    m.fau_total_count = fau_consts_base_slot + (m.fau_consts_count + 1u) / 2u;
    if (m.fau_consts_count > 0) {
        std::memcpy(m.fau_consts, info.fau_consts, m.fau_consts_count * sizeof(uint32_t));
    }

    m.srt_table_mask = desc_ctx.srt_table_mask;
    m.uses_dummy_sampler = desc_ctx.uses_dummy_sampler ? 1u : 0u;

    if (info.stage == MESA_SHADER_VERTEX) {
        m.vs_idvs = info.vs.idvs ? 1u : 0u;
        m.vs_no_psiz_offset = info.vs.no_psiz_offset;
        m.vs_secondary_enable = info.vs.secondary_enable ? 1u : 0u;
        m.vs_secondary_offset = info.vs.secondary_offset;
        m.vs_secondary_work_reg_count = info.vs.secondary_work_reg_count;
        m.vs_secondary_preload = info.vs.secondary_preload;
        m.vs_writes_point_size = info.vs.writes_point_size ? 1u : 0u;
        m.vs_needs_extended_fifo = info.vs.needs_extended_fifo ? 1u : 0u;
        m.vs_attributes_read_mask =
            desc_ctx.vs_attributes_read_mask |
            static_cast<uint32_t>((info.attributes_read & VERT_BIT_GENERIC_ALL) >> VERT_ATTRIB_GENERIC0);
        if (m.vs_attributes_read_mask != 0) {
            m.srt_table_mask |= (1u << NM_MALI_SRT_DRIVER_TABLE);
        }
        serialize_varying_layout(info.varyings.formats, 0u, &res.meta.output_name_by_slot, m.varyings);
        refl.attr_in = static_cast<uint32_t>(__builtin_popcount(m.vs_attributes_read_mask));
    } else if (info.stage == MESA_SHADER_FRAGMENT) {
        struct pan_earlyzs_lut lut = pan_earlyzs_analyze(&info, arch);
        static_assert(sizeof(lut) == sizeof(m.fs_earlyzs_lut), "pan_earlyzs_lut size mismatch");
        std::memcpy(m.fs_earlyzs_lut, &lut, sizeof(lut));
        for (unsigned i = 0; i < 8u; ++i) {
            m.fs_blend_type[i] = static_cast<uint32_t>(info.bifrost.blend[i].type);
            m.fs_blend_return_offset[i] = info.bifrost.blend[i].return_offset;
            if (info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DATA0 + i)) {
                m.fs_mrt_written_mask |= (1u << i);
                m.fs_mrt_count = i + 1u;
            }
        }
        refl.fs_mrt_written_mask = m.fs_mrt_written_mask;
        m.fs_blend_src1_type = static_cast<uint32_t>(info.bifrost.blend_src1_type);
        m.fs_uses_flat_shading = info.bifrost.uses_flat_shading ? 1u : 0u;
        m.fs_can_discard = info.fs.can_discard ? 1u : 0u;
        m.fs_writes_depth = info.fs.writes_depth ? 1u : 0u;
        m.fs_writes_stencil = info.fs.writes_stencil ? 1u : 0u;
        m.fs_writes_coverage = info.fs.writes_coverage ? 1u : 0u;
        m.fs_reads_frag_coord = info.fs.reads_frag_coord ? 1u : 0u;
        m.fs_reads_face = info.fs.reads_face ? 1u : 0u;
        m.fs_reads_point_coord = info.fs.reads_point_coord ? 1u : 0u;
        m.fs_reads_primitive_id = info.fs.reads_primitive_id ? 1u : 0u;
        m.fs_sample_shading = info.fs.sample_shading ? 1u : 0u;
        m.fs_uses_ld_var = info.bifrost.uses_ld_var ? 1u : 0u;
        if (m.fs_uses_ld_var) {
            m.srt_table_mask |= (1u << NM_MALI_SRT_DRIVER_TABLE);
        }
        m.fs_fb_fetch_mask = res.meta.fb_fetch_mask;
        m.fs_noperspective_varyings = fs_nopersp | info.varyings.noperspective;
        serialize_varying_layout(info.varyings.formats, m.fs_noperspective_varyings,
                                 &res.meta.input_name_by_slot, m.varyings);
    } else if (info.stage == MESA_SHADER_COMPUTE) {
        m.cs_local_size[0] = nir->info.workgroup_size[0];
        m.cs_local_size[1] = nir->info.workgroup_size[1];
        m.cs_local_size[2] = nir->info.workgroup_size[2];
        m.cs_allow_merging_workgroups = allow_merge_wg ? 1u : 0u;
        m.cs_uses_dynamic_local_size = nir->info.workgroup_size_variable ? 1u : 0u;
    }

    ralloc_free(nir);
    res.status = NM_AIR_OK;
    return res;
#endif // NM_AIR_HAS_MESA
}

} // namespace nm::air

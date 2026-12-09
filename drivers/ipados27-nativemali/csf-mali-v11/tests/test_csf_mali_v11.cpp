/* SPDX-License-Identifier: MIT */
/* Offline host verification for Mali-G615 Valhall CSF v11 descriptors + CommandBatch emitter.
 * Compiles REAL Apple Metal AIR shaders -> Valhall v11 ISA -> Mali CSF v11 command streams,
 * and decodes EVERY emitted stream & hardware descriptor using Mesa pandecode_interpret_cs! */
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "air_to_nir/air_to_nir_cabi.h"
#include "csf_mali_v11/csf_mali_v11_cabi.h"
#include "csf_mali_v11/descriptors_mali_v11.h"

extern "C" {
#include "panfrost/lib/wrap.h"
}

static std::vector<uint8_t> read_file_bytes(const char *path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        fprintf(stderr, "FATAL: cannot open fixture %s\n", path);
        std::exit(1);
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(ifs)),
                                std::istreambuf_iterator<char>());
}

/* Minimal CommandBatch builder matching schema/include/native_metal/command_batch.h */
struct TestBatchBuilder {
    std::vector<NmCommandRecord> cmds;
    std::vector<NmResourceDescriptor> resources;
    std::vector<NmRelocEntry> relocs;
    std::vector<uint8_t> payload;

    uint32_t add_res(uint64_t id, uint64_t va, uint64_t sz, uint16_t kind = NM_RES_BUFFER) {
        NmResourceDescriptor d{};
        d.token.id = id;
        d.token.generation = 1;
        d.token.kind = kind;
        d.gpu_addr.va = va;
        d.gpu_addr.address_space_generation = 1;
        d.gpu_addr.size_bytes = sz;
        d.gpu_addr.align_bytes = 4096;
        d.visibility.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
        d.visibility.cpu_access_mask = 3;
        d.visibility.gpu_access_mask = 3;
        uint32_t idx = (uint32_t)resources.size();
        resources.push_back(d);
        return idx;
    }

    uint32_t append_payload(const void *data, size_t len) {
        while (payload.size() % 4u != 0u) payload.push_back(0);
        uint32_t off = (uint32_t)payload.size();
        const uint8_t *b = (const uint8_t *)data;
        payload.insert(payload.end(), b, b + len);
        return off;
    }

    void push_cmd(uint16_t op, uint32_t pay_off, uint32_t pay_len,
                  uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0, uint64_t a4 = 0) {
        NmCommandRecord c{};
        c.opcode = op;
        c.payload_offset = pay_off;
        c.payload_bytes = pay_len;
        c.inline_args[0] = a0;
        c.inline_args[1] = a1;
        c.inline_args[2] = a2;
        c.inline_args[3] = a3;
        c.inline_args[4] = a4;
        cmds.push_back(c);
    }

    std::vector<uint8_t> finalize() const {
        NmCommandBatchHeader hdr{};
        hdr.magic = NM_COMMAND_BATCH_MAGIC;
        hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
        hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
        hdr.header_bytes = sizeof(hdr);
        hdr.backend_kind = NM_BACKEND_XNU_MALI;
        hdr.address_space_generation = 1;
        hdr.batch_id = 1;
        hdr.command_count = (uint32_t)cmds.size();
        hdr.resource_count = (uint32_t)resources.size();
        hdr.reloc_count = (uint32_t)relocs.size();
        hdr.fence_count = 0;

        uint32_t off = sizeof(hdr);
        auto align8 = [&](uint32_t v) { return (v + 7u) & ~7u; };

        off = align8(off);
        hdr.commands_offset = off;
        hdr.commands_bytes = (uint32_t)(cmds.size() * sizeof(NmCommandRecord));
        off += hdr.commands_bytes;

        off = align8(off);
        hdr.resources_offset = off;
        hdr.resources_bytes = (uint32_t)(resources.size() * sizeof(NmResourceDescriptor));
        off += hdr.resources_bytes;

        off = align8(off);
        hdr.relocs_offset = off;
        hdr.relocs_bytes = (uint32_t)(relocs.size() * sizeof(NmRelocEntry));
        off += hdr.relocs_bytes;

        off = align8(off);
        hdr.fences_offset = off;
        hdr.fences_bytes = 0;

        off = align8(off);
        hdr.payload_offset = off;
        hdr.payload_bytes = (uint32_t)payload.size();
        off += hdr.payload_bytes;

        hdr.total_bytes = off;

        std::vector<uint8_t> buf(hdr.total_bytes, 0);
        memcpy(buf.data(), &hdr, sizeof(hdr));
        if (!cmds.empty())
            memcpy(buf.data() + hdr.commands_offset, cmds.data(), hdr.commands_bytes);
        if (!resources.empty())
            memcpy(buf.data() + hdr.resources_offset, resources.data(), hdr.resources_bytes);
        if (!relocs.empty())
            memcpy(buf.data() + hdr.relocs_offset, relocs.data(), hdr.relocs_bytes);
        if (!payload.empty())
            memcpy(buf.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);

        hdr.checksum = nm_command_batch_compute_checksum(buf.data(), buf.size());
        memcpy(buf.data(), &hdr, sizeof(hdr));
        return buf;
    }
};

/* Helper: run pandecode_interpret_cs and capture its stderr output to a std::string! */
static std::string run_pandecode_capture(struct pandecode_context *pctx,
                                         uint64_t stream_gpu_va,
                                         uint32_t stream_size,
                                         uint64_t gpu_id) {
    /* pandecode_create_context(true) writes directly to stderr; capture via tmpfile + dup2. */
    FILE *tmp = tmpfile();
    assert(tmp != nullptr);
    fflush(stderr);
    int saved_err = dup(fileno(stderr));
    dup2(fileno(tmp), fileno(stderr));

    uint32_t regs[256];
    memset(regs, 0, sizeof(regs));
    pandecode_interpret_cs(pctx, stream_gpu_va, stream_size, gpu_id, regs);
    fflush(stderr);

    dup2(saved_err, fileno(stderr));
    close(saved_err);

    fseek(tmp, 0, SEEK_END);
    long sz = ftell(tmp);
    fseek(tmp, 0, SEEK_SET);
    std::string out((size_t)(sz > 0 ? sz : 0), '\0');
    if (sz > 0) {
        size_t n = fread(out.data(), 1, (size_t)sz, tmp);
        out.resize(n);
    }
    fclose(tmp);
    return out;
}

static void assert_contains(const std::string &haystack, const char *needle, const char *label) {
    if (haystack.find(needle) == std::string::npos) {
        fprintf(stderr, "FAIL [%s]: pandecode output missing '%s'\n--- pandecode excerpt ---\n%s\n",
                label, needle, haystack.substr(0, 3000).c_str());
        std::exit(1);
    }
}

static void test_descriptors() {
    uint32_t dw[16];
    assert(nm_mali_v11_pack_buffer_descriptor(0x110000000ull, 4096, dw) == NM_EMIT_OK);
    assert(dw[0] != 0 && dw[1] == 4096);
    assert(dw[8] == 0 && dw[15] == 0);

    NmMaliTextureDescParams tp{};
    tp.gpu_va = 0x120000000ull;
    tp.width = 256;
    tp.height = 128;
    tp.depth_or_layers = 1;
    tp.stride_bytes = 256 * 4;
    tp.mip_levels = 1;
    tp.sample_count = 1;
    tp.pixel_format = NM_FMT_BGRA8_UNORM;
    tp.layout = NM_LAYOUT_LINEAR;
    tp.tex_type = NM_MALI_TEX_2D;

    assert(nm_mali_v11_texture_planes_bytes(&tp) == 32u);
    assert(nm_mali_v11_pack_texture_descriptor(&tp, 0x130000000ull, dw) == NM_EMIT_OK);
    assert(dw[0] != 0 && dw[8] != 0); /* Both MALI_TEXTURE (+0) and inline MALI_PLANE (+32) populated */

    /* Multi-mip requires external plane payload */
    tp.mip_levels = 4;
    assert(nm_mali_v11_texture_planes_bytes(&tp) == 4u * 32u);
    assert(nm_mali_v11_pack_texture_descriptor(&tp, 0x130000000ull, dw) == NM_EMIT_ERR_OUT_OF_CAPACITY);
    std::vector<uint8_t> ext_planes(256, 0);
    assert(nm_mali_v11_pack_texture_descriptor_ex(&tp, 0x130000000ull, ext_planes.data(),
                                                  0x131000000ull, (uint32_t)ext_planes.size(),
                                                  nullptr, 0.0f, 0, dw) == NM_EMIT_OK);

    /* Sampler */
    NmMaliSamplerDescParams sp{};
    sp.min_filter = NM_MALI_FILTER_LINEAR;
    sp.mag_filter = NM_MALI_FILTER_LINEAR;
    sp.mip_filter = NM_MALI_MIP_LINEAR;
    sp.max_anisotropy = 4;
    sp.addr_s = NM_MALI_ADDR_REPEAT;
    sp.addr_t = NM_MALI_ADDR_CLAMP_TO_EDGE;
    sp.addr_r = NM_MALI_ADDR_CLAMP_TO_BORDER;
    sp.border_color = NM_MALI_BORDER_OPAQUE_WHITE;
    sp.lod_max_clamp = 12.0f;
    assert(nm_mali_v11_pack_sampler_descriptor(&sp, dw) == NM_EMIT_OK);
    assert(dw[0] != 0);

    /* Linear mip layout */
    NmMaliLinearMipLayout lay{};
    assert(nm_mali_v11_compute_linear_mip_layout(512, 512, NM_FMT_RGBA8_UNORM, 4, 2, &lay) == NM_EMIT_OK);
    assert(lay.level_offset[0] == 0 && lay.level_offset[1] > 0 && lay.total_bo_bytes == lay.layer_size_bytes * 2ull);

    printf("[PASS] Test 1: Mali v11 Buffer/Texture/Plane/Sampler/MipLayout descriptors\n");
}

int main() {
    test_descriptors();

    /* Setup simulated Mali-G615 GPU virtual address space (all within 0x1_0000_0000 .. 0x1_FFFF_FFFF) */
    const uint64_t VA_STATIC  = 0x100000000ull; /* 2 MiB EXEC+RW static BO */
    const uint64_t VA_SLAB    = 0x101000000ull; /* 4 MiB CSF slab */
    const uint64_t VA_TLS     = 0x102000000ull; /* 1 MiB TLS scratch */
    const uint64_t VA_THEAP   = 0x103000000ull; /* 2 MiB tiler heap chunk */
    const uint64_t VA_THCTX   = 0x104000000ull; /* 4 KiB tiler heap ctx */
    const uint64_t VA_SHADERS = 0x105000000ull; /* 1 MiB user shader EXEC BO (same 4G region!) */
    const uint64_t VA_BINDL   = 0x106000000ull; /* 128 KiB bindless pool */
    const uint64_t VA_DATA    = 0x107000000ull; /* 4 MiB data / RT / VB / IB / TS BO */

    std::vector<uint8_t> static_bo(2 * 1024 * 1024, 0);
    std::vector<uint8_t> slab_bo(4 * 1024 * 1024, 0);
    std::vector<uint8_t> tls_bo(1 * 1024 * 1024, 0);
    std::vector<uint8_t> theap_bo(2 * 1024 * 1024, 0);
    std::vector<uint8_t> thctx_bo(4096, 0);
    std::vector<uint8_t> shader_bo(1 * 1024 * 1024, 0);
    std::vector<uint8_t> bindl_bo(128 * 1024, 0);
    std::vector<uint8_t> data_bo(4 * 1024 * 1024, 0);

    NmMaliV11ContextConfig ccfg{};
    ccfg.gpu_id = NM_AIR_CHIP_MALI_G615_V11;
    ccfg.shader_present = NM_MALI_DEFAULT_SHADER_PRESENT;
    ccfg.tiler_features = 0x809u;
    ccfg.cs_reg_count = 96u;
    ccfg.unpreserved_cs_reg_count = 4u;
    ccfg.tiler_chunk_size = 2 * 1024 * 1024;
    ccfg.tiler_heap_ctx_va = VA_THCTX;
    ccfg.tiler_first_chunk_va = VA_THEAP;
    ccfg.tls_scratch_va = VA_TLS;
    ccfg.tls_scratch_size = tls_bo.size();
    ccfg.static_bo_cpu = static_bo.data();
    ccfg.static_bo_gpu_va = VA_STATIC;
    ccfg.static_bo_size = static_bo.size();

    NmMaliV11Context *ctx = nm_mali_v11_ctx_create(&ccfg);
    assert(ctx != nullptr);
    printf("[PASS] Context init compiled 7 built-in Valhall v11 blit shaders (static_bo used=%llu B)\n",
           (unsigned long long)nm_mali_v11_ctx_static_bo_used(ctx));

    /* Setup Mesa pandecode_context with ALL simulated GPU BOs mapped! */
    struct pandecode_context *pctx = pandecode_create_context(true);
    assert(pctx != nullptr);
    pandecode_inject_mmap(pctx, VA_STATIC,  static_bo.data(), (unsigned)static_bo.size(), "static_bo");
    pandecode_inject_mmap(pctx, VA_SLAB,    slab_bo.data(),   (unsigned)slab_bo.size(),   "csf_slab");
    pandecode_inject_mmap(pctx, VA_TLS,     tls_bo.data(),    (unsigned)tls_bo.size(),    "tls_scratch");
    pandecode_inject_mmap(pctx, VA_THEAP,   theap_bo.data(),  (unsigned)theap_bo.size(),  "tiler_heap");
    pandecode_inject_mmap(pctx, VA_THCTX,   thctx_bo.data(),  (unsigned)thctx_bo.size(),  "tiler_ctx");
    pandecode_inject_mmap(pctx, VA_SHADERS, shader_bo.data(), (unsigned)shader_bo.size(), "user_shaders");
    pandecode_inject_mmap(pctx, VA_BINDL,   bindl_bo.data(),  (unsigned)bindl_bo.size(),  "bindless_pool");
    pandecode_inject_mmap(pctx, VA_DATA,    data_bo.data(),   (unsigned)data_bo.size(),   "data_bo");

    NmAirCompiler *air_comp = nullptr;
    assert(nm_air_compiler_create(NM_AIR_CHIP_MALI_G615_V11, &air_comp) == NM_AIR_OK && air_comp != nullptr);

    size_t shader_cursor = 0;
    auto upload_user_shader = [&](const NmAirCompiledShader &sh) -> uint64_t {
        shader_cursor = (shader_cursor + 127u) & ~127u;
        assert(shader_cursor + sh.ir3_byte_count <= shader_bo.size());
        memcpy(shader_bo.data() + shader_cursor, sh.ir3_bytes, sh.ir3_byte_count);
        uint64_t va = VA_SHADERS + shader_cursor;
        shader_cursor += sh.ir3_byte_count;
        assert(nm_mali_v11_ctx_register_shader(ctx, va, &sh.reflection.mali) == NM_EMIT_OK);
        return va;
    };

    /* ---- TEST 2: Real Apple Metal Compute Shader -> Valhall v11 -> CSF v11 -> pandecode ---- */
    {
        auto air = read_file_bytes(
            "/Users/imagination/Documents/Unixnu/local-artifacts/ipados27-bringup/m2d-root/gpu-m5/air-fixtures/scanout_convert.air");
        NmAirCompileRequest req{};
        req.bitcode_bytes = air.data();
        req.bitcode_size = air.size();
        req.function_name = "scanout_convert";
        req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
        NmAirCompiledShader cres{};
        assert(nm_air_compile(air_comp, &req, &cres) == NM_AIR_OK);
        uint64_t cs_va = upload_user_shader(cres);
        nm_air_shader_free(&cres);

        /* Populate bindless pool slots: texture 0 (slot 32), texture 1 (slot 33), buffer 0 (slot 0) */
        NmMaliTextureDescParams tp{};
        tp.gpu_va = VA_DATA;
        tp.width = 64;
        tp.height = 64;
        tp.depth_or_layers = 1;
        tp.stride_bytes = 256;
        tp.mip_levels = 1;
        tp.sample_count = 1;
        tp.pixel_format = NM_FMT_BGRA8_UNORM;
        tp.layout = NM_LAYOUT_LINEAR;
        tp.tex_type = NM_MALI_TEX_2D;
        assert(nm_mali_v11_pack_buffer_descriptor(VA_DATA + 0x10000, 256, (uint32_t *)(bindl_bo.data() + 0 * 64)) == NM_EMIT_OK);
        assert(nm_mali_v11_pack_texture_descriptor(&tp, VA_BINDL + 32 * 64, (uint32_t *)(bindl_bo.data() + 32 * 64)) == NM_EMIT_OK);
        tp.gpu_va = VA_DATA + 0x20000;
        assert(nm_mali_v11_pack_texture_descriptor(&tp, VA_BINDL + 33 * 64, (uint32_t *)(bindl_bo.data() + 33 * 64)) == NM_EMIT_OK);

        TestBatchBuilder bb;
        bb.add_res(1, cs_va, 4096, NM_RES_SHADER_BINARY);
        bb.add_res(2, VA_BINDL, bindl_bo.size(), NM_RES_DESCRIPTOR_POOL);
        bb.add_res(3, VA_DATA + 0x30000, 64, NM_RES_BUFFER);
        bb.push_cmd(NM_CMD_BIND_COMPUTE_PIPELINE, 0, 0, cs_va);
        bb.push_cmd(NM_CMD_SET_COMPUTE_BINDLESS, 0, 0, 0, VA_BINDL);
        bb.push_cmd(NM_CMD_DISPATCH_COMPUTE, 0, 0,
                    (8ull) | (8ull << 32), 1ull, (8ull) | (8ull << 32), 1ull, VA_BINDL);
        bb.push_cmd(NM_CMD_WRITE_TIMESTAMP, 0, 0, VA_DATA + 0x30000);
        auto batch = bb.finalize();

        NmCsfMaliEmitResult eres{};
        NmEmitStatus st = nm_csf_mali_v11_emit_batch(
            ctx, batch.data(), batch.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eres);
        assert(st == NM_EMIT_OK);
        assert(eres.compute_dispatches == 1u);
        assert(eres.stream_size_bytes > 0u && (eres.stream_size_bytes & 7u) == 0u);

        std::string dec = run_pandecode_capture(pctx, eres.stream_gpu_va, eres.stream_size_bytes,
                                                NM_AIR_CHIP_MALI_G615_V11);
        assert_contains(dec, "REQ_RESOURCE", "Test2");
        assert_contains(dec, "RUN_COMPUTE", "Test2");
        assert_contains(dec, "Shader @", "Test2");
        assert_contains(dec, "FAU @", "Test2");
        assert_contains(dec, "Local Storage", "Test2");
        assert_contains(dec, "Workgroup size", "Test2");
        assert_contains(dec, "FLUSH_CACHE2", "Test2");
        assert_contains(dec, "STORE_STATE", "Test2");
        printf("[PASS] Test 2: Compute CSF v11 (scanout_convert.air, %uB CS, %uB slab, %zuB pandecode)\n",
               eres.stream_size_bytes, eres.slab_used_bytes, dec.size());
    }

    /* ---- TEST 3: Built-in Blit Compute Ops -> CSF v11 -> pandecode ---- */
    {
        TestBatchBuilder bb;
        bb.add_res(10, VA_DATA, 0x200000, NM_RES_BUFFER);
        bb.push_cmd(NM_CMD_BLIT_FILL_BUFFER, 0, 0, VA_DATA, 4096, 0xDEADBEEFu);
        bb.push_cmd(NM_CMD_BLIT_COPY_BUFFER, 0, 0, VA_DATA, VA_DATA + 0x10000, 4096);
        bb.push_cmd(NM_CMD_BLIT_CLEAR_TEXTURE, 0, 0,
                    VA_DATA + 0x20000, (64ull) | (64ull << 32),
                    (256ull) | ((uint64_t)NM_FMT_BGRA8_UNORM << 32),
                    0x3f800000ull, (0x3f800000ull << 32));
        bb.push_cmd(NM_CMD_BLIT_COPY_TEXTURE, 0, 0,
                    VA_DATA + 0x20000, VA_DATA + 0x40000, (64ull) | (64ull << 32),
                    (256ull) | (256ull << 32),
                    (uint64_t)NM_FMT_BGRA8_UNORM | ((uint64_t)NM_FMT_BGRA8_UNORM << 16));
        NmBufferTextureCopyPayload btc{};
        btc.buf_va = VA_DATA;
        btc.tex_va = VA_DATA + 0x60000;
        btc.tex_size_bytes = 64 * 256;
        btc.buf_bytes_per_row = 256;
        btc.tex_bytes_per_row = 256;
        btc.tex_width = 64;
        btc.tex_height = 64;
        btc.copy_width = 32;
        btc.copy_height = 32;
        btc.pixel_format = NM_FMT_BGRA8_UNORM;
        uint32_t btc_off = bb.append_payload(&btc, sizeof(btc));
        bb.push_cmd(NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE, btc_off, sizeof(btc), btc.buf_va, btc.tex_va);

        NmMipmapGenPayload mp{};
        mp.base_va = VA_DATA + 0x80000;
        mp.total_size_bytes = 0x40000;
        mp.width0 = 64;
        mp.height0 = 64;
        mp.pitch0 = 256;
        mp.pixel_format = NM_FMT_RGBA8_UNORM;
        mp.mip_levels = 4;
        mp.array_layers = 1;
        uint32_t mp_off = bb.append_payload(&mp, sizeof(mp));
        bb.push_cmd(NM_CMD_BLIT_GENERATE_MIPMAPS, mp_off, sizeof(mp), mp.base_va, 4ull | (1ull << 32));

        auto batch = bb.finalize();
        NmCsfMaliEmitResult eres{};
        NmEmitStatus st = nm_csf_mali_v11_emit_batch(
            ctx, batch.data(), batch.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eres);
        assert(st == NM_EMIT_OK);
        assert(eres.blit_ops == 6u);

        std::string dec = run_pandecode_capture(pctx, eres.stream_gpu_va, eres.stream_size_bytes,
                                                NM_AIR_CHIP_MALI_G615_V11);
        assert_contains(dec, "RUN_COMPUTE", "Test3");
        assert_contains(dec, "FLUSH_CACHE2", "Test3");
        printf("[PASS] Test 3: All 6 Blit CSF v11 ops (%uB CS, %uB slab, %zuB pandecode)\n",
               eres.stream_size_bytes, eres.slab_used_bytes, dec.size());
    }

    /* ---- TEST 4: 3D TBDR Render Pass (Clear + Indexed Draw + Depth/Stencil + Alpha Blend + Load Preload + Prog Blend) ---- */
    {
        auto air = read_file_bytes(
            "/Users/imagination/Documents/Unixnu/local-artifacts/ipados27-bringup/m2d-root/gpu-m5/air-fixtures/runtime_examples.air");

        /* Compile VS */
        NmAirCompileRequest vreq{};
        vreq.bitcode_bytes = air.data();
        vreq.bitcode_size = air.size();
        vreq.function_name = "colored_vertex";
        vreq.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
        NmAirCompiledShader vres{};
        assert(nm_air_compile(air_comp, &vreq, &vres) == NM_AIR_OK);
        NmMaliVaryingLayout vs_vary = vres.reflection.mali.varyings;
        uint64_t vs_va = upload_user_shader(vres);
        nm_air_shader_free(&vres);

        /* Compile linked FS with VS varying layout */
        NmAirCompileRequest freq{};
        freq.bitcode_bytes = air.data();
        freq.bitcode_size = air.size();
        freq.function_name = "colored_fragment";
        freq.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
        freq.vs_varying_layout = &vs_vary;
        NmAirCompiledShader fres{};
        assert(nm_air_compile(air_comp, &freq, &fres) == NM_AIR_OK);
        uint64_t fs_va = upload_user_shader(fres);
        nm_air_shader_free(&fres);

        TestBatchBuilder bb;
        bb.add_res(20, vs_va, 4096, NM_RES_SHADER_BINARY);
        bb.add_res(21, fs_va, 4096, NM_RES_SHADER_BINARY);
        bb.add_res(22, VA_DATA, 0x300000, NM_RES_TEXTURE_2D);

        /* Pass A: CLEAR BGRA8 + CLEAR D32F_S8 + Alpha Blend + Indexed Draw */
        NmRenderPassBeginPayload rpA{};
        rpA.color_count = 1;
        rpA.has_depth_stencil = 1;
        rpA.render_width = 256;
        rpA.render_height = 256;
        rpA.sample_count = 1;
        rpA.colors[0].va = VA_DATA;
        rpA.colors[0].size_bytes = 256 * 256 * 4;
        rpA.colors[0].width = 256;
        rpA.colors[0].height = 256;
        rpA.colors[0].stride_bytes = 256 * 4;
        rpA.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rpA.colors[0].layout = NM_LAYOUT_LINEAR;
        rpA.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rpA.colors[0].store_action = NM_STORE_ACTION_STORE;
        rpA.colors[0].clear_value[3] = 0x3f800000u; /* opaque black */
        rpA.colors[0].sample_count = 1;

        rpA.depth_stencil.va = VA_DATA + 0x100000;
        rpA.depth_stencil.size_bytes = 0x80000;
        rpA.depth_stencil.width = 256;
        rpA.depth_stencil.height = 256;
        rpA.depth_stencil.stride_bytes = 256 * 4;
        rpA.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT_STENCIL8;
        rpA.depth_stencil.layout = NM_LAYOUT_LINEAR;
        rpA.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
        rpA.depth_stencil.store_action = NM_STORE_ACTION_STORE;
        rpA.depth_stencil.clear_value[0] = 0x3f800000u; /* depth = 1.0 */
        rpA.depth_stencil.sample_count = 1;
        rpA.stencil_clear_value = 0;

        uint32_t rpA_off = bb.append_payload(&rpA, sizeof(rpA));
        bb.push_cmd(NM_CMD_BEGIN_PASS, rpA_off, sizeof(rpA), 1);

        NmRenderPipelinePayload pso{};
        pso.vs_va = vs_va;
        pso.fs_va = fs_va;
        pso.cull_mode = NM_CULL_BACK;
        pso.front_facing_cw = 0;
        pso.sample_count = 1;
        pso.color_write_mask = 0xF;
        pso.blend_enable = 1;
        pso.src_rgb_factor = NM_BLEND_SRC_ALPHA;
        pso.dst_rgb_factor = NM_BLEND_ONE_MINUS_SRC_ALPHA;
        pso.rgb_blend_op = NM_BLEND_OP_ADD;
        pso.src_alpha_factor = NM_BLEND_ONE;
        pso.dst_alpha_factor = NM_BLEND_ONE_MINUS_SRC_ALPHA;
        pso.alpha_blend_op = NM_BLEND_OP_ADD;
        pso.mrt0_format = NM_FMT_BGRA8_UNORM;
        uint32_t pso_off = bb.append_payload(&pso, sizeof(pso));
        bb.push_cmd(NM_CMD_BIND_RENDER_PIPELINE, pso_off, sizeof(pso), vs_va, fs_va);

        NmViewportScissorPayload vp{};
        vp.origin_x = 0; vp.origin_y = 0; vp.width = 256; vp.height = 256;
        vp.znear = 0.0f; vp.zfar = 1.0f;
        vp.scissor_w = 256; vp.scissor_h = 256;
        vp.viewport_count = 1;
        uint32_t vp_off = bb.append_payload(&vp, sizeof(vp));
        bb.push_cmd(NM_CMD_SET_VIEWPORT_SCISSOR, vp_off, sizeof(vp), 0, 1);

        NmVertexInputPayload vi{};
        vi.binding_count = 1;
        vi.attr_count = 1;
        vi.bindings[0].va = VA_DATA + 0x200000;
        vi.bindings[0].size_bytes = 4096;
        vi.bindings[0].stride = 16;
        vi.attrs[0].buffer_index = 0;
        vi.attrs[0].offset = 0;
        vi.attrs[0].vertex_format = NM_VTX_FMT_FLOAT4;
        vi.attrs[0].dst_regid = 0;
        uint32_t vi_off = bb.append_payload(&vi, sizeof(vi));
        bb.push_cmd(NM_CMD_SET_VERTEX_BUFFERS, vi_off, sizeof(vi), 1, 1);

        NmDepthStencilPayload ds{};
        ds.depth_test_enable = 1;
        ds.depth_write_enable = 1;
        ds.depth_compare_func = NM_COMPARE_LESS_EQUAL;
        uint32_t ds_off = bb.append_payload(&ds, sizeof(ds));
        bb.push_cmd(NM_CMD_SET_DEPTH_STENCIL_STATE, ds_off, sizeof(ds));

        bb.push_cmd(NM_CMD_SET_GRAPHICS_BINDLESS, 0, 0, 0, VA_BINDL);
        bb.push_cmd(NM_CMD_DRAW_INDEXED_PRIMITIVES, 0, 0,
                    VA_DATA + 0x210000,
                    (uint64_t)NM_PRIM_TRIANGLE_LIST | ((uint64_t)NM_INDEX_TYPE_UINT16 << 32),
                    (3ull) | (1ull << 32), 0ull, 6ull);
        bb.push_cmd(NM_CMD_END_PASS, 0, 0, 1);

        /* Pass B: LOAD BGRA8 (triggers on-demand Valhall Pre-Frame Load Shader!)
         *       + non-homogeneous BLEND_COLOR (triggers on-demand Valhall Programmable Blend Shader!) */
        NmRenderPassBeginPayload rpB = rpA;
        rpB.has_depth_stencil = 0;
        rpB.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        rpB.colors[0].store_action = NM_STORE_ACTION_STORE;
        uint32_t rpB_off = bb.append_payload(&rpB, sizeof(rpB));
        bb.push_cmd(NM_CMD_BEGIN_PASS, rpB_off, sizeof(rpB), 2);

        NmRenderPipelinePayload psoB = pso;
        psoB.src_rgb_factor = NM_BLEND_BLEND_COLOR;
        psoB.dst_rgb_factor = NM_BLEND_ONE_MINUS_BLEND_COLOR;
        uint32_t psoB_off = bb.append_payload(&psoB, sizeof(psoB));
        bb.push_cmd(NM_CMD_BIND_RENDER_PIPELINE, psoB_off, sizeof(psoB), vs_va, fs_va);
        /* Non-homogeneous blend color: R=0.25, G=0.5, B=0.75, A=1.0 -> forces Mali blend shader! */
        uint32_t c_r = 0x3e800000u, c_g = 0x3f000000u, c_b = 0x3f400000u, c_a = 0x3f800000u;
        bb.push_cmd(NM_CMD_SET_BLEND_COLOR, 0, 0,
                    (uint64_t)c_r | ((uint64_t)c_g << 32),
                    (uint64_t)c_b | ((uint64_t)c_a << 32));
        bb.push_cmd(NM_CMD_SET_VIEWPORT_SCISSOR, vp_off, sizeof(vp), 0, 1);
        bb.push_cmd(NM_CMD_SET_VERTEX_BUFFERS, vi_off, sizeof(vi), 1, 1);
        bb.push_cmd(NM_CMD_SET_GRAPHICS_BINDLESS, 0, 0, 0, VA_BINDL);
        bb.push_cmd(NM_CMD_DRAW_PRIMITIVES, 0, 0,
                    NM_PRIM_TRIANGLE_LIST, (0ull) | (3ull << 32), (1ull) | (0ull << 32));
        bb.push_cmd(NM_CMD_END_PASS, 0, 0, 2);

        auto batch = bb.finalize();
        NmCsfMaliEmitResult eres{};
        NmEmitStatus st = nm_csf_mali_v11_emit_batch(
            ctx, batch.data(), batch.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eres);
        if (st != NM_EMIT_OK) {
            char site[128]; uint32_t cidx = 0, op = 0;
            nm_csf_mali_v11_take_last_failure(site, sizeof(site), &cidx, &op);
            fprintf(stderr, "FAIL Test 4 emit rc=%d site=%s cmd=%u op=%u\n", (int)st, site, cidx, op);
            return 1;
        }
        assert(eres.render_passes == 2u && eres.draw_calls == 2u);

        std::string dec = run_pandecode_capture(pctx, eres.stream_gpu_va, eres.stream_size_bytes,
                                                NM_AIR_CHIP_MALI_G615_V11);
        if (getenv("NM_DUMP_TEST4")) {
            size_t pos = 0;
            bool skip_null = false;
            while (pos < dec.size()) {
                size_t nl = dec.find('\n', pos);
                if (nl == std::string::npos) nl = dec.size();
                std::string line = dec.substr(pos, nl - pos);
                pos = (nl < dec.size()) ? (nl + 1) : dec.size();
                if (line.find("NullDescriptor") != std::string::npos) { skip_null = true; continue; }
                if (skip_null && line.find("Type: Null") != std::string::npos) { skip_null = false; continue; }
                skip_null = false;
                fprintf(stdout, "%s\n", line.c_str());
            }
        }
        assert_contains(dec, "HEAP_SET", "Test4");
        assert_contains(dec, "RUN_IDVS", "Test4");
        assert_contains(dec, "FINISH_TILING", "Test4");
        assert_contains(dec, "RUN_FRAGMENT", "Test4");
        assert_contains(dec, "FINISH_FRAGMENT", "Test4");
        assert_contains(dec, "Tiler Context", "Test4");
        assert_contains(dec, "Tiler Heap:", "Test4");
        assert_contains(dec, "Framebuffer @", "Test4");
        assert_contains(dec, "ZS:", "Test4");
        assert_contains(dec, "Render Target", "Test4");
        assert_contains(dec, "Depth/stencil", "Test4");
        assert_contains(dec, "Blend RT 0:", "Test4");
        assert_contains(dec, "Blend shader 0 @", "Test4");
        assert_contains(dec, "Pre frame 0 @", "Test4");

        printf("[PASS] Test 4: 3D TBDR Render Passes A+B (CLEAR+D32S8+Indexed + LOAD Pre-Frame Shader + Blend Shader)\n"
               "       %uB CS, %uB slab, %zuB pandecode, static_bo used=%llu B\n",
               eres.stream_size_bytes, eres.slab_used_bytes, dec.size(),
               (unsigned long long)nm_mali_v11_ctx_static_bo_used(ctx));
    }

    /* =====================================================================
     * TEST 5: 0-draw Clear-only RenderPass + Dynamic TLS capacity overflow
     * ===================================================================== */
    {
        /* 5A: 0-draw clear-only RenderPass (must NEVER deref NULL tiler_ctx!) */
        TestBatchBuilder bb;
        NmRenderPassBeginPayload rp0{};
        rp0.render_width = 640;
        rp0.render_height = 480;
        rp0.color_count = 1;
        rp0.sample_count = 1;
        rp0.colors[0].va = VA_DATA;
        rp0.colors[0].size_bytes = 640u * 480u * 4u;
        rp0.colors[0].width = 640;
        rp0.colors[0].height = 480;
        rp0.colors[0].stride_bytes = 640u * 4u;
        rp0.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp0.colors[0].sample_count = 1;
        rp0.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp0.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp0.colors[0].clear_value[0] = 0x3f800000u;
        uint32_t rp0_off = bb.append_payload(&rp0, sizeof(rp0));
        bb.push_cmd(NM_CMD_BEGIN_PASS, rp0_off, sizeof(rp0), 1);
        bb.push_cmd(NM_CMD_END_PASS, 0, 0, 1);
        auto batch0 = bb.finalize();

        NmCsfMaliEmitResult eres0{};
        NmEmitStatus st0 = nm_csf_mali_v11_emit_batch(
            ctx, batch0.data(), batch0.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eres0);
        assert(st0 == NM_EMIT_OK);
        assert(eres0.render_passes == 1u && eres0.draw_calls == 0u);
        std::string dec0 = run_pandecode_capture(pctx, eres0.stream_gpu_va, eres0.stream_size_bytes,
                                                 NM_AIR_CHIP_MALI_G615_V11);
        assert_contains(dec0, "RUN_FRAGMENT", "Test5A");
        assert_contains(dec0, "Framebuffer @", "Test5A");

        /* 5B: TLS overflow detection for Mali-G615 sparse shader_present=0x130011 (core_id_range=21) */
        const uint64_t spill_cs_va = VA_SHADERS + 0x10000ull;
        NmMaliShaderMeta spill_meta{};
        spill_meta.stage = NM_AIR_STAGE_COMPUTE;
        spill_meta.work_reg_count = 32u;
        spill_meta.tls_size = 256u; /* 256 * 2048 * 21 = 11,010,048 B (> 1 MiB initial TLS) */
        assert(nm_mali_v11_ctx_register_shader(ctx, spill_cs_va, &spill_meta) == NM_EMIT_OK);

        TestBatchBuilder bb1;
        bb1.push_cmd(NM_CMD_BIND_COMPUTE_PIPELINE, 0, 0, spill_cs_va);
        bb1.push_cmd(NM_CMD_DISPATCH_COMPUTE, 0, 0,
                     (1ull) | (1ull << 32), 1ull, (64ull) | (1ull << 32), 1ull, 0ull);
        auto batch1 = bb1.finalize();

        NmCsfMaliEmitResult eres1{};
        NmEmitStatus st1 = nm_csf_mali_v11_emit_batch(
            ctx, batch1.data(), batch1.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eres1);
        assert(st1 == NM_EMIT_ERR_OUT_OF_CAPACITY);
        assert(eres1.required_tls_bytes == 256ull * 2048ull * 21ull);

        nm_mali_v11_ctx_update_tls(ctx, VA_TLS, 16ull * 1024ull * 1024ull);
        NmCsfMaliEmitResult eres2{};
        NmEmitStatus st2 = nm_csf_mali_v11_emit_batch(
            ctx, batch1.data(), batch1.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eres2);
        assert(st2 == NM_EMIT_OK);
        assert(eres2.compute_dispatches == 1u);
        nm_mali_v11_ctx_unregister_shader(ctx, spill_cs_va);
        printf("[PASS] Test 5: 0-draw Clear-only RenderPass + Mali-G615 sparse-core TLS growth (%llu B)\n",
               (unsigned long long)eres1.required_tls_bytes);
    }

    /* ---- Test 6: Mali 16x16 U-interleaved Tiled RT + Sampled Texture + B2T/T2B ---- */
    {
        /* 6A: Pack a NM_LAYOUT_TILED_6_3 sampled texture descriptor (non-16-aligned height 750!) */
        NmMaliTextureDescParams tp{};
        tp.gpu_va = VA_DATA;
        tp.width = 1472;
        tp.height = 750;
        tp.depth_or_layers = 1;
        tp.mip_levels = 1;
        tp.sample_count = 1;
        tp.pixel_format = NM_FMT_BGRA8_UNORM;
        tp.layout = NM_LAYOUT_TILED_6_3;
        tp.tex_type = NM_MALI_TEX_2D;
        uint32_t tdesc[16] = {0};
        assert(nm_mali_v11_pack_texture_descriptor(&tp, VA_DATA + 0x200000ull, tdesc) == NM_EMIT_OK);
        /* 6A-storage: Pack NM_LAYOUT_TILED_6_3 storage texture (MTLTextureUsageShaderWrite) */
        uint32_t sdesc[16] = {0};
        assert(nm_mali_v11_pack_texture_descriptor_ex(
                   &tp, VA_DATA + 0x200040ull, nullptr, 0ull, 0u, nullptr, 0.0f, 1, sdesc) == NM_EMIT_OK);
        assert((sdesc[0] & 0xFu) != 0u && (sdesc[8] != 0u || sdesc[9] != 0u));
        /* Expected row_stride_B = align_up(1472, 16) * 16 * 4 = 94208; total = 1472 * 752 * 4 = 4427776 */

        /* 6B: RenderPass with NM_LAYOUT_TILED_6_3 color target + T2B + B2T */
        TestBatchBuilder bb;
        NmRenderPassBeginPayload rpt{};
        rpt.render_width = 640;
        rpt.render_height = 480;
        rpt.color_count = 1;
        rpt.sample_count = 1;
        rpt.colors[0].va = VA_DATA;
        rpt.colors[0].size_bytes = 640u * 480u * 4u;
        rpt.colors[0].width = 640;
        rpt.colors[0].height = 480;
        rpt.colors[0].stride_bytes = 640u * 4u;
        rpt.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rpt.colors[0].layout = NM_LAYOUT_TILED_6_3;
        rpt.colors[0].sample_count = 1;
        rpt.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rpt.colors[0].store_action = NM_STORE_ACTION_STORE;
        rpt.colors[0].clear_value[1] = 0x3f800000u;
        uint32_t rpt_off = bb.append_payload(&rpt, sizeof(rpt));
        bb.push_cmd(NM_CMD_BEGIN_PASS, rpt_off, sizeof(rpt), 1);
        bb.push_cmd(NM_CMD_END_PASS, 0, 0, 1);

        NmBufferTextureCopyPayload t2b{};
        t2b.buf_va = VA_DATA + 0x300000ull;
        t2b.tex_va = VA_DATA;
        t2b.tex_size_bytes = 640u * 480u * 4u;
        t2b.buf_bytes_per_row = 640u * 4u;
        t2b.tex_bytes_per_row = 640u * 4u;
        t2b.tex_width = 640;
        t2b.tex_height = 480;
        t2b.copy_width = 64;
        t2b.copy_height = 64;
        t2b.pixel_format = NM_FMT_BGRA8_UNORM;
        t2b.tex_layout = NM_LAYOUT_TILED_6_3;
        uint32_t t2b_off = bb.append_payload(&t2b, sizeof(t2b));
        bb.push_cmd(NM_CMD_BLIT_COPY_TEXTURE_TO_BUFFER, t2b_off, sizeof(t2b), t2b.buf_va, t2b.tex_va);
        bb.push_cmd(NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE, t2b_off, sizeof(t2b), t2b.buf_va, t2b.tex_va);

        auto batch_t = bb.finalize();
        NmCsfMaliEmitResult erest{};
        NmEmitStatus stt = nm_csf_mali_v11_emit_batch(
            ctx, batch_t.data(), batch_t.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &erest);
        assert(stt == NM_EMIT_OK);
        assert(erest.render_passes == 1u && erest.blit_ops == 2u);
        std::string dect = run_pandecode_capture(pctx, erest.stream_gpu_va, erest.stream_size_bytes,
                                                 NM_AIR_CHIP_MALI_G615_V11);
        assert_contains(dect, "Writeback Block Format: Tiled U-Interleaved", "Test6");
        assert_contains(dect, "FLUSH_CACHE", "Test6");
        assert_contains(dect, "RUN_COMPUTE", "Test6");
        for (size_t pos = 0; (pos = dect.find("FLUSH_CACHE", pos)) != std::string::npos; ) {
            size_t eol = dect.find('\n', pos);
            printf("       [Test6] %s\n", dect.substr(pos, eol - pos).c_str());
            pos = (eol == std::string::npos) ? dect.size() : eol + 1;
        }
        printf("[PASS] Test 6: 16x16 U-interleaved Tiled RT + Sampled Tex + U16 B2T/T2B (%zuB pandecode)\n",
               dect.size());
    }

    /* ---- Test 7: Hardware Profiler STORE_STATE + Intersect Preload + Tightened BBox ---- */
    {
        const uint64_t p_vs_va = VA_SHADERS + 0x40000ull;
        const uint64_t p_fs_va = VA_SHADERS + 0x41000ull;
        NmMaliShaderMeta vs_m{};
        vs_m.stage = NM_AIR_STAGE_VERTEX;
        vs_m.work_reg_count = 16;
        NmMaliShaderMeta fs_m{};
        fs_m.stage = NM_AIR_STAGE_FRAGMENT;
        fs_m.work_reg_count = 32;
        fs_m.fs_mrt_written_mask = 1u;
        assert(nm_mali_v11_ctx_register_shader(ctx, p_vs_va, &vs_m) == NM_EMIT_OK);
        assert(nm_mali_v11_ctx_register_shader(ctx, p_fs_va, &fs_m) == NM_EMIT_OK);

        TestBatchBuilder bb;
        NmRenderPassBeginPayload rpl{};
        rpl.render_width = 1920;
        rpl.render_height = 1080;
        rpl.color_count = 1;
        rpl.sample_count = 1;
        rpl.colors[0].va = VA_DATA;
        rpl.colors[0].size_bytes = 1920u * 1080u * 4u;
        rpl.colors[0].width = 1920;
        rpl.colors[0].height = 1080;
        rpl.colors[0].stride_bytes = 1920u * 4u;
        rpl.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rpl.colors[0].layout = NM_LAYOUT_TILED_6_3;
        rpl.colors[0].sample_count = 1;
        rpl.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        rpl.colors[0].store_action = NM_STORE_ACTION_STORE;
        uint32_t rpl_off = bb.append_payload(&rpl, sizeof(rpl));
        bb.push_cmd(NM_CMD_BEGIN_PASS, rpl_off, sizeof(rpl), 1);

        NmRenderPipelinePayload pso{};
        pso.vs_va = p_vs_va;
        pso.fs_va = p_fs_va;
        pso.color_write_mask = 0xFu;
        uint32_t pso_off = bb.append_payload(&pso, sizeof(pso));
        bb.push_cmd(NM_CMD_BIND_RENDER_PIPELINE, pso_off, sizeof(pso), p_vs_va, p_fs_va);

        NmViewportScissorPayload vp{};
        vp.origin_x = 0.0f; vp.origin_y = 0.0f; vp.width = 1920.0f; vp.height = 1080.0f;
        vp.znear = 0.0f; vp.zfar = 1.0f;
        vp.scissor_x = 100; vp.scissor_y = 120; vp.scissor_w = 200; vp.scissor_h = 150;
        uint32_t vp_off = bb.append_payload(&vp, sizeof(vp));
        bb.push_cmd(NM_CMD_SET_VIEWPORT_SCISSOR, vp_off, sizeof(vp));
        bb.push_cmd(NM_CMD_DRAW_PRIMITIVES, 0, 0, NM_PRIM_TRIANGLE_LIST, (3ull << 32), 1ull);
        bb.push_cmd(NM_CMD_END_PASS, 0, 0, 1);

        auto batch_p = bb.finalize();
        NmMaliProfTrace ptrace{};
        ptrace.ts_gpu_va = VA_STATIC + 0x12400ull;
        ptrace.ts_capacity_u64 = 128u;
        nm_mali_v11_ctx_set_prof_trace(ctx, &ptrace);
        NmCsfMaliEmitResult eresp{};
        NmEmitStatus stp = nm_csf_mali_v11_emit_batch(
            ctx, batch_p.data(), batch_p.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eresp);
        nm_mali_v11_ctx_set_prof_trace(ctx, nullptr);
        assert(stp == NM_EMIT_OK);
        assert(ptrace.op_count == 1u);
        assert(ptrace.ops[0].bbox_w < 1920u && ptrace.ops[0].bbox_h < 1080u);
        assert(ptrace.ts_idx_batch_start != UINT32_MAX && ptrace.ts_idx_batch_end != UINT32_MAX);
        assert(ptrace.ts_idx_cyc_start != UINT32_MAX && ptrace.ts_idx_cyc_end != UINT32_MAX);
        std::string decp = run_pandecode_capture(pctx, eresp.stream_gpu_va, eresp.stream_size_bytes,
                                                 NM_AIR_CHIP_MALI_G615_V11);
        assert_contains(decp, "STORE_STATE", "Test7");
        assert_contains(decp, "Pre Frame 0: Intersect", "Test7");
        nm_mali_v11_ctx_unregister_shader(ctx, p_vs_va);
        nm_mali_v11_ctx_unregister_shader(ctx, p_fs_va);
        printf("[PASS] Test 7: HW Profiler STORE_STATE + Intersect Preload + Tightened BBox (%ux%u -> %ux%u, %zuB pandecode)\n",
               ptrace.ops[0].width, ptrace.ops[0].height, ptrace.ops[0].bbox_w, ptrace.ops[0].bbox_h, decp.size());
    }

    /* ---- Test 8: Mali AFBC 16x16 Multi-Mip Layout, Sub-Mip Consistency, BGRA8/sRGB/RGBA16F ---- */
    {
        uint64_t mod_bgra = nm_mali_v11_afbc_modifier_for_format(NM_FMT_BGRA8_UNORM);
        uint64_t mod_srgb = nm_mali_v11_afbc_modifier_for_format(NM_FMT_BGRA8_UNORM_SRGB);
        uint64_t mod_f16  = nm_mali_v11_afbc_modifier_for_format(NM_FMT_RGBA16_FLOAT);
        uint64_t mod_d32  = nm_mali_v11_afbc_modifier_for_format(NM_FMT_DEPTH32_FLOAT);
        assert(mod_bgra != 0ull && mod_bgra == mod_srgb);
        assert(mod_f16 != 0ull && mod_f16 != mod_bgra); /* FP16 disables YTR */
        assert(mod_d32 == 0ull);

        /* Multi-mip 1088x1856 6-mip AFBC blur pyramid (Control Center exact dimensions!) */
        NmMaliImageMipLayout afbc_lay{};
        assert(nm_mali_v11_compute_image_mip_layout(1088, 1856, NM_FMT_BGRA8_UNORM, 6, 1,
                                                    NM_LAYOUT_UBWC_4, &afbc_lay) == NM_EMIT_OK);
        assert(afbc_lay.mip_levels == 6u && afbc_lay.total_bo_bytes > 0ull);
        /* Verify every mip level offset is 4K-aligned and matches standalone 1-mip sub-view layout bit-for-bit! */
        for (uint32_t lv = 0u; lv < 6u; ++lv) {
            assert((afbc_lay.level_offset[lv] & 4095u) == 0u);
            assert(afbc_lay.level_header_size[lv] > 0u);
            uint32_t lw = (1088u >> lv) ? (1088u >> lv) : 1u;
            uint32_t lh = (1856u >> lv) ? (1856u >> lv) : 1u;
            NmMaliImageMipLayout sub_lay{};
            assert(nm_mali_v11_compute_image_mip_layout(lw, lh, NM_FMT_BGRA8_UNORM, 1, 1,
                                                        NM_LAYOUT_UBWC_4, &sub_lay) == NM_EMIT_OK);
            assert(sub_lay.level_pitch[0] == afbc_lay.level_pitch[lv]);
            assert(sub_lay.level_size[0] == afbc_lay.level_size[lv]);
            assert(sub_lay.level_header_size[0] == afbc_lay.level_header_size[lv]);
        }

        /* Multi-mip 512x704 7-mip U-Tiled layout + descriptor with ext_planes */
        NmMaliImageMipLayout tile_lay{};
        assert(nm_mali_v11_compute_image_mip_layout(512, 704, NM_FMT_BGRA8_UNORM, 7, 1,
                                                    NM_LAYOUT_TILED_6_3, &tile_lay) == NM_EMIT_OK);
        for (uint32_t lv = 0u; lv < 7u; ++lv) {
            assert((tile_lay.level_offset[lv] & 63u) == 0u);
            uint32_t lw = (512u >> lv) ? (512u >> lv) : 1u;
            uint32_t lh = (704u >> lv) ? (704u >> lv) : 1u;
            NmMaliImageMipLayout sub_t{};
            assert(nm_mali_v11_compute_image_mip_layout(lw, lh, NM_FMT_BGRA8_UNORM, 1, 1,
                                                        NM_LAYOUT_TILED_6_3, &sub_t) == NM_EMIT_OK);
            assert(sub_t.level_pitch[0] == tile_lay.level_pitch[lv]);
            assert(sub_t.level_size[0] == tile_lay.level_size[lv]);
        }

        NmMaliTextureDescParams ap{};
        ap.gpu_va = VA_DATA;
        ap.width = 1088; ap.height = 1856; ap.depth_or_layers = 1; ap.mip_levels = 6; ap.sample_count = 1;
        ap.pixel_format = NM_FMT_BGRA8_UNORM; ap.layout = NM_LAYOUT_UBWC_4; ap.tex_type = NM_MALI_TEX_2D;
        uint32_t pbytes = nm_mali_v11_texture_planes_bytes(&ap);
        assert(pbytes == 6u * 32u);
        std::vector<uint8_t> planes_buf(pbytes, 0);
        uint32_t adesc[16] = {0};
        assert(nm_mali_v11_pack_texture_descriptor_ex(&ap, 0ull, planes_buf.data(), VA_DATA + 0x200000ull,
                                                      pbytes, nullptr, 0.0f, 0, adesc) == NM_EMIT_OK);
        assert((adesc[0] & 0xFu) != 0u);
        printf("[PASS] Test 8: AFBC 16x16 & U-Tiled multi-mip layout + sub-mip exact parity (1088x1856x6=%lluB, hdr0=%uB)\n",
               (unsigned long long)afbc_lay.total_bo_bytes, afbc_lay.level_header_size[0]);
    }

    /* ---- Test 9: AFBC RT RenderPass + 0-Draw TBDR Dirty-BBox AFBC->LIN Resolve + AFBC Clear ---- */
    {
        const uint64_t p_vs_va = VA_SHADERS + 0x50000ull;
        const uint64_t p_fs_va = VA_SHADERS + 0x51000ull;
        NmMaliShaderMeta vs_m{}; vs_m.stage = NM_AIR_STAGE_VERTEX; vs_m.work_reg_count = 16;
        NmMaliShaderMeta fs_m{}; fs_m.stage = NM_AIR_STAGE_FRAGMENT; fs_m.work_reg_count = 32; fs_m.fs_mrt_written_mask = 1u;
        assert(nm_mali_v11_ctx_register_shader(ctx, p_vs_va, &vs_m) == NM_EMIT_OK);
        assert(nm_mali_v11_ctx_register_shader(ctx, p_fs_va, &fs_m) == NM_EMIT_OK);

        const uint64_t afbc_va = VA_DATA;
        const uint64_t lin_va  = VA_DATA + 0x1800000ull;
        NmMaliImageMipLayout swap_afbc{};
        assert(nm_mali_v11_compute_image_mip_layout(2944, 1840, NM_FMT_BGRA8_UNORM, 1, 1,
                                                    NM_LAYOUT_UBWC_4, &swap_afbc) == NM_EMIT_OK);

        TestBatchBuilder bb;
        /* 9A: Partial scissor LOAD/STORE pass on 2944x1840 AFBC shadow */
        NmRenderPassBeginPayload rpa{};
        rpa.render_width = 2944; rpa.render_height = 1840; rpa.color_count = 1; rpa.sample_count = 1;
        rpa.colors[0].va = afbc_va;
        rpa.colors[0].size_bytes = swap_afbc.total_bo_bytes;
        rpa.colors[0].width = 2944; rpa.colors[0].height = 1840;
        rpa.colors[0].stride_bytes = swap_afbc.level_pitch[0];
        rpa.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rpa.colors[0].layout = NM_LAYOUT_UBWC_4;
        rpa.colors[0].sample_count = 1;
        rpa.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        rpa.colors[0].store_action = NM_STORE_ACTION_STORE;
        uint32_t rpa_off = bb.append_payload(&rpa, sizeof(rpa));
        bb.push_cmd(NM_CMD_BEGIN_PASS, rpa_off, sizeof(rpa), 1);
        NmRenderPipelinePayload pso{}; pso.vs_va = p_vs_va; pso.fs_va = p_fs_va; pso.color_write_mask = 0xFu;
        uint32_t pso_off = bb.append_payload(&pso, sizeof(pso));
        bb.push_cmd(NM_CMD_BIND_RENDER_PIPELINE, pso_off, sizeof(pso), p_vs_va, p_fs_va);
        NmViewportScissorPayload vp{};
        vp.origin_x = 0.0f; vp.origin_y = 0.0f; vp.width = 2944.0f; vp.height = 1840.0f;
        vp.znear = 0.0f; vp.zfar = 1.0f;
        vp.scissor_x = 64; vp.scissor_y = 96; vp.scissor_w = 256; vp.scissor_h = 192;
        uint32_t vp_off = bb.append_payload(&vp, sizeof(vp));
        bb.push_cmd(NM_CMD_SET_VIEWPORT_SCISSOR, vp_off, sizeof(vp));
        bb.push_cmd(NM_CMD_DRAW_PRIMITIVES, 0, 0, NM_PRIM_TRIANGLE_LIST, (3ull << 32), 1ull);
        bb.push_cmd(NM_CMD_END_PASS, 0, 0, 1);

        /* 9B: Dirty-bbox 0-draw TBDR resolve AFBC -> LIN (2944x1840 clipped to 256x192!) */
        NmCommandRecord rcmd{};
        rcmd.opcode = NM_CMD_BLIT_COPY_TEXTURE;
        rcmd.flags = 0x8000u; /* NM_CMD_FLAG_DIRTY_RESOLVE_BIT */
        rcmd.inline_args[0] = afbc_va;
        rcmd.inline_args[1] = lin_va;
        rcmd.inline_args[2] = 2944ull | (1840ull << 32);
        rcmd.inline_args[3] = (uint64_t)swap_afbc.level_pitch[0] | ((2944ull * 4ull) << 32);
        rcmd.inline_args[4] = (uint64_t)NM_FMT_BGRA8_UNORM | ((uint64_t)NM_FMT_BGRA8_UNORM << 16) |
                              ((uint64_t)NM_LAYOUT_UBWC_4 << 32) | ((uint64_t)NM_LAYOUT_LINEAR << 48);
        bb.cmds.push_back(rcmd);

        /* 9C: 0-draw TBDR AFBC clear */
        bb.push_cmd(NM_CMD_BLIT_CLEAR_TEXTURE, 0, 0,
                    afbc_va, 2944ull | (1840ull << 32),
                    (uint64_t)swap_afbc.level_pitch[0] | ((uint64_t)NM_FMT_BGRA8_UNORM << 32) |
                    ((uint64_t)NM_LAYOUT_UBWC_4 << 48), 0ull, 0ull);

        auto batch_a = bb.finalize();
        NmMaliProfTrace ptrace{};
        ptrace.ts_gpu_va = VA_STATIC + 0x12400ull;
        ptrace.ts_capacity_u64 = 128u;
        nm_mali_v11_ctx_set_prof_trace(ctx, &ptrace);
        NmCsfMaliEmitResult eresa{};
        NmEmitStatus sta = nm_csf_mali_v11_emit_batch(
            ctx, batch_a.data(), batch_a.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eresa);
        nm_mali_v11_ctx_set_prof_trace(ctx, nullptr);
        assert(sta == NM_EMIT_OK);
        assert(eresa.render_passes == 1u && eresa.blit_ops == 2u);
        assert(ptrace.op_count == 2u);
        assert(ptrace.ops[1].kind == 3u && ptrace.ops[1].bbox_w == 256u && ptrace.ops[1].bbox_h == 192u);
        std::string deca = run_pandecode_capture(pctx, eresa.stream_gpu_va, eresa.stream_size_bytes,
                                                 NM_AIR_CHIP_MALI_G615_V11);
        assert_contains(deca, "Writeback Block Format: AFBC Tiled", "Test9");
        assert_contains(deca, "Pre Frame 0: Always", "Test9");
        assert_contains(deca, "Writeback Block Format: Linear", "Test9");
        assert_contains(deca, "Clean Tile Write Enable: true", "Test9");
        assert_contains(deca, "YUV Transform: true", "Test9");
        assert_contains(deca, "AFBC", "Test9");
        for (size_t pos = 0; (pos = deca.find("AFBC", pos)) != std::string::npos; ) {
            size_t ls = deca.rfind('\n', pos);
            ls = (ls == std::string::npos) ? 0 : ls + 1;
            size_t eol = deca.find('\n', pos);
            printf("       [Test9] %s\n", deca.substr(ls, eol - ls).c_str());
            pos = (eol == std::string::npos) ? deca.size() : eol + 1;
        }
        nm_mali_v11_ctx_unregister_shader(ctx, p_vs_va);
        nm_mali_v11_ctx_unregister_shader(ctx, p_fs_va);
        printf("[PASS] Test 9: AFBC 2944x1840 RT + 0-draw TBDR Dirty Resolve (%ux%u) + AFBC Clear (%zuB pandecode)\n",
               ptrace.ops[1].bbox_w, ptrace.ops[1].bbox_h, deca.size());
    }

    /* ---- Test 10: Native 0-BO Hardware TBDR Bilinear AFBC & TILED Mipmap Generation ---- */
    {
        NmMaliImageMipLayout afbc_mip{};
        assert(nm_mali_v11_compute_image_mip_layout(3728, 3016, NM_FMT_BGRA8_UNORM, 12, 1,
                                                    NM_LAYOUT_UBWC_4, &afbc_mip) == NM_EMIT_OK);
        NmMaliImageMipLayout tiled_mip{};
        assert(nm_mali_v11_compute_image_mip_layout(256, 256, NM_FMT_BGRA8_UNORM_SRGB, 9, 1,
                                                    NM_LAYOUT_TILED_6_3, &tiled_mip) == NM_EMIT_OK);
        assert(afbc_mip.total_bo_bytes > 0 && afbc_mip.total_bo_bytes <= 72ull * 1024ull * 1024ull);

        TestBatchBuilder bb;
        NmMipmapGenPayload mp_afbc{};
        mp_afbc.base_va = 0x0000000140000000ull;
        mp_afbc.total_size_bytes = afbc_mip.total_bo_bytes;
        mp_afbc.width0 = 3728;
        mp_afbc.height0 = 3016;
        mp_afbc.pitch0 = afbc_mip.level_pitch[0];
        mp_afbc.layer_size_bytes = afbc_mip.layer_size_bytes;
        mp_afbc.pixel_format = NM_FMT_BGRA8_UNORM;
        mp_afbc.layout = NM_LAYOUT_UBWC_4;
        mp_afbc.mip_levels = 12;
        mp_afbc.array_layers = 1;
        uint32_t off1 = bb.append_payload(&mp_afbc, sizeof(mp_afbc));
        bb.push_cmd(NM_CMD_BLIT_GENERATE_MIPMAPS, off1, sizeof(mp_afbc), mp_afbc.base_va, 12ull | (1ull << 32));

        NmMipmapGenPayload mp_tiled{};
        mp_tiled.base_va = 0x0000000148000000ull;
        mp_tiled.total_size_bytes = tiled_mip.total_bo_bytes;
        mp_tiled.width0 = 256;
        mp_tiled.height0 = 256;
        mp_tiled.pitch0 = tiled_mip.level_pitch[0];
        mp_tiled.layer_size_bytes = tiled_mip.layer_size_bytes;
        mp_tiled.pixel_format = NM_FMT_BGRA8_UNORM_SRGB;
        mp_tiled.layout = NM_LAYOUT_TILED_6_3;
        mp_tiled.mip_levels = 9;
        mp_tiled.array_layers = 1;
        uint32_t off2 = bb.append_payload(&mp_tiled, sizeof(mp_tiled));
        bb.push_cmd(NM_CMD_BLIT_GENERATE_MIPMAPS, off2, sizeof(mp_tiled), mp_tiled.base_va, 9ull | (1ull << 32));

        auto batch_m = bb.finalize();
        NmMaliProfTrace ptrace{};
        ptrace.ts_gpu_va = VA_STATIC + 0x12400ull;
        ptrace.ts_capacity_u64 = 128u;
        nm_mali_v11_ctx_set_prof_trace(ctx, &ptrace);
        NmCsfMaliEmitResult eres_m{};
        NmEmitStatus stm = nm_csf_mali_v11_emit_batch(
            ctx, batch_m.data(), batch_m.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eres_m);
        nm_mali_v11_ctx_set_prof_trace(ctx, nullptr);
        assert(stm == NM_EMIT_OK);
        assert(eres_m.blit_ops == 2u);
        assert(ptrace.op_count == 2u);
        assert(ptrace.ops[0].width == 3728u && ptrace.ops[0].height == 3016u && ptrace.ops[0].bbox_w == 12u);
        assert(ptrace.ops[1].width == 256u && ptrace.ops[1].height == 256u && ptrace.ops[1].bbox_w == 9u);
        std::string decm = run_pandecode_capture(pctx, eres_m.stream_gpu_va, eres_m.stream_size_bytes,
                                                 NM_AIR_CHIP_MALI_G615_V11);
        assert_contains(decm, "Pre Frame 0: Always", "Test10");
        assert_contains(decm, "Writeback Block Format: AFBC Tiled", "Test10");
        assert_contains(decm, "Writeback Block Format: Tiled U-Interleaved", "Test10");
        assert_contains(decm, "Minify nearest: false", "Test10");
        assert_contains(decm, "Magnify nearest: false", "Test10");
        assert_contains(decm, "Normalized Coordinates: true", "Test10");
        assert_contains(decm, "sRGB: true", "Test10");
        assert_contains(decm, "Plane type: AFBC", "Test10");
        printf("[PASS] Test 10: Native 0-BO TBDR Bilinear Mipgen AFBC 3728x3016x12 (%llu MiB) + TILED sRGB 256x256x9 (%zuB pandecode)\n",
               (unsigned long long)(afbc_mip.total_bo_bytes >> 20), decm.size());
    }

    /* ---- Test 11: 4x MSAA Planar-Sample Linear Color + D32F_S8 Bounds + StoreAndMultisampleResolve ---- */
    {
        /* Verify 4x MSAA 512x512 BGRA8 color (BO=4MiB, bpr=8192) + 301x205 D32F_S8 depth/stencil
         * stay strictly inside their allocated BOs (zero 3x overrun!) and StoreAndMultisampleResolve
         * emits both the 4x MSAA store AND the 0-draw TBDR MSAA average resolve pass! */
        const uint64_t msaa_va    = 0x0000000150000000ull; /* 512x512x4x4 = 4 MiB */
        const uint64_t resolve_va = 0x0000000151000000ull; /* 512x512x4 = 1 MiB */
        const uint64_t ds_va      = 0x0000000152000000ull; /* 512x512x4 D32F(4MiB) + S8(1MiB) = 5 MiB */

        TestBatchBuilder bb;
        NmRenderPassBeginPayload rpb{};
        rpb.render_width = 512u;
        rpb.render_height = 512u;
        rpb.sample_count = 4u;
        rpb.color_count = 1u;
        rpb.colors[0].va = msaa_va;
        rpb.colors[0].width = 512u;
        rpb.colors[0].height = 512u;
        rpb.colors[0].stride_bytes = 512u * 4u * 4u; /* 8192B interleaved budget -> 2048B/sample */
        rpb.colors[0].array_pitch_bytes = 512u * 4u * 4u * 512u; /* 4 MiB total BO */
        rpb.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rpb.colors[0].layout = NM_LAYOUT_LINEAR;
        rpb.colors[0].sample_count = 4u;
        rpb.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rpb.colors[0].store_action = NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE;
        rpb.colors[0].flags = NM_ATT_FLAG_HAS_RESOLVE_TARGET;

        rpb.has_depth_stencil = 1u;
        rpb.depth_stencil.va = ds_va;
        rpb.depth_stencil.width = 512u;
        rpb.depth_stencil.height = 512u;
        rpb.depth_stencil.stride_bytes = 512u * 4u * 4u; /* 8192B -> 2048B/sample */
        rpb.depth_stencil.array_pitch_bytes = 5u * 1024u * 1024u;
        rpb.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT_STENCIL8;
        rpb.depth_stencil.layout = NM_LAYOUT_LINEAR;
        rpb.depth_stencil.sample_count = 4u;
        rpb.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
        rpb.depth_stencil.store_action = NM_STORE_ACTION_STORE;

        NmRenderPassAttachmentDesc res_att{};
        res_att.va = resolve_va;
        res_att.width = 512u;
        res_att.height = 512u;
        res_att.stride_bytes = 512u * 4u;
        res_att.pixel_format = NM_FMT_BGRA8_UNORM;
        res_att.layout = NM_LAYOUT_LINEAR;
        res_att.sample_count = 1u;

        std::vector<uint8_t> rp_blob(sizeof(rpb) + sizeof(res_att));
        memcpy(rp_blob.data(), &rpb, sizeof(rpb));
        memcpy(rp_blob.data() + sizeof(rpb), &res_att, sizeof(res_att));
        uint32_t rp_off = bb.append_payload(rp_blob.data(), rp_blob.size());
        bb.push_cmd(NM_CMD_BEGIN_PASS, rp_off, (uint32_t)rp_blob.size());
        bb.push_cmd(NM_CMD_END_PASS, 0u, 0u);

        auto batch_msaa = bb.finalize();
        NmCsfMaliEmitResult eres_msaa{};
        NmEmitStatus st_msaa = nm_csf_mali_v11_emit_batch(
            ctx, batch_msaa.data(), batch_msaa.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eres_msaa);
        assert(st_msaa == NM_EMIT_OK);
        assert(eres_msaa.render_passes == 1u);
        std::string dec_msaa = run_pandecode_capture(pctx, eres_msaa.stream_gpu_va, eres_msaa.stream_size_bytes,
                                                     NM_AIR_CHIP_MALI_G615_V11);
        /* 1. Color & Depth MSAA writeback MUST use row_stride=2048 & surface_stride=0x100000 (NOT 8192 & 0x400000!) */
        assert_contains(dec_msaa, "Row Stride: 2048", "Test11");
        assert_contains(dec_msaa, "Surface Stride: 0x100000", "Test11");
        /* 2. Stencil S8 MSAA plane MUST start at ds_va + 4 MiB (0x152400000) with row_stride=512, surface_stride=0x40000 */
        assert_contains(dec_msaa, "0x152400000", "Test11");
        assert_contains(dec_msaa, "Row Stride: 512", "Test11");
        assert_contains(dec_msaa, "Surface Stride: 0x40000", "Test11");
        /* 3. Post-pass 0-draw TBDR MSAA Resolve MUST sample msaa_va (Slice stride 0x100000) & write average to resolve_va */
        assert_contains(dec_msaa, "Pre Frame 0: Always", "Test11");
        assert_contains(dec_msaa, "Slice stride: 0x100000", "Test11");
        assert_contains(dec_msaa, "0x151000000", "Test11");
        assert_contains(dec_msaa, "Sample Pattern: Rotated 4x Grid", "Test11");
        assert_contains(dec_msaa, "Writeback MSAA: Average", "Test11");
        assert(dec_msaa.find("Surface Stride: 0x400000") == std::string::npos);
        assert(dec_msaa.find("Row Stride: 8192") == std::string::npos);
        printf("[PASS] Test 11: 4x MSAA Planar-Sample Color (2048/1MiB) + D32F_S8 (512/256KiB) + StoreAndMultisampleResolve (%zuB pandecode)\n",
               dec_msaa.size());
    }

    /* ---- Test 12: TBDR Render-Pass Coalescing (CLEAR+STORE -> BARRIER -> LOAD+STORE x2 -> 1 RUN_FRAGMENT!) ---- */
    {
        TestBatchBuilder bb;
        const uint64_t rt_va = 0x0000000160000000ull;
        NmRenderPassBeginPayload rp0{};
        rp0.render_width = 2944u;
        rp0.render_height = 1840u;
        rp0.sample_count = 1u;
        rp0.color_count = 1u;
        rp0.colors[0].va = rt_va;
        rp0.colors[0].width = 2944u;
        rp0.colors[0].height = 1840u;
        rp0.colors[0].stride_bytes = 2944u * 4u;
        rp0.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp0.colors[0].layout = NM_LAYOUT_UBWC_4;
        rp0.colors[0].sample_count = 1u;
        rp0.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp0.colors[0].store_action = NM_STORE_ACTION_STORE;

        NmRenderPassBeginPayload rp1 = rp0;
        rp1.colors[0].load_action = NM_LOAD_ACTION_LOAD;

        uint32_t off0 = bb.append_payload(&rp0, sizeof(rp0));
        uint32_t off1 = bb.append_payload(&rp1, sizeof(rp1));
        bb.push_cmd(NM_CMD_BEGIN_PASS, off0, (uint32_t)sizeof(rp0), 1u, 0u, 0u);
        bb.push_cmd(NM_CMD_END_PASS, 0u, 0u, 1u);
        bb.push_cmd(NM_CMD_BARRIER, 0u, 0u);
        bb.push_cmd(NM_CMD_BEGIN_PASS, off1, (uint32_t)sizeof(rp1), 2u, 0u, 0u);
        bb.push_cmd(NM_CMD_END_PASS, 0u, 0u, 2u);
        bb.push_cmd(NM_CMD_BARRIER, 0u, 0u);
        bb.push_cmd(NM_CMD_BEGIN_PASS, off1, (uint32_t)sizeof(rp1), 3u, 0u, 0u);
        bb.push_cmd(NM_CMD_END_PASS, 0u, 0u, 3u);

        auto batch_coal = bb.finalize();
        NmCsfMaliEmitResult eres_coal{};
        NmEmitStatus st_coal = nm_csf_mali_v11_emit_batch(
            ctx, batch_coal.data(), batch_coal.size(), 1, 1,
            slab_bo.data(), VA_SLAB, slab_bo.size(), &eres_coal);
        assert(st_coal == NM_EMIT_OK);
        assert(eres_coal.render_passes == 3u);
        std::string dec_coal = run_pandecode_capture(pctx, eres_coal.stream_gpu_va, eres_coal.stream_size_bytes,
                                                     NM_AIR_CHIP_MALI_G615_V11);
        size_t frag_cnt = 0u, pos = 0u;
        while ((pos = dec_coal.find("RUN_FRAGMENT", pos)) != std::string::npos) {
            ++frag_cnt;
            pos += 12u;
        }
        assert(frag_cnt == 1u);
        assert(dec_coal.find("Pre Frame 0: Always") == std::string::npos);
        printf("[PASS] Test 12: TBDR Render-Pass Coalescing (3 passes -> %zu RUN_FRAGMENT, 0 PreFrameLoad, %zuB pandecode)\n",
               frag_cnt, dec_coal.size());
    }

    /* ---- Test 13: v20ap Dual-Scoreboard Tiler/Fragment Overlap & RAW Hazard Drains ---- */
    {
        const uint64_t vs_plain_va = VA_SHADERS + 0x60000ull;
        const uint64_t vs_tex_va   = VA_SHADERS + 0x61000ull;
        const uint64_t fs_va       = VA_SHADERS + 0x62000ull;
        NmMaliShaderMeta vs_plain{}; vs_plain.stage = NM_AIR_STAGE_VERTEX; vs_plain.work_reg_count = 16;
        NmMaliShaderMeta vs_tex{};   vs_tex.stage = NM_AIR_STAGE_VERTEX; vs_tex.work_reg_count = 16;
        vs_tex.srt_table_mask = NM_MALI_SRT_FLAG_READS_TEXTURE;
        NmMaliShaderMeta fs_m{};     fs_m.stage = NM_AIR_STAGE_FRAGMENT; fs_m.work_reg_count = 32; fs_m.fs_mrt_written_mask = 1u;
        assert(nm_mali_v11_ctx_register_shader(ctx, vs_plain_va, &vs_plain) == NM_EMIT_OK);
        assert(nm_mali_v11_ctx_register_shader(ctx, vs_tex_va, &vs_tex) == NM_EMIT_OK);
        assert(nm_mali_v11_ctx_register_shader(ctx, fs_va, &fs_m) == NM_EMIT_OK);

        auto emit_two_passes = [&](uint64_t vs2_va, bool vb_aliases_rt1) -> std::string {
            TestBatchBuilder bb;
            const uint64_t rt1_va = VA_DATA + 0x2000000ull;
            const uint64_t rt2_va = VA_DATA + 0x2400000ull;
            NmRenderPassBeginPayload rp1{};
            rp1.render_width = 256u; rp1.render_height = 256u; rp1.sample_count = 1u; rp1.color_count = 1u;
            rp1.colors[0].va = rt1_va; rp1.colors[0].width = 256u; rp1.colors[0].height = 256u;
            rp1.colors[0].stride_bytes = 1024u; rp1.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
            rp1.colors[0].layout = NM_LAYOUT_LINEAR; rp1.colors[0].sample_count = 1u;
            rp1.colors[0].load_action = NM_LOAD_ACTION_CLEAR; rp1.colors[0].store_action = NM_STORE_ACTION_STORE;
            NmRenderPassBeginPayload rp2 = rp1;
            rp2.colors[0].va = rt2_va;

            NmViewportScissorPayload vp{};
            vp.width = 256.0f; vp.height = 256.0f; vp.zfar = 1.0f;
            vp.scissor_w = 256u; vp.scissor_h = 256u;
            uint32_t vp_off = bb.append_payload(&vp, sizeof(vp));

            uint32_t r1_off = bb.append_payload(&rp1, sizeof(rp1));
            NmRenderPipelinePayload pso1{}; pso1.vs_va = vs_plain_va; pso1.fs_va = fs_va; pso1.color_write_mask = 0xFu;
            uint32_t p1_off = bb.append_payload(&pso1, sizeof(pso1));
            bb.push_cmd(NM_CMD_BEGIN_PASS, r1_off, sizeof(rp1), 1u);
            bb.push_cmd(NM_CMD_BIND_RENDER_PIPELINE, p1_off, sizeof(pso1), vs_plain_va, fs_va);
            bb.push_cmd(NM_CMD_SET_VIEWPORT_SCISSOR, vp_off, sizeof(vp));
            bb.push_cmd(NM_CMD_DRAW_PRIMITIVES, 0, 0, NM_PRIM_TRIANGLE_LIST, (3ull << 32), 1ull);
            bb.push_cmd(NM_CMD_END_PASS, 0, 0, 1u);

            /* Pure-TBDR barrier between passes must NOT break Tiler2/Frag1 overlap. */
            bb.push_cmd(NM_CMD_BARRIER, 0, 0);

            uint32_t r2_off = bb.append_payload(&rp2, sizeof(rp2));
            NmRenderPipelinePayload pso2{}; pso2.vs_va = vs2_va; pso2.fs_va = fs_va; pso2.color_write_mask = 0xFu;
            uint32_t p2_off = bb.append_payload(&pso2, sizeof(pso2));
            bb.push_cmd(NM_CMD_BEGIN_PASS, r2_off, sizeof(rp2), 2u);
            bb.push_cmd(NM_CMD_BIND_RENDER_PIPELINE, p2_off, sizeof(pso2), vs2_va, fs_va);
            bb.push_cmd(NM_CMD_SET_VIEWPORT_SCISSOR, vp_off, sizeof(vp));
            if (vb_aliases_rt1) {
                NmVertexInputPayload vtx{};
                vtx.binding_count = 1u;
                vtx.bindings[0].va = rt1_va + 4096ull;
                vtx.bindings[0].size_bytes = 4096u;
                vtx.bindings[0].stride = 16u;
                uint32_t v_off = bb.append_payload(&vtx, sizeof(vtx));
                bb.push_cmd(NM_CMD_SET_VERTEX_BUFFERS, v_off, sizeof(vtx));
            }
            bb.push_cmd(NM_CMD_DRAW_PRIMITIVES, 0, 0, NM_PRIM_TRIANGLE_LIST, (3ull << 32), 1ull);
            bb.push_cmd(NM_CMD_END_PASS, 0, 0, 2u);

            auto batch = bb.finalize();
            NmCsfMaliEmitResult er{};
            assert(nm_csf_mali_v11_emit_batch(ctx, batch.data(), batch.size(), 1, 1,
                                              slab_bo.data(), VA_SLAB, slab_bo.size(), &er) == NM_EMIT_OK);
            assert(er.render_passes == 2u && er.draw_calls == 2u);
            return run_pandecode_capture(pctx, er.stream_gpu_va, er.stream_size_bytes,
                                         NM_AIR_CHIP_MALI_G615_V11);
        };

        /* 13A: Plain VS -> RUN_FRAGMENT #1 < RUN_IDVS #2 < FINISH_FRAGMENT #1 < RUN_FRAGMENT #2 */
        std::string d_ov = emit_two_passes(vs_plain_va, false);
        size_t idvs1 = d_ov.find("RUN_IDVS");
        size_t frag1 = d_ov.find("RUN_FRAGMENT");
        size_t idvs2 = d_ov.find("RUN_IDVS", idvs1 + 8u);
        size_t finf1 = d_ov.find("FINISH_FRAGMENT");
        size_t frag2 = d_ov.find("RUN_FRAGMENT", frag1 + 12u);
        assert(idvs1 != std::string::npos && frag1 != std::string::npos &&
               idvs2 != std::string::npos && finf1 != std::string::npos && frag2 != std::string::npos);
        assert(idvs1 < frag1 && frag1 < idvs2 && idvs2 < finf1 && finf1 < frag2);
        /* Epilogue omits redundant pre-epilogue FLUSH_CACHE2 (only 1 inter-pass + 1 epilogue = 2 total) */
        size_t fl_cnt = 0u, fp = 0u;
        while ((fp = d_ov.find("FLUSH_CACHE2", fp)) != std::string::npos) { ++fl_cnt; fp += 12u; }
        assert(fl_cnt == 2u);

        /* 13B: VS reads texture -> FINISH_FRAGMENT #1 drains BEFORE RUN_IDVS #2 */
        std::string d_tx = emit_two_passes(vs_tex_va, false);
        size_t tx_idvs1 = d_tx.find("RUN_IDVS");
        size_t tx_idvs2 = d_tx.find("RUN_IDVS", tx_idvs1 + 8u);
        size_t tx_finf1 = d_tx.find("FINISH_FRAGMENT");
        assert(tx_finf1 < tx_idvs2);

        /* 13C: Vertex buffer VA aliases Pass 1 RT -> FINISH_FRAGMENT #1 drains BEFORE RUN_IDVS #2 */
        std::string d_vb = emit_two_passes(vs_plain_va, true);
        size_t vb_idvs1 = d_vb.find("RUN_IDVS");
        size_t vb_idvs2 = d_vb.find("RUN_IDVS", vb_idvs1 + 8u);
        size_t vb_finf1 = d_vb.find("FINISH_FRAGMENT");
        assert(vb_finf1 < vb_idvs2);

        nm_mali_v11_ctx_unregister_shader(ctx, vs_plain_va);
        nm_mali_v11_ctx_unregister_shader(ctx, vs_tex_va);
        nm_mali_v11_ctx_unregister_shader(ctx, fs_va);
        printf("[PASS] Test 13: Dual-Scoreboard Tiler/Frag Overlap (frag1<idvs2<finf1<frag2, flushes=%zu) + VS-tex & VB-alias drains\n",
               fl_cnt);
    }

    /* Test 14: Hardware ETC2/EAC (10 formats) + ASTC 2D (42 sRGB/LDR/HDR formats) descriptor packing */
    {
        struct CompFmtCase {
            uint16_t fmt;
            uint32_t w, h;
            uint32_t expect_bpb;
            uint32_t expect_pitch0;
        };
        const CompFmtCase cases[] = {
            { NM_FMT_EAC_R11_UNORM,     64u, 64u,  8u, 128u },
            { NM_FMT_EAC_R11_SNORM,     64u, 64u,  8u, 128u },
            { NM_FMT_EAC_RG11_UNORM,    64u, 64u, 16u, 256u },
            { NM_FMT_EAC_RG11_SNORM,    64u, 64u, 16u, 256u },
            { NM_FMT_EAC_RGBA8,         64u, 64u, 16u, 256u },
            { NM_FMT_EAC_RGBA8_SRGB,    64u, 64u, 16u, 256u },
            { NM_FMT_ETC2_RGB8,         64u, 64u,  8u, 128u },
            { NM_FMT_ETC2_RGB8_SRGB,    64u, 64u,  8u, 128u },
            { NM_FMT_ETC2_RGB8A1,       64u, 64u,  8u, 128u },
            { NM_FMT_ETC2_RGB8A1_SRGB,  64u, 64u,  8u, 128u },
            { NM_FMT_ASTC_4x4_SRGB,     64u, 64u, 16u, 256u },
            { NM_FMT_ASTC_5x5_LDR,      50u, 50u, 16u, 192u },
            { NM_FMT_ASTC_8x6_LDR,      64u, 48u, 16u, 128u },
            { NM_FMT_ASTC_10x10_SRGB,  100u, 100u, 16u, 192u },
            { NM_FMT_ASTC_12x12_HDR,    72u, 72u, 16u, 128u },
        };
        for (const auto &c : cases) {
            assert(nm_mali_v11_format_bpp(c.fmt) == c.expect_bpb);
            assert(nm_mali_v11_afbc_modifier_for_format(c.fmt) == 0ull);
            NmMaliLinearMipLayout ml{};
            assert(nm_mali_v11_compute_linear_mip_layout(c.w, c.h, c.fmt, 2u, 1u, &ml) == NM_EMIT_OK);
            assert(ml.level_pitch[0] == c.expect_pitch0);
            NmMaliTextureDescParams tp{};
            tp.gpu_va = 0x102000000ull;
            tp.width = c.w;
            tp.height = c.h;
            tp.depth_or_layers = 1u;
            tp.mip_levels = 1u;
            tp.sample_count = 1u;
            tp.stride_bytes = ml.level_pitch[0];
            tp.pixel_format = c.fmt;
            tp.layout = NM_LAYOUT_LINEAR;
            tp.tex_type = NM_MALI_TEX_2D;
            uint32_t dwords[16] = {};
            assert(nm_mali_v11_pack_texture_descriptor(&tp, VA_SLAB, dwords) == NM_EMIT_OK);
            assert(dwords[0] != 0u && dwords[8] != 0u);
        }
        printf("[PASS] Test 14: Mali-G615 Valhall v11 Hardware ETC2/EAC + ASTC 2D (sRGB/LDR/HDR) (%zu cases)\n",
               sizeof(cases) / sizeof(cases[0]));
    }

    pandecode_destroy_context(pctx);
    nm_mali_v11_ctx_destroy(ctx);
    nm_air_compiler_destroy(air_comp);
    printf("ALL CSF MALI V11 + PANDECODE TESTS PASSED!\n");
    return 0;
}

import Foundation

enum BenchShaders {
    static let mslSource: String = """
    #include <metal_stdlib>
    using namespace metal;

    struct ComputeParams {
        uint iters;
        uint pad0;
        uint pad1;
        uint pad2;
        float4 m1;
        float4 k1;
        float4 m2;
        float4 k2;
    };

    // =========================================================================
    // B1: FP32 FMA Compute Peak (nonlinear cross-coupled -> 0 constant folding)
    //     64 float4 FMAs = 512 FP32 FLOPs per loop iteration per thread
    // =========================================================================
    kernel void bench_fp32_fma(
        device float4 *out [[buffer(0)]],
        constant ComputeParams &p [[buffer(1)]],
        uint tid [[thread_position_in_grid]])
    {
        float4 seed = fract(out[tid]) * 0.25f;
        float4 a = seed + float4(0.11f, 0.12f, 0.13f, 0.14f);
        float4 b = seed + float4(0.15f, 0.16f, 0.17f, 0.18f);
        float4 c = seed + float4(0.19f, 0.20f, 0.21f, 0.22f);
        float4 d = seed + float4(0.23f, 0.24f, 0.25f, 0.26f);
        float4 m1 = p.m1, k1 = p.k1, m2 = p.m2, k2 = p.k2;

        for (uint i = 0; i < p.iters; ++i) {
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
        }
        out[tid] = a + b + c + d;
    }

    // =========================================================================
    // B2: FP16 FMA Compute Peak (nonlinear cross-coupled half4 -> v2f16 test)
    //     64 half4 FMAs = 512 FP16 FLOPs per loop iteration per thread
    // =========================================================================
    kernel void bench_fp16_fma(
        device float4 *out [[buffer(0)]],
        constant ComputeParams &p [[buffer(1)]],
        uint tid [[thread_position_in_grid]])
    {
        half4 seed = half4(fract(out[tid]) * 0.25f);
        half4 a = seed + half4(0.11h, 0.12h, 0.13h, 0.14h);
        half4 b = seed + half4(0.15h, 0.16h, 0.17h, 0.18h);
        half4 c = seed + half4(0.19h, 0.20h, 0.21h, 0.22h);
        half4 d = seed + half4(0.23h, 0.24h, 0.25h, 0.26h);
        half4 m1 = half4(p.m1), k1 = half4(p.k1), m2 = half4(p.m2), k2 = half4(p.k2);

        for (uint i = 0; i < p.iters; ++i) {
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
            a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);
            a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);
        }
        out[tid] = float4(a + b + c + d);
    }

    // =========================================================================
    // B3: Global Memory Streaming Copy Bandwidth (4 x float4 = 64 B R + 64 B W)
    // =========================================================================
    kernel void bench_mem_copy(
        const device float4 *src [[buffer(0)]],
        device float4 *dst [[buffer(1)]],
        uint tid [[thread_position_in_grid]])
    {
        uint base = tid * 4u;
        float4 v0 = src[base + 0u];
        float4 v1 = src[base + 1u];
        float4 v2 = src[base + 2u];
        float4 v3 = src[base + 3u];
        dst[base + 0u] = v0;
        dst[base + 1u] = v1;
        dst[base + 2u] = v2;
        dst[base + 3u] = v3;
    }

    // =========================================================================
    // B4 / B5 / B6 / B7: 2D Textured Quad, Separable Glass Blur & Frosted Panel
    // =========================================================================
    struct QuadUniforms {
        float4 rect;      // x, y, w, h in NDC (-1..1)
        float4 tint;      // rgba
        float4 params;    // x=dx, y=dy, z=radius, w=phase
    };

    struct QuadOut {
        float4 position [[position]];
        float2 uv;
        float4 tint;
    };

    vertex QuadOut vs_quad(
        uint vid [[vertex_id]],
        constant QuadUniforms &u [[buffer(0)]])
    {
        const float2 corners[6] = {
            float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, 1.0f),
            float2(1.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)
        };
        float2 c = corners[vid % 6u];
        QuadOut o;
        o.position = float4(u.rect.xy + c * u.rect.zw, 0.0f, 1.0f);
        o.uv = c;
        o.tint = u.tint;
        return o;
    }

    fragment float4 fs_tex_blend(
        QuadOut in [[stage_in]],
        texture2d<float> tex [[texture(0)]],
        sampler samp [[sampler(0)]])
    {
        float4 c = tex.sample(samp, in.uv);
        return float4(c.rgb * in.tint.rgb, in.tint.a);
    }

    fragment float4 fs_blur9(
        QuadOut in [[stage_in]],
        texture2d<float> tex [[texture(0)]],
        sampler samp [[sampler(0)]],
        constant QuadUniforms &u [[buffer(0)]])
    {
        const float w[5] = { 0.22702703f, 0.19459459f, 0.12162162f, 0.05405405f, 0.01621622f };
        float2 stepUV = u.params.xy;
        float4 acc = tex.sample(samp, in.uv) * w[0];
        for (int i = 1; i < 5; ++i) {
            float2 off = stepUV * float(i);
            acc += tex.sample(samp, in.uv + off) * w[i];
            acc += tex.sample(samp, in.uv - off) * w[i];
        }
        return float4(acc.rgb, 1.0f);
    }

    fragment float4 fs_frosted_panel(
        QuadOut in [[stage_in]],
        texture2d<float> backdrop [[texture(0)]],
        texture2d<float> content [[texture(1)]],
        sampler samp [[sampler(0)]],
        constant QuadUniforms &u [[buffer(0)]])
    {
        float2 p = abs(in.uv - 0.5f) - float2(0.46f, 0.46f);
        float d = length(max(p, 0.0f)) - 0.03f;
        float mask = 1.0f - smoothstep(-0.006f, 0.006f, d);
        float4 bg = backdrop.sample(samp, in.uv);
        float4 fg = content.sample(samp, in.uv);
        float3 glass = mix(bg.rgb, fg.rgb, 0.42f) + in.tint.rgb * 0.12f;
        float rim = smoothstep(0.012f, 0.0f, abs(d)) * 0.25f;
        return float4(glass + rim, mask * in.tint.a);
    }

    // =========================================================================
    // B8: 3D Lit Geometry Stress (Vertex Transform + Blinn-Phong + Depth32F)
    // =========================================================================
    struct MeshVertex {
        float4 pos;
        float4 nrm;
    };

    struct MeshUniforms {
        float4x4 mvp;
        float4 lightDir;
        float4 baseColor;
    };

    struct MeshOut {
        float4 position [[position]];
        float3 normal;
        float3 color;
    };

    vertex MeshOut vs_mesh(
        uint vid [[vertex_id]],
        const device MeshVertex *verts [[buffer(0)]],
        constant MeshUniforms &u [[buffer(1)]])
    {
        MeshVertex v = verts[vid];
        MeshOut o;
        o.position = u.mvp * float4(v.pos.xyz, 1.0f);
        o.normal = v.nrm.xyz;
        o.color = mix(u.baseColor.rgb, float3(0.25f, 0.72f, 0.98f), v.pos.w);
        return o;
    }

    fragment float4 fs_mesh(
        MeshOut in [[stage_in]],
        constant MeshUniforms &u [[buffer(1)]])
    {
        float3 N = normalize(in.normal);
        float3 L = normalize(u.lightDir.xyz);
        float3 V = float3(0.0f, 0.0f, 1.0f);
        float3 H = normalize(L + V);
        float diff = max(dot(N, L), 0.0f);
        float spec = pow(max(dot(N, H), 0.0f), 24.0f) * 0.45f;
        float3 col = in.color * (0.18f + 0.82f * diff) + float3(spec);
        return float4(col, 1.0f);
    }
    """
}

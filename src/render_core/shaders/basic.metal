#include <metal_stdlib>
using namespace metal;

struct VertexIn {
    float4 position [[attribute(0)]];
    float4 color    [[attribute(1)]];
    float2 texcoord [[attribute(2)]];
};

struct VertexOut {
    float4 position [[position]];
    float4 color;
    float2 texcoord;
};

vertex VertexOut vertex_main(VertexIn in [[stage_in]]) {
    VertexOut out;
    out.position = in.position;
    out.color = in.color;
    out.texcoord = in.texcoord;
    return out;
}

fragment float4 fragment_main(
    VertexOut in [[stage_in]],
    texture2d<float> tex0 [[texture(0)]],
    sampler smp0 [[sampler(0)]]) {
    float4 tex_color = tex0.sample(smp0, in.texcoord);
    return in.color * tex_color;
}

// ---- D3D9 fixed-function pipeline (x86 D3D9 bridge, Phase 2) --------------------------
//
// Mirrors the reference rasterizer (d3d9_softraster.cpp) so a GPU frame and a
// MACKY_DUMP_FRAMES capture of the same frame match: D3D9 pixel centres on integer
// coordinates, the texture stage cascade (D3DTOP_* / D3DTA_*), alpha test on the 0..255
// alpha. Lighting, fog, specular add and user clip planes are not applied by either path yet.

constant bool kPretransformed [[function_constant(0)]];
constant bool kHasColor0 [[function_constant(1)]];
constant bool kHasColor1 [[function_constant(2)]];
constant bool kHasTex0 [[function_constant(3)]];
constant bool kHasTex1 [[function_constant(4)]];
constant bool kHasTex2 [[function_constant(5)]];
constant bool kHasTex3 [[function_constant(6)]];

struct FFVertexIn {
    float4 position [[attribute(0)]];
    float4 color0 [[attribute(1), function_constant(kHasColor0)]];
    float4 color1 [[attribute(2), function_constant(kHasColor1)]];
    float4 tex0 [[attribute(3), function_constant(kHasTex0)]];
    float4 tex1 [[attribute(4), function_constant(kHasTex1)]];
    float4 tex2 [[attribute(5), function_constant(kHasTex2)]];
    float4 tex3 [[attribute(6), function_constant(kHasTex3)]];
};

struct FFVaryings {
    float4 position [[position]];
    float4 color0;
    float4 color1;
    float4 tex0;
    float4 tex1;
    float4 tex2;
    float4 tex3;
};

struct FFVertexUniforms {
    float4x4 wvp;          // D3D row-major bytes: m * v == v * M (row vector)
    float4 target_size;    // w, h, 1/w, 1/h
    float4 viewport_size;  // w, h, 1/w, 1/h
    float4 default_diffuse;
};

vertex FFVaryings ff_vertex(FFVertexIn in [[stage_in]], constant FFVertexUniforms& u [[buffer(20)]]) {
    FFVaryings o;
    if (kPretransformed) {
        // POSITIONT: screen pixels with D3D9 centres on integers (Metal: +0.5), z as given,
        // perspective from RHW. The bridge sets a full-target viewport with depth 0..1.
        const float rhw = in.position.w;
        const float w = rhw != 0.0f ? 1.0f / rhw : 1.0f;
        const float2 ndc = float2((in.position.x + 0.5f) * u.target_size.z * 2.0f - 1.0f,
                                  1.0f - (in.position.y + 0.5f) * u.target_size.w * 2.0f);
        o.position = float4(ndc * w, in.position.z * w, w);
    } else {
        float4 p = u.wvp * float4(in.position.xyz, 1.0f);
        // Half-pixel: D3D9 samples pixel centres at integer window coordinates.
        p.x += p.w * u.viewport_size.z;
        p.y -= p.w * u.viewport_size.w;
        o.position = p;
    }
    o.color0 = kHasColor0 ? in.color0 : (kPretransformed ? float4(1.0f) : u.default_diffuse);
    o.color1 = kHasColor1 ? in.color1 : float4(0.0f, 0.0f, 0.0f, 1.0f);
    o.tex0 = kHasTex0 ? in.tex0 : float4(0.0f, 0.0f, 0.0f, 1.0f);
    o.tex1 = kHasTex1 ? in.tex1 : float4(0.0f, 0.0f, 0.0f, 1.0f);
    o.tex2 = kHasTex2 ? in.tex2 : float4(0.0f, 0.0f, 0.0f, 1.0f);
    o.tex3 = kHasTex3 ? in.tex3 : float4(0.0f, 0.0f, 0.0f, 1.0f);
    return o;
}

struct FFStage {
    uint4 color; // op, arg1, arg2, arg0
    uint4 alpha; // op, arg1, arg2, arg0
    uint4 misc;  // result_arg, texcoord_index, has_texture, -
};

struct FFFragmentUniforms {
    FFStage stages[4];
    float4 tfactor;
    uint4 alpha_test; // enable, func, ref, stage_count
};

static float4 ff_arg(uint arg, float4 diffuse, float4 specular, float4 current, float4 tex, float4 tfactor, float4 temp) {
    float4 v;
    switch (arg & 0xFu) {
        case 0: v = diffuse; break;
        case 1: v = current; break;
        case 2: v = tex; break;
        case 3: v = tfactor; break;
        case 4: v = specular; break;
        case 5: v = temp; break;
        default: v = float4(1.0f); break;
    }
    if (arg & 0x10u) v = 1.0f - v;      // D3DTA_COMPLEMENT
    if (arg & 0x20u) v = float4(v.w);   // D3DTA_ALPHAREPLICATE
    return v;
}

static float4 ff_op(uint op, float4 a1, float4 a2, float4 a0, float4 diffuse, float4 tex, float4 tfactor, float4 current) {
    switch (op) {
        case 2: return a1;                                   // SELECTARG1
        case 3: return a2;                                   // SELECTARG2
        case 4: return a1 * a2;                              // MODULATE
        case 5: return 2.0f * a1 * a2;                       // MODULATE2X
        case 6: return 4.0f * a1 * a2;                       // MODULATE4X
        case 7: return a1 + a2;                              // ADD
        case 8: return a1 + a2 - 0.5f;                       // ADDSIGNED
        case 9: return 2.0f * (a1 + a2 - 0.5f);              // ADDSIGNED2X
        case 10: return a1 - a2;                             // SUBTRACT
        case 11: return a1 + a2 - a1 * a2;                   // ADDSMOOTH
        case 12: return mix(a2, a1, diffuse.w);              // BLENDDIFFUSEALPHA
        case 13: return mix(a2, a1, tex.w);                  // BLENDTEXTUREALPHA
        case 14: return mix(a2, a1, tfactor.w);              // BLENDFACTORALPHA
        case 15: return a1 + a2 * (1.0f - tex.w);            // BLENDTEXTUREALPHAPM
        case 16: return mix(a2, a1, current.w);              // BLENDCURRENTALPHA
        case 24: return float4(saturate(4.0f * dot(a1.xyz - 0.5f, a2.xyz - 0.5f))); // DOTPRODUCT3
        case 25: return a1 * a2 + a0;                        // MULTIPLYADD
        case 26: return a0 * a1 + (1.0f - a0) * a2;          // LERP
        default: return a1;
    }
}

static bool ff_compare(uint func, float a, float ref) {
    switch (func) {
        case 1: return false;
        case 2: return a < ref;
        case 3: return a == ref;
        case 4: return a <= ref;
        case 5: return a > ref;
        case 6: return a != ref;
        case 7: return a >= ref;
        default: return true;
    }
}

static float4 ff_texcoord(FFVaryings in, uint index) {
    switch (index) {
        case 1: return in.tex1;
        case 2: return in.tex2;
        case 3: return in.tex3;
        default: return in.tex0;
    }
}

fragment float4 ff_fragment(
    FFVaryings in [[stage_in]],
    constant FFFragmentUniforms& u [[buffer(20)]],
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
    texture2d<float> t2 [[texture(2)]], texture2d<float> t3 [[texture(3)]],
    sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]],
    sampler s2 [[sampler(2)]], sampler s3 [[sampler(3)]]) {
    const float4 diffuse = in.color0, specular = in.color1;
    float4 current = diffuse, temp = float4(0.0f, 0.0f, 0.0f, 1.0f);
    const uint stage_count = min(u.alpha_test.w, 4u);
    for (uint stage = 0; stage < stage_count; ++stage) {
        const FFStage st = u.stages[stage];
        float4 tex = float4(1.0f);
        if (st.misc.z != 0) {
            const float2 uv = ff_texcoord(in, st.misc.y).xy;
            switch (stage) {
                case 0: tex = t0.sample(s0, uv); break;
                case 1: tex = t1.sample(s1, uv); break;
                case 2: tex = t2.sample(s2, uv); break;
                default: tex = t3.sample(s3, uv); break;
            }
        }
        const float4 c1 = ff_arg(st.color.y, diffuse, specular, current, tex, u.tfactor, temp);
        const float4 c2 = ff_arg(st.color.z, diffuse, specular, current, tex, u.tfactor, temp);
        const float4 c0 = ff_arg(st.color.w, diffuse, specular, current, tex, u.tfactor, temp);
        const float4 a1 = ff_arg(st.alpha.y, diffuse, specular, current, tex, u.tfactor, temp);
        const float4 a2 = ff_arg(st.alpha.z, diffuse, specular, current, tex, u.tfactor, temp);
        const float4 a0 = ff_arg(st.alpha.w, diffuse, specular, current, tex, u.tfactor, temp);
        float4 out;
        out.xyz = ff_op(st.color.x, c1, c2, c0, diffuse, tex, u.tfactor, current).xyz;
        const uint aop = st.alpha.x;
        out.w = (aop <= 1u) ? current.w : ff_op(aop, a1, a2, a0, diffuse, tex, u.tfactor, current).w;
        if (st.color.x == 24u) out.w = out.x;
        out = saturate(out);
        if (st.misc.x == 5u) temp = out; else current = out; // RESULTARG: D3DTA_TEMP / CURRENT
    }
    if (u.alpha_test.x != 0 && !ff_compare(u.alpha_test.y, round(current.w * 255.0f), float(u.alpha_test.z))) {
        discard_fragment();
    }
    return current;
}

// ---- D3D9 Clear (scissored full-screen triangle; colour and/or depth) ------------------

struct ClearVaryings {
    float4 position [[position]];
};

struct ClearUniforms {
    float4 color;
    float4 depth; // x = z
};

struct ClearOut {
    float4 color [[color(0)]];
    float depth [[depth(any)]];
};

vertex ClearVaryings clear_vertex(uint vid [[vertex_id]]) {
    const float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? 3.0f : -1.0f);
    ClearVaryings o;
    o.position = float4(p, 0.0f, 1.0f);
    return o;
}

fragment ClearOut clear_fragment(ClearVaryings in [[stage_in]], constant ClearUniforms& u [[buffer(0)]]) {
    ClearOut o;
    o.color = u.color;
    o.depth = u.depth.x;
    return o;
}

// ---- Direct presentation: a render target drawn into the CAMetalLayer drawable --------------
// (MetalBackend::PresentRenderTargetToLayer). Full-screen triangle; uv (0,0) = top-left texel,
// the sampler (nearest at 1:1, linear when the drawable is scaled) is picked on the host.

struct PresentVaryings {
    float4 position [[position]];
    float2 uv;
};

vertex PresentVaryings present_vertex(uint vid [[vertex_id]]) {
    const float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? 3.0f : -1.0f);
    PresentVaryings o;
    o.position = float4(p, 0.0f, 1.0f);
    o.uv = float2(p.x * 0.5f + 0.5f, 0.5f - p.y * 0.5f);
    return o;
}

fragment float4 present_fragment(PresentVaryings in [[stage_in]], texture2d<float> src [[texture(0)]],
                                 sampler smp [[sampler(0)]]) {
    return float4(src.sample(smp, in.uv).rgb, 1.0f);
}

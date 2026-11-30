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
// alpha. Fixed-function lighting (up to 8 D3DLIGHT9), the specular add and points / point
// sprites run here only: the reference rasterizer does not do them yet. Fog (vertex and table)
// and the 6 user clip planes ([[clip_distance]]) run here only too.

constant bool kPretransformed [[function_constant(0)]];
constant bool kHasColor0 [[function_constant(1)]];
constant bool kHasColor1 [[function_constant(2)]];
constant bool kHasTex0 [[function_constant(3)]];
constant bool kHasTex1 [[function_constant(4)]];
constant bool kHasTex2 [[function_constant(5)]];
constant bool kHasTex3 [[function_constant(6)]];
constant bool kHasNormal [[function_constant(7)]];
constant bool kHasPointSize [[function_constant(8)]];
constant bool kPoints [[function_constant(9)]];   // D3DPT_POINTLIST: writes [[point_size]]
constant bool kLighting [[function_constant(10)]]; // D3DRS_LIGHTING with untransformed vertices

struct FFVertexIn {
    float4 position [[attribute(0)]];
    float4 color0 [[attribute(1), function_constant(kHasColor0)]];
    float4 color1 [[attribute(2), function_constant(kHasColor1)]];
    float4 tex0 [[attribute(3), function_constant(kHasTex0)]];
    float4 tex1 [[attribute(4), function_constant(kHasTex1)]];
    float4 tex2 [[attribute(5), function_constant(kHasTex2)]];
    float4 tex3 [[attribute(6), function_constant(kHasTex3)]];
    float4 normal [[attribute(7), function_constant(kHasNormal)]];
    float psize [[attribute(8), function_constant(kHasPointSize)]];
};

struct FFVaryings {
    float4 position [[position]];
    float4 color0;
    float4 color1;
    float4 tex0;
    float4 tex1;
    float4 tex2;
    float4 tex3;
    float fog;   // vertex fog factor (1 = no fog)
    float fog_w; // clip w: eye-relative depth for w-based table fog
};

// Vertex output: the varyings plus the point size (read by the rasterizer for point lists only).
struct FFVertexOut {
    float4 position [[position]];
    float4 color0;
    float4 color1;
    float4 tex0;
    float4 tex1;
    float4 tex2;
    float4 tex3;
    float fog;
    float fog_w;
    float point_size [[point_size]];
    float clip_distance [[clip_distance]] [6];
};

struct FFVertexUniforms {
    float4x4 wvp;          // D3D row-major bytes: m * v == v * M (row vector)
    float4 target_size;    // w, h, 1/w, 1/h
    float4 viewport_size;  // w, h, 1/w, 1/h
    float4 default_diffuse;
    float4 point;          // size, min, max, scale enable
    float4 point_scale;    // A, B, C, viewport height
    float4x4 world_view;   // camera space (lighting, point scale, vertex fog)
    float4 fog;            // FOGSTART, FOGEND, FOGDENSITY, -
    uint4 fog_mode;        // fog enable, FOGTABLEMODE, FOGVERTEXMODE, RANGEFOGENABLE
    float4 clip[6];        // user clip planes, already moved from world to object space
    uint4 clip_enable;     // D3DRS_CLIPPLANEENABLE, -, -, -
    // Texture coordinates of stage s (D3DTSS_TEXCOORDINDEX / TEXTURETRANSFORMFLAGS, D3DTS_TEXTUREs).
    float4x4 tex_matrix[4]; // D3D row-major bytes, like wvp
    uint4 tex_stage[4];     // source set (low word), D3DTSS_TCI_* >> 16, TTFF, source set components (0 = absent)
    float4x4 normal_matrix; // inverse transpose of WORLD * VIEW (camera-space normals for texgen)
};

// D3D9 fog factor (1 = no fog) for D3DFOGMODE EXP 1, EXP2 2, LINEAR 3 at depth d ("Fog
// Formulas", Direct3D 9). p: start, end, density.
static float ff_fog_factor(uint mode, float d, float4 p) {
    switch (mode) {
        case 1: return exp(-(p.z * d));
        case 2: return exp(-(p.z * d) * (p.z * d));
        case 3: return p.y != p.x ? (p.y - d) / (p.y - p.x) : 1.0f;
        default: return 1.0f;
    }
}

// One light, already in camera space (positions by VIEW, directions by VIEW's 3x3).
struct FFLight {
    float4 diffuse, specular, ambient;
    float4 position;   // xyz
    float4 direction;  // xyz, normalized, pointing where the light shines
    float4 atten;      // range, attenuation0, attenuation1, attenuation2
    float4 spot;       // falloff, cos(theta / 2), cos(phi / 2), type (1 point, 2 spot, 3 directional)
};

struct FFLighting {
    float4x4 normal_matrix;  // inverse transpose of WORLD * VIEW (upper 3x3)
    float4 mat_diffuse, mat_ambient, mat_specular, mat_emissive;
    float4 global_ambient;   // D3DRS_AMBIENT
    uint4 sources;           // diffuse, specular, ambient, emissive (D3DMCS_*; COLORVERTEX off = MATERIAL)
    uint4 flags;             // light count, specular enable, local viewer, normalize normals
    float4 power;            // x = D3DMATERIAL9.Power
    FFLight lights[8];
};

// D3DMCS_*: the material colour, or the vertex diffuse / specular when the vertex has it.
static float4 ff_material_color(uint source, float4 material, float4 c0, float4 c1) {
    if (source == 1u && kHasColor0) return c0;
    if (source == 2u && kHasColor1) return c1;
    return material;
}

vertex FFVertexOut ff_vertex(FFVertexIn in [[stage_in]], constant FFVertexUniforms& u [[buffer(20)]],
                             constant FFLighting& lit [[buffer(21), function_constant(kLighting)]]) {
    FFVertexOut o;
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
    if (kLighting) {
        // D3D9 lighting, camera space: Emissive + Ambient * (GlobalAmbient + sum Atten*Spot*La)
        // + sum Atten*Spot*max(N.L, 0)*Ld*Diffuse; specular sum Atten*Spot*(N.H)^P*Ls*Specular.
        const float4 c0 = kHasColor0 ? in.color0 : float4(1.0f);
        const float4 c1 = kHasColor1 ? in.color1 : float4(0.0f);
        const float4 md = ff_material_color(lit.sources.x, lit.mat_diffuse, c0, c1);
        const float4 ms = ff_material_color(lit.sources.y, lit.mat_specular, c0, c1);
        const float4 ma = ff_material_color(lit.sources.z, lit.mat_ambient, c0, c1);
        const float4 me = ff_material_color(lit.sources.w, lit.mat_emissive, c0, c1);
        const float3 vp = (u.world_view * float4(in.position.xyz, 1.0f)).xyz;
        float3 n = kHasNormal ? (lit.normal_matrix * float4(in.normal.xyz, 0.0f)).xyz : float3(0.0f);
        if (lit.flags.w != 0u && kHasNormal) n = normalize(n);
        // LOCALVIEWER: towards the camera at the origin; otherwise an infinite viewer on -z
        // (the limit of the local direction; D3D9 camera space looks down +z).
        const float3 to_eye = lit.flags.z != 0u ? normalize(-vp) : float3(0.0f, 0.0f, -1.0f);
        float3 amb = float3(0.0f), dif = float3(0.0f), spe = float3(0.0f);
        const uint count = min(lit.flags.x, 8u);
        for (uint i = 0; i < count; ++i) {
            const FFLight L = lit.lights[i];
            const uint type = uint(L.spot.w);
            float3 ldir;
            float att = 1.0f;
            if (type == 3u) {
                ldir = -L.direction.xyz;
            } else {
                const float3 d = L.position.xyz - vp;
                const float dist = length(d);
                if (dist > L.atten.x) continue; // beyond Range: no contribution at all
                ldir = dist > 0.0f ? d / dist : float3(0.0f);
                att = 1.0f / (L.atten.y + L.atten.z * dist + L.atten.w * dist * dist);
                if (type == 2u) {
                    const float rho = dot(-L.direction.xyz, ldir);
                    if (rho <= L.spot.z) continue;
                    if (rho <= L.spot.y) att *= powr((rho - L.spot.z) / (L.spot.y - L.spot.z), L.spot.x);
                }
            }
            amb += att * L.ambient.rgb;
            const float ndl = dot(n, ldir);
            if (ndl > 0.0f) {
                dif += att * ndl * L.diffuse.rgb;
                if (lit.flags.y != 0u) {
                    const float ndh = max(dot(n, normalize(to_eye + ldir)), 0.0f);
                    spe += att * powr(ndh, lit.power.x) * L.specular.rgb;
                }
            }
        }
        const float3 rgb = me.rgb + ma.rgb * (lit.global_ambient.rgb + amb) + md.rgb * dif;
        o.color0 = float4(saturate(rgb), md.a);
        o.color1 = float4(saturate(ms.rgb * spe), kHasColor1 ? in.color1.a : 1.0f);
    }
    // Texture coordinates: varying texN is what texture stage N samples (the fixed-function
    // pipeline processes coordinates per stage, so a ps_1_x..2_x t# input N gets stage N's too).
    {
        const float4 src[4] = {kHasTex0 ? in.tex0 : float4(0.0f, 0.0f, 0.0f, 1.0f),
                               kHasTex1 ? in.tex1 : float4(0.0f, 0.0f, 0.0f, 1.0f),
                               kHasTex2 ? in.tex2 : float4(0.0f, 0.0f, 0.0f, 1.0f),
                               kHasTex3 ? in.tex3 : float4(0.0f, 0.0f, 0.0f, 1.0f)};
        float3 cam_pos = float3(0.0f), cam_n = float3(0.0f);
        if (!kPretransformed) {
            cam_pos = (u.world_view * float4(in.position.xyz, 1.0f)).xyz;
            if (kHasNormal) {
                cam_n = (u.normal_matrix * float4(in.normal.xyz, 0.0f)).xyz;
                if (dot(cam_n, cam_n) > 0.0f) cam_n = normalize(cam_n);
            }
        }
        float4 tc[4];
        for (uint s = 0; s < 4u; ++s) {
            const uint4 ts = u.tex_stage[s];
            float4 t;
            if (kPretransformed || ts.y == 0u) {
                // D3DTSS_TCI_PASSTHRU: the vertex's set (low word). Fewer than 4 components are
                // padded with 1 in the first missing one, then 0: (u, 1, 0, 0), (u, v, 1, 0),
                // (u, v, w, 1), so row 3 of a texture matrix translates 2D coordinates.
                const uint set = ts.x;
                t = set < 4u ? src[set] : float4(0.0f, 0.0f, 0.0f, 1.0f);
                if (ts.w == 1u) t = float4(t.x, 1.0f, 0.0f, 0.0f);
                else if (ts.w == 2u) t = float4(t.xy, 1.0f, 0.0f);
                else if (ts.w == 3u) t = float4(t.xyz, 1.0f);
            } else if (ts.y == 1u) {
                t = float4(cam_n, 0.0f);                                  // CAMERASPACENORMAL
            } else if (ts.y == 2u) {
                t = float4(cam_pos, 1.0f);                                // CAMERASPACEPOSITION
            } else {
                const float3 e = dot(cam_pos, cam_pos) > 0.0f ? normalize(cam_pos) : float3(0.0f, 0.0f, 1.0f);
                t = float4(reflect(e, cam_n), 0.0f);                      // CAMERASPACEREFLECTIONVECTOR
            }
            // D3DTSS_TEXTURETRANSFORMFLAGS: COUNTn multiplies by D3DTS_TEXTUREs (row vector, like
            // wvp); POSITIONT vertices skip it. PROJECTED: the first coordinates are divided by
            // the last one (COUNTn's n-th) per pixel: it moves to w and the fragment divides.
            const uint count = ts.z & 0xFFu;
            if (!kPretransformed && count != 0u) {
                t = u.tex_matrix[s] * t;
                if ((ts.z & 0x100u) != 0u && count >= 2u && count <= 4u) {
                    const float q = t[count - 1u];
                    if (count < 4u) t[count - 1u] = 0.0f;
                    t.w = q;
                }
            }
            tc[s] = t;
        }
        o.tex0 = tc[0]; o.tex1 = tc[1]; o.tex2 = tc[2]; o.tex3 = tc[3];
    }
    o.point_size = 1.0f;
    if (kPoints) {
        // D3D9 point size: PSIZE or D3DRS_POINTSIZE; with POINTSCALEENABLE (untransformed only)
        // Size = ViewportHeight * Si * sqrt(1 / (A + B*De + C*De^2)), De = eye distance. Clamped
        // to [POINTSIZE_MIN, POINTSIZE_MAX].
        float size = kHasPointSize ? in.psize : u.point.x;
        if (u.point.w != 0.0f && !kPretransformed) {
            const float de = length((u.world_view * float4(in.position.xyz, 1.0f)).xyz);
            size = u.point_scale.w * size * sqrt(1.0f / (u.point_scale.x + u.point_scale.y * de + u.point_scale.z * de * de));
        }
        o.point_size = clamp(size, u.point.y, u.point.z);
    }
    // Vertex fog (D3DRS_FOGTABLEMODE NONE): FOGVERTEXMODE on the camera-space z, or the eye
    // distance with RANGEFOGENABLE. POSITIONT vertices, and FOGVERTEXMODE NONE, carry the factor
    // in the specular alpha (the fixed-function "fog coordinate"). Table fog is per pixel.
    o.fog = 1.0f;
    if (u.fog_mode.x != 0u && u.fog_mode.y == 0u) {
        if (kPretransformed || u.fog_mode.z == 0u) {
            o.fog = o.color1.w;
        } else {
            const float3 eye = (u.world_view * float4(in.position.xyz, 1.0f)).xyz;
            o.fog = ff_fog_factor(u.fog_mode.z, u.fog_mode.w != 0u ? length(eye) : eye.z, u.fog);
        }
    }
    o.fog_w = o.position.w;
    // User clip planes (world space for the fixed-function pipeline, IDirect3DDevice9::
    // SetClipPlane); POSITIONT vertices are not clipped. Disabled planes keep everything.
    for (uint p = 0; p < 6u; ++p) {
        o.clip_distance[p] = (!kPretransformed && ((u.clip_enable.x >> p) & 1u) != 0u)
                                 ? dot(u.clip[p], float4(in.position.xyz, 1.0f)) : 1.0f;
    }
    return o;
}

struct FFStage {
    uint4 color; // op, arg1, arg2, arg0
    uint4 alpha; // op, arg1, arg2, arg0
    uint4 misc;  // result_arg, -, has_texture, projected (D3DTTFF_PROJECTED: uv = tex.xy / tex.w)
};

struct FFFragmentUniforms {
    FFStage stages[4];
    float4 tfactor;
    uint4 alpha_test; // enable, func, ref, stage_count
    uint4 misc;       // specular add (D3DRS_SPECULARENABLE), point sprite (texcoords = point coord), -, -
    float4 fog_color; // D3DRS_FOGCOLOR rgb
    float4 fog_params; // FOGSTART, FOGEND, FOGDENSITY, -
    uint4 fog_mode;   // enable, FOGTABLEMODE, w-fog (depth = clip w, else z), -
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

// Stage `stage`'s coordinates (already selected and transformed by ff_vertex).
static float4 ff_texcoord(FFVaryings in, uint stage, bool sprite, float2 point_coord) {
    if (sprite) return float4(point_coord, 0.0f, 1.0f); // D3DRS_POINTSPRITEENABLE: every stage
    switch (stage) {
        case 1: return in.tex1;
        case 2: return in.tex2;
        case 3: return in.tex3;
        default: return in.tex0;
    }
}

fragment float4 ff_fragment(
    FFVaryings in [[stage_in]],
    float2 point_coord [[point_coord]],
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
            const float4 tc = ff_texcoord(in, stage, u.misc.y != 0u, point_coord);
            const float2 uv = (st.misc.w != 0u && u.misc.y == 0u && tc.w != 0.0f) ? tc.xy / tc.w : tc.xy;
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
    // D3DRS_SPECULARENABLE: the specular colour is added after the texture stages (alpha kept).
    if (u.misc.x != 0u) current.rgb = saturate(current.rgb + specular.rgb);
    // D3DRS_FOGENABLE: table fog from the pixel depth (eye w, or the z buffer value), else the
    // interpolated vertex factor; blended into rgb with D3DRS_FOGCOLOR.
    if (u.fog_mode.x != 0u) {
        const float fd = u.fog_mode.z != 0u ? in.fog_w : in.position.z;
        const float f = u.fog_mode.y != 0u ? ff_fog_factor(u.fog_mode.y, fd, u.fog_params) : in.fog;
        current.rgb = mix(u.fog_color.rgb, current.rgb, saturate(f));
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

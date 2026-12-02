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
constant bool kHasTex4 [[function_constant(7)]];
constant bool kHasTex5 [[function_constant(8)]];
constant bool kHasTex6 [[function_constant(9)]];
constant bool kHasTex7 [[function_constant(10)]];
constant bool kHasNormal [[function_constant(11)]];
constant bool kHasPointSize [[function_constant(12)]];
constant bool kHasBlendWeight [[function_constant(13)]];
constant bool kHasBlendIndices [[function_constant(14)]];
constant bool kHasPosition1 [[function_constant(15)]];
constant bool kHasNormal1 [[function_constant(16)]];
constant bool kPoints [[function_constant(17)]];      // D3DPT_POINTLIST: writes [[point_size]]
constant bool kLighting [[function_constant(18)]];    // D3DRS_LIGHTING with untransformed vertices
constant bool kTexGen [[function_constant(19)]];      // some output texcoord has texgen or a texture transform
constant bool kVertexBlend [[function_constant(20)]]; // D3DRS_VERTEXBLEND 1..3 weights (or indexed, 0 weights)
constant bool kIndexedBlend [[function_constant(21)]]; // D3DRS_INDEXEDVERTEXBLENDENABLE: matrices by BLENDINDICES
constant bool kTween [[function_constant(22)]];       // D3DVBF_TWEENING: lerp POSITION0/1 and NORMAL0/1
constant bool kBlendUniforms = kVertexBlend || kTween;

struct FFVertexIn {
    float4 position [[attribute(0)]];
    float4 color0 [[attribute(1), function_constant(kHasColor0)]];
    float4 color1 [[attribute(2), function_constant(kHasColor1)]];
    float4 tex0 [[attribute(3), function_constant(kHasTex0)]];
    float4 tex1 [[attribute(4), function_constant(kHasTex1)]];
    float4 tex2 [[attribute(5), function_constant(kHasTex2)]];
    float4 tex3 [[attribute(6), function_constant(kHasTex3)]];
    float4 tex4 [[attribute(7), function_constant(kHasTex4)]];
    float4 tex5 [[attribute(8), function_constant(kHasTex5)]];
    float4 tex6 [[attribute(9), function_constant(kHasTex6)]];
    float4 tex7 [[attribute(10), function_constant(kHasTex7)]];
    float4 normal [[attribute(11), function_constant(kHasNormal)]];
    float psize [[attribute(12), function_constant(kHasPointSize)]];
    float4 blend_weight [[attribute(13), function_constant(kHasBlendWeight)]];
    float4 blend_indices [[attribute(14), function_constant(kHasBlendIndices)]];
    float4 position1 [[attribute(15), function_constant(kHasPosition1)]];
    float4 normal1 [[attribute(16), function_constant(kHasNormal1)]];
};

// tex0..tex7 are the output texcoords (= texture stages), the names a translated pixel shader's
// MackyPsIn reads as t0..t7.
struct FFVaryings {
    float4 position [[position]];
    float4 color0;
    float4 color1;
    float4 tex0;
    float4 tex1;
    float4 tex2;
    float4 tex3;
    float4 tex4;
    float4 tex5;
    float4 tex6;
    float4 tex7;
    float fog;   // vertex fog factor (1 = no fog)
    float fog_w; // clip w: eye-relative depth for w-based table fog
};

// D3DRS_SHADEMODE = D3DSHADE_FLAT: same layout, colours not interpolated (first vertex of the triangle).
struct FFVaryingsFlat {
    float4 position [[position]];
    float4 color0 [[flat]];
    float4 color1 [[flat]];
    float4 tex0;
    float4 tex1;
    float4 tex2;
    float4 tex3;
    float4 tex4;
    float4 tex5;
    float4 tex6;
    float4 tex7;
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
    float4 tex4;
    float4 tex5;
    float4 tex6;
    float4 tex7;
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
    float4x4 world_view;   // camera space (lighting, point scale, vertex fog, texgen)
    float4 fog;            // FOGSTART, FOGEND, FOGDENSITY, -
    uint4 fog_mode;        // fog enable, FOGTABLEMODE, FOGVERTEXMODE, RANGEFOGENABLE
    float4 clip[6];        // user clip planes, already moved from world to object space
    uint4 clip_enable;     // D3DRS_CLIPPLANEENABLE, -, -, -
    uint4 tc_index[2];     // input set of output texcoords 0..7 (D3DTSS_TEXCOORDINDEX low word)
};

// One output texcoord with texgen / texture transform (kTexGen).
struct FFTexCoordGen {
    float4x4 m;  // D3DTS_TEXTUREn (row-major bytes, row-vector maths)
    uint4 cfg;   // gen (D3DTSS_TCI_* >> 16), D3DTTFF flags, input components (1..4), -
};

struct FFTexGenUniforms {
    float4x4 normal_matrix; // inverse transpose of WORLD * VIEW (upper 3x3)
    uint4 flags;            // NORMALIZENORMALS, LOCALVIEWER, -, -
    FFTexCoordGen tc[8];
};

// Vertex blending (kVertexBlend): camera space per matrix, then the projection.
struct FFBlendUniforms {
    float4x4 world_view[4];
    float4x4 normal_matrix[4];
    float4x4 proj;
    uint4 count;            // matrices (1..4), indexed matrices N (identity at N), -, -
    float4 misc;            // tween factor, BLENDINDICES scale (255 for normalized formats), -, -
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

// D3DTSS_TCI_* texgen in camera space (Direct3D 9 "Texture Coordinate Processing"; the
// reflection / sphere-map formulas as DXVK and wined3d compute them). Result: (x, y, z, 1).
static float4 ff_texgen(uint gen, float3 cam_pos, float3 cam_n, bool local_viewer) {
    const float3 incident = local_viewer ? normalize(cam_pos) : float3(0.0f, 0.0f, 1.0f);
    switch (gen) {
        case 1: return float4(cam_n, 1.0f);   // CAMERASPACENORMAL
        case 2: return float4(cam_pos, 1.0f); // CAMERASPACEPOSITION
        case 3: return float4(reflect(incident, cam_n), 1.0f); // CAMERASPACEREFLECTIONVECTOR
        case 4: {                             // SPHEREMAP
            const float3 r = reflect(incident, cam_n);
            const float m = 2.0f * length(float3(r.x, r.y, r.z + 1.0f));
            return m != 0.0f ? float4(r.x / m + 0.5f, r.y / m + 0.5f, 0.0f, 1.0f) : float4(0.5f, 0.5f, 0.0f, 1.0f);
        }
        default: return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
}

vertex FFVertexOut ff_vertex(FFVertexIn in [[stage_in]], constant FFVertexUniforms& u [[buffer(20)]],
                             constant FFLighting& lit [[buffer(21), function_constant(kLighting)]],
                             constant FFTexGenUniforms& tg [[buffer(22), function_constant(kTexGen)]],
                             constant FFBlendUniforms& vb [[buffer(23), function_constant(kBlendUniforms)]],
                             // kIndexedBlend: world * view for WORLDMATRIX(0..N), identity at N,
                             // then the N + 1 normal matrices.
                             constant float4x4* ibm [[buffer(24), function_constant(kIndexedBlend)]]) {
    FFVertexOut o;
    // Camera-space position and normal (untransformed vertices): lighting, point scale, vertex
    // fog and texgen read them. Vertex blending computes them as the weighted sum over WORLD..
    // WORLD3 ("Geometry Blending", Direct3D 9): the last weight is 1 - the others.
    float3 cam_pos = float3(0.0f), cam_n = float3(0.0f);
    float4 obj_pos = float4(in.position.xyz, 1.0f);
    float3 obj_n = kHasNormal ? in.normal.xyz : float3(0.0f);
    if (kTween && !kPretransformed) {
        // D3DVBF_TWEENING ("Vertex Tweening", Direct3D 9): V = V0 + (V1 - V0) * D3DRS_TWEENFACTOR
        // for the position and the normal; then the WORLD matrix as usual.
        const float t = vb.misc.x;
        if (kHasPosition1) obj_pos.xyz = mix(obj_pos.xyz, in.position1.xyz, t);
        if (kHasNormal && kHasNormal1) obj_n = mix(obj_n, in.normal1.xyz, t);
    }
    if (kPretransformed) {
        // POSITIONT: screen pixels with D3D9 centres on integers (Metal: +0.5), z as given,
        // perspective from RHW. The bridge sets a full-target viewport with depth 0..1.
        const float rhw = in.position.w;
        const float w = rhw != 0.0f ? 1.0f / rhw : 1.0f;
        const float2 ndc = float2((in.position.x + 0.5f) * u.target_size.z * 2.0f - 1.0f,
                                  1.0f - (in.position.y + 0.5f) * u.target_size.w * 2.0f);
        o.position = float4(ndc * w, in.position.z * w, w);
    } else {
        float4 p;
        if (kVertexBlend) {
            const float4 bw = kHasBlendWeight ? in.blend_weight : float4(0.0f);
            const uint n = clamp(vb.count.x, 1u, 4u);
            // The matrix of weight i: WORLDMATRIX(i), or WORLDMATRIX(BLENDINDICES[i]) when indexed
            // (an index past the set matrices is an unset one = identity, entry N).
            const float4 bi = (kIndexedBlend && kHasBlendIndices) ? in.blend_indices * vb.misc.y : float4(0.0f, 1.0f, 2.0f, 3.0f);
            float rest = 1.0f;
            float4 cp = float4(0.0f);
            float3 cn = float3(0.0f);
            const float3 nin = obj_n;
            for (uint i = 0; i < n; ++i) {
                float w = rest;
                if (i + 1u < n) { w = bw[i]; rest -= w; }
                float4x4 wv, nm;
                if (kIndexedBlend) {
                    const uint mi = min(uint(max(bi[i] + 0.5f, 0.0f)), vb.count.y);
                    wv = ibm[mi];
                    nm = ibm[vb.count.y + 1u + mi];
                } else {
                    wv = vb.world_view[i];
                    nm = vb.normal_matrix[i];
                }
                cp += w * (wv * obj_pos);
                cn += w * (nm * float4(nin, 0.0f)).xyz;
            }
            cam_pos = cp.xyz;
            cam_n = cn;
            p = vb.proj * float4(cp.xyz, 1.0f);
        } else {
            p = u.wvp * obj_pos;
            if (kLighting || kPoints || kTexGen || u.fog_mode.x != 0u) cam_pos = (u.world_view * obj_pos).xyz;
            if (kHasNormal && kLighting) cam_n = (lit.normal_matrix * float4(obj_n, 0.0f)).xyz;
            else if (kHasNormal && kTexGen) cam_n = (tg.normal_matrix * float4(obj_n, 0.0f)).xyz;
        }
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
        const float3 vp = cam_pos;
        float3 n = cam_n;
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
    // Output texcoord n = input set TEXCOORDINDEX(n) (absent sets read (0, 0, 0, 1)), or its
    // D3DTSS_TCI_* texgen, then D3DTS_TEXTUREn when D3DTSS_TEXTURETRANSFORMFLAGS is on.
    const float4 none = float4(0.0f, 0.0f, 0.0f, 1.0f);
    float4 sets[8] = {kHasTex0 ? in.tex0 : none, kHasTex1 ? in.tex1 : none, kHasTex2 ? in.tex2 : none,
                      kHasTex3 ? in.tex3 : none, kHasTex4 ? in.tex4 : none, kHasTex5 ? in.tex5 : none,
                      kHasTex6 ? in.tex6 : none, kHasTex7 ? in.tex7 : none};
    float4 outs[8];
    for (uint t = 0; t < 8u; ++t) {
        const uint idx = u.tc_index[t >> 2u][t & 3u] & 7u;
        float4 c = sets[idx];
        if (kTexGen) {
            const FFTexCoordGen g = tg.tc[t];
            const uint gen = g.cfg.x;
            uint dims = clamp(g.cfg.z, 1u, 4u);
            if (gen != 0u && !kPretransformed) {
                float3 n = cam_n;
                if (tg.flags.x != 0u && kHasNormal && gen != 2u) n = normalize(n);
                c = ff_texgen(gen, cam_pos, n, tg.flags.y != 0u);
                dims = 3u;
            }
            const uint count = g.cfg.y & 0xFFu;
            const bool projected = (g.cfg.y & 0x100u) != 0u;
            if (count >= 2u && count <= 4u) {
                // D3D9 pads an n-component input with 1 then 0 before the matrix (a 2D set is
                // (u, v, 1, 0): _31 / _32 translate it); output components past COUNT are 0, and
                // with D3DTTFF_PROJECTED the pixel stage divides by component COUNT-1: it goes to w.
                float4 v = c;
                if (dims == 1u) v = float4(c.x, 1.0f, 0.0f, 0.0f);
                else if (dims == 2u) v = float4(c.xy, 1.0f, 0.0f);
                else if (dims == 3u) v = float4(c.xyz, 1.0f);
                float4 r = g.m * v;
                if (count < 4u) r.w = 0.0f;
                if (count < 3u) r.z = 0.0f;
                if (projected) r.w = r[count - 1u];
                c = r;
            } else if (projected) {
                // COUNT 0 / 1 (or out of range): no matrix; PROJECTED divides by the last component
                // the set (or the texgen) provides. Windows, as Wine's visual.c
                // test_texture_transform_flags checks and wined3d compute_texture_matrix models.
                c.w = c[dims - 1u];
            }
        }
        outs[t] = c;
    }
    o.tex0 = outs[0]; o.tex1 = outs[1]; o.tex2 = outs[2]; o.tex3 = outs[3];
    o.tex4 = outs[4]; o.tex5 = outs[5]; o.tex6 = outs[6]; o.tex7 = outs[7];
    o.point_size = 1.0f;
    if (kPoints) {
        // D3D9 point size: PSIZE or D3DRS_POINTSIZE; with POINTSCALEENABLE (untransformed only)
        // Size = ViewportHeight * Si * sqrt(1 / (A + B*De + C*De^2)), De = eye distance. Clamped
        // to [POINTSIZE_MIN, POINTSIZE_MAX].
        float size = kHasPointSize ? in.psize : u.point.x;
        if (u.point.w != 0.0f && !kPretransformed) {
            const float de = length(cam_pos);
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
            o.fog = ff_fog_factor(u.fog_mode.z, u.fog_mode.w != 0u ? length(cam_pos) : cam_pos.z, u.fog);
        }
    }
    o.fog_w = o.position.w;
    // User clip planes (world space for the fixed-function pipeline, IDirect3DDevice9::
    // SetClipPlane); POSITIONT vertices are not clipped. Disabled planes keep everything.
    for (uint p = 0; p < 6u; ++p) {
        o.clip_distance[p] = (!kPretransformed && ((u.clip_enable.x >> p) & 1u) != 0u)
                                 ? dot(u.clip[p], obj_pos) : 1.0f;
    }
    return o;
}

struct FFStage {
    uint4 color;  // op, arg1, arg2, arg0
    uint4 alpha;  // op, arg1, arg2, arg0
    uint4 misc;   // result_arg, texture (0 none, 1 2D, 2 cube), D3DTTFF_PROJECTED (divide by w), D3DTSS_CONSTANT (D3DCOLOR ARGB)
    float4 bump;  // D3DTSS_BUMPENVMAT00, 01, 10, 11
    float4 bump_l; // D3DTSS_BUMPENVLSCALE, BUMPENVLOFFSET, -, -
};

struct FFFragmentUniforms {
    FFStage stages[8];
    float4 tfactor;
    uint4 alpha_test; // enable, func, ref, stage_count
    uint4 misc;       // specular add (D3DRS_SPECULARENABLE), point sprite (texcoords = point coord), SRGBWRITEENABLE, -
    float4 fog_color; // D3DRS_FOGCOLOR rgb
    float4 fog_params; // FOGSTART, FOGEND, FOGDENSITY, -
    uint4 fog_mode;   // enable, FOGTABLEMODE, w-fog (depth = clip w, else z), -
};

static float4 ff_arg(uint arg, float4 diffuse, float4 specular, float4 current, float4 tex, float4 tfactor, float4 temp, uint stage_const) {
    float4 v;
    switch (arg & 0xFu) {
        case 0: v = diffuse; break;
        case 1: v = current; break;
        case 2: v = tex; break;
        case 3: v = tfactor; break;
        case 4: v = specular; break;
        case 5: v = temp; break;
        case 6: // D3DTA_CONSTANT: D3DTSS_CONSTANT of this stage (D3DCOLOR 0xAARRGGBB)
            v = float4(float((stage_const >> 16) & 0xFFu), float((stage_const >> 8) & 0xFFu), float(stage_const & 0xFFu),
                       float(stage_const >> 24)) * (1.0f / 255.0f);
            break;
        default: v = float4(1.0f); break;
    }
    if (arg & 0x10u) v = 1.0f - v;      // D3DTA_COMPLEMENT
    if (arg & 0x20u) v = float4(v.w);   // D3DTA_ALPHAREPLICATE
    return v;
}

// D3DTEXTUREOP (d3d9types.h). PREMODULATE returns Arg1 here; the next stage multiplies Current by
// its texture (SwiftShader's / wined3d's reading of "modulate with the next texture stage").
// BUMPENVMAP / BUMPENVMAPLUMINANCE produce no colour (Current passes): they perturb the next
// stage's texcoords (ff_fragment).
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
        case 17: return a1;                                  // PREMODULATE (see above)
        case 18: return float4(a1.xyz + a1.w * a2.xyz, a1.w);            // MODULATEALPHA_ADDCOLOR
        case 19: return float4(a1.xyz * a2.xyz + a1.w, a1.w);            // MODULATECOLOR_ADDALPHA
        case 20: return float4((1.0f - a1.w) * a2.xyz + a1.xyz, a1.w);   // MODULATEINVALPHA_ADDCOLOR
        case 21: return float4((1.0f - a1.xyz) * a2.xyz + a1.w, a1.w);   // MODULATEINVCOLOR_ADDALPHA
        case 22: case 23: return current;                    // BUMPENVMAP / BUMPENVMAPLUMINANCE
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

template <typename Varyings>
static float4 ff_texcoord(Varyings in, uint stage) {
    switch (stage) {
        case 1: return in.tex1;
        case 2: return in.tex2;
        case 3: return in.tex3;
        case 4: return in.tex4;
        case 5: return in.tex5;
        case 6: return in.tex6;
        case 7: return in.tex7;
        default: return in.tex0;
    }
}

// Signed bump channel: V8U8 / L6V5U5 / X8L8V8U8 texels are uploaded biased (+128, the bridge's
// decode), D3D9 SNORM: -128 and -127 are -1.
static float ff_snorm(float unorm) {
    return max((round(unorm * 255.0f) - 128.0f) / 127.0f, -1.0f);
}

// D3DRS_SRGBWRITEENABLE: linear -> sRGB (IEC 61966-2-1).
static float3 ff_linear_to_srgb(float3 c) {
    c = saturate(c);
    return select(1.055f * powr(c, 1.0f / 2.4f) - 0.055f, 12.92f * c, c <= 0.0031308f);
}

template <typename Varyings>
static float4 ff_fragment_impl(
    Varyings in,
    float2 point_coord,
    constant FFFragmentUniforms& u,
    texture2d<float> t0, texture2d<float> t1, texture2d<float> t2, texture2d<float> t3,
    texture2d<float> t4, texture2d<float> t5, texture2d<float> t6, texture2d<float> t7,
    texturecube<float> c0, texturecube<float> c1, texturecube<float> c2, texturecube<float> c3,
    texturecube<float> c4, texturecube<float> c5, texturecube<float> c6, texturecube<float> c7,
    sampler s0, sampler s1, sampler s2, sampler s3, sampler s4, sampler s5, sampler s6, sampler s7) {
    const float4 diffuse = in.color0, specular = in.color1;
    float4 current = diffuse, temp = float4(0.0f, 0.0f, 0.0f, 1.0f);
    const uint stage_count = min(u.alpha_test.w, 8u);
    // Carried from the previous stage: BUMPENVMAP(LUMINANCE) offset / luminance, PREMODULATE.
    float2 bump_offset = float2(0.0f);
    float bump_lum = 1.0f;
    uint prev_op = 1u;
    for (uint stage = 0; stage < stage_count; ++stage) {
        const FFStage st = u.stages[stage];
        float4 tex = float4(1.0f);
        if (st.misc.y == 2u) {
            // FFP-01: cube map on a fixed-function stage, addressed by the texcoord's xyz (the
            // reflection / normal / position texgen, or a 3-component set). D3D9 does not
            // project cube lookups; the bump offset of the previous stage does not apply.
            const float3 dir = (u.misc.y != 0u) ? float3(point_coord, 1.0f) : ff_texcoord(in, stage).xyz;
            switch (stage) {
                case 0: tex = c0.sample(s0, dir); break;
                case 1: tex = c1.sample(s1, dir); break;
                case 2: tex = c2.sample(s2, dir); break;
                case 3: tex = c3.sample(s3, dir); break;
                case 4: tex = c4.sample(s4, dir); break;
                case 5: tex = c5.sample(s5, dir); break;
                case 6: tex = c6.sample(s6, dir); break;
                default: tex = c7.sample(s7, dir); break;
            }
            if (prev_op == 23u) tex.rgb *= bump_lum;
            if (prev_op == 17u) current = saturate(current * tex);
        } else if (st.misc.y != 0) {
            float2 uv;
            if (u.misc.y != 0u) {
                uv = point_coord; // D3DRS_POINTSPRITEENABLE: every stage
            } else {
                const float4 tc = ff_texcoord(in, stage);
                // D3DTTFF_PROJECTED: divided by w (w = 0 samples (0, 0), as Windows does).
                uv = st.misc.z != 0u ? (tc.w != 0.0f ? tc.xy / tc.w : float2(0.0f)) : tc.xy;
            }
            // D3DTOP_BUMPENVMAP on the previous stage: u' = u + M00 du + M10 dv, v' = v + M01 du + M11 dv.
            if (prev_op == 22u || prev_op == 23u) uv += bump_offset;
            switch (stage) {
                case 0: tex = t0.sample(s0, uv); break;
                case 1: tex = t1.sample(s1, uv); break;
                case 2: tex = t2.sample(s2, uv); break;
                case 3: tex = t3.sample(s3, uv); break;
                case 4: tex = t4.sample(s4, uv); break;
                case 5: tex = t5.sample(s5, uv); break;
                case 6: tex = t6.sample(s6, uv); break;
                default: tex = t7.sample(s7, uv); break;
            }
            if (prev_op == 23u) tex.rgb *= bump_lum; // BUMPENVMAPLUMINANCE: L modulates this texture
            if (prev_op == 17u) current = saturate(current * tex); // PREMODULATE on the previous stage
        }
        const float4 c1 = ff_arg(st.color.y, diffuse, specular, current, tex, u.tfactor, temp, st.misc.w);
        const float4 c2 = ff_arg(st.color.z, diffuse, specular, current, tex, u.tfactor, temp, st.misc.w);
        const float4 c0 = ff_arg(st.color.w, diffuse, specular, current, tex, u.tfactor, temp, st.misc.w);
        const float4 a1 = ff_arg(st.alpha.y, diffuse, specular, current, tex, u.tfactor, temp, st.misc.w);
        const float4 a2 = ff_arg(st.alpha.z, diffuse, specular, current, tex, u.tfactor, temp, st.misc.w);
        const float4 a0 = ff_arg(st.alpha.w, diffuse, specular, current, tex, u.tfactor, temp, st.misc.w);
        if (st.color.x == 22u || st.color.x == 23u) {
            const float du = ff_snorm(tex.x), dv = ff_snorm(tex.y);
            bump_offset = float2(st.bump.x * du + st.bump.z * dv, st.bump.y * du + st.bump.w * dv);
            bump_lum = saturate(tex.z * st.bump_l.x + st.bump_l.y);
        }
        float4 out;
        out.xyz = ff_op(st.color.x, c1, c2, c0, diffuse, tex, u.tfactor, current).xyz;
        const uint aop = st.alpha.x;
        out.w = (aop <= 1u) ? current.w : ff_op(aop, a1, a2, a0, diffuse, tex, u.tfactor, current).w;
        if (st.color.x == 24u) out.w = out.x;
        out = saturate(out);
        if (st.misc.x == 5u) temp = out; else current = out; // RESULTARG: D3DTA_TEMP / CURRENT
        prev_op = st.color.x;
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
    if (u.misc.z != 0u) current.rgb = ff_linear_to_srgb(current.rgb);
    return current;
}

#define FF_FRAGMENT_PARAMS \
    float2 point_coord [[point_coord]], \
    constant FFFragmentUniforms& u [[buffer(20)]], \
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], \
    texture2d<float> t2 [[texture(2)]], texture2d<float> t3 [[texture(3)]], \
    texture2d<float> t4 [[texture(4)]], texture2d<float> t5 [[texture(5)]], \
    texture2d<float> t6 [[texture(6)]], texture2d<float> t7 [[texture(7)]], \
    texturecube<float> c0 [[texture(8)]], texturecube<float> c1 [[texture(9)]], \
    texturecube<float> c2 [[texture(10)]], texturecube<float> c3 [[texture(11)]], \
    texturecube<float> c4 [[texture(12)]], texturecube<float> c5 [[texture(13)]], \
    texturecube<float> c6 [[texture(14)]], texturecube<float> c7 [[texture(15)]], \
    sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]], sampler s2 [[sampler(2)]], sampler s3 [[sampler(3)]], \
    sampler s4 [[sampler(4)]], sampler s5 [[sampler(5)]], sampler s6 [[sampler(6)]], sampler s7 [[sampler(7)]]

fragment float4 ff_fragment(FFVaryings in [[stage_in]], FF_FRAGMENT_PARAMS) {
    return ff_fragment_impl(in, point_coord, u, t0, t1, t2, t3, t4, t5, t6, t7, c0, c1, c2, c3, c4, c5, c6, c7, s0, s1, s2, s3, s4, s5, s6, s7);
}

fragment float4 ff_fragment_flat(FFVaryingsFlat in [[stage_in]], FF_FRAGMENT_PARAMS) {
    return ff_fragment_impl(in, point_coord, u, t0, t1, t2, t3, t4, t5, t6, t7, c0, c1, c2, c3, c4, c5, c6, c7, s0, s1, s2, s3, s4, s5, s6, s7);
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

// `gamma`: 256 x 1 RGBA16Unorm, texel i = D3DGAMMARAMP red[i], green[i], blue[i] (SetGammaRamp;
// identity by default, which maps every 8-bit level onto itself exactly).
fragment float4 present_fragment(PresentVaryings in [[stage_in]], texture2d<float> src [[texture(0)]],
                                 texture2d<float> gamma [[texture(1)]], sampler smp [[sampler(0)]]) {
    const uint3 i = uint3(round(saturate(src.sample(smp, in.uv).rgb) * 255.0f));
    return float4(gamma.read(uint2(i.r, 0)).r, gamma.read(uint2(i.g, 0)).g, gamma.read(uint2(i.b, 0)).b, 1.0f);
}

// ---- StretchRect (IDirect3DDevice9::StretchRect, Metal backend StretchRenderTarget) ----------
// A triangle covering the viewport (= destination rect); uv walks the source rect (u0, v0, u1,
// v1, normalized), sampled with the D3DTEXF_POINT / LINEAR sampler the host picks.
struct StretchVaryings {
    float4 position [[position]];
    float2 uv;
};
struct StretchUniforms {
    float4 uv_rect;
};

vertex StretchVaryings macky_stretch_vertex(uint vid [[vertex_id]], constant StretchUniforms& u [[buffer(0)]]) {
    const float2 t = float2((vid == 1) ? 2.0f : 0.0f, (vid == 2) ? 2.0f : 0.0f);
    StretchVaryings o;
    o.position = float4(t.x * 2.0f - 1.0f, 1.0f - t.y * 2.0f, 0.0f, 1.0f);
    o.uv = u.uv_rect.xy + (u.uv_rect.zw - u.uv_rect.xy) * t;
    return o;
}

fragment float4 macky_stretch_fragment(StretchVaryings in [[stage_in]], texture2d<float> src [[texture(0)]],
                                       sampler smp [[sampler(0)]]) {
    return src.sample(smp, in.uv);
}

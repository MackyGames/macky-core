// Test shaders for the D3D12 root signature binding (tests/test_d3d12_msc.cpp, "root binding").
// No RTS0 inside: the root signature is built in the test, as AoM Retold builds its own in code.
//   param 0: 4 root constants  b0 space0  (Tint)
//   param 1: root CBV          b1 space0  (Xform: xy = offset, zw = scale)
//   param 2: table, SRV t0..t1 space0 starting at offset 1 of the table (Tex = t1)
//   param 3: table, sampler s0 space0
// Regenerate the .dxil files with ./generate.sh (needs a libdxcompiler; see that script).

cbuffer Tint : register(b0) { float4 tint; };
cbuffer Xform : register(b1) { float4 xform; };
Texture2D<float4> Unused : register(t0);
Texture2D<float4> Tex : register(t1);
SamplerState Smp : register(s0);

struct VsIn {
    float2 pos : POSITION;
    float2 uv : TEXCOORD0;
};
struct VsOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

VsOut vs_main(VsIn i) {
    VsOut o;
    o.pos = float4(i.pos * xform.zw + xform.xy, 0.0, 1.0);
    o.uv = i.uv;
    return o;
}

float4 ps_main(VsOut i) : SV_Target0 {
    return (Tex.Sample(Smp, i.uv) + Unused.Sample(Smp, i.uv) * 0.0) * tint;
}

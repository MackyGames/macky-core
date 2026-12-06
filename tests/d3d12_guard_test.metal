// Stand-in for Metal Shader Converter output in test_d3d12_msc (compile guard tests): a stage-in
// vertex function that reads its first input at [[attribute(11)]], where converted shaders put
// input 0 (kIRStageInAttributeStartIndex), and a fragment function. Built into a metallib at
// build time, so the PSO path runs without DXIL fixtures or game files.
#include <metal_stdlib>
using namespace metal;

struct VIn {
    float2 pos [[attribute(11)]];
};

vertex float4 guard_vs(VIn in [[stage_in]]) { return float4(in.pos, 0.0, 1.0); }

fragment float4 guard_ps() { return float4(0.0, 1.0, 0.0, 1.0); }

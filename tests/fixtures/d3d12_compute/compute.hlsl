// Test compute shaders for D3D12 compute and ExecuteIndirect (tests/test_d3d12_compute.cpp).
// No RTS0 inside: the root signature is built in the test, as AoM Retold builds its own in code.
//   param 0: 2 root constants  b0 space0  (Params: mul, add)
//   param 1: table, UAV u0 space0         (Out: 4-byte words)
// Regenerate the .dxil files with ./generate.sh (needs a libdxcompiler; see that script).

cbuffer Params : register(b0) { uint mul; uint add; };
RWStructuredBuffer<uint> Out : register(u0);

// Read-modify-write without atomics: two dispatches in a row only give the expected value when the
// second runs after the first (UAV barrier).
[numthreads(8, 1, 1)]
void cs_rmw(uint3 id : SV_DispatchThreadID) {
    Out[id.x] = Out[id.x] * mul + add;
}

// Commutative: commands of one ExecuteIndirect may overlap (D3D12 orders them only by recording).
[numthreads(8, 1, 1)]
void cs_atomic(uint3 id : SV_DispatchThreadID) {
    InterlockedAdd(Out[id.x], add);
}

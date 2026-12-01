#pragma once

// CPU interpreter of the common shader IR (macky::ir): runs one vertex shader invocation on the
// host with the same semantics the MSL backend gives the GPU (rcp / rsq / log / pow / lit with
// the D3D9 clamped infinities, a0 / aL relative constant addressing, predication, rep / loop /
// if / call). Frontend-agnostic: it reads an IrProgram, so D3D9 SM1-3 today and DX8 or DXBC
// later share it. Used by IDirect3DDevice9::ProcessVertices with a vertex shader bound.
//
// Pixel-only operations (texture sampling, derivatives, discard, ps_1_x texture ops) are not
// interpreted: IrInterpSupported reports the first one and RunIrVertex fails with the same text.

#include "macky/shader_ir.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace macky {
namespace ir {

// Constant files and registers of one invocation.
struct IrInterpState {
    // Application constants. `const_f` holds `const_f_count` float4 (a read past it is 0, as
    // the MSL macky_c); shader `def` values win over it.
    const float* const_f = nullptr;
    uint32_t const_f_count = 0;
    const int32_t (*const_i)[4] = nullptr; // 16 int4 (nullptr = zeros)
    const uint32_t* const_b = nullptr;     // 16 bools (nullptr = false)
    float in[16][4] = {};                  // v0..v15
    float out[16][4] = {};                 // output registers by IrOperand::index (see IrIoDecl)
};

// Program analysed once (flow-control matching, labels, `def` constants, support check) and
// then run per vertex. Keeps a reference to `program`: it must outlive the runner.
class IrVertexRunner {
public:
    explicit IrVertexRunner(const IrProgram& program);
    // Empty when the program can run, else why not (first unsupported opcode / register).
    const std::string& Unsupported() const { return unsupported_; }
    // One invocation. `state.out` is not cleared: the caller zeroes it.
    bool Run(IrInterpState& state, std::string* error) const;

private:
    struct Impl;
    const IrProgram& prog_;
    std::string unsupported_;
    std::vector<int32_t> jump_;               // If -> Else / EndIf, Else -> EndIf, Loop / Rep -> its end
    std::vector<uint32_t> label_ids_, label_begin_;
    size_t main_end_ = 0;
    std::vector<float> def_f_;                // float4 per register (float_const_count)
    std::vector<uint8_t> def_f_set_;
    int32_t def_i_[16][4] = {};
    uint32_t def_i_set_ = 0;
    uint32_t def_b_[16] = {};
    uint32_t def_b_set_ = 0;
};

// Empty string when RunIrVertex can execute `program`, else why not (first unsupported opcode,
// register file or flow-control shape). Cheap enough to call once per shader.
std::string IrInterpSupported(const IrProgram& program);

// Runs the program once. false + *error when it cannot (unsupported op, runaway loop).
// `state.out` is not cleared: the caller zeroes it.
bool RunIrVertex(const IrProgram& program, IrInterpState& state, std::string* error);

// Output registers (index into IrInterpState::out) the program writes anywhere in its code,
// as a bit mask (bit n = register n).
uint32_t IrWrittenOutputs(const IrProgram& program);

} // namespace ir
} // namespace macky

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
    friend class IrVertexBatch;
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

// The same program over up to kWidth vertices at a time (structure of arrays, NEON): every
// instruction is decoded once, then runs for all the lanes before the next one. Same bits as
// IrVertexRunner::Run, lane by lane (test_shader_ir_interp compares them). Programs whose
// control flow depends on the vertex (if / break with a comparison, or on the predicate) are
// not batched: Supported() is false and the caller uses IrVertexRunner::Run.
// Holds the register file, so it is not shared between threads. `runner` must outlive it.
class IrVertexBatch {
public:
    static constexpr uint32_t kWidth = 32;
    explicit IrVertexBatch(const IrVertexRunner& runner);
    IrVertexBatch(const IrVertexBatch&) = delete; // the decoded code points into the register file
    IrVertexBatch& operator=(const IrVertexBatch&) = delete;
    bool Supported() const { return unsupported_.empty(); }
    const std::string& Unsupported() const { return unsupported_; }
    // Sets the constants (only const_* of `consts` are read; the arrays must live until the last
    // Run) for batches of up to `lanes` vertices, and every input the program reads to 0.
    void Begin(const IrInterpState& consts, uint32_t lanes);
    // Component `comp` of input register v<reg> (reg < 16), kWidth lanes. Kept between runs.
    float* In(uint32_t reg, uint32_t comp) { return file_.data() + (kInSlot + reg) * kSlot + comp * kWidth; }
    // Component of an output register after Run (zeros when the program does not write it).
    const float* Out(uint32_t reg, uint32_t comp) const {
        return file_.data() + (reg < 16 ? (kOutSlot + reg) * kSlot : 0u) + comp * kWidth;
    }
    // Runs lanes [0, n), n <= the `lanes` of Begin. Fails with the text IrVertexRunner::Run gives.
    bool Run(uint32_t n, std::string* error);

private:
    static constexpr uint32_t kSlot = 4 * kWidth;                         // floats of one register
    static constexpr uint32_t kInSlot = 1, kOutSlot = 17, kTempSlot = 33; // slot 0: zeros
    struct Lanes4 { const float* c[4]; };
    enum class SrcKind : uint8_t { Lanes, Gather, Scalar };
    struct Src {
        SrcKind kind = SrcKind::Lanes;
        bool modified = false;      // swizzled lanes go through a modifier into `mod_at`
        bool gathered = false;      // Gather: an earlier instruction left the same rows in `at`
        uint8_t need = 0;           // components the instruction reads (after the swizzle)
        const IrOperand* op = nullptr;
        uint32_t index = 0;         // register (a matrix row adds its number)
        uint32_t at = 0;            // first float of the register (or of its gather space)
        uint32_t mod_at = 0;
        bool work = false;          // Fetch has something to fill
        Lanes4 lanes = {};          // the components as the instruction reads them
    };
    struct Inst {
        const IrInstruction* in = nullptr;
        uint8_t mask = 0, nsrc = 0;
        bool flow = false, direct = false, drop = false;
        Src src[5];
        uint32_t dst = 0;           // first float of the destination register
        float* out[4] = {};         // where the result goes: `dst`, or the scratch register
    };
    struct ConstSlot { uint32_t reg, at; };
    struct Immediate { const IrOperand* op; uint32_t at; };

    uint32_t NewSlot();
    void Decode(Src& s, const IrOperand& o, uint32_t index, uint8_t need);
    void Fetch(const Src& s);
    void Gather(const Src& s);
    void Zero(uint32_t slot, uint32_t n);
    void Exec(const Inst& d);
    void Commit(const Inst& d);
    int RunRange(size_t pc, size_t end);
    bool RunNanLanes(uint32_t n, std::string* error);
    void IntConst(uint32_t n, int32_t out[4]) const;
    bool BoolConst(uint32_t n) const;
    const float* ConstRow(int64_t n) const;

    const IrVertexRunner& r_;
    std::string unsupported_, error_;
    std::vector<Inst> code_;
    std::vector<float> file_;       // every register, 4 components of kWidth lanes each
    std::vector<ConstSlot> consts_; // directly addressed constants, spread over the lanes by Begin
    std::vector<Immediate> imms_;
    uint32_t temp_slots_ = 1, written_ = 0, read_ = 0, tmp_at_ = 0, slots_ = 0;
    bool has_defs_ = false;
    const float* c_f_ = nullptr;
    uint32_t c_f_count_ = 0;
    const int32_t (*c_i_)[4] = nullptr;
    const uint32_t* c_b_ = nullptr;
    uint32_t n_ = 0;                // lanes of this run, rounded up to a multiple of 4
    int32_t a0_[4][kWidth] = {};
    uint32_t p0_[4][kWidth] = {};   // all ones or 0
    int32_t aL_ = 0;
    int depth_ = 0;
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

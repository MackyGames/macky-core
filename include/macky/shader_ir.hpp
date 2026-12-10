#pragma once

// Common shader IR: the one representation every frontend lowers to (D3D9 SM1-3 bytecode
// today, DXBC SM4/SM5 later) and the MSL emitter reads. It is a flat, register-based list of
// instructions close to D3D assembly, so a frontend stays a near 1:1 mapping and the emitter
// owns all Metal specifics (PLAN.md, "Shaders: everything is translated at install time").
//
// Lives in macky::ir because macky::ShaderStage already exists in d3d9_shader_translator.hpp
// with D3D9 meaning (Unknown/Vertex/Pixel).

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace macky {
namespace ir {

// Version of the IR's meaning, hashed first by HashIrProgram: bump it whenever an opcode,
// operand or declaration changes what it means, so the shader manifest misses instead of
// matching stale entries (docs/dxmt-metal4-estudio.md, "IR version inside the hash").
constexpr uint32_t kIrVersion = 2; // 2: D3D9 SM1-3 frontend (source modifiers, shift, SM1 texture ops, subroutines)

enum class ShaderStage : uint8_t { Vertex, Fragment, Compute };

enum class SamplerDim : uint8_t { Tex2D, TexCube, Tex3D };

enum class IrRegFile : uint8_t {
    Input,      // v# / vertex attributes / interpolants
    Output,     // o# / oPos / oC# / oDepth (meaning given by IrIoDecl)
    Temp,       // r#
    ConstFloat, // c#
    ConstInt,   // i#
    ConstBool,  // b#
    Sampler,    // s#
    Address,    // a0 / aL (relative addressing)
    Predicate,  // p0
    Immediate,  // literal in IrOperand::imm (DXBC l(...), D3D9 def folded by a frontend)
    // D3D9 ps t#: interpolated texture coordinate `index`. Model 1: a read/write register that
    // starts as that coordinate; model 2+: the read-only interpolant itself.
    TexCoord,
    Loop,       // aL: counter of the innermost Loop (index 0)
    Label,      // l#: operand of Label / Call / CallNZ
    SysValue,   // pixel system value: index 0 = position (D3D9 vPos), 1 = front facing (vFace)
};

enum class IrOp : uint8_t {
    Mov, Add, Sub, Mul, Mad, Dp3, Dp4, Rcp, Rsq, Min, Max, Clamp, Frac, Exp, Log, Pow,
    Slt, Sge, Cmp, Lrp, Nrm,
    TexSample, TexSampleBias, TexSampleLod, TexSampleProj,
    Discard,
    If, Else, EndIf, Loop, EndLoop, Break, Ret,
    // ---- kIrVersion 2: D3D9 SM1-3 (names follow the D3D9 asm reference) ----
    ExpP,           // model 1: (2^floor(x), frac(x), 2^x, 1); model 2+: 2^x
    Lit, Dst, Crs, Sgn, Abs, SinCos, Cnd, Dp2Add, Dsx, Dsy,
    M4x4, M4x3, M3x4, M3x3, M3x2, // src1 = first row; rows are src1.index + k
    TexSampleGrad,  // src2 / src3 = ddx / ddy
    // Model 1 texture ops. `dst.index` names the texture stage (sampler, bump matrix, coordinate).
    TexCoord,       // dst = saturate(texcoord[dst.index]) (ps_1_1..1_3 texcoord)
    TexBem, TexBemL, Bem,
    TexM3x2Pad, TexM3x2Tex, TexM3x2Depth,
    TexM3x3Pad, TexM3x3Tex, TexM3x3Spec, TexM3x3VSpec, TexM3x3,
    Rep, EndRep,    // Rep: src0 = ConstInt (count .x)
    Call,           // src0 = Label
    CallNZ,         // src0 = Label, src1 = ConstBool or Predicate
    Label,          // src0 = Label: subroutine body up to its Ret (main ends at the first Label)
    Setp,           // dst = Predicate, cond = comparison of src0 / src1 per component
};
// Semantics the D3D9 frontend relies on (the MSL backend implements them):
//  - Rcp / Rsq / Exp / Log / Pow read lane x and replicate it; Rcp(0) / Rsq(0) / Log(0) follow
//    the D3D9 infinities clamped to FLT_MAX (MslMathPrelude). Frac = x - floor(x).
//  - Mov to an Address register converts to integer: floor in model 1, round in model 2+.
//  - Discard: discards when any of src0.xyz < 0 (D3D9 texkill).
//  - If / Break: cond NonZero tests src0.x of a ConstBool or Predicate operand; a comparison
//    cond compares src0.x with src1.x. Loop: src0 = Loop, src1 = ConstInt (count, start, step).

// Condition of If / Break (D3D9 if/ifc/breakc/break_pred, DXBC if_z/if_nz/breakc).
enum class IrCond : uint8_t { Always, NonZero, Zero, Gt, Ge, Eq, Ne, Lt, Le };

// What an Input/Output register carries, for the MSL interface (stage_in / [[user(...)]]).
enum class IrSemantic : uint8_t {
    Generic, Position, Color, TexCoord, Normal, Tangent, Binormal, BlendWeight, BlendIndices,
    PointSize, Fog, Depth, VertexId, InstanceId, FrontFacing,
    TessFactor, PositionT, Sample, // kIrVersion 2: rest of D3DDECLUSAGE
};

// D3D9 source modifiers beyond negate / abs. With IrOperand::negate: Bias = x - 0.5 (negated
// 0.5 - x), Bx2 = 2x - 1 (1 - 2x), X2 = 2x (-2x), Comp = 1 - x, Dz / Dw = x / x.z, x / x.w
// (unchanged when 0), Not = (x == 0) per lane (predicate: logical not).
enum class IrSrcMod : uint8_t { None, Bias, Bx2, Comp, X2, Dz, Dw, Not };

struct IrOperand {
    IrRegFile file = IrRegFile::Temp;
    uint32_t index = 0;
    std::array<uint8_t, 4> swizzle{{0, 1, 2, 3}}; // source: component read per lane (0=x .. 3=w)
    uint8_t write_mask = 0xF;                     // destination: bit0=x .. bit3=w
    bool negate = false;
    bool abs = false;
    // Relative addressing: index + rel_file[rel_index].rel_component (c[a0.x + n]).
    bool relative = false;
    IrRegFile rel_file = IrRegFile::Address;
    uint32_t rel_index = 0;
    uint8_t rel_component = 0;
    std::array<uint32_t, 4> imm{{0, 0, 0, 0}}; // raw bits when file == Immediate
    IrSrcMod mod = IrSrcMod::None;              // applied before negate / abs
};

struct IrInstruction {
    IrOp op = IrOp::Mov;
    IrOperand dst;
    std::array<IrOperand, 4> src{};
    uint8_t src_count = 0;
    bool saturate = false;
    IrCond cond = IrCond::Always;    // If / Break
    uint32_t sampler = 0;            // Tex* : s# index (also in src when the frontend has one)
    bool predicated = false;         // executes only where predicate lanes are set
    IrOperand predicate;             // file == Predicate
    int8_t shift = 0;                // result scale 2^shift before saturate (D3D9 _x2 / _x4 / _d2 ...)
};

struct IrSamplerDecl {
    uint32_t index = 0;
    SamplerDim dim = SamplerDim::Tex2D;
};

struct IrIoDecl {
    IrRegFile file = IrRegFile::Input; // Input or Output
    uint32_t reg = 0;
    IrSemantic semantic = IrSemantic::Generic;
    uint32_t semantic_index = 0;
    uint8_t mask = 0xF;
};

// Constant defined inside the shader (D3D9 def/defi/defb, DXBC immediate constant buffer).
// Raw bits so float, int and bool constants hash the same way.
struct IrConstDef {
    IrRegFile file = IrRegFile::ConstFloat;
    uint32_t index = 0;
    std::array<uint32_t, 4> bits{{0, 0, 0, 0}};
};

struct IrProgram {
    ShaderStage stage = ShaderStage::Vertex;
    uint32_t source_version = 0; // frontend version token (0xFFFE0300 vs_3_0, DXBC version, ...)
    uint32_t temp_count = 0;
    uint32_t float_const_count = 0; // size of the float constant file (bound of relative reads)
    uint8_t model_major = 0;        // shader model (D3D9 1..3; picks the legacy interface)
    uint8_t model_minor = 0;
    std::vector<IrIoDecl> io;
    std::vector<IrSamplerDecl> samplers;
    std::vector<IrConstDef> constants;
    std::vector<IrInstruction> code;
};

// ---- Deterministic hash (FNV-1a 64-bit) ----------------------------------------------------
//
// Hashes every field explicitly, in a fixed order and width, never raw struct bytes (padding
// would make it depend on the compiler). Same program -> same hash on every run and machine,
// so it can key the shader manifest.

namespace detail {

constexpr uint64_t kFnvOffset = 0xcbf29ce484222325ull;
constexpr uint64_t kFnvPrime = 0x100000001b3ull;

inline void FnvByte(uint64_t& h, uint8_t b) {
    h ^= b;
    h *= kFnvPrime;
}

inline void FnvU32(uint64_t& h, uint32_t v) {
    for (int i = 0; i < 4; ++i) FnvByte(h, static_cast<uint8_t>(v >> (8 * i)));
}

inline void FnvOperand(uint64_t& h, const IrOperand& o) {
    FnvByte(h, static_cast<uint8_t>(o.file));
    FnvU32(h, o.index);
    for (uint8_t s : o.swizzle) FnvByte(h, s);
    FnvByte(h, o.write_mask);
    FnvByte(h, static_cast<uint8_t>((o.negate ? 1 : 0) | (o.abs ? 2 : 0) | (o.relative ? 4 : 0)));
    if (o.relative) {
        FnvByte(h, static_cast<uint8_t>(o.rel_file));
        FnvU32(h, o.rel_index);
        FnvByte(h, o.rel_component);
    }
    if (o.file == IrRegFile::Immediate) {
        for (uint32_t v : o.imm) FnvU32(h, v);
    }
    FnvByte(h, static_cast<uint8_t>(o.mod));
}

} // namespace detail

inline uint64_t HashIrProgram(const IrProgram& p) {
    using namespace detail;
    uint64_t h = kFnvOffset;
    FnvU32(h, kIrVersion); // a change to the IR's meaning invalidates every cached hash
    FnvByte(h, static_cast<uint8_t>(p.stage));
    FnvU32(h, p.source_version);
    FnvU32(h, p.temp_count);
    FnvU32(h, p.float_const_count);
    FnvByte(h, p.model_major);
    FnvByte(h, p.model_minor);

    FnvU32(h, static_cast<uint32_t>(p.io.size()));
    for (const IrIoDecl& d : p.io) {
        FnvByte(h, static_cast<uint8_t>(d.file));
        FnvU32(h, d.reg);
        FnvByte(h, static_cast<uint8_t>(d.semantic));
        FnvU32(h, d.semantic_index);
        FnvByte(h, d.mask);
    }
    FnvU32(h, static_cast<uint32_t>(p.samplers.size()));
    for (const IrSamplerDecl& s : p.samplers) {
        FnvU32(h, s.index);
        FnvByte(h, static_cast<uint8_t>(s.dim));
    }
    FnvU32(h, static_cast<uint32_t>(p.constants.size()));
    for (const IrConstDef& c : p.constants) {
        FnvByte(h, static_cast<uint8_t>(c.file));
        FnvU32(h, c.index);
        for (uint32_t v : c.bits) FnvU32(h, v);
    }
    FnvU32(h, static_cast<uint32_t>(p.code.size()));
    for (const IrInstruction& in : p.code) {
        FnvByte(h, static_cast<uint8_t>(in.op));
        FnvOperand(h, in.dst);
        FnvByte(h, in.src_count);
        for (size_t i = 0; i < in.src_count && i < in.src.size(); ++i) FnvOperand(h, in.src[i]);
        FnvByte(h, static_cast<uint8_t>((in.saturate ? 1 : 0) | (in.predicated ? 2 : 0)));
        FnvByte(h, static_cast<uint8_t>(in.cond));
        FnvU32(h, in.sampler);
        if (in.predicated) FnvOperand(h, in.predicate);
        FnvByte(h, static_cast<uint8_t>(in.shift));
    }
    return h;
}

// ---- MSL backend (src/render_core/shader_ir_msl.cpp) ---------------------------------------
//
// Emits one Metal function from a program. The register code is generic; the interface (stage
// in / out structs, MackyMisc, fog, alpha test, sRGB, half-pixel offset) is the D3D9 one
// documented in d3d9_shader_translator.hpp, chosen by model_major.

struct MslResult {
    bool success = false;
    std::string error;
    std::string msl;
    // What the emitted function binds (only code that is reached counts).
    uint32_t sampler_mask = 0, sampler_cube_mask = 0, sampler_volume_mask = 0;
    uint32_t texcoord_mask = 0;     // pixel: interpolated tex0..tex7 read
    uint32_t float_const_count = 0; // c registers to upload
    uint32_t color_out_mask = 0;    // pixel: [[color(n)]] outputs
    bool writes_depth = false;
};

// `banner`: first line of the source (a comment naming the original shader).
MslResult EmitMsl(const IrProgram& program, const std::string& entry_name, const std::string& banner);

// D3D9 scalar math helpers (macky_rcp, macky_rsq, macky_log, macky_pow, macky_nrm, macky_lit).
const char* MslMathPrelude();

// Member name of a generic varying ("normal0"), empty for semantics with a fixed member.
std::string MslGenericVaryingName(IrSemantic semantic, uint32_t index);

} // namespace ir
} // namespace macky

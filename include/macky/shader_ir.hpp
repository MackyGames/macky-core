#pragma once

// Common shader IR: the one representation every frontend lowers to (D3D9 SM1-3 bytecode
// today, DXBC SM4/SM5 later) and the MSL emitter reads. It is a flat, register-based list of
// instructions close to D3D assembly, so a frontend stays a near 1:1 mapping and the emitter
// owns all Metal specifics (PLAN.md, "Shaders: todo se traduce al instalar").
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
// matching stale entries (docs/dxmt-metal4-estudio.md, "Versión del IR dentro del hash").
constexpr uint32_t kIrVersion = 1;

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
};

enum class IrOp : uint8_t {
    Mov, Add, Sub, Mul, Mad, Dp3, Dp4, Rcp, Rsq, Min, Max, Clamp, Frac, Exp, Log, Pow,
    Slt, Sge, Cmp, Lrp, Nrm,
    TexSample, TexSampleBias, TexSampleLod, TexSampleProj,
    Discard,
    If, Else, EndIf, Loop, EndLoop, Break, Ret,
};

// Condition of If / Break (D3D9 if/ifc/breakc/break_pred, DXBC if_z/if_nz/breakc).
enum class IrCond : uint8_t { Always, NonZero, Zero, Gt, Ge, Eq, Ne, Lt, Le };

// What an Input/Output register carries, for the MSL interface (stage_in / [[user(...)]]).
enum class IrSemantic : uint8_t {
    Generic, Position, Color, TexCoord, Normal, Tangent, Binormal, BlendWeight, BlendIndices,
    PointSize, Fog, Depth, VertexId, InstanceId, FrontFacing,
};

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
    uint32_t float_const_count = 0;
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
    }
    return h;
}

} // namespace ir
} // namespace macky

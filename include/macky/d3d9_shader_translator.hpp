#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace macky {

namespace ir { struct IrProgram; }

enum class ShaderStage {
    Unknown,
    Vertex,
    Pixel,
};
// Unambiguous name of the D3D9 stage for files that also open macky::d3d12 (whose old
// d3d12::ShaderStage alias names DxilShaderStage).
using D3D9ShaderStage = ShaderStage;

struct ShaderConstantDef {
    uint32_t reg_index = 0;
    float value[4] = {0.0f, 0.0f, 0.0f, 0.0f};
};

// A vertex shader input register and the D3DDECLUSAGE / usage index its dcl gave it.
struct ShaderInputDecl {
    uint32_t reg = 0;
    uint32_t usage = 0;
    uint32_t usage_index = 0;
};

struct TranslatedShader {
    bool success = false;
    ShaderStage stage = ShaderStage::Unknown;
    std::string profile;
    std::string entry_name;
    uint64_t source_hash = 0;
    std::string msl_source;
    std::vector<ShaderConstantDef> default_constants;
    std::string error;

    // Filled by TranslateBytecode (the interface the Metal backend binds).
    uint32_t version = 0;                // version token (0xFFFE0101 vs_1_1, 0xFFFF0200 ps_2_0, ...)
    std::vector<ShaderInputDecl> inputs; // vertex shader: v# -> vertex element semantics
    uint32_t sampler_mask = 0;           // pixel shader: samplers s# it reads
    uint32_t sampler_cube_mask = 0;      // ... of which dcl_cube (texturecube<float>)
    uint32_t sampler_volume_mask = 0;    // ... of which dcl_volume (texture3d<float>)
    uint32_t texcoord_mask = 0;          // pixel shader: interpolated tex0..tex7 it reads
    uint32_t float_const_count = 0;      // c registers to upload (whole file when relatively addressed)
    bool writes_depth = false;           // pixel shader writes oDepth
    uint32_t color_out_mask = 0;         // pixel shader: oC0..oC3 it writes (ps_1_x: r0 = bit 0)
};

// ---- MSL interface of TranslateBytecode ---------------------------------------------------
//
// Vertex function: `[[stage_in]]` attribute N = input register vN; float constants
// `constant float4* c [[buffer(kMslVsConstBuffer)]]`, MslShaderMisc at kMslVsMiscBuffer.
// Vertex buffers 0..15 are the D3D9 streams; kMslVsZeroStream feeds inputs no element provides.
// Input N is a float4 attribute unless the library is compiled with MACKY_V<N>_UINT /
// MACKY_V<N>_SINT defined (integer vertex formats: D3DDECLTYPE_UBYTE4, SHORT2, SHORT4).
// Output: position, color0, color1, tex0..tex7, fog (oFog), fog_w (clip w, table fog depth)
// and clip_distance[6] (user clip planes from MslShaderMisc) - the same member names as the
// fixed-function varyings, so either stage can be paired with the fixed-function other one.
// vs_3_0 outputs / ps_3_0 inputs with a generic D3DDECLUSAGE (BLENDWEIGHT, BLENDINDICES, NORMAL,
// PSIZE, TANGENT, BINORMAL, TESSFACTOR) travel in extra members named after the semantic
// (MslGenericVarying: "normal0", "tangent1", ...), so a vs_3_0 / ps_3_0 pair links by name
// whatever registers each one used. `point_size [[point_size]]` is always present: oPts (vs_1_1..2_x) or
// a dcl_psize output (vs_3_0) clamped to MslShaderMisc.point min/max, else D3DRS_POINTSIZE (misc.point.x).
// Vertex input N may also be compiled with MACKY_V<N>_UDEC3 (D3DDECLTYPE_UDEC3: Metal UInt1010102Normalized,
// rescaled to 0..1023, w = 1) or MACKY_V<N>_DEC3N (Int1010102Normalized, w = 1). The fragment function
// replaces its interpolated texcoords with [[point_coord]] when MslShaderMisc.point.w != 0.
// Fragment function: constants at kMslPsConstBuffer, MslShaderMisc at kMslPsMiscBuffer,
// sampler sN = texture(N) + sampler(N). Output oCn -> [[color(n)]], saturated unless the library
// is compiled with MACKY_RT<n>_FLOAT (floating-point target n). ps_1_x..2_x apply the D3D9
// fixed-function fog to oC0 when MslShaderMisc.fog_mode.x is set.
constexpr uint32_t kMslVsConstBuffer = 16;
constexpr uint32_t kMslVsMiscBuffer = 17;
constexpr uint32_t kMslVsZeroStream = 18;
constexpr uint32_t kMslPsConstBuffer = 0;
constexpr uint32_t kMslPsMiscBuffer = 1;
constexpr uint32_t kMslVsFloatConsts = 256; // D3D9 vs_2_0+ float registers
constexpr uint32_t kSwvpVsFloatConsts = 8192; // software vertex processing (DXVK caps::MaxFloatConstantsSoftware)
constexpr uint32_t kMslPsFloatConsts = 224; // ps_3_0 float registers

// Mirrors `MackyMisc` in the generated MSL.
struct MslShaderMisc {
    float viewport[4];      // viewport w, h, 1/w, 1/h (vertex: D3D9 half-pixel offset)
    int32_t i[16][4];       // integer constants i0..i15 (loop / rep)
    uint32_t b[16];         // boolean constants b0..b15 (if)
    uint32_t alpha_test[4]; // pixel: enable, D3DCMPFUNC, reference 0..255, D3DRS_SRGBWRITEENABLE
    float fog_color[4];     // pixel: D3DRS_FOGCOLOR rgb
    float fog_params[4];    // pixel: FOGSTART, FOGEND, FOGDENSITY, -
    uint32_t fog_mode[4];   // pixel: enable, D3DRS_FOGTABLEMODE, w-fog (depth = clip w, else z), -
    float clip_planes[6][4]; // vertex: user clip planes (clip space)
    // vertex: D3DRS_CLIPPLANEENABLE | pixel: [1] bit N = D3DTTFF_PROJECTED on stage N (ps_1_0..1_3 tex tN)
    uint32_t clip_enable[4];
    // pixel: per texture stage, D3DTSS_BUMPENVMAT00, 01, 10, 11 | BUMPENVLSCALE, BUMPENVLOFFSET, -, -
    // (ps_1_x texbem / texbeml / bem). All zero = the D3D9 defaults of those stage states.
    float bump_env[8][2][4];
    // vertex: D3DRS_POINTSIZE, POINTSIZE_MIN, POINTSIZE_MAX (a vertex shader that does not write oPts
    // takes the render-state size) | pixel: [3] != 0 = D3DRS_POINTSPRITEENABLE on a point list.
    float point[4];
};
static_assert(sizeof(MslShaderMisc) == 784, "MslShaderMisc must match MackyMisc in the MSL");

// MSL member name of a generic vs_3_0 output / ps_3_0 input varying ("normal0"), or an empty
// string when the D3DDECLUSAGE is not one of the generic ones (position, color, texcoord, fog
// have their own fixed members).
std::string MslGenericVarying(uint32_t usage, uint32_t usage_index);

/**
 * Translates D3D9 shaders into Metal Shading Language (MSL): shader assembly text
 * (TranslateAsm, offline tooling) or the bytecode the game hands to CreateVertexShader /
 * CreatePixelShader (TranslateBytecode: vs_1_1..vs_3_0, ps_1_1..ps_3_0).
 */
class D3D9ShaderTranslator {
public:
    // Version of the generated MSL: part of every on-disk shader cache key, bump it whenever
    // the translation of any instruction changes (a stale cached MSL is never reused).
    static constexpr uint32_t kTranslatorVersion = 8; // 5: Lote 11-A predication/call/bump/varyings; 6: + SRGBWRITEENABLE in MackyPsOut; 7: point size/sprite misc, UDEC3/DEC3N inputs; 8: ps_1_0..1_3 tex honours D3DTTFF_PROJECTED
    // MSL helpers both translators emit (D3D9 rcp / rsq / log / pow / nrm / lit semantics).
    static const char* MslMathPrelude();
    static uint64_t HashSource(const std::string& source);
    static uint64_t HashBytecode(const uint32_t* tokens, size_t count);
    TranslatedShader TranslateAsm(const std::string& d3d9_asm, const std::string& entry_name = "shader_main") const;
    // `count` tokens (the stream may end earlier, at D3DSIO_END). Predication (setp, p0, if p0,
    // breakp), subroutines (call / callnz / label, inlined up to depth 4) and the ps_1_x bump /
    // matrix texture ops are translated. What the GPU path does not express yet (vertex texture
    // fetch, texreg2* / texdp3*, ...) fails with `error` set: the caller falls back.
    TranslatedShader TranslateBytecode(const uint32_t* tokens, size_t count, const std::string& entry_name) const;
    // Only the frontend half: bytecode -> macky::ir (no MSL). `info` (optional) gets the same
    // interface fields as TranslateBytecode (inputs, default_constants, version); `success` is
    // false with `error` set for bytecode the frontend rejects. Used by the CPU interpreter
    // (ProcessVertices with a vertex shader). `vs_float_consts`: size of a vertex shader's float
    // constant file (kSwvpVsFloatConsts under software vertex processing, which addresses
    // c0..c8191; the GPU path keeps kMslVsFloatConsts).
    bool LowerBytecode(const uint32_t* tokens, size_t count, ir::IrProgram* program, TranslatedShader* info = nullptr,
                       uint32_t vs_float_consts = kMslVsFloatConsts) const;

private:
    TranslatedShader TranslateBytecodeImpl(const uint32_t* tokens, size_t count, const std::string& entry_name, ir::IrProgram* ir_out,
                                           bool emit_msl, uint32_t vs_float_consts = kMslVsFloatConsts) const;
};

} // namespace macky

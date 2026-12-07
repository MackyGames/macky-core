#pragma once

#include "macky/d3d12/d3d12_root_signature.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace macky::prep {
class CompileGuard;
}

namespace macky::d3d12 {

// The DXIL -> Metal translation point of the D3D12 path (pure C++17 interface).
//
// D3D12 games ship DXIL (AoMRT: 2 964 shaders, SM 6.2 / 6.5). Each shader is translated when
// the game creates the pipeline state that uses it, together with the root signature of that
// pipeline: a bindless engine's shaders carry no RTS0 part and declare unbounded arrays that
// only the root signature can size ("Unbounded arrays require specifying a root signature").
// The result is a Metal library (AIR, .metallib bytes) plus the entry point name.
//
// Implementations: Apple's Metal Shader Converter (libmetalirconverter) when macky-core is built
// with it, otherwise the unavailable fallback, which fails every request explicitly and logs it.

enum class DxilShaderStage : uint8_t { Vertex, Pixel, Hull, Domain, Geometry, Compute, Amplification, Mesh };
// The old name, kept so existing code builds. A file that opens both `macky` (shader_prep.hpp and
// d3d9_shader_translator.hpp bring the D3D9 macky::ShaderStage) and `macky::d3d12` finds two
// different `ShaderStage` there; it writes DxilShaderStage / D3D9ShaderStage, which never clash.
using ShaderStage = DxilShaderStage;
const char* ShaderStageName(DxilShaderStage stage);
// "vs" / "vertex", "ps" / "pixel" / "fs" / "fragment", "hs", "ds", "gs", "cs", "as", "ms" (and the
// long names), or a profile such as "ps_6_0". False for anything else.
bool ParseDxilShaderStage(const std::string& text, DxilShaderStage* out);

// One vertex shader input as the converter lays it out: the D3D12 semantic (name + index,
// spelled the way the converter reports it) and the [[attribute(n)]] its stage-in reads.
struct DxilVertexInput {
    std::string name;
    uint32_t attribute = 0;
};

struct DxilTranslation {
    bool ok = false;
    std::string error;              // why it failed (translator unavailable, converter diagnostic)
    // Short, stable text that groups failures for counting ("IRErrorCodeCompilationError: <first
    // line of the converter's message>"). Empty when ok.
    std::string reason;
    std::vector<uint8_t> metallib;  // MTLLibrary bytes (newLibraryWithData)
    std::string entry;              // function name inside metallib
    uint64_t hash = 0;              // cache key: DXIL + stage + root signature + converter identity
    uint64_t dxil_hash = 0;         // FNV-1a of the DXIL bytes alone (content hash, list files)
    std::vector<DxilVertexInput> vertex_inputs;   // vertex stage only
    uint32_t threadgroup_size[3] = {0, 0, 0};     // compute stage only: [numthreads] (reflection)
};

class DxilTranslator {
public:
    virtual ~DxilTranslator() = default;
    virtual const char* Name() const = 0;
    // False when the translator cannot translate anything (the fallback).
    virtual bool Available() const = 0;
    // Highest shader model the translator accepts, D3D_SHADER_MODEL encoding (0x62 = 6.2). The
    // device answers D3D12_FEATURE_SHADER_MODEL with it.
    virtual uint32_t HighestShaderModel() const = 0;
    // `dxil` is the D3D12_SHADER_BYTECODE the game passed (a DXBC container with a DXIL part).
    // `root_signature` may be null (the shader must then embed RTS0).
    // Thread-safe: the pipeline prepare step translates from several threads at once.
    virtual DxilTranslation Translate(const uint8_t* dxil, size_t size, DxilShaderStage stage,
                                      const RootSignatureDesc* root_signature) = 0;
    // The cache key Translate gives the same arguments (DxilTranslation::hash) without translating:
    // the prepare step names its work and its verdicts with it, so what it prepares is exactly what
    // the game asks for later. 0 when the translator has no cache (or the root signature does not
    // serialize).
    virtual uint64_t TranslationKey(const uint8_t* dxil, size_t size, DxilShaderStage stage,
                                    const RootSignatureDesc* root_signature) const {
        (void)dxil, (void)size, (void)stage, (void)root_signature;
        return 0;
    }
    // True when the translation under `key` is already in memory or in the on-disk cache (one
    // stat, no load).
    virtual bool HasTranslation(uint64_t key) const {
        (void)key;
        return false;
    }
    // What produced the output: name, converter version and the identity of the loaded library
    // (path, size, mtime), so caches and pipeline archives built by another converter are not
    // reused. Stable for the life of the process.
    virtual std::string Identity() const { return Name(); }
    // Crash memory and refusals for an in-process converter (macky::prep; OpenD3D12CompileGuard).
    // With a guard, each compile runs inside a marker (a crash is remembered for this macOS build),
    // a refusal is recorded under "msc:<hash hex>" with its reason, and a key with a verdict is not
    // compiled again: Translate fails with prep::RememberedReason. Default: ignored.
    virtual void SetCompileGuard(std::shared_ptr<prep::CompileGuard> guard) { (void)guard; }
};

// Compile-guard key of a translation (DxilTranslation::hash, which already folds the DXIL, stage,
// root signature and the translator's Identity()).
std::string DxilGuardKey(uint64_t translation_hash);   // "msc:<16 hex>"

// FNV-1a 64 of `size` bytes (the DXIL content hash used by the list and the source store).
uint64_t DxilContentHash(const void* data, size_t size);

// The fallback: Available() == false, every Translate fails with a logged reason.
std::unique_ptr<DxilTranslator> CreateUnavailableDxilTranslator();
// Metal Shader Converter (only in builds that found libmetalirconverter; see MetalShaderConverterLinked).
// `cache_dir` (e.g. ~/Library/Application Support/MackyGames/<Game>) keeps translated metallibs in
// "<cache_dir>/dxil/<key>.mkdx", keyed by DXIL bytes + stage + root signature + converter version;
// empty = memory cache only.
bool MetalShaderConverterLinked();
std::unique_ptr<DxilTranslator> CreateMetalShaderConverterTranslator(const std::string& cache_dir);
// Diagnostics: the converter's JSON for `desc`, built by the translator (false) or by the
// converter's own D3D12 blob import, IRVersionedRootSignatureDescriptorCreateFromBlob (true).
// Both must match. "" when the converter is not linked or rejects the description.
std::string MetalShaderConverterRootSignatureJson(const RootSignatureDesc& desc, bool via_blob_import);
// Diagnostics: the top-level argument buffer layout as the converter computes it
// (IRRootSignatureGetResourceLocations), to check ComputeRootArgumentLayout against. False when
// the converter is not linked or rejects the description.
bool MetalShaderConverterRootLayout(const RootSignatureDesc& desc, RootArgumentLayout* out);
// The best translator this build has (Metal Shader Converter if linked, else the fallback).
std::unique_ptr<DxilTranslator> CreateDefaultDxilTranslator(const std::string& cache_dir = "");

} // namespace macky::d3d12

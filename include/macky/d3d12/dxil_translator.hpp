#pragma once

#include "macky/d3d12/d3d12_root_signature.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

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

enum class ShaderStage : uint8_t { Vertex, Pixel, Hull, Domain, Geometry, Compute, Amplification, Mesh };
const char* ShaderStageName(ShaderStage stage);

struct DxilTranslation {
    bool ok = false;
    std::string error;              // why it failed (translator unavailable, converter diagnostic)
    std::vector<uint8_t> metallib;  // MTLLibrary bytes (newLibraryWithData)
    std::string entry;              // function name inside metallib
    uint64_t hash = 0;              // FNV-1a of DXIL bytes + root signature blob (cache key)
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
    virtual DxilTranslation Translate(const uint8_t* dxil, size_t size, ShaderStage stage,
                                      const RootSignatureDesc* root_signature) = 0;
};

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
// The best translator this build has (Metal Shader Converter if linked, else the fallback).
std::unique_ptr<DxilTranslator> CreateDefaultDxilTranslator(const std::string& cache_dir = "");

} // namespace macky::d3d12

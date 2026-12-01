#include "macky/d3d12/dxil_translator.hpp"

#include <cstdio>

namespace macky::d3d12 {

const char* ShaderStageName(ShaderStage stage) {
    switch (stage) {
        case ShaderStage::Vertex: return "vertex";
        case ShaderStage::Pixel: return "pixel";
        case ShaderStage::Hull: return "hull";
        case ShaderStage::Domain: return "domain";
        case ShaderStage::Geometry: return "geometry";
        case ShaderStage::Compute: return "compute";
        case ShaderStage::Amplification: return "amplification";
        case ShaderStage::Mesh: return "mesh";
    }
    return "?";
}

namespace {

class UnavailableDxilTranslator final : public DxilTranslator {
public:
    const char* Name() const override { return "unavailable"; }
    bool Available() const override { return false; }
    // D3D12 requires at least SM 5.1 from every device; nothing above it can be honoured here.
    uint32_t HighestShaderModel() const override { return 0x51; }
    DxilTranslation Translate(const uint8_t*, size_t size, ShaderStage stage, const RootSignatureDesc*) override {
        DxilTranslation t;
        t.error = "DXIL -> Metal translator not available in this build (Metal Shader Converter not linked)";
        if (logged_ < 8) {
            ++logged_;
            std::fprintf(stderr, "[dxil] pendiente: %s shader (%zu bytes) sin traducir: %s\n", ShaderStageName(stage),
                         size, t.error.c_str());
        }
        return t;
    }

private:
    int logged_ = 0;
};

} // namespace

std::unique_ptr<DxilTranslator> CreateUnavailableDxilTranslator() {
    return std::make_unique<UnavailableDxilTranslator>();
}

#if MACKY_HAS_METAL_IRCONVERTER
bool MetalShaderConverterLinked() { return true; }
// CreateMetalShaderConverterTranslator lives in dxil_translator_msc.cpp.
#else
bool MetalShaderConverterLinked() { return false; }
std::unique_ptr<DxilTranslator> CreateMetalShaderConverterTranslator(const std::string&) {
    return CreateUnavailableDxilTranslator();
}
std::string MetalShaderConverterRootSignatureJson(const RootSignatureDesc&, bool) { return {}; }
#endif

std::unique_ptr<DxilTranslator> CreateDefaultDxilTranslator(const std::string& cache_dir) {
    return MetalShaderConverterLinked() ? CreateMetalShaderConverterTranslator(cache_dir)
                                        : CreateUnavailableDxilTranslator();
}

} // namespace macky::d3d12

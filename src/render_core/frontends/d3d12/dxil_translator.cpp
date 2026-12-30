#include "macky/d3d12/dxil_translator.hpp"
#include "macky/shader_prep.hpp"

#include <dlfcn.h>

#include <atomic>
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

bool ParseDxilShaderStage(const std::string& text, DxilShaderStage* out) {
    std::string t;
    for (char c : text) t += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (t.size() > 2 && t[2] == '_') t.resize(2);   // a profile: "ps_6_0"
    static const struct {
        const char* a;
        const char* b;
        DxilShaderStage s;
    } kNames[] = {{"vs", "vertex", DxilShaderStage::Vertex},     {"ps", "pixel", DxilShaderStage::Pixel},
                  {"fs", "fragment", DxilShaderStage::Pixel},    {"hs", "hull", DxilShaderStage::Hull},
                  {"ds", "domain", DxilShaderStage::Domain},     {"gs", "geometry", DxilShaderStage::Geometry},
                  {"cs", "compute", DxilShaderStage::Compute},   {"as", "amplification", DxilShaderStage::Amplification},
                  {"ms", "mesh", DxilShaderStage::Mesh}};
    for (const auto& n : kNames) {
        if (t == n.a || t == n.b) {
            *out = n.s;
            return true;
        }
    }
    return false;
}

uint64_t DxilContentHash(const void* data, size_t size) {
    const auto* b = static_cast<const uint8_t*>(data);
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}

std::string DxilGuardKey(uint64_t translation_hash) { return "msc:" + prep::Hex64(translation_hash); }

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
        t.reason = "translator unavailable";
        if (logged_.fetch_add(1) < 8) {
            std::fprintf(stderr, "[dxil] pending: %s shader (%zu bytes) not translated: %s\n", ShaderStageName(stage),
                         size, t.error.c_str());
        }
        return t;
    }

private:
    std::atomic<int> logged_{0};
};

} // namespace

std::unique_ptr<DxilTranslator> CreateUnavailableDxilTranslator() {
    return std::make_unique<UnavailableDxilTranslator>();
}

#if MACKY_HAS_METAL_IRCONVERTER
bool MetalShaderConverterLinked() {
    static const bool there = ::dlsym(RTLD_DEFAULT, "IRCompilerCreate") != nullptr;  // linked weak: this Mac may not have it
    return there;
}
// CreateMetalShaderConverterTranslator lives in dxil_translator_msc.cpp.
#else
bool MetalShaderConverterLinked() { return false; }
std::unique_ptr<DxilTranslator> CreateMetalShaderConverterTranslator(const std::string&) {
    return CreateUnavailableDxilTranslator();
}
std::string MetalShaderConverterRootSignatureJson(const RootSignatureDesc&, bool) { return {}; }
bool MetalShaderConverterRootLayout(const RootSignatureDesc&, RootArgumentLayout*) { return false; }
#endif

std::unique_ptr<DxilTranslator> CreateDefaultDxilTranslator(const std::string& cache_dir) {
    return MetalShaderConverterLinked() ? CreateMetalShaderConverterTranslator(cache_dir)
                                        : CreateUnavailableDxilTranslator();
}

} // namespace macky::d3d12

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace macky {

enum class ShaderStage {
    Unknown,
    Vertex,
    Pixel,
};

struct ShaderConstantDef {
    uint32_t reg_index = 0;
    float value[4] = {0.0f, 0.0f, 0.0f, 0.0f};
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
};

/**
 * Translates D3D9 Shader Assembly (vs_1_1..vs_3_0, ps_2_0..ps_3_0) into Metal Shading Language (MSL).
 */
class D3D9ShaderTranslator {
public:
    static uint64_t HashSource(const std::string& source);
    TranslatedShader TranslateAsm(const std::string& d3d9_asm, const std::string& entry_name = "shader_main") const;
};

} // namespace macky

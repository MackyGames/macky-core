// prep::DxilConverter over a d3d12::DxilTranslator (see macky/d3d12/dxil_prep_converter.hpp).

#include "macky/d3d12/dxil_prep_converter.hpp"

namespace macky::d3d12 {

bool DxilTranslatorConverter::Read(const prep::DxilInput& input, DxilShaderStage* stage, RootSignatureDesc* rs,
                                   bool* has_rs, std::string* why) const {
    if (!ParseDxilShaderStage(input.stage.empty() ? input.profile : input.stage, stage)) {
        *why = "unknown shader stage '" + (input.stage.empty() ? input.profile : input.stage) + "'";
        return false;
    }
    *has_rs = false;
    if (!input.root_signature_blob.empty()) {
        std::string err;
        if (!ParseRootSignature(input.root_signature_blob.data(), input.root_signature_blob.size(), *rs, err)) {
            *why = "root signature: " + err;
            return false;
        }
        *has_rs = true;
    } else if (!input.root_signature.empty()) {
        // A JSON path is the CLI's way; in process the converter takes the D3D12 blob.
        *why = "root signature JSON is for the CLI: pass root_signature_blob";
        return false;
    }
    return true;
}

uint64_t DxilTranslatorConverter::KeyOf(const prep::DxilInput& input) const {
    DxilShaderStage stage;
    RootSignatureDesc rs;
    bool has_rs = false;
    std::string why;
    if (input.container.empty() || !Read(input, &stage, &rs, &has_rs, &why)) return 0;
    return translator_.TranslationKey(input.container.data(), input.container.size(), stage, has_rs ? &rs : nullptr);
}

std::string DxilTranslatorConverter::Key(const prep::DxilInput& input) const {
    const uint64_t k = KeyOf(input);
    return k ? prep::Hex64(k) : std::string();
}

bool DxilTranslatorConverter::Cached(const prep::DxilInput& input) const {
    const uint64_t k = KeyOf(input);
    return k && translator_.HasTranslation(k);
}

prep::ConvertResult DxilTranslatorConverter::Convert(const prep::DxilInput& input, const std::string& output_path) {
    (void)output_path;   // OwnsOutput: the translation goes to the translator's cache
    prep::ConvertResult r;
    DxilShaderStage stage;
    RootSignatureDesc rs;
    bool has_rs = false;
    if (!Read(input, &stage, &rs, &has_rs, &r.reason)) return r;
    const DxilTranslation t =
        translator_.Translate(input.container.data(), input.container.size(), stage, has_rs ? &rs : nullptr);
    r.ok = t.ok;
    if (!t.ok) r.reason = !t.reason.empty() ? t.reason : !t.error.empty() ? t.error : "translation failed";
    return r;
}

} // namespace macky::d3d12

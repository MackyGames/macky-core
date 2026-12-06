#pragma once

// prep::PrepareDxil over the D3D12 frontend's own translator (pure C++17 header).
//
// The prepare step and the game must convert the same way and look up the same key, or every
// shader prepared before the first frame is converted again when the game creates its PSO. This
// adapter is that seam: Convert calls DxilTranslator::Translate (Metal Shader Converter in this
// process, one IRCompiler per worker thread, the same settings and root signature handling the
// runtime uses) and the translation lands in the translator's own cache (<cache>/dxil/<key>.mkdx),
// the one CreatePipelineState reads. Key() is DxilTranslator::TranslationKey in hex, Identity() is
// the translator's Identity(): the converter identity of the runtime.
//
//   auto translator = d3d12::CreateMetalShaderConverterTranslator(cache_dir);  // the game's one
//   d3d12::DxilTranslatorConverter conv(*translator);
//   prep::DxilInput in;  in.stage = "ps";  in.container = dxil;  in.root_signature_blob = rts0;
//   prep::PrepareDxil({in}, conv, {cache_dir, manifest_path, {}});
//
// Verdicts: PrepareDxil keeps its negative file and crash markers in
// <cache>/metallib/<id-...>/ (Identity() digested); the translator still applies its own compile
// guard (<cache>/d3d12_guard) when the game set one.

#include "macky/d3d12/dxil_translator.hpp"
#include "macky/shader_prep.hpp"

namespace macky::d3d12 {

class DxilTranslatorConverter final : public prep::DxilConverter {
public:
    // `translator` must outlive the converter (and be thread-safe, as Translate already is).
    explicit DxilTranslatorConverter(DxilTranslator& translator) : translator_(translator) {}

    bool Available() const override { return translator_.Available(); }
    std::string Identity() const override { return translator_.Identity(); }
    bool InProcess() const override { return true; }
    bool OwnsOutput() const override { return true; }
    // "<16 hex of DxilTranslation::hash>"; "" when the stage is unknown, the root signature blob does
    // not parse, or the translator has no key.
    std::string Key(const prep::DxilInput& input) const override;
    bool Cached(const prep::DxilInput& input) const override;
    // Translates into the translator's cache; `output_path` is not written (OwnsOutput).
    prep::ConvertResult Convert(const prep::DxilInput& input, const std::string& output_path) override;

private:
    // Stage and root signature of `input`; false (and *why) when either cannot be read.
    bool Read(const prep::DxilInput& input, DxilShaderStage* stage, RootSignatureDesc* rs, bool* has_rs,
              std::string* why) const;
    uint64_t KeyOf(const prep::DxilInput& input) const;

    DxilTranslator& translator_;
};

} // namespace macky::d3d12

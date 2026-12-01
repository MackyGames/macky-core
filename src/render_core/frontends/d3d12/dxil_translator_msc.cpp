// DXIL -> Metal through Apple's Metal Shader Converter (libmetalirconverter). Built only when
// CMake finds the library (MACKY_HAS_METAL_IRCONVERTER); dxil_translator.cpp falls back to the
// unavailable translator otherwise.
//
// Each translation takes the root signature the game created (CreateRootSignature) and sets it as
// the global root signature: AoMRT is bindless and no shader embeds RTS0, so without it 2 542 of
// 2 964 shaders fail with "Unbounded arrays require specifying a root signature"
// (knowledge/metal-shader-converter/measured-dxil-conversion.md). The D3D12 blob is decoded by
// d3d12_root_signature (RTS0) and rebuilt as an IRVersionedRootSignatureDescriptor; the manual
// documents no blob import (knowledge/metal-shader-converter/manual-4.0.md#root-signature-json).
//
// Minimum deployment target macOS 15.0.0: without it the converter rejects dx.op.atomicBinOp on
// globallycoherent textures (measured on AoMRT; manual: globally-coherent memory requires macOS 15).

#include "macky/d3d12/dxil_translator.hpp"

#include <metal_irconverter/ir_version.h>
#include <metal_irconverter/metal_irconverter.h>

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace macky::d3d12 {

namespace {

constexpr const char* kDeploymentTarget = "15.0.0";
// Bump when the key or the file format changes (also folds in the converter version).
constexpr uint32_t kCacheFormat = 1;
constexpr uint32_t kCacheMagic = 0x58444B4Du;   // "MKDX"

uint64_t Fnv(uint64_t h, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}

IRShaderStage ToIrStage(ShaderStage s) {
    switch (s) {
        case ShaderStage::Vertex: return IRShaderStageVertex;
        case ShaderStage::Pixel: return IRShaderStageFragment;
        case ShaderStage::Hull: return IRShaderStageHull;
        case ShaderStage::Domain: return IRShaderStageDomain;
        case ShaderStage::Geometry: return IRShaderStageGeometry;
        case ShaderStage::Compute: return IRShaderStageCompute;
        case ShaderStage::Amplification: return IRShaderStageAmplification;
        case ShaderStage::Mesh: return IRShaderStageMesh;
    }
    return IRShaderStageInvalid;
}

const char* ErrorName(uint32_t code) {
    static const char* const kNames[] = {
        "NoError", "ShaderRequiresRootSignature", "UnrecognizedRootSignatureDescriptor",
        "UnrecognizedParameterTypeInRootSignature", "ResourceNotReferencedByRootSignature",
        "ShaderIncompatibleWithDualSourceBlending", "UnsupportedWaveSize", "UnsupportedInstruction",
        "CompilationError", "FailedToSynthesizeStageInFunction", "FailedToSynthesizeStreamOutFunction",
        "FailedToSynthesizeIndirectIntersectionFunction", "UnableToVerifyModule", "UnableToLinkModule",
        "UnrecognizedDXILHeader", "InvalidRaytracingAttribute", "NullHullShaderInputOutputMismatch",
        "InvalidRaytracingUserAttributeSize", "IncorrectHitgroupType", "FP64Usage"};
    return code < sizeof(kNames) / sizeof(kNames[0]) ? kNames[code] : "Unknown";
}

std::string Describe(IRError* err) {
    if (!err) return "no error object";
    const uint32_t code = IRErrorGetCode(err);
    std::string s = std::string("IRErrorCode") + ErrorName(code) + " (" + std::to_string(code) + ")";
    IRErrorDestroy(err);
    return s;
}

// RootSignatureDesc (D3D12 RTS0 contents) -> the converter's descriptor, always version 1.1:
// IRRootSignatureCreateFromDescriptor answers IRErrorCodeUnrecognizedRootSignatureDescriptor for
// 1.0 descriptors (measured, MSC 4.0.3). 1.0 is promoted exactly as the converter's own blob import
// (IRVersionedRootSignatureDescriptorCreateFromBlob) promotes it: every descriptor range gets
// DESCRIPTORS_VOLATILE | DATA_VOLATILE (3), samplers included, and root descriptors DATA_VOLATILE.
// The equivalence is checked by MetalShaderConverterRootSignatureJson in the tests.
class IrRootSignatureBuilder {
public:
    explicit IrRootSignatureBuilder(const RootSignatureDesc& d) {
        const bool v10 = d.version != kRootSignatureVersion1_1;
        v_.version = IRRootSignatureVersion_1_1;
        for (const StaticSampler& s : d.samplers) {
            IRStaticSamplerDescriptor x{};
            x.Filter = static_cast<IRFilter>(s.filter);
            x.AddressU = static_cast<IRTextureAddressMode>(s.address_u);
            x.AddressV = static_cast<IRTextureAddressMode>(s.address_v);
            x.AddressW = static_cast<IRTextureAddressMode>(s.address_w);
            x.MipLODBias = s.mip_lod_bias;
            x.MaxAnisotropy = s.max_anisotropy;
            x.ComparisonFunc = static_cast<IRComparisonFunction>(s.comparison_func);
            x.BorderColor = static_cast<IRStaticBorderColor>(s.border_color);
            x.MinLOD = s.min_lod;
            x.MaxLOD = s.max_lod;
            x.ShaderRegister = s.shader_register;
            x.RegisterSpace = s.space;
            x.ShaderVisibility = static_cast<IRShaderVisibility>(s.visibility);
            samplers_.push_back(x);
        }
        ranges_.resize(d.params.size());
        for (size_t i = 0; i < d.params.size(); ++i) {
            const RootParameter& p = d.params[i];
            IRRootParameter1 x{};
            x.ParameterType = static_cast<IRRootParameterType>(p.type);
            x.ShaderVisibility = static_cast<IRShaderVisibility>(p.visibility);
            if (p.type == kRootParamDescriptorTable) {
                for (const RootDescriptorRange& r : p.ranges)
                    ranges_[i].push_back({static_cast<IRDescriptorRangeType>(r.type), r.num_descriptors,
                                          r.base_register, r.space,
                                          static_cast<IRDescriptorRangeFlags>(v10 ? 3u : r.flags), r.offset});
                x.DescriptorTable.NumDescriptorRanges = static_cast<uint32_t>(ranges_[i].size());
                x.DescriptorTable.pDescriptorRanges = ranges_[i].data();
            } else if (p.type == kRootParam32BitConstants) {
                x.Constants = {p.shader_register, p.space, p.num_32bit_values};
            } else {
                x.Descriptor = {p.shader_register, p.space, static_cast<IRRootDescriptorFlags>(v10 ? 2u : p.flags)};
            }
            params_.push_back(x);
        }
        auto& r = v_.desc_1_1;
        r.NumParameters = static_cast<uint32_t>(params_.size());
        r.pParameters = params_.data();
        r.NumStaticSamplers = static_cast<uint32_t>(samplers_.size());
        r.pStaticSamplers = samplers_.data();
        r.Flags = static_cast<IRRootSignatureFlags>(d.flags);
    }
    const IRVersionedRootSignatureDescriptor& Get() const { return v_; }

private:
    IRVersionedRootSignatureDescriptor v_{};
    std::vector<IRStaticSamplerDescriptor> samplers_;
    std::vector<IRRootParameter1> params_;
    std::vector<std::vector<IRDescriptorRange1>> ranges_;
};

class MscTranslator final : public DxilTranslator {
public:
    explicit MscTranslator(std::string cache_dir) : cache_dir_(std::move(cache_dir)) {
        compiler_ = IRCompilerCreate();
        if (compiler_) IRCompilerSetMinimumDeploymentTarget(compiler_, IROperatingSystem_macOS, kDeploymentTarget);
        if (!cache_dir_.empty()) {
            ::mkdir(cache_dir_.c_str(), 0755);   // parent (…/MackyGames/<Game>) is the caller's
            cache_dir_ += "/dxil";
            ::mkdir(cache_dir_.c_str(), 0755);
        }
    }
    ~MscTranslator() override {
        for (auto& kv : root_sigs_) IRRootSignatureDestroy(kv.second);
        if (compiler_) IRCompilerDestroy(compiler_);
    }

    const char* Name() const override { return "metal-shader-converter"; }
    bool Available() const override { return compiler_ != nullptr; }
    // The converter's feature matrix lists SM 6.0 .. 6.6 (with partial features); D3D_SHADER_MODEL_6_6.
    uint32_t HighestShaderModel() const override { return 0x66; }

    DxilTranslation Translate(const uint8_t* dxil, size_t size, ShaderStage stage,
                              const RootSignatureDesc* rs) override {
        DxilTranslation t;
        if (!compiler_) { t.error = "IRCompilerCreate failed"; return t; }
        std::vector<uint8_t> rs_blob;
        std::string err;
        if (rs && !SerializeRootSignature(*rs, rs_blob, err)) { t.error = "root signature: " + err; return t; }
        uint64_t key = Fnv(0xcbf29ce484222325ull, dxil, size);
        const auto st = static_cast<uint8_t>(stage);
        key = Fnv(key, &st, 1);
        key = Fnv(key, rs_blob.data(), rs_blob.size());
        key = Fnv(key, &kCacheFormat, sizeof(kCacheFormat));
        const int ver[3] = {IR_VERSION_MAJOR, IR_VERSION_MINOR, IR_VERSION_PATCH};
        key = Fnv(key, ver, sizeof(ver));
        key = Fnv(key, kDeploymentTarget, std::strlen(kDeploymentTarget));
        t.hash = key;
        if (auto it = memory_.find(key); it != memory_.end()) return it->second;
        if (LoadDisk(key, t)) { memory_[key] = t; ++disk_hits_; return t; }

        IRRootSignature* root = nullptr;
        if (rs) {
            const uint64_t rk = Fnv(0xcbf29ce484222325ull, rs_blob.data(), rs_blob.size());
            auto it = root_sigs_.find(rk);
            if (it == root_sigs_.end()) {
                IrRootSignatureBuilder b(*rs);
                IRError* e = nullptr;
                root = IRRootSignatureCreateFromDescriptor(&b.Get(), &e);
                if (!root) {
                    t.error = "IRRootSignatureCreateFromDescriptor: " + Describe(e);
                    Log(stage, size, t.error);
                    return t;
                }
                root_sigs_.emplace(rk, root);
            } else {
                root = it->second;
            }
        }
        // As vkd3d-proton (knowledge/directx/vkd3d-proton-d3d12.md): the PSO's root signature wins and
        // an RTS0 embedded in the DXIL is only used when the PSO brings none.
        IRCompilerSetGlobalRootSignature(compiler_, root);
        IRCompilerIgnoreRootSignature(compiler_, root != nullptr);

        IRObject* in = IRObjectCreateFromDXIL(dxil, size, IRBytecodeOwnershipNone);
        IRError* e = nullptr;
        IRObject* out = in ? IRCompilerAllocCompileAndLink(compiler_, nullptr, in, &e) : nullptr;
        if (in) IRObjectDestroy(in);
        if (!out) {
            t.error = "IRCompilerAllocCompileAndLink: " + Describe(e);
            Log(stage, size, t.error);
            return t;
        }
        IRMetalLibBinary* lib = IRMetalLibBinaryCreate();
        IRShaderReflection* refl = IRShaderReflectionCreate();
        const IRShaderStage irs = ToIrStage(stage);
        if (IRObjectGetMetalLibBinary(out, irs, lib)) {
            t.metallib.resize(IRMetalLibGetBytecodeSize(lib));
            IRMetalLibGetBytecode(lib, t.metallib.data());
        }
        if (IRObjectGetReflection(out, irs, refl))
            if (const char* n = IRShaderReflectionGetEntryPointFunctionName(refl)) t.entry = n;
        IRShaderReflectionDestroy(refl);
        IRMetalLibBinaryDestroy(lib);
        IRObjectDestroy(out);
        if (t.metallib.empty() || t.entry.empty()) {
            t.metallib.clear();
            t.error = std::string("no metallib/entry point for the ") + ShaderStageName(stage) +
                      " stage (shader of another stage?)";
            Log(stage, size, t.error);
            return t;
        }
        t.ok = true;
        SaveDisk(key, t);
        memory_[key] = t;
        return t;
    }

private:
    void Log(ShaderStage stage, size_t size, const std::string& why) {
        if (logged_ < 16) {
            ++logged_;
            std::fprintf(stderr, "[dxil] %s shader (%zu bytes) sin traducir: %s\n", ShaderStageName(stage), size,
                         why.c_str());
        }
    }
    std::string PathFor(uint64_t key) const {
        char name[32];
        std::snprintf(name, sizeof(name), "/%016llx.mkdx", static_cast<unsigned long long>(key));
        return cache_dir_ + name;
    }
    // File: magic, format, u32 entry length, entry, metallib bytes. Only metadata the converter
    // produced from the user's own copy; it lives in Application Support, never in the repo.
    bool LoadDisk(uint64_t key, DxilTranslation& t) const {
        if (cache_dir_.empty()) return false;
        std::ifstream f(PathFor(key), std::ios::binary);
        if (!f) return false;
        std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), {});
        uint32_t h[3];
        if (b.size() < sizeof(h)) return false;
        std::memcpy(h, b.data(), sizeof(h));
        if (h[0] != kCacheMagic || h[1] != kCacheFormat || b.size() < sizeof(h) + h[2] + 1) return false;
        t.entry.assign(reinterpret_cast<const char*>(b.data() + sizeof(h)), h[2]);
        t.metallib.assign(b.begin() + static_cast<long>(sizeof(h) + h[2]), b.end());
        t.ok = true;
        return true;
    }
    // Atomic: write <file>.tmp, fsync, rename.
    void SaveDisk(uint64_t key, const DxilTranslation& t) const {
        if (cache_dir_.empty()) return;
        const std::string path = PathFor(key), tmp = path + ".tmp";
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return;
        const uint32_t h[3] = {kCacheMagic, kCacheFormat, static_cast<uint32_t>(t.entry.size())};
        bool ok = ::write(fd, h, sizeof(h)) == static_cast<ssize_t>(sizeof(h)) &&
                  ::write(fd, t.entry.data(), t.entry.size()) == static_cast<ssize_t>(t.entry.size()) &&
                  ::write(fd, t.metallib.data(), t.metallib.size()) == static_cast<ssize_t>(t.metallib.size());
        ok = ok && ::fsync(fd) == 0;
        ::close(fd);
        if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) ::unlink(tmp.c_str());
    }

    IRCompiler* compiler_ = nullptr;
    std::string cache_dir_;
    std::unordered_map<uint64_t, IRRootSignature*> root_sigs_;
    std::unordered_map<uint64_t, DxilTranslation> memory_;
    int logged_ = 0;
    int disk_hits_ = 0;
};

} // namespace

std::string MetalShaderConverterRootSignatureJson(const RootSignatureDesc& desc, bool via_blob_import) {
    std::string out;
    if (via_blob_import) {
        std::vector<uint8_t> blob;
        std::string err;
        if (!SerializeRootSignature(desc, blob, err)) return out;
        IRError* e = nullptr;
        IRVersionedRootSignatureDescriptor* d =
            IRVersionedRootSignatureDescriptorCreateFromBlob(blob.data(), static_cast<uint32_t>(blob.size()), &e);
        if (!d) { if (e) IRErrorDestroy(e); return out; }
        if (const char* j = IRVersionedRootSignatureDescriptorCopyJSONString(d)) {
            out = j;
            IRVersionedRootSignatureDescriptorReleaseString(j);
        }
        IRVersionedRootSignatureDescriptorRelease(d);
        return out;
    }
    IrRootSignatureBuilder b(desc);
    if (const char* j = IRVersionedRootSignatureDescriptorCopyJSONString(&b.Get())) {
        out = j;
        IRVersionedRootSignatureDescriptorReleaseString(j);
    }
    return out;
}

std::unique_ptr<DxilTranslator> CreateMetalShaderConverterTranslator(const std::string& cache_dir) {
    return std::make_unique<MscTranslator>(cache_dir);
}

} // namespace macky::d3d12

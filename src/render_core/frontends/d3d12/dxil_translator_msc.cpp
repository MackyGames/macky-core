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
//
// Threading: the manual says an IRCompiler is not reentrant, so every thread gets its own
// (VIvid creates one per conversion, crates/victory-metal/src/msc.rs L580-620); the memory cache
// and the root signature cache are behind one mutex. Compatibility flags SamplerLODBias and
// TextureMinLODClamp are always on, as in VIvid (msc.rs L86-95, L616): without them the converter
// ignores the LOD bias and min-LOD clamp carried by descriptor entries. They are part of the key.

#include "macky/d3d12/d3d12_pso_list.hpp"
#include "macky/d3d12/dxil_translator.hpp"
#include "macky/shader_prep.hpp"

#include <metal_irconverter/ir_version.h>
#include <metal_irconverter/metal_irconverter.h>

#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <fstream>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace macky::d3d12 {

namespace {

constexpr const char* kDeploymentTarget = "15.0.0";
// Bump when the key or the file format changes (also folds in the converter version).
// 2: compatibility flags in the key, converter identity in the key, vertex inputs in the file.
// 3: compute threadgroup size in the file.
// 4: the output configuration (OutputConfig) in the key.
// 5: geometry/tessellation emulation (flag, input topology and layout in the key; emulation
//    reflection and the stage-in metallib in the file).
constexpr uint32_t kCacheFormat = 5;
constexpr uint32_t kCompatibilityFlags = IRCompatibilityFlagSamplerLODBias | IRCompatibilityFlagTextureMinLODClamp;
static_assert(IR_VERSION_MAJOR >= 3, "Metal Shader Converter 3.0 is the floor (texture arrays, manual 4.0 p. 6-7)");
constexpr uint32_t kCacheMagic = 0x58444B4Du;   // "MKDX"

// Converter settings that change the metallib of a stage (MetalHorizon docs/PASSATION-IA.md:724-726
// lists them: dual-source blending, depth feedback, int / unorm8 render target masks, sample mask).
// The converter resets each of them after every compile (metal_irconverter.h), so Translate sets
// the ones marked `set` before each compile, and the whole struct is folded into the cache key:
// a translation made with other settings is never served. Today none is set (the converter's own
// defaults, what the runtime has always used). SetUnorm8RTMask is not in MSC 4.0.3's header; when a
// newer converter brings it, it gets a field here before anyone calls it.
struct OutputConfig {
    uint8_t dual_source_set = 0, dual_source = 0;         // IRDualSourceBlendingConfiguration
    uint8_t depth_feedback_set = 0, depth_feedback = 0;   // IRDepthFeedbackConfiguration
    uint8_t int_rt_mask_set = 0, int_rt_mask = 0;         // IRCompilerSetIntRTMask
    uint8_t sample_mask_set = 0, pad = 0;
    uint32_t sample_mask = 0xFFFFFFFFu;                   // IRCompilerSetSampleMask (converter default)
};
static_assert(sizeof(OutputConfig) == 12, "OutputConfig is hashed as bytes: no padding");
constexpr OutputConfig kOutputConfig{};

void ApplyOutputConfig(IRCompiler* c, const OutputConfig& o) {
    if (o.dual_source_set)
        IRCompilerSetDualSourceBlendingConfiguration(c, static_cast<IRDualSourceBlendingConfiguration>(o.dual_source));
    if (o.depth_feedback_set)
        IRCompilerSetDepthFeedbackConfiguration(c, static_cast<IRDepthFeedbackConfiguration>(o.depth_feedback));
    if (o.int_rt_mask_set) IRCompilerSetIntRTMask(c, o.int_rt_mask);
    if (o.sample_mask_set) IRCompilerSetSampleMask(c, o.sample_mask);
}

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

// `err` is destroyed. `with_payload`: the error came from IRCompilerAllocCompileAndLink, whose
// payload is the converter's message as a C string ("<Name> : <detail>", what the CLI prints;
// VIvid reads it the same way, msc.rs L630-645). Other calls' payloads are typed structs.
// `reason` gets the grouping text: the code name plus the first line of the message.
std::string Describe(IRError* err, bool with_payload, std::string* reason) {
    if (!err) {
        if (reason) *reason = "no error object";
        return "no error object";
    }
    const uint32_t code = IRErrorGetCode(err);
    std::string s = std::string("IRErrorCode") + ErrorName(code) + " (" + std::to_string(code) + ")";
    std::string r = std::string("IRErrorCode") + ErrorName(code);
    if (with_payload) {
        if (const auto* p = static_cast<const char*>(IRErrorGetPayload(err))) {
            const std::string msg(p, strnlen(p, 4096));
            if (!msg.empty()) {
                s += ": " + msg;
                std::string first = msg.substr(0, msg.find('\n'));
                if (first.size() > 160) first.resize(160);
                r += ": " + first;
            }
        }
    }
    IRErrorDestroy(err);
    if (reason) *reason = r;
    return s;
}

// The loaded converter: install path, size and mtime of the image that holds IRCompilerCreate.
// A converter update changes it even when IR_VERSION_* (the headers we built with) does not.
std::string ConverterIdentity() {
    std::string id = "msc " + std::to_string(IR_VERSION_MAJOR) + "." + std::to_string(IR_VERSION_MINOR) + "." +
                     std::to_string(IR_VERSION_PATCH);
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void*>(&IRCompilerCreate), &info) && info.dli_fname) {
        id += std::string(" ") + info.dli_fname;
        struct stat st{};
        if (::stat(info.dli_fname, &st) == 0)
            id += " " + std::to_string(static_cast<long long>(st.st_size)) + " " +
                  std::to_string(static_cast<long long>(st.st_mtimespec.tv_sec));
    }
    return id;
}

// One IRCompiler per thread, configured once; destroyed when the thread ends.
struct ThreadCompiler {
    IRCompiler* c = nullptr;
    ThreadCompiler() {
        c = IRCompilerCreate();
        if (!c) return;
        IRCompilerSetMinimumDeploymentTarget(c, IROperatingSystem_macOS, kDeploymentTarget);
        IRCompilerSetCompatibilityFlags(c, static_cast<IRCompatibilityFlags>(kCompatibilityFlags));
    }
    ~ThreadCompiler() {
        if (c) IRCompilerDestroy(c);
    }
    ThreadCompiler(const ThreadCompiler&) = delete;
    ThreadCompiler& operator=(const ThreadCompiler&) = delete;
};

IRCompiler* CompilerForThisThread() {
    thread_local ThreadCompiler tc;
    return tc.c;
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
    explicit MscTranslator(std::string cache_dir) : cache_dir_(std::move(cache_dir)), identity_(ConverterIdentity()) {
        available_ = CompilerForThisThread() != nullptr;
        if (!cache_dir_.empty()) {
            ::mkdir(cache_dir_.c_str(), 0755);   // parent (…/MackyGames/<Game>) is the caller's
            cache_dir_ += "/dxil";
            ::mkdir(cache_dir_.c_str(), 0755);
        }
    }
    ~MscTranslator() override {
        // Thread compilers may still name a root signature as their global one; it is always
        // replaced before the next compile, so only the objects are released here.
        for (auto& kv : root_sigs_) IRRootSignatureDestroy(kv.second);
    }

    const char* Name() const override { return "metal-shader-converter"; }
    bool Available() const override { return available_; }
    // The converter's feature matrix lists SM 6.0 .. 6.6 (with partial features); D3D_SHADER_MODEL_6_6.
    uint32_t HighestShaderModel() const override { return 0x66; }
    std::string Identity() const override { return identity_; }
    void SetCompileGuard(std::shared_ptr<prep::CompileGuard> guard) override {
        std::lock_guard<std::mutex> lock(mu_);
        guard_ = std::move(guard);
    }

    uint64_t TranslationKey(const uint8_t* dxil, size_t size, ShaderStage stage,
                            const RootSignatureDesc* rs) const override {
        std::vector<uint8_t> rs_blob;
        std::string err;
        if (rs && !SerializeRootSignature(*rs, rs_blob, err)) return 0;
        return Key(dxil, size, stage, rs_blob, nullptr);
    }
    bool HasTranslation(uint64_t key) const override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (memory_.count(key)) return true;
        }
        struct stat st{};
        return !cache_dir_.empty() && ::stat(PathFor(key).c_str(), &st) == 0 && st.st_size > 16;
    }

    DxilTranslation Translate(const uint8_t* dxil, size_t size, ShaderStage stage,
                              const RootSignatureDesc* rs) override {
        return Run(dxil, size, stage, rs, nullptr);
    }
    DxilTranslation TranslateEmulated(const uint8_t* dxil, size_t size, ShaderStage stage, const RootSignatureDesc* rs,
                                      const DxilEmulation& emu) override {
        return Run(dxil, size, stage, rs, &emu);
    }

private:
    DxilTranslation Run(const uint8_t* dxil, size_t size, ShaderStage stage, const RootSignatureDesc* rs,
                        const DxilEmulation* emu) {
        DxilTranslation t;
        t.dxil_hash = DxilContentHash(dxil, size);
        IRCompiler* compiler = CompilerForThisThread();
        if (!compiler) {
            t.error = t.reason = "IRCompilerCreate failed";
            return t;
        }
        std::vector<uint8_t> rs_blob;
        std::string err;
        if (rs && !SerializeRootSignature(*rs, rs_blob, err)) {
            t.error = "root signature: " + err;
            t.reason = "root signature: serialize";
            return t;
        }
        const uint64_t key = Key(dxil, size, stage, rs_blob, emu);
        t.hash = key;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (auto it = memory_.find(key); it != memory_.end()) return it->second;
        }
        if (LoadDisk(key, t)) {
            std::lock_guard<std::mutex> lock(mu_);
            memory_[key] = t;
            ++disk_hits_;
            return t;
        }

        // Compile guard (macky::prep): a verdict of an earlier run skips the converter. A refusal
        // keeps its reason (the PSO is dropped under the same text every start); a crash or a
        // timeout on this macOS build reads "crashed compiler (remembered)" / "... timed out ...".
        std::shared_ptr<prep::CompileGuard> guard;
        {
            std::lock_guard<std::mutex> lock(mu_);
            guard = guard_;
        }
        const std::string guard_key = guard ? DxilGuardKey(key) : std::string();
        if (guard && guard->Negative()) {
            if (const std::optional<prep::NegativeEntry> e = guard->Negative()->Find(guard_key)) {
                t.reason = prep::RememberedReason(*e);
                t.error = t.reason + " (remembered verdict, not converted again)";
                Log(stage, size, t.error);
                return t;
            }
        }
        // The converter runs in this process: a crash in it takes the game down. The marker stays
        // on disk until this translation returns, so the next start skips it instead of crashing
        // again. Refusals are recorded with their reason (reset when Identity() changes).
        prep::CompileGuard::Scope scope;
        if (guard) {
            char stages[48];
            std::snprintf(stages, sizeof(stages), "%s:%016llx", ShaderStageName(stage),
                          static_cast<unsigned long long>(t.dxil_hash));
            scope = guard->Begin(guard_key, stages);
        }
        const auto started = std::chrono::steady_clock::now();
        auto refuse = [&](DxilTranslation& r) -> DxilTranslation& {
            if (guard && guard->Negative()) guard->Negative()->Add(guard_key, prep::NegativeKind::Failed, r.reason);
            return r;
        };

        IRRootSignature* root = nullptr;
        if (rs) {
            const uint64_t rk = Fnv(0xcbf29ce484222325ull, rs_blob.data(), rs_blob.size());
            std::lock_guard<std::mutex> lock(mu_);
            auto it = root_sigs_.find(rk);
            if (it == root_sigs_.end()) {
                IrRootSignatureBuilder b(*rs);
                IRError* e = nullptr;
                root = IRRootSignatureCreateFromDescriptor(&b.Get(), &e);
                if (!root) {
                    std::string why;
                    t.error = "IRRootSignatureCreateFromDescriptor: " + Describe(e, false, &why);
                    t.reason = "root signature: " + why;
                    Log(stage, size, t.error);
                    return refuse(t);
                }
                root_sigs_.emplace(rk, root);   // lives as long as the translator (shared by threads)
            } else {
                root = it->second;
            }
        }
        // As vkd3d-proton (knowledge/directx/vkd3d-proton-d3d12.md): the PSO's root signature wins and
        // an RTS0 embedded in the DXIL is only used when the PSO brings none.
        IRCompilerSetGlobalRootSignature(compiler, root);
        IRCompilerIgnoreRootSignature(compiler, root != nullptr);
        ApplyOutputConfig(compiler, kOutputConfig);   // reset by the converter after each compile
        // Emulation settings persist in the compiler (metal_irconverter.h): set on every compile,
        // so a thread's compiler never carries one PSO's mode into the next.
        IRCompilerEnableGeometryAndTessellationEmulation(compiler, emu != nullptr);
        IRCompilerSetStageInGenerationMode(compiler, emu && stage == ShaderStage::Vertex
                                                         ? IRStageInCodeGenerationModeUseSeparateStageInFunction
                                                         : IRStageInCodeGenerationModeUseMetalVertexFetch);
        IRCompilerSetInputTopology(compiler, static_cast<IRInputTopology>(emu ? emu->input_topology : 0u));

        // Guarded by `scope` above. The compile is synchronous and in-process, so the 60 s cap
        // cannot interrupt it: one that ran past it is recorded as a "timeout" verdict afterwards.
        IRObject* in = IRObjectCreateFromDXIL(dxil, size, IRBytecodeOwnershipNone);
        IRError* e = nullptr;
        IRObject* out = in ? IRCompilerAllocCompileAndLink(compiler, nullptr, in, &e) : nullptr;
        if (in) IRObjectDestroy(in);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        if (!out) {
            std::string why;
            t.error = "IRCompilerAllocCompileAndLink: " + Describe(e, true, &why);
            t.reason = why;
            Log(stage, size, t.error);
            return refuse(t);
        }
        if (guard && seconds > prep::CompileGuard::kCapSeconds) guard->RecordTimeout(guard_key, seconds);
        IRMetalLibBinary* lib = IRMetalLibBinaryCreate();
        IRShaderReflection* refl = IRShaderReflectionCreate();
        const IRShaderStage irs = ToIrStage(stage);
        if (IRObjectGetMetalLibBinary(out, irs, lib)) {
            t.metallib.resize(IRMetalLibGetBytecodeSize(lib));
            IRMetalLibGetBytecode(lib, t.metallib.data());
        }
        bool stage_in_failed = false;
        if (IRObjectGetReflection(out, irs, refl)) {
            if (const char* n = IRShaderReflectionGetEntryPointFunctionName(refl)) t.entry = n;
            if (emu) {
                t.emulated = true;
                stage_in_failed = !ReflectEmulation(compiler, refl, stage, *emu, &t);
            }
            if (stage == ShaderStage::Vertex) {
                IRVersionedVSInfo vs{};
                if (IRShaderReflectionCopyVertexInfo(refl, IRReflectionVersion_1_0, &vs)) {
                    for (size_t i = 0; i < vs.info_1_0.num_vertex_inputs; ++i) {
                        const IRVertexInputInfo_1_0& v = vs.info_1_0.vertex_inputs[i];
                        t.vertex_inputs.push_back({v.name ? v.name : "", v.attributeIndex});
                    }
                    IRShaderReflectionReleaseVertexInfo(&vs);
                }
            }
            if (stage == ShaderStage::Compute) {
                // [numthreads]: Metal takes the threadgroup size at dispatch, not from the function.
                IRVersionedCSInfo cs{};
                if (IRShaderReflectionCopyComputeInfo(refl, IRReflectionVersion_1_0, &cs)) {
                    for (int i = 0; i < 3; ++i) t.threadgroup_size[i] = cs.info_1_0.tg_size[i];
                    IRShaderReflectionReleaseComputeInfo(&cs);
                }
            }
        }
        IRShaderReflectionDestroy(refl);
        IRMetalLibBinaryDestroy(lib);
        IRObjectDestroy(out);
        if (stage_in_failed) {
            t.metallib.clear();
            if (t.error.empty()) t.error = "stage-in function not synthesized";
            t.reason = "emulation: " + t.error;
            Log(stage, size, t.error);
            return refuse(t);
        }
        if (stage == ShaderStage::Compute && !t.metallib.empty() && !t.entry.empty() &&
            !(t.threadgroup_size[0] && t.threadgroup_size[1] && t.threadgroup_size[2])) {
            // Metal takes the size at each dispatch: without it the kernel cannot run.
            t.metallib.clear();
            t.error = "no threadgroup size in the compute reflection";
            t.reason = "compute: no threadgroup size";
            Log(stage, size, t.error);
            return refuse(t);
        }
        if (t.metallib.empty() || t.entry.empty()) {
            t.metallib.clear();
            t.vertex_inputs.clear();
            t.error = std::string("no metallib/entry point for the ") + ShaderStageName(stage) +
                      " stage (shader of another stage?)";
            t.reason = "stage mismatch";
            Log(stage, size, t.error);
            return refuse(t);
        }
        t.ok = true;
        SaveDisk(key, t);
        std::lock_guard<std::mutex> lock(mu_);
        memory_[key] = t;
        return t;
    }

private:
    // Emulation reflection of the converted stage into t->emulation; the vertex stage also gets its
    // stage-in function, synthesized from its reflection and the PSO input layout (manual 4.0,
    // "Visible function vertex fetch"). False (t->error set) when the stage-in cannot be made.
    static bool ReflectEmulation(IRCompiler* compiler, IRShaderReflection* refl, ShaderStage stage,
                                 const DxilEmulation& emu, DxilTranslation* t) {
        DxilEmulationInfo& x = t->emulation;
        switch (stage) {
            case ShaderStage::Vertex: {
                IRVersionedVSInfo vs{};
                if (!IRShaderReflectionCopyVertexInfo(refl, IRReflectionVersion_1_0, &vs)) {
                    t->error = "no vertex reflection";
                    return false;
                }
                x.vs_output_size = vs.info_1_0.vertex_output_size_in_bytes;
                // The converter's input names ("texcoord1") -> upper-case semantic + index, matched
                // to the PSO's elements by SemanticHash like the plain path (BuildMetallibPipelineDesc).
                IRVersionedInputLayoutDescriptor L{};
                L.version = IRInputLayoutDescriptorVersion_1;
                std::vector<std::string> names;
                names.reserve(vs.info_1_0.num_vertex_inputs);
                bool ok = vs.info_1_0.num_vertex_inputs <= 31;
                for (size_t i = 0; ok && i < vs.info_1_0.num_vertex_inputs; ++i) {
                    const std::string n = vs.info_1_0.vertex_inputs[i].name ? vs.info_1_0.vertex_inputs[i].name : "";
                    size_t end = n.size();
                    while (end > 0 && n[end - 1] >= '0' && n[end - 1] <= '9') --end;
                    std::string base = n.substr(0, end);
                    for (char& c : base) c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c);
                    const uint32_t index = end < n.size() ? static_cast<uint32_t>(std::strtoul(n.c_str() + end, nullptr, 10)) : 0u;
                    const uint32_t hash = SemanticHash(base);
                    const DxilInputElement* e = nullptr;
                    for (const DxilInputElement& c : emu.input_layout)
                        if (c.semantic_hash == hash && c.semantic_index == index) e = &c;
                    if (!e) {
                        t->error = "vertex input " + n + " has no input element";
                        ok = false;
                        break;
                    }
                    names.push_back(base);
                    IRInputElementDescriptor1& d = L.desc_1_0.inputElementDescs[i];
                    d.semanticIndex = index;
                    d.format = static_cast<IRFormat>(e->format);
                    d.inputSlot = e->slot;
                    d.alignedByteOffset = e->offset;
                    d.instanceDataStepRate = e->per_instance ? e->step_rate : 0u;
                    d.inputSlotClass = e->per_instance ? IRInputClassificationPerInstanceData
                                                       : IRInputClassificationPerVertexData;
                }
                IRShaderReflectionReleaseVertexInfo(&vs);
                if (!ok) return false;
                L.desc_1_0.numElements = static_cast<uint32_t>(names.size());
                for (size_t i = 0; i < names.size(); ++i) L.desc_1_0.semanticNames[i] = names[i].c_str();
                IRMetalLibBinary* si = IRMetalLibBinaryCreate();
                const bool made = IRMetalLibSynthesizeStageInFunction(compiler, refl, &L, si);
                if (made) {
                    t->stage_in_metallib.resize(IRMetalLibGetBytecodeSize(si));
                    IRMetalLibGetBytecode(si, t->stage_in_metallib.data());
                }
                IRMetalLibBinaryDestroy(si);
                if (!made || t->stage_in_metallib.empty()) {
                    t->error = "IRMetalLibSynthesizeStageInFunction failed";
                    return false;
                }
                // The object function the mesh pipeline takes (IRRuntimeNewGeometryEmulationPipeline).
                t->entry += ".dxil_irconverter_object_shader";
                return true;
            }
            case ShaderStage::Geometry: {
                IRVersionedGSInfo gs{};
                if (IRShaderReflectionCopyGeometryInfo(refl, IRReflectionVersion_1_0, &gs)) {
                    x.gs_input_primitive = gs.info_1_0.input_primitive;
                    x.gs_max_input_prims_per_mesh_tg = gs.info_1_0.max_input_primitives_per_mesh_threadgroup;
                    x.gs_instance_count = gs.info_1_0.instance_count;
                    IRShaderReflectionReleaseGeometryInfo(&gs);
                }
                return true;
            }
            case ShaderStage::Hull: {
                IRVersionedHSInfo hs{};
                if (IRShaderReflectionCopyHullInfo(refl, IRReflectionVersion_1_0, &hs)) {
                    const IRHSInfo_1_0& h = hs.info_1_0;
                    x.hs_input_control_points = h.input_control_point_count;
                    x.hs_output_control_points = h.output_control_point_count;
                    x.hs_output_control_point_size = h.output_control_point_size;
                    x.hs_patches_per_object_tg = h.max_patches_per_object_threadgroup;
                    x.hs_object_threads_per_patch = h.max_object_threads_per_patch;
                    x.hs_domain = h.tessellator_domain;
                    x.hs_partitioning = h.tessellator_partitioning;
                    x.hs_output_primitive = h.tessellator_output_primitive;
                    x.hs_patch_constants_size = h.patch_constants_size;
                    x.hs_max_tessellation_factor = h.max_tessellation_factor;
                    IRShaderReflectionReleaseHullInfo(&hs);
                }
                return true;
            }
            case ShaderStage::Domain: {
                IRVersionedDSInfo ds{};
                if (IRShaderReflectionCopyDomainInfo(refl, IRReflectionVersion_1_0, &ds)) {
                    const IRDSInfo_1_0& d = ds.info_1_0;
                    x.ds_domain = d.tessellator_domain;
                    x.ds_max_input_prims_per_mesh_tg = d.max_input_prims_per_mesh_threadgroup;
                    x.ds_input_control_points = d.input_control_point_count;
                    x.ds_input_control_point_size = d.input_control_point_size;
                    x.ds_patch_constants_size = d.patch_constants_size;
                    IRShaderReflectionReleaseDomainInfo(&ds);
                }
                return true;
            }
            default: return true;   // pixel: nothing more than the plain conversion
        }
    }

    // The whole DXIL container (every part, HASH included: a rewritten shader is a new key even if
    // its HASH part was not updated, unlike D3DMetal's cache, MetalHorizon PASSATION-IA.md:724),
    // stage, serialized root signature, converter version, settings and the loaded library.
    uint64_t Key(const uint8_t* dxil, size_t size, ShaderStage stage, const std::vector<uint8_t>& rs_blob,
                 const DxilEmulation* emu) const {
        uint64_t key = Fnv(0xcbf29ce484222325ull, dxil, size);
        if (emu) {
            // Emulated conversions get their own keys (another function set in the metallib). The
            // input layout only shapes the vertex stage's stage-in function.
            key = Fnv(key, "emu", 3);
            key = Fnv(key, &emu->input_topology, sizeof(emu->input_topology));
            if (stage == ShaderStage::Vertex)
                for (const DxilInputElement& e : emu->input_layout) key = Fnv(key, &e, sizeof(e));
        }
        const auto st = static_cast<uint8_t>(stage);
        key = Fnv(key, &st, 1);
        key = Fnv(key, rs_blob.data(), rs_blob.size());
        key = Fnv(key, &kCacheFormat, sizeof(kCacheFormat));
        key = Fnv(key, &kCompatibilityFlags, sizeof(kCompatibilityFlags));
        key = Fnv(key, &kOutputConfig, sizeof(kOutputConfig));
        const int ver[3] = {IR_VERSION_MAJOR, IR_VERSION_MINOR, IR_VERSION_PATCH};
        key = Fnv(key, ver, sizeof(ver));
        key = Fnv(key, kDeploymentTarget, std::strlen(kDeploymentTarget));
        key = Fnv(key, identity_.data(), identity_.size());
        return key;
    }
    void Log(ShaderStage stage, size_t size, const std::string& why) {
        if (logged_.fetch_add(1) < 16)
            std::fprintf(stderr, "[dxil] %s shader (%zu bytes) not translated: %s\n", ShaderStageName(stage), size,
                         why.c_str());
    }
    std::string PathFor(uint64_t key) const {
        char name[32];
        std::snprintf(name, sizeof(name), "/%016llx.mkdx", static_cast<unsigned long long>(key));
        return cache_dir_ + name;
    }
    // File: magic, format, u32 entry length, u32 vertex input count, u32 threadgroup size[3], u32
    // emulated, u32 stage-in size, DxilEmulationInfo, entry, inputs (u32 attribute, u32 name length,
    // name), stage-in metallib bytes, metallib bytes. Only what the converter
    // produced from the user's own copy; it lives in Application Support, never in the repo.
    bool LoadDisk(uint64_t key, DxilTranslation& t) const {
        if (cache_dir_.empty()) return false;
        std::ifstream f(PathFor(key), std::ios::binary);
        if (!f) return false;
        std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), {});
        uint32_t h[4];
        if (b.size() < sizeof(h)) return false;
        std::memcpy(h, b.data(), sizeof(h));
        if (h[0] != kCacheMagic || h[1] != kCacheFormat || h[3] > 64) return false;
        size_t at = sizeof(h);
        uint32_t tg[3];
        if (b.size() < at + sizeof(tg)) return false;
        std::memcpy(tg, b.data() + at, sizeof(tg));
        at += sizeof(tg);
        uint32_t emu[2];   // emulated flag, stage-in metallib size
        DxilEmulationInfo info;
        if (b.size() < at + sizeof(emu) + sizeof(info)) return false;
        std::memcpy(emu, b.data() + at, sizeof(emu));
        at += sizeof(emu);
        std::memcpy(&info, b.data() + at, sizeof(info));
        at += sizeof(info);
        if (b.size() < at + h[2]) return false;
        std::string entry(reinterpret_cast<const char*>(b.data() + at), h[2]);
        at += h[2];
        std::vector<DxilVertexInput> inputs;
        for (uint32_t i = 0; i < h[3]; ++i) {
            uint32_t v[2];
            if (b.size() < at + sizeof(v)) return false;
            std::memcpy(v, b.data() + at, sizeof(v));
            at += sizeof(v);
            if (v[1] > 256 || b.size() < at + v[1]) return false;
            inputs.push_back({std::string(reinterpret_cast<const char*>(b.data() + at), v[1]), v[0]});
            at += v[1];
        }
        if (b.size() < at + emu[1]) return false;
        t.stage_in_metallib.assign(b.begin() + static_cast<long>(at), b.begin() + static_cast<long>(at + emu[1]));
        at += emu[1];
        if (b.size() <= at) return false;
        t.emulated = emu[0] != 0;
        t.emulation = info;
        t.entry = std::move(entry);
        t.vertex_inputs = std::move(inputs);
        std::memcpy(t.threadgroup_size, tg, sizeof(tg));
        t.metallib.assign(b.begin() + static_cast<long>(at), b.end());
        t.ok = true;
        return true;
    }
    // Atomic: write <file>.tmp.<thread>, fsync, rename (two threads may save the same key).
    void SaveDisk(uint64_t key, const DxilTranslation& t) const {
        if (cache_dir_.empty()) return;
        std::string blob;
        const uint32_t h[4] = {kCacheMagic, kCacheFormat, static_cast<uint32_t>(t.entry.size()),
                               static_cast<uint32_t>(t.vertex_inputs.size())};
        blob.append(reinterpret_cast<const char*>(h), sizeof(h));
        blob.append(reinterpret_cast<const char*>(t.threadgroup_size), sizeof(t.threadgroup_size));
        const uint32_t emu[2] = {t.emulated ? 1u : 0u, static_cast<uint32_t>(t.stage_in_metallib.size())};
        blob.append(reinterpret_cast<const char*>(emu), sizeof(emu));
        blob.append(reinterpret_cast<const char*>(&t.emulation), sizeof(t.emulation));
        blob += t.entry;
        for (const DxilVertexInput& v : t.vertex_inputs) {
            const uint32_t x[2] = {v.attribute, static_cast<uint32_t>(v.name.size())};
            blob.append(reinterpret_cast<const char*>(x), sizeof(x));
            blob += v.name;
        }
        blob.append(reinterpret_cast<const char*>(t.stage_in_metallib.data()), t.stage_in_metallib.size());
        blob.append(reinterpret_cast<const char*>(t.metallib.data()), t.metallib.size());
        const std::string path = PathFor(key);
        char suffix[40];
        std::snprintf(suffix, sizeof(suffix), ".tmp.%llx",
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&blob)));
        const std::string tmp = path + suffix;
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return;
        bool ok = ::write(fd, blob.data(), blob.size()) == static_cast<ssize_t>(blob.size());
        ok = ok && ::fsync(fd) == 0;
        ::close(fd);
        if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) ::unlink(tmp.c_str());
    }

    std::string cache_dir_;
    const std::string identity_;
    bool available_ = false;
    mutable std::mutex mu_;   // root_sigs_, memory_, disk_hits_, guard_
    std::shared_ptr<prep::CompileGuard> guard_;
    std::unordered_map<uint64_t, IRRootSignature*> root_sigs_;
    std::unordered_map<uint64_t, DxilTranslation> memory_;
    std::atomic<int> logged_{0};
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

bool MetalShaderConverterRootLayout(const RootSignatureDesc& desc, RootArgumentLayout* out) {
    IrRootSignatureBuilder b(desc);
    IRError* e = nullptr;
    IRRootSignature* rs = IRRootSignatureCreateFromDescriptor(&b.Get(), &e);
    if (!rs) {
        if (e) IRErrorDestroy(e);
        return false;
    }
    // One location per root parameter, in parameter order, then one for the static sampler table when
    // there are static samplers (measured with MSC 4.0.3).
    std::vector<IRResourceLocation> loc(IRRootSignatureGetResourceCount(rs));
    IRRootSignatureGetResourceLocations(rs, loc.data());
    IRRootSignatureDestroy(rs);
    RootArgumentLayout l;
    uint32_t end = 0;
    for (size_t i = 0; i < loc.size(); ++i) {
        if (i == desc.params.size() && !desc.samplers.empty()) {
            l.static_samplers = loc[i].topLevelOffset;
            end = std::max(end, l.static_samplers + static_cast<uint32_t>(loc[i].sizeBytes));
            continue;
        }
        RootArgumentLayout::Param p;
        p.type = i < desc.params.size() ? desc.params[i].type : ~0u;
        p.offset = loc[i].topLevelOffset;
        p.size = static_cast<uint32_t>(loc[i].sizeBytes);
        end = std::max(end, p.offset + p.size);
        l.params.push_back(p);
    }
    l.size = (end + 7u) & ~7u;
    *out = std::move(l);
    return true;
}

std::unique_ptr<DxilTranslator> CreateMetalShaderConverterTranslator(const std::string& cache_dir) {
    return std::make_unique<MscTranslator>(cache_dir);
}

} // namespace macky::d3d12

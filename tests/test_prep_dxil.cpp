// macky::prep over the D3D12 runtime (no game files; DXIL fixtures of tests/fixtures):
//  - both `using namespace` (macky and macky::d3d12) compile with DxilShaderStage / D3D9ShaderStage;
//  - PrepareDxil with d3d12::DxilTranslatorConverter: keys are the runtime's DxilTranslation::hash,
//    a fresh translator over the same cache finds every prepared shader (zero misses by key), a
//    second run is warm, refusals and inputs it cannot key are reported, the key covers the whole
//    container (a rewritten byte is a new key);
//  - Metal pipeline refusals in the negative cache: a compute pipeline Metal refuses is recorded
//    ("cpso:", this macOS build), not compiled again ("(remembered)"), and retried with another
//    converter identity; the same for a render pipeline ("pso:");
//  - compute PSOs in the prepare step and the indexed archive store (.keys).

#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include <unistd.h>

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/d3d12/d3d12_pso_list.hpp"
#include "macky/d3d12/dxil_prep_converter.hpp"
#include "macky/d3d12/graphics_step.hpp"
#include "macky/d3d12/dxil_translator.hpp"
#include "macky/dxgi/dxgi_types.hpp"
#include "macky/shader_prep.hpp"

using namespace macky;
using namespace macky::d3d12;
using namespace macky::dxgi;

namespace {

// The two stage enums under both directives: the specific names never clash.
static_assert(!std::is_same_v<DxilShaderStage, D3D9ShaderStage>, "two different enums");
static_assert(std::is_same_v<d3d12::ShaderStage, DxilShaderStage>, "old D3D12 name kept");
static_assert(std::is_same_v<macky::ShaderStage, D3D9ShaderStage>, "old D3D9 name kept");
constexpr DxilShaderStage kPixel = DxilShaderStage::Pixel;
constexpr D3D9ShaderStage kD3D9Vertex = D3D9ShaderStage::Vertex;

std::string TempDir(const char* tag) {
    std::string t = std::string("/tmp/macky_") + tag + "_XXXXXX";
    char* made = mkdtemp(t.data());
    assert(made);
    return t;
}

std::vector<uint8_t> ReadFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
}

RootSignatureDesc GraphicsRoot(uint32_t consts = 4) {
    RootSignatureDesc d;
    d.version = kRootSignatureVersion1_1;
    d.flags = 0x1;
    RootParameter c;
    c.type = kRootParam32BitConstants;
    c.num_32bit_values = consts;
    RootParameter cbv;
    cbv.type = kRootParamCbv;
    cbv.shader_register = 1;
    RootParameter srv;
    srv.visibility = 5;
    srv.ranges.push_back({kRangeSrv, 0xFFFFFFFFu, 0, 0, 0x1, 1});
    RootParameter smp;
    smp.visibility = 5;
    smp.ranges.push_back({kRangeSampler, 1, 0, 0, 0, 0});
    d.params = {c, cbv, srv, smp};
    return d;
}

RootSignatureDesc ComputeRoot() {
    RootSignatureDesc d;
    d.version = kRootSignatureVersion1_1;
    RootParameter c;
    c.type = kRootParam32BitConstants;
    c.num_32bit_values = 2;
    RootParameter uav;
    uav.ranges.push_back({kRangeUav, 1, 0, 0, 0, 0});
    d.params = {c, uav};
    return d;
}

std::vector<uint8_t> Blob(const RootSignatureDesc& d) {
    std::vector<uint8_t> b;
    std::string err;
    assert(SerializeRootSignature(d, b, err));
    return b;
}

void TestStageNames() {
    DxilShaderStage s;
    assert(ParseDxilShaderStage("ps", &s) && s == kPixel);
    assert(ParseDxilShaderStage("Vertex", &s) && s == DxilShaderStage::Vertex);
    assert(ParseDxilShaderStage("cs_6_6", &s) && s == DxilShaderStage::Compute);
    assert(!ParseDxilShaderStage("tess", &s));
    assert(kD3D9Vertex == macky::ShaderStage::Vertex);
}

void TestPrepareDxilInProcess() {
    if (!MetalShaderConverterLinked()) {
        std::printf("[test_prep_dxil] Metal Shader Converter not linked: PrepareDxil test skipped\n");
        return;
    }
    const std::string dir = MACKY_PREP_FIXTURES;
    const std::vector<uint8_t> vs = ReadFile(dir + "/d3d12_root_binding/root_binding_vs.dxil");
    const std::vector<uint8_t> ps = ReadFile(dir + "/d3d12_root_binding/root_binding_ps.dxil");
    const std::vector<uint8_t> cs = ReadFile(dir + "/d3d12_compute/compute_rmw.dxil");
    assert(!vs.empty() && !ps.empty() && !cs.empty());
    const std::vector<uint8_t> grs = Blob(GraphicsRoot()), grs8 = Blob(GraphicsRoot(8)), crs = Blob(ComputeRoot());

    std::vector<prep::DxilInput> in(7);
    in[0] = {"shaders/tri.vs", "vs", "6.0", vs, "", grs};
    in[1] = {"shaders/tri.ps", "ps", "6.0", ps, "", grs};
    in[2] = {"shaders/tri.ps", "ps", "6.0", ps, "", grs8};   // same DXIL, another root signature
    in[3] = {"shaders/rmw.cs", "cs", "6.0", cs, "", crs};
    in[4] = in[1];                                             // duplicate: prepared once
    in[5] = {"shaders/what", "tess", "", ps, "", grs};          // cannot be keyed
    in[6] = {"shaders/junk.ps", "ps", "6.0", std::vector<uint8_t>(64, 0x5a), "", grs};   // refused

    const std::string cache = TempDir("prep_dxil");
    std::vector<std::string> keys;
    {
        auto tr = CreateMetalShaderConverterTranslator(cache);
        DxilTranslatorConverter conv(*tr);
        assert(conv.Available() && conv.InProcess() && conv.OwnsOutput() && conv.Identity() == tr->Identity());
        for (int i : {0, 1, 2, 3}) keys.push_back(conv.Key(in[i]));
        assert(keys[1] != keys[2]);              // the root signature is in the key
        assert(conv.Key(in[5]).empty());
        // The key is the runtime's DxilTranslation::hash, and covers every byte of the container.
        RootSignatureDesc rs;
        std::string err;
        assert(ParseRootSignature(grs.data(), grs.size(), rs, err));
        assert(keys[1] == prep::Hex64(tr->TranslationKey(ps.data(), ps.size(), DxilShaderStage::Pixel, &rs)));
        std::vector<uint8_t> edited = ps;
        edited[edited.size() / 2] ^= 1;
        assert(tr->TranslationKey(edited.data(), edited.size(), DxilShaderStage::Pixel, &rs) !=
               tr->TranslationKey(ps.data(), ps.size(), DxilShaderStage::Pixel, &rs));

        prep::Manifest manifest;
        const prep::PrepStats st = prep::PrepareDxil(in, conv, {cache, "", {}}, &manifest);
        assert(st.inputs == 7 && st.unique == 6);
        assert(st.produced == 4 && st.failed == 1 && st.cached == 0);
        assert(manifest.Count(prep::Status::Skipped) == 1);
        const std::string mdir = prep::DxilMetallibDir(cache, conv);
        assert(mdir.rfind(cache + "/metallib/id-", 0) == 0);   // the identity has a path: digested
        assert(std::filesystem::exists(mdir + "/negative.tsv"));
    }
    {
        // A fresh translator over the same cache (what the game opens next start): every prepared
        // shader is found under the key the game asks for, before any conversion.
        auto tr = CreateMetalShaderConverterTranslator(cache);
        for (const std::string& k : keys) assert(tr->HasTranslation(std::stoull(k, nullptr, 16)));
        RootSignatureDesc rs;
        std::string err;
        assert(ParseRootSignature(grs.data(), grs.size(), rs, err));
        const DxilTranslation t = tr->Translate(ps.data(), ps.size(), DxilShaderStage::Pixel, &rs);
        assert(t.ok && prep::Hex64(t.hash) == keys[1]);
        // Warm run: nothing converted, the refusal is remembered.
        DxilTranslatorConverter conv(*tr);
        const prep::PrepStats st = prep::PrepareDxil(in, conv, {cache, "", {}});
        assert(st.produced == 0 && st.cached == 4 && st.negative == 1 && st.failed == 0);
    }
    std::filesystem::remove_all(cache);
    std::printf("[test_prep_dxil] PrepareDxil in process: runtime keys, warm start, refusal remembered\n");
}

// Metal refusals of compute and render pipelines go to the negative cache with their reason.
void TestPipelineRefusals() {
    if (!MetalShaderConverterLinked()) return;
    auto dev = D3D12Device::Create();
    if (!dev) {
        std::printf("[test_prep_dxil] no Metal 4 device: pipeline refusal test skipped\n");
        return;
    }
    const std::vector<uint8_t> cs = ReadFile(std::string(MACKY_PREP_FIXTURES) + "/d3d12_compute/compute_rmw.dxil");
    const RootSignatureDesc crs = ComputeRoot();
    auto tr = CreateMetalShaderConverterTranslator("");
    const DxilTranslation t = tr->Translate(cs.data(), cs.size(), DxilShaderStage::Compute, &crs);
    assert(t.ok);
    // A kernel Metal refuses with an error (not a validation abort): 64 KiB of threadgroup memory,
    // twice what a threadgroup may have.
    const char* kBigThreadgroup =
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void big_tg(device float* out [[buffer(0)]], uint i [[thread_index_in_threadgroup]]) {\n"
        "    threadgroup float big[16384];\n"
        "    big[i] = float(i);\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    out[i] = big[16383 - i];\n"
        "}\n";
    const uint64_t big_hash = 0xb16b16b16b16b161ull;
    const uint32_t group[3] = {32, 1, 1};

    const std::string cache = TempDir("prep_refusal");
    std::string key;
    {
        auto guard = OpenD3D12CompileGuard(cache, "tool A");
        gpu::GpuCompiler& comp = dev->Gpu().Compiler();
        comp.SetCompileGuard(guard);
        assert(comp.LoadLibrary(t.metallib.data(), t.metallib.size(), t.entry.c_str(), t.hash));
        assert(comp.CompileMsl(kBigThreadgroup, "big_tg", big_hash));
        std::string why;
        assert(!comp.GetComputePipeline(big_hash, group, &why));
        key = gpu::GpuCompiler::ComputeGuardKey(big_hash, group);
        assert(key.rfind("cpso:", 0) == 0);
        const std::optional<prep::NegativeEntry> e = guard->Negative()->Find(key);
        assert(e && e->kind == prep::NegativeKind::Failed && e->os_build == prep::OsBuild());
        assert(e->reason.rfind("gpu compute pipeline build failed: ", 0) == 0);
        // A good kernel still builds (another key).
        assert(comp.GetComputePipeline(t.hash, t.threadgroup_size, &why));
        comp.SetCompileGuard(nullptr);
    }
    {
        // Next start: refused from the verdict, not compiled again.
        auto dev2 = D3D12Device::Create();
        auto guard = OpenD3D12CompileGuard(cache, "tool A");
        gpu::GpuCompiler& comp = dev2->Gpu().Compiler();
        comp.SetCompileGuard(guard);
        assert(comp.CompileMsl(kBigThreadgroup, "big_tg", big_hash));
        std::string why;
        assert(!comp.GetComputePipeline(big_hash, group, &why));
        assert(why == "gpu compute pipeline build failed (remembered)");
    }
    {
        // Another converter identity: the verdict is gone.
        auto guard = OpenD3D12CompileGuard(cache, "tool B");
        assert(!guard->Negative()->Find(key));
    }

    // Render: a float4 fragment output into an integer target is refused by Metal.
    std::vector<uint8_t> lib = ReadFile(MACKY_D3D12_GUARD_METALLIB);
    assert(!lib.empty());
    DxilTranslation tv, tp;
    tv.ok = tp.ok = true;
    tv.metallib = tp.metallib = lib;
    tv.entry = "guard_vs";
    tp.entry = "guard_ps";
    tv.hash = 0x7e7a5e0000000001ull;
    tp.hash = 0x7e7a5e0000000002ull;
    tv.vertex_inputs = {{"POSITION", 0}};
    D3D12MetallibPipelineDesc md;
    md.vs = &tv;
    md.ps = &tp;
    D3D12PsoState& s = md.state;
    s.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    s.num_render_targets = 1;
    s.rtv_formats[0] = DXGI_FORMAT_R32_UINT;
    s.sample_count = 1;
    s.blend[0].write_mask = 0xF;
    s.cull_mode = D3D12_CULL_MODE_NONE;
    s.num_elements = 1;
    s.elements[0] = {SemanticHash("POSITION"), 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, 0, 0};
    NormalizePsoState(&s);
    {
        auto dev3 = D3D12Device::Create();
        auto guard = OpenD3D12CompileGuard(cache, "tool B");
        dev3->Gpu().Compiler().SetCompileGuard(guard);
        std::unique_ptr<D3D12PipelineState> pso = dev3->CreatePipelineStateFromMetallib(md);
        gpu::GpuPipelineDesc pd;
        std::string why;
        assert(dev3->BuildMetallibPipelineDesc(md, &pd, &why));
        const std::string rkey = gpu::GpuCompiler::GuardKey(pd);
        // The PSO object exists; its pipeline is built (and refused) when first needed.
        const bool built = pso->Usable() && pso->Pipeline(gpu::GpuPrimitive::Triangles);
        if (built) {
            std::printf("[test_prep_dxil] Metal accepted float4 -> R32Uint: render refusal check skipped\n");
        } else {
            const std::optional<prep::NegativeEntry> e = guard->Negative()->Find(rkey);
            assert(e && e->kind == prep::NegativeKind::Failed && e->os_build == prep::OsBuild());
            assert(e->reason.rfind("gpu pipeline build failed: ", 0) == 0);
            std::string again;
            assert(!dev3->Gpu().Compiler().GetPipeline(pd, &again) && again == "gpu pipeline build failed (remembered)");
        }
    }
    std::filesystem::remove_all(cache);
    std::printf("[test_prep_dxil] Metal pipeline refusals: recorded, remembered, reset by a new identity\n");
}

// Compute PSOs of the list: built by the prepare step, archived (.keys), found again from it.
void TestComputePrepare() {
    if (!MetalShaderConverterLinked()) return;
    const std::vector<uint8_t> cs = ReadFile(std::string(MACKY_PREP_FIXTURES) + "/d3d12_compute/compute_rmw.dxil");
    const std::vector<uint8_t> crs = Blob(ComputeRoot());
    const std::string cache = TempDir("prep_compute");
    const DxilSourceStore sources(cache + "/dxil_src");
    D3D12PsoKey k;
    k.shaders[0] = DxilContentHash(cs.data(), cs.size());
    k.root_signature = DxilContentHash(crs.data(), crs.size());
    k.state.compute = 1;
    assert(sources.PutShader(k.shaders[0], cs.data(), cs.size()) && sources.PutRootSignature(k.root_signature, crs));
    D3D12PsoList list;
    list.Open(cache + "/pso_user_d3d12.tsv");
    assert(list.Add(k));
    {
        D3D12PsoList again;
        again.Open(cache + "/pso_user_d3d12.tsv");   // the compute line reads back
        assert(again.Size() == 1 && again.Keys()[0].state.compute == 1);
    }
    for (int pass = 0; pass < 2; ++pass) {
        auto dev = D3D12Device::Create();
        if (!dev) return;
        auto tr = CreateMetalShaderConverterTranslator(cache);
        auto guard = OpenD3D12CompileGuard(cache, tr->Identity());
        tr->SetCompileGuard(guard);
        gpu::GpuCompiler& comp = dev->Gpu().Compiler();
        comp.SetCompileGuard(guard);
        assert(comp.OpenArchiveStore(cache + "/pso_archive_d3d12", "d3d12 1 | " + tr->Identity()));
        const D3D12PrepareStats st = PrepareD3D12Pipelines(*dev, *tr, list, sources, 1);
        assert(st.listed == 1 && st.translated == 1 && st.not_buildable == 0 && st.built == 1);
        assert(st.from_archive == static_cast<uint32_t>(pass) && st.Failed() == 0);
        assert(comp.ArchiveSegmentCount() == 1);
        // The game's own CreateComputePipelineState then finds it ready (same library hash and size).
        RootSignatureDesc rs = ComputeRoot();
        const DxilTranslation t = tr->Translate(cs.data(), cs.size(), DxilShaderStage::Compute, &rs);
        assert(comp.ArchiveHasComputePipeline(t.hash, t.threadgroup_size));
        D3D12MetallibPipelineDesc md;
        md.state.compute = 1;
        md.cs = &t;
        md.root_signature = &rs;
        assert(dev->CreatePipelineStateFromMetallib(md)->Usable());
    }
    // A pipeline whose shader is gone counts as failed; the others are still prepared.
    if (auto dev = D3D12Device::Create()) {
        D3D12PsoKey gone = k;
        gone.shaders[0] ^= 1;
        assert(list.Add(gone));
        auto tr = CreateMetalShaderConverterTranslator(cache);
        const D3D12PrepareStats st = PrepareD3D12Pipelines(*dev, *tr, list, sources, 1);
        assert(st.listed == 2 && st.built == 1 && st.missing_source == 1 && st.Failed() == 1);
        D3D12PrepareStats known;
        known.listed = 3, known.built = 2, known.remembered = 1;
        assert(known.Failed() == 0);
    }
    std::filesystem::remove_all(cache);
    std::printf("[test_prep_dxil] compute PSO: prepared, archived with its .keys, served from the archive\n");
}

// Stopped half way it keeps what it built; as a step it runs once per copy and says what it could not build.
void TestGraphicsStep() {
    if (!MetalShaderConverterLinked() || !D3D12Device::Create()) return;
    const std::vector<uint8_t> cs = ReadFile(std::string(MACKY_PREP_FIXTURES) + "/d3d12_compute/compute_rmw.dxil");
    const std::vector<uint8_t> crs = Blob(ComputeRoot());
    const std::string cache = TempDir("prep_step");
    D3D12PsoKey good, gone;
    good.shaders[0] = DxilContentHash(cs.data(), cs.size());
    good.root_signature = DxilContentHash(crs.data(), crs.size());
    good.state.compute = 1;
    gone = good;
    gone.shaders[0] ^= 1;
    D3D12PsoList list;
    list.Open(cache + "/seed.tsv");
    assert(list.Add(good) && list.Add(gone));
    const auto fill = [&](const DxilSourceStore& to) {
        return to.PutShader(good.shaders[0], cs.data(), cs.size()) && to.PutRootSignature(good.root_signature, crs);
    };
    {
        const std::string half = cache + "/half";
        const DxilSourceStore store(half + "/dxil_src");
        assert(fill(store));
        for (int pass = 0; pass < 2; ++pass) {
            auto dev = D3D12Device::Create();
            auto tr = CreateMetalShaderConverterTranslator(half);
            assert(dev->Gpu().Compiler().OpenArchiveStore(half + "/pso_archive_d3d12", "d3d12 1 | " + tr->Identity()));
            int asked = 0;
            const D3D12PrepareStats st = PrepareD3D12Pipelines(*dev, *tr, list, store, 1, {}, [&] { return pass == 0 && asked++ == 1; });
            assert(st.built == 1 && st.stopped == (pass == 0) && st.from_archive == static_cast<uint32_t>(pass));
        }
    }
    GraphicsStepOptions o;
    std::string copy = "archive one";
    int filled = 0;
    bool there = false;
    o.cache_dir = cache + "/game";
    o.seed_list = cache + "/seed.tsv";
    o.sources_key = [&] { return copy; };
    o.sources = [&](const DxilSourceStore& to, std::string* error) { return ++filled, there ? fill(to) : (*error = "shaders.bar", false); };
    std::FILE* lines = std::tmpfile();
    steps::Writer out(lines);
    const auto run = [&] {
        steps::StepList steps(cache + "/prepare");
        steps.Add(GraphicsStep(o));
        return steps.Run(out);
    };
    assert(run() == steps::RunEnd::Failed && filled == 1);
    there = true;
    assert(run() == steps::RunEnd::Ready && filled == 2);
    assert(run() == steps::RunEnd::Ready && filled == 2);
    copy = "archive two";   // the store updated the game
    assert(run() == steps::RunEnd::Ready && filled == 3);
    std::string text(static_cast<size_t>(std::ftell(lines)), 0);
    std::rewind(lines);
    assert(std::fread(text.data(), 1, text.size(), lines) == text.size());
    std::fclose(lines);
    assert(text.find("source_missing") != std::string::npos && text.find("failed=1") != std::string::npos);
    std::filesystem::remove_all(cache);
    std::printf("[test_prep_dxil] graphics step: stopped and continued, once per copy, failures counted\n");
}

} // namespace

int main() {
    TestStageNames();
    TestGraphicsStep();
    TestPrepareDxilInProcess();
    TestPipelineRefusals();
    TestComputePrepare();
    std::printf("[test_prep_dxil] all tests passed\n");
    return 0;
}

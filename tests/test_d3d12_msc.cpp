// D3D12 pipeline path pieces that do not need a game:
//  - pipeline list (D3D12PsoKey format, normalization, append-only file) and DXIL source store;
//  - unusable PSOs: draws and dispatches dropped and counted per reason;
//  - BC4..BC7 and the other added formats (DXGI <-> GpuFormat <-> Metal textures);
//  - gpu core: indexed archive store (segments + .keys), GPU feedback, zero-copy buffers;
//  - Metal Shader Converter from several threads (same bytes), error payload text;
//  - compile guard (macky::prep, <cache>/d3d12_guard): a crash marker left by an earlier run makes
//    the next PSO unusable with "crashed compiler (remembered)"; a converter refusal is remembered
//    and not converted again; another tool identity clears the verdicts. The PSO half uses a
//    metallib built from tests/d3d12_guard_test.metal (no game files).
// Optional: MACKY_DXIL_FIXTURES=<dir with tri_vs.dxil and tri_ps.dxil> (a VS with POSITION float2,
// TEXCOORD float2, COLOR float4 and a PS) builds a real metallib pipeline, archives it and finds
// it again from the archive in a fresh device.

#undef NDEBUG
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/d3d12/d3d12_pso_list.hpp"
#include "macky/d3d12/d3d12_root_signature.hpp"
#include "macky/d3d12/dxil_translator.hpp"
#include "macky/d3d12/hlsl_compiler.hpp"
#include "macky/formats/dxbc.hpp"
#include "macky/dxgi/dxgi_types.hpp"
#include "macky/shader_prep.hpp"

using namespace macky;
using namespace macky::d3d12;
using namespace macky::dxgi;

namespace {

using macky::d3d12::ShaderStage;   // shader_prep.hpp also brings macky::ShaderStage (D3D9)

std::string TempDir(const char* tag) {
    std::string t = std::string("/tmp/macky_") + tag + "_XXXXXX";
    char* p = mkdtemp(t.data());
    assert(p);
    return p;
}

D3D12PsoKey SampleKey() {
    D3D12PsoKey k;
    k.shaders[0] = 0x1122334455667788ull;
    k.shaders[1] = 0x99aabbccddeeff00ull;
    k.root_signature = 0x0123456789abcdefull;
    D3D12PsoState& s = k.state;
    s.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    s.num_render_targets = 1;
    s.rtv_formats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    s.sample_count = 1;
    s.sample_mask = 0xFFFFFFFFu;
    s.blend[0].write_mask = 0xF;
    s.blend[0].src = 5;   // ignored: blend off
    s.fill_mode = 3;
    s.cull_mode = 3;
    s.depth_clip = 1;
    s.stencil_read_mask = 0xFF;   // ignored: stencil off
    s.num_elements = 2;
    s.elements[0] = {SemanticHash("POSITION"), 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, 0, 0};
    s.elements[1] = {SemanticHash("COLOR"), 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, 0, 3};   // step rate ignored
    return k;
}

void TestPsoList() {
    D3D12PsoKey k = SampleKey();
    const std::string line = FormatPsoKey(k);
    D3D12PsoKey back;
    assert(ParsePsoKey(line, &back));
    assert(back == k);
    // Normalization: blend factors with blend off, stencil masks with stencil off, step rate of
    // per-vertex data and the other render targets' copies of RT0 go away.
    D3D12PsoState n = k.state;
    NormalizePsoState(&n);
    assert(n.blend[0].src == 0 && n.stencil_read_mask == 0 && n.elements[1].step_rate == 0);
    // A damaged line fails its check.
    std::string bad = line;
    bad[bad.find('\t') + 3] = 'c';
    assert(!ParsePsoKey(bad, &back));
    assert(SemanticHash("texcoord") == SemanticHash("TEXCOORD"));

    const std::string dir = TempDir("d3d12_psolist");
    const std::string path = dir + "/pso_user_d3d12.tsv";
    {
        D3D12PsoList list;
        list.Open(path);
        assert(list.Add(k));
        assert(!list.Add(k));   // same pipeline once
        D3D12PsoKey c;
        c.shaders[0] = 42;
        c.state.compute = 1;
        c.state.num_render_targets = 3;   // compute: graphics state cleared
        assert(list.Add(c));
        assert(list.Size() == 2);
    }
    {
        std::ofstream f(path, std::ios::app);
        f << "D1\tg\tjunk\n" << "D9\tg\t1,2,3,4,5\t0\t-\t0\n";
    }
    D3D12PsoList again;
    again.Open(path);
    assert(again.Size() == 2 && again.Contains(k));
    assert(again.Stats().corrupt == 1 && again.Stats().other_version == 1);
    assert(again.Keys()[1].state.num_render_targets == 0);

    // The text holds hashes and state only.
    std::ifstream f(path);
    const std::string text((std::istreambuf_iterator<char>(f)), {});
    assert(text.find("POSITION") == std::string::npos);

    DxilSourceStore store(dir + "/dxil_src");
    const uint8_t bytes[5] = {1, 2, 3, 4, 5};
    const uint64_t h = DxilContentHash(bytes, sizeof(bytes));
    assert(store.PutShader(h, bytes, sizeof(bytes)));
    std::vector<uint8_t> got;
    assert(store.GetShader(h, got) && got.size() == 5 && got[4] == 5);
    assert(!store.GetShader(h + 1, got));
    std::filesystem::remove_all(dir);
    std::printf("[test_d3d12_msc] pipeline list + source store OK\n");
}

void TestFormats(gpu::GpuDevice* gpu) {
    // DXGI 95 is BC6H_UF16 (unsigned), 96 is BC6H_SF16 (signed): VIvid had them swapped.
    assert(ToGpuFormat(static_cast<DXGI_FORMAT>(95)) == gpu::GpuFormat::BC6H_Ufloat);
    assert(ToGpuFormat(static_cast<DXGI_FORMAT>(96)) == gpu::GpuFormat::BC6H_Sfloat);
    const DXGI_FORMAT added[] = {DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_BC5_UNORM,
                                 DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_SF16,
                                 DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB, DXGI_FORMAT_R11G11B10_FLOAT,
                                 DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM,
                                 DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R16G16B16A16_UNORM};
    for (DXGI_FORMAT f : added) {
        const gpu::GpuFormat g = ToGpuFormat(f);
        assert(g != gpu::GpuFormat::Invalid && FromGpuFormat(g) == f);
        if (!gpu) continue;
        gpu::GpuTextureDesc td;
        td.format = g;
        td.width = td.height = 16;
        td.usage = gpu::kUsageSampled;
        gpu::GpuTexture* t = gpu->CreateTexture(td);
        assert(t);
        gpu->Destroy(t);
    }
    assert(gpu::BlockBytes(gpu::GpuFormat::BC4) == 8 && gpu::BlockBytes(gpu::GpuFormat::BC7) == 16);
    assert(gpu::IsBlockCompressed(gpu::GpuFormat::BC6H_Sfloat) && !gpu::IsBlockCompressed(gpu::GpuFormat::RG8Unorm));
    std::printf("[test_d3d12_msc] formats: %zu added DXGI formats OK\n", sizeof(added) / sizeof(added[0]));
}

void TestDrops(D3D12Device& dev) {
    std::unique_ptr<D3D12PipelineState> bad =
        dev.CreateUnusablePipelineState(false, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, "pixel shader rejected: test");
    std::unique_ptr<D3D12PipelineState> cs =
        dev.CreateUnusablePipelineState(true, D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED, kDropComputeNotImplemented);
    assert(!bad->Usable() && !cs->Usable() && cs->IsCompute());
    auto alloc = dev.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto list = dev.CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), bad.get());
    assert(list);
    const uint64_t before = dev.Drops().Total();
    for (int i = 0; i < 100; ++i) list->DrawInstanced(3, 1, 0, 0);
    list->SetPipelineState(cs.get());
    list->Dispatch(1, 1, 1);
    list->Dispatch(0, 1, 1);   // empty: not even counted
    assert(list->SkippedDraws() == 101);
    assert(dev.Drops().Total() == before + 101);
    assert(dev.Drops().Counts().at("pixel shader rejected: test") == 100);
    assert(dev.Drops().Counts().at(kDropComputeNotImplemented) == 1);
    assert(list->Close() == S_OK);
    auto queue = dev.CreateCommandQueue(D3D12_COMMAND_QUEUE_DESC{});
    D3D12GraphicsCommandList* l = list.get();
    queue->ExecuteCommandLists(1, &l);
    dev.Gpu().Wait(queue->LastSubmitted());
    dev.Drops().Summary(false);
    std::printf("[test_d3d12_msc] unusable PSOs: draws/dispatches dropped and counted per reason OK\n");
}

const char* kMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VIn { float2 pos [[attribute(0)]]; };
vertex float4 vs_main(VIn in [[stage_in]]) { return float4(in.pos, 0.0, 1.0); }
fragment float4 ps_main() { return float4(1.0, 0.0, 0.0, 1.0); }
)MSL";

gpu::GpuPipelineDesc MslDesc(gpu::GpuCompiler& c, uint32_t variant) {
    assert(c.CompileMsl(kMsl, "vs_main", 0x1001));
    assert(c.CompileMsl(kMsl, "ps_main", 0x1002));
    gpu::GpuPipelineDesc d;
    d.vertex_shader = 0x1001;
    d.fragment_shader = 0x1002;
    d.color[0].format = variant ? gpu::GpuFormat::RGBA8 : gpu::GpuFormat::BGRA8;
    d.color[0].write_mask = 0xF;
    d.layout.attr_count = 1;
    d.layout.attrs[0].format = gpu::GpuVertexFormat::Float2;
    d.layout.stream_mask = 1;
    return d;
}

void TestArchiveStore() {
    const std::string dir = TempDir("d3d12_archive");
    {
        auto gpu = gpu::GpuDevice::Create();
        gpu::GpuCompiler& c = gpu->Compiler();
        assert(c.OpenArchiveStore(dir, "test"));
        assert(c.GetPipeline(MslDesc(c, 0)));
        assert(c.FlushArchiveStore());
        assert(!c.FlushArchiveStore());   // nothing new: no empty segment
        assert(c.GetPipeline(MslDesc(c, 1)));
        assert(c.FlushArchiveStore());
        assert(c.ArchiveSegmentCount() == 2);
    }
    size_t keys = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir)) keys += e.path().extension() == ".keys";
    assert(keys == 2);
    {
        auto gpu = gpu::GpuDevice::Create();
        gpu::GpuCompiler& c = gpu->Compiler();
        assert(c.OpenArchiveStore(dir, "test"));
        const gpu::GpuPipelineDesc d0 = MslDesc(c, 0), d1 = MslDesc(c, 1);
        assert(c.ArchiveHasPipeline(d0) && c.ArchiveHasPipeline(d1));
        assert(c.GetPipeline(d0) && c.GetPipeline(d1));
        assert(c.ArchiveHitCount() == 2);
        assert(!c.FlushArchiveStore());   // both came from the store
    }
    {
        // Another stamp (translator / converter changed): every segment is stale and removed.
        auto gpu = gpu::GpuDevice::Create();
        gpu::GpuCompiler& c = gpu->Compiler();
        assert(c.OpenArchiveStore(dir, "another translator"));
        assert(c.ArchiveSegmentCount() == 0);
        assert(c.GetPipeline(MslDesc(c, 0)) && c.ArchiveHitCount() == 0);
    }
    std::filesystem::remove_all(dir);
    std::printf("[test_d3d12_msc] indexed archive store OK\n");
}

void TestNoCopyAndFeedback() {
    auto gpu = gpu::GpuDevice::Create();
    const size_t page = gpu::GpuDevice::HostPageSize();
    void* host = nullptr;
    assert(posix_memalign(&host, page, page) == 0);
    std::memset(host, 0, page);
    assert(!gpu->CreateBufferNoCopy(static_cast<uint8_t*>(host) + 16, page));   // misaligned: refused
    gpu::GpuBuffer* src = gpu->CreateBufferNoCopy(host, page);
    assert(src && src->cpu == host);
    gpu::GpuBuffer* dst = gpu->CreateBuffer(page, true);
    for (size_t i = 0; i < page; ++i) static_cast<uint8_t*>(host)[i] = static_cast<uint8_t>(i * 7);
    gpu::GpuCommandList* l = gpu->BeginCommandList();
    l->CopyBuffer(dst->gpu_address, src->gpu_address, page);
    const gpu::GpuTimeline t = gpu->Submit(l);
    gpu->Wait(t);
    assert(gpu->SubmittedValue() == t);
    assert(std::memcmp(dst->cpu, host, page) == 0);
    // Feedback arrives on a Metal thread shortly after completion.
    for (int i = 0; i < 200 && gpu->GetFeedback().completed < 1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const gpu::GpuDevice::Feedback fb = gpu->GetFeedback();
    assert(fb.completed >= 1 && fb.errors == 0);
    gpu->Destroy(src);
    gpu->Destroy(dst);
    gpu->Wait(gpu->Submit(gpu->BeginCommandList()));   // releases the no-copy buffer
    gpu.reset();
    std::free(host);
    std::printf("[test_d3d12_msc] zero-copy buffer + GPU feedback OK (%.3f ms GPU)\n", fb.gpu_ms_total);
}

std::vector<uint8_t> ReadFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
}

void TestConverter() {
    if (!MetalShaderConverterLinked()) {
        std::printf("[test_d3d12_msc] Metal Shader Converter not linked: converter tests skipped\n");
        return;
    }
    auto tr = CreateMetalShaderConverterTranslator("");
    assert(tr->Identity().find("msc ") == 0);
    // Error text from IRErrorGetPayload, grouped by reason.
    const uint8_t junk[64] = {'D', 'X', 'B', 'C'};
    const DxilTranslation bad = tr->Translate(junk, sizeof(junk), ShaderStage::Pixel, nullptr);
    assert(!bad.ok && bad.reason.find("IRErrorCodeUnrecognizedDXILHeader: ") == 0);
    assert(bad.dxil_hash == DxilContentHash(junk, sizeof(junk)));

    const char* dir = std::getenv("MACKY_DXIL_FIXTURES");
    std::vector<uint8_t> vs, ps;
    if (dir) {
        vs = ReadFile(std::string(dir) + "/tri_vs.dxil");
        ps = ReadFile(std::string(dir) + "/tri_ps.dxil");
    }
    // Four threads translate the same batch with fresh translators sharing nothing but the
    // process: same bytes everywhere (one IRCompiler per thread, caches behind a mutex).
    auto shared = CreateMetalShaderConverterTranslator("");
    std::vector<std::vector<uint8_t>> out(4);
    std::vector<std::thread> th;
    for (int i = 0; i < 4; ++i)
        th.emplace_back([&, i] {
            for (int r = 0; r < 3; ++r) {
                const DxilTranslation a = vs.empty() ? shared->Translate(junk, sizeof(junk), ShaderStage::Vertex, nullptr)
                                                     : shared->Translate(vs.data(), vs.size(), ShaderStage::Vertex, nullptr);
                out[i] = a.ok ? a.metallib : std::vector<uint8_t>(a.reason.begin(), a.reason.end());
            }
        });
    for (auto& t : th) t.join();
    for (int i = 1; i < 4; ++i) assert(out[i] == out[0]);
    std::printf("[test_d3d12_msc] converter: payload text, 4 threads with identical output OK\n");
    if (vs.empty() || ps.empty()) {
        std::printf("[test_d3d12_msc] MACKY_DXIL_FIXTURES not set: metallib pipeline test skipped\n");
        return;
    }

    const DxilTranslation tv = tr->Translate(vs.data(), vs.size(), ShaderStage::Vertex, nullptr);
    const DxilTranslation tp = tr->Translate(ps.data(), ps.size(), ShaderStage::Pixel, nullptr);
    assert(tv.ok && tp.ok && tv.vertex_inputs.size() == 3);
    D3D12MetallibPipelineDesc md;
    md.vs = &tv;
    md.ps = &tp;
    D3D12PsoState& s = md.state;
    s.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    s.num_render_targets = 1;
    s.rtv_formats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    s.sample_count = 1;
    s.blend[0].write_mask = 0xF;
    s.cull_mode = D3D12_CULL_MODE_NONE;
    s.num_elements = 3;
    s.elements[0] = {SemanticHash("POSITION"), 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, 0, 0};
    s.elements[1] = {SemanticHash("TEXCOORD"), 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, 0, 0};
    s.elements[2] = {SemanticHash("COLOR"), 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, 0, 0};
    NormalizePsoState(&s);

    const std::string cache = TempDir("d3d12_prepare");
    gpu::GpuPipelineDesc pd;
    {
        auto dev = D3D12Device::Create();
        assert(dev->Gpu().Compiler().OpenArchiveStore(cache + "/pso_archive_d3d12", tr->Identity()));
        std::unique_ptr<D3D12PipelineState> pso = dev->CreatePipelineStateFromMetallib(md);
        // Built (so it is archived) and drawable: the list binds the root arguments.
        assert(pso->FromMetallib() && pso->Usable());
        std::string why;
        assert(dev->BuildMetallibPipelineDesc(md, &pd, &why));
        assert(dev->Gpu().Compiler().FlushArchiveStore());
        // A vertex input without an element is refused with the reason.
        D3D12MetallibPipelineDesc missing = md;
        missing.state.num_elements = 2;
        assert(!dev->BuildMetallibPipelineDesc(missing, &pd, &why) && why.find("color0") != std::string::npos);
        assert(dev->BuildMetallibPipelineDesc(md, &pd, &why));
    }
    // Prepare from the list + source store in a fresh device: the pipeline comes from the archive.
    {
        D3D12PsoList list;
        list.Open(cache + "/pso_user_d3d12.tsv");
        DxilSourceStore src(cache + "/dxil_src");
        D3D12PsoKey k;
        k.shaders[0] = DxilContentHash(vs.data(), vs.size());
        k.shaders[1] = DxilContentHash(ps.data(), ps.size());
        k.state = s;
        assert(src.PutShader(k.shaders[0], vs.data(), vs.size()) && src.PutShader(k.shaders[1], ps.data(), ps.size()));
        assert(list.Add(k));
        D3D12PsoKey lost = k;
        lost.shaders[1] = 77;   // no source: counted, not fatal
        assert(list.Add(lost));
        auto dev = D3D12Device::Create();
        assert(dev->Gpu().Compiler().OpenArchiveStore(cache + "/pso_archive_d3d12", tr->Identity()));
        const D3D12PrepareStats st = PrepareD3D12Pipelines(*dev, *tr, list, src, 4);
        assert(st.listed == 2 && st.built == 1 && st.from_archive == 1 && st.missing_source == 1);
        assert(dev->Gpu().Compiler().ArchiveHitCount() == 1);
    }
    std::filesystem::remove_all(cache);
    std::printf("[test_d3d12_msc] metallib pipeline: built, archived, prepared from the list OK\n");
}

// Geometry / tessellation emulation with real shaders (no dxc here to build synthetic HS/DS/GS):
// MACKY_EMU_SHADERS = a folder with .hlslc files extracted from Age of Mythology: Retold's
// ShaderCacheDX12.bar (debuglines VS/GS/PS, materialshore VS/HS/DS/PS), MACKY_EMU_RTS0 = one of
// its captured root signatures. Checks the converter reflection the draws depend on and that the
// mesh pipelines build on Metal 4 (object = VS [+ HS], mesh = GS or DS passthrough).
void TestEmulation() {
    const char* dir = std::getenv("MACKY_EMU_SHADERS");
    const char* rts = std::getenv("MACKY_EMU_RTS0");
    if (!MetalShaderConverterLinked() || !dir || !rts) {
        std::printf("[test_d3d12_msc] MACKY_EMU_SHADERS / MACKY_EMU_RTS0 not set: emulation test skipped\n");
        return;
    }
    const std::vector<uint8_t> rs_blob = ReadFile(rts);
    RootSignatureDesc rs;
    std::string err;
    assert(ParseRootSignature(rs_blob.data(), rs_blob.size(), rs, err));
    auto tr = CreateMetalShaderConverterTranslator("");
    auto dxil = [&](const char* name) {
        formats::Hlslc h;
        const std::vector<uint8_t> blob = ReadFile(std::string(dir) + "/" + name);
        assert(!blob.empty() && formats::ParseHlslc(blob, h, &err));
        return h.dxbc;
    };
    // An input layout with every VS input as R32G32B32A32 in slot 0 (what the game declares does
    // not change which functions are produced, only the fetch code).
    auto layout = [&](const std::vector<uint8_t>& vs, uint32_t topology) {
        const DxilTranslation plain = tr->Translate(vs.data(), vs.size(), ShaderStage::Vertex, &rs);
        assert(plain.ok);
        D3D12PsoState st;
        st.topology_type = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(topology);
        st.num_render_targets = 1;
        st.rtv_formats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
        st.sample_count = 1;
        st.blend[0].write_mask = 0xF;
        st.cull_mode = D3D12_CULL_MODE_NONE;
        for (const DxilVertexInput& v : plain.vertex_inputs) {
            std::string n = v.name;
            size_t end = n.size();
            while (end && n[end - 1] >= '0' && n[end - 1] <= '9') --end;
            const uint32_t index = end < n.size() ? static_cast<uint32_t>(std::stoul(n.substr(end))) : 0u;
            st.elements[st.num_elements] = {SemanticHash(n.substr(0, end)), index, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
                                            16 * st.num_elements, 0, 0};
            ++st.num_elements;
        }
        NormalizePsoState(&st);
        return st;
    };
    auto dev = D3D12Device::Create();
    assert(dev);

    // GS: debuglines (line list in, IRInputPrimitive 2).
    {
        const auto vs = dxil("debuglines_VSMain_vs_964ad94c8.hlslc");
        const auto gs = dxil("debuglines_GSMain_gs_c14fdb848.hlslc");
        const auto ps = dxil("debuglines_PSMain_ps_759a4cbe8.hlslc");
        D3D12MetallibPipelineDesc md;
        md.state = layout(vs, D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE);
        const DxilEmulation emu = PsoEmulation(md.state);
        assert(emu.input_topology == 2 && !emu.input_layout.empty());
        const DxilTranslation tv = tr->TranslateEmulated(vs.data(), vs.size(), ShaderStage::Vertex, &rs, emu);
        const DxilTranslation tg = tr->TranslateEmulated(gs.data(), gs.size(), ShaderStage::Geometry, &rs, emu);
        const DxilTranslation tp = tr->TranslateEmulated(ps.data(), ps.size(), ShaderStage::Pixel, &rs, emu);
        assert(tv.ok && tg.ok && tp.ok && tv.emulated && tg.emulated);
        assert(tv.entry.find(".dxil_irconverter_object_shader") != std::string::npos && !tv.stage_in_metallib.empty());
        assert(tv.emulation.vs_output_size == 32);
        assert(tg.emulation.gs_input_primitive == 2 && tg.emulation.gs_max_input_prims_per_mesh_tg == 32);
        md.vs = &tv;
        md.gs = &tg;
        md.ps = &tp;
        md.other_stages = true;
        std::unique_ptr<D3D12PipelineState> pso = dev->CreatePipelineStateFromMetallib(md);
        assert(pso->Usable() && pso->EmulationPipeline() && pso->GeometryInputPrimitive() == 2 && !pso->ControlPoints());
        // Same desc, same pipeline object (cached).
        gpu::GpuEmulationPipelineDesc ed;
        std::string why;
        assert(dev->BuildEmulationPipelineDesc(md, &ed, &why));
        assert(dev->Gpu().Compiler().GetEmulationPipeline(ed) == pso->EmulationPipeline());
        // The plain path refuses it with the reason.
        gpu::GpuPipelineDesc pd;
        assert(!dev->BuildMetallibPipelineDesc(md, &pd, &why) && why.find("emulation") != std::string::npos);
    }
    // Tessellation: materialshore (4-control-point quad patches, triangle output, passthrough DS).
    {
        const auto vs = dxil("materialshore_VSMain_vs_61d5b5798.hlslc");
        const auto hs = dxil("materialshore_HSMain_hs_4c9da7f78.hlslc");
        const auto ds = dxil("materialshore_DSMain_ds_4d72fc0d8.hlslc");
        const auto ps = dxil("materialshore_PSMain_ps_9ed6e4468.hlslc");
        D3D12MetallibPipelineDesc md;
        md.state = layout(vs, D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH);
        const DxilEmulation emu = PsoEmulation(md.state);
        assert(emu.input_topology == 4);
        const DxilTranslation tv = tr->TranslateEmulated(vs.data(), vs.size(), ShaderStage::Vertex, &rs, emu);
        const DxilTranslation th = tr->TranslateEmulated(hs.data(), hs.size(), ShaderStage::Hull, &rs, emu);
        const DxilTranslation td = tr->TranslateEmulated(ds.data(), ds.size(), ShaderStage::Domain, &rs, emu);
        const DxilTranslation tp = tr->TranslateEmulated(ps.data(), ps.size(), ShaderStage::Pixel, &rs, emu);
        assert(tv.ok && th.ok && td.ok && tp.ok);
        const DxilEmulationInfo& h = th.emulation;
        assert(h.hs_input_control_points == 4 && h.hs_output_control_points == 4 && h.hs_output_control_point_size == 48);
        assert(h.hs_patches_per_object_tg == 32 && h.hs_object_threads_per_patch == 4 && h.hs_max_tessellation_factor == 64.0f);
        assert(td.emulation.ds_input_control_points == 4 && td.emulation.ds_max_input_prims_per_mesh_tg == 256);
        assert(tv.emulation.vs_output_size == h.hs_output_control_point_size);
        md.vs = &tv;
        md.hs = &th;
        md.ds = &td;
        md.ps = &tp;
        md.other_stages = true;
        std::unique_ptr<D3D12PipelineState> pso = dev->CreatePipelineStateFromMetallib(md);
        assert(pso->Usable() && pso->EmulationPipeline() && pso->ControlPoints() == 4);
        // A hull shader needs the PATCH topology type (and only it takes one).
        D3D12MetallibPipelineDesc tri = md;
        tri.state.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        std::unique_ptr<D3D12PipelineState> bad = dev->CreatePipelineStateFromMetallib(tri);
        assert(!bad->Usable() && bad->UnusableReason().find("PATCH") != std::string::npos);
    }
    std::printf("[test_d3d12_msc] emulation: GS and HS/DS reflection, mesh pipelines built OK\n");
}

size_t InflightMarkers(const std::string& cache) {
    size_t n = 0;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(cache + "/d3d12_guard/inflight", ec))
        n += e.path().extension() == ".inflight";
    return n;
}

// What a process that died mid-compile leaves: the marker its Scope never removed. The Scope is
// leaked on purpose (its destructor would remove the marker); the guard is closed afterwards.
void LeaveCrashMarker(const std::string& cache, const std::string& tool, const std::string& key) {
    std::shared_ptr<prep::CompileGuard> g = OpenD3D12CompileGuard(cache, tool);
    assert(g);
    auto* leaked = new prep::CompileGuard::Scope(g->Begin(key, "test: died mid-compile"));
    assert(leaked->Active());
}

// Crash memory around the Metal pipeline compile (gpu::GpuCompiler::SetCompileGuard).
void TestPipelineGuard() {
    std::vector<uint8_t> lib = ReadFile(MACKY_D3D12_GUARD_METALLIB);
    assert(!lib.empty());
    DxilTranslation tv, tp;
    tv.ok = tp.ok = true;
    tv.metallib = tp.metallib = lib;
    tv.entry = "guard_vs";
    tp.entry = "guard_ps";
    tv.hash = 0x6a11a5e000000001ull;
    tp.hash = 0x6a11a5e000000002ull;
    tv.vertex_inputs = {{"POSITION", 0}};
    D3D12MetallibPipelineDesc md;
    md.vs = &tv;
    md.ps = &tp;
    D3D12PsoState& s = md.state;
    s.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    s.num_render_targets = 1;
    s.rtv_formats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    s.sample_count = 1;
    s.blend[0].write_mask = 0xF;
    s.cull_mode = D3D12_CULL_MODE_NONE;
    s.num_elements = 1;
    s.elements[0] = {SemanticHash("POSITION"), 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, 0, 0};
    NormalizePsoState(&s);

    const std::string cache = TempDir("d3d12_guard");
    std::string key;
    {
        // Clean run: built through the guard (async compile under the cap), no marker left.
        std::shared_ptr<prep::CompileGuard> guard = OpenD3D12CompileGuard(cache, "tool A");
        auto dev = D3D12Device::Create();
        dev->Gpu().Compiler().SetCompileGuard(guard);
        std::unique_ptr<D3D12PipelineState> pso = dev->CreatePipelineStateFromMetallib(md);
        assert(pso->FromMetallib() && pso->Usable());
        assert(pso->Pipeline(gpu::GpuPrimitive::Triangles));
        gpu::GpuPipelineDesc pd;
        std::string why;
        assert(dev->BuildMetallibPipelineDesc(md, &pd, &why));
        key = gpu::GpuCompiler::GuardKey(pd);
        assert(key.rfind("pso:", 0) == 0);
        assert(InflightMarkers(cache) == 0);
    }
    // The process died while Metal compiled this pipeline.
    LeaveCrashMarker(cache, "tool A", key);
    assert(InflightMarkers(cache) == 1);
    {
        // Next start: the marker becomes a verdict for this macOS build and the PSO is created
        // unusable with the remembered reason; its draws are dropped and counted under it.
        size_t recovered = 0;
        std::shared_ptr<prep::CompileGuard> guard = OpenD3D12CompileGuard(cache, "tool A", &recovered);
        assert(recovered == 1 && InflightMarkers(cache) == 0);
        std::string why;
        assert(guard->ShouldSkip(key, &why) && why.rfind("crash: ", 0) == 0);
        auto dev = D3D12Device::Create();
        dev->Gpu().Compiler().SetCompileGuard(guard);
        std::unique_ptr<D3D12PipelineState> pso = dev->CreatePipelineStateFromMetallib(md);
        assert(!pso->Usable() && pso->UnusableReason() == "crashed compiler (remembered)");
        assert(dev->Gpu().Compiler().PrecompiledCount() == 0);   // not compiled again
        auto alloc = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
        auto list = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), pso.get());
        list->DrawInstanced(3, 1, 0, 0);
        assert(dev->Drops().Counts().at("crashed compiler (remembered)") == 1);
        assert(list->Close() == S_OK);
    }
    {
        // Another converter (tool identity): earlier verdicts no longer apply.
        std::shared_ptr<prep::CompileGuard> guard = OpenD3D12CompileGuard(cache, "tool B");
        assert(!guard->ShouldSkip(key));
        auto dev = D3D12Device::Create();
        dev->Gpu().Compiler().SetCompileGuard(guard);
        std::unique_ptr<D3D12PipelineState> pso = dev->CreatePipelineStateFromMetallib(md);
        assert(pso->Usable());
    }
    std::filesystem::remove_all(cache);
    std::printf("[test_d3d12_msc] compile guard: crash marker -> PSO unusable (remembered), new tool retries OK\n");
}

// Refusals and crashes of the in-process converter (DxilTranslator::SetCompileGuard).
void TestConverterGuard() {
    if (!MetalShaderConverterLinked()) {
        std::printf("[test_d3d12_msc] Metal Shader Converter not linked: converter guard test skipped\n");
        return;
    }
    const std::string cache = TempDir("d3d12_msc_guard");
    const uint8_t junk[64] = {'D', 'X', 'B', 'C', 7};
    std::string key, real_reason;
    {
        std::shared_ptr<prep::CompileGuard> guard = OpenD3D12CompileGuard(cache, "tool A");
        auto tr = CreateMetalShaderConverterTranslator("");
        tr->SetCompileGuard(guard);
        const DxilTranslation bad = tr->Translate(junk, sizeof(junk), ShaderStage::Pixel, nullptr);
        assert(!bad.ok && bad.reason.find("IRErrorCodeUnrecognizedDXILHeader: ") == 0);
        real_reason = bad.reason;
        key = DxilGuardKey(bad.hash);
        const std::optional<prep::NegativeEntry> e = guard->Negative()->Find(key);
        assert(e && e->kind == prep::NegativeKind::Failed && e->reason == bad.reason);
        assert(InflightMarkers(cache) == 0);
        // Mark the verdict so a skipped conversion is told apart from a repeated one.
        guard->Negative()->Add(key, prep::NegativeKind::Failed, "test: remembered refusal");
    }
    {
        // Next start: the refusal is not converted again; the PSO would carry the cached reason.
        std::shared_ptr<prep::CompileGuard> guard = OpenD3D12CompileGuard(cache, "tool A");
        auto tr = CreateMetalShaderConverterTranslator("");
        tr->SetCompileGuard(guard);
        const DxilTranslation r = tr->Translate(junk, sizeof(junk), ShaderStage::Pixel, nullptr);
        assert(!r.ok && r.reason == "test: remembered refusal");
        assert(r.error.find("remembered verdict") != std::string::npos);
    }
    // A conversion that took the process down is skipped as a crash on this macOS build.
    LeaveCrashMarker(cache, "tool A", key);
    {
        size_t recovered = 0;
        std::shared_ptr<prep::CompileGuard> guard = OpenD3D12CompileGuard(cache, "tool A", &recovered);
        assert(recovered == 1);
        auto tr = CreateMetalShaderConverterTranslator("");
        tr->SetCompileGuard(guard);
        const DxilTranslation r = tr->Translate(junk, sizeof(junk), ShaderStage::Pixel, nullptr);
        assert(!r.ok && r.reason == "crashed compiler (remembered)");
    }
    {
        // Another tool identity (a converter update): the negative file starts over and the
        // converter runs again (its own reason comes back).
        std::shared_ptr<prep::CompileGuard> guard = OpenD3D12CompileGuard(cache, "tool B");
        assert(guard->Negative()->WasReset() && guard->Negative()->Size() == 0);
        auto tr = CreateMetalShaderConverterTranslator("");
        tr->SetCompileGuard(guard);
        const DxilTranslation r = tr->Translate(junk, sizeof(junk), ShaderStage::Pixel, nullptr);
        assert(!r.ok && r.reason == real_reason);
    }
    std::filesystem::remove_all(cache);
    std::printf("[test_d3d12_msc] compile guard: converter refusal remembered, crash skipped, new tool retries OK\n");
}

} // namespace

// ---- Root signature binding with real DXIL (tests/fixtures/d3d12_root_binding) -----------------
// The root signature of root_binding.hlsl, built in code as AoM Retold builds its own:
// 4 root constants b0, root CBV b1, an unbounded SRV table starting at offset 1 (t0.., pixel), and
// a sampler table (s0, pixel). `consts` changes the constant count to build a mismatching layout.
RootSignatureDesc BindingRootSignature(uint32_t consts = 4) {
    RootSignatureDesc d;
    d.version = kRootSignatureVersion1_1;
    d.flags = 0x1;   // ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
    RootParameter c;
    c.type = kRootParam32BitConstants;
    c.shader_register = 0;
    c.num_32bit_values = consts;
    RootParameter cbv;
    cbv.type = kRootParamCbv;
    cbv.shader_register = 1;
    RootParameter srv;
    srv.visibility = 5;   // PIXEL
    srv.ranges.push_back({kRangeSrv, 0xFFFFFFFFu, 0, 0, 0x1 /*DESCRIPTORS_VOLATILE*/, 1});
    RootParameter smp;
    smp.visibility = 5;
    smp.ranges.push_back({kRangeSampler, 1, 0, 0, 0, 0});
    d.params = {c, cbv, srv, smp};
    return d;
}

std::unique_ptr<D3D12Resource> UploadBuffer(D3D12Device& dev, size_t bytes, void** cpu) {
    D3D12_HEAP_PROPERTIES hp;
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd;
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    auto r = dev.CreateCommittedResource(hp, 0, rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
    assert(r && r->Map(0, nullptr, cpu) == S_OK);
    return r;
}

void TestRootBinding(bool static_sampler) {
    const char* dir = MACKY_D3D12_ROOT_BINDING_DIR;
    const std::vector<uint8_t> vs = ReadFile(std::string(dir) + "/root_binding_vs.dxil");
    const std::vector<uint8_t> ps = ReadFile(std::string(dir) + "/root_binding_ps.dxil");
    assert(!vs.empty() && !ps.empty());
    RootSignatureDesc rsd = BindingRootSignature();
    if (static_sampler) {
        // The same s0 as a static sampler, second of two: the table goes by position, not by
        // register, and the first one (s1, linear) would blend the two texels.
        rsd.params.pop_back();
        StaticSampler linear, point;
        linear.filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        linear.shader_register = 1;
        point.filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        point.max_lod = 3.402823466e+38f;
        rsd.samplers = {linear, point};
    }
    // Our layout is the converter's (IRRootSignatureGetResourceLocations): 0 / 16 / 24 / 32.
    const RootArgumentLayout layout = ComputeRootArgumentLayout(rsd);
    assert(layout.params[1].offset == 16 && layout.size == 40);
    assert(static_sampler ? layout.params.size() == 3 && layout.static_samplers == 32
                          : layout.params.size() == 4 && layout.params[3].offset == 32 &&
                                layout.static_samplers == RootArgumentLayout::kNoStaticSamplers);
    RootSignatureDesc odd = BindingRootSignature(3);   // 3 constants: the CBV still starts at 16
    assert(ComputeRootArgumentLayout(odd).params[1].offset == 16);
    if (!MetalShaderConverterLinked()) {
        std::printf("[test_d3d12_msc] Metal Shader Converter not linked: root binding test skipped\n");
        return;
    }
    RootArgumentLayout msc;
    assert(MetalShaderConverterRootLayout(rsd, &msc) && msc == layout);
    assert(MetalShaderConverterRootLayout(odd, &msc) && msc == ComputeRootArgumentLayout(odd));

    auto tr = CreateMetalShaderConverterTranslator("");
    const DxilTranslation tv = tr->Translate(vs.data(), vs.size(), d3d12::ShaderStage::Vertex, &rsd);
    const DxilTranslation tp = tr->Translate(ps.data(), ps.size(), d3d12::ShaderStage::Pixel, &rsd);
    if (!tv.ok || !tp.ok) std::fprintf(stderr, "vs: %s\nps: %s\n", tv.error.c_str(), tp.error.c_str());
    assert(tv.ok && tp.ok && tv.vertex_inputs.size() == 2);

    auto dev = D3D12Device::Create();
    if (!dev) return;
    D3D12MetallibPipelineDesc md;
    md.vs = &tv;
    md.ps = &tp;
    md.root_signature = &rsd;
    D3D12PsoState& s = md.state;
    s.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    s.num_render_targets = 1;
    s.rtv_formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    s.sample_count = 1;
    s.blend[0].write_mask = 0xF;
    s.cull_mode = D3D12_CULL_MODE_NONE;
    s.num_elements = 2;
    s.elements[0] = {SemanticHash("POSITION"), 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, 0, 0};
    s.elements[1] = {SemanticHash("TEXCOORD"), 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, 0, 0};
    NormalizePsoState(&s);
    std::unique_ptr<D3D12PipelineState> pso = dev->CreatePipelineStateFromMetallib(md);
    assert(pso->FromMetallib() && pso->Usable() && pso->RootLayoutHash() != 0);
    auto root = dev->CreateRootSignature(rsd);
    auto other_root = dev->CreateRootSignature(BindingRootSignature(8));
    assert(root && other_root && root->LayoutHash() == pso->RootLayoutHash());
    assert(other_root->LayoutHash() != root->LayoutHash());

    // Resources: an 8x4 RGBA8 target, a 2x1 texture (red | green), vertices, two CBV slots.
    constexpr uint32_t kW = 8, kH = 4;
    D3D12_HEAP_PROPERTIES def;
    D3D12_RESOURCE_DESC td;
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = kW;
    td.Height = kH;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    auto rt = dev->CreateCommittedResource(def, 0, td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
    td.Width = 2;
    td.Height = 1;
    td.Flags = D3D12_RESOURCE_FLAG_NONE;
    auto tex = dev->CreateCommittedResource(def, 0, td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(rt && tex);
    void* p = nullptr;
    auto texels = UploadBuffer(*dev, 256, &p);
    const uint32_t two[2] = {0xFF0000FFu, 0xFF00FF00u};   // R8G8B8A8 in memory: red, green
    std::memcpy(p, two, sizeof(two));
    auto vb = UploadBuffer(*dev, 6 * 16, &p);
    float quad[6][4] = {{0, 0, 0, 1}, {1, 0, 1, 1}, {0, 1, 0, 0}, {1, 0, 1, 1}, {1, 1, 1, 0}, {0, 1, 0, 0}};
    // One texture width further: only a wrapping sampler still gives red | green. A null sampler (what
    // Metal uses when the static table is missing) is nearest + clamp, so u in 0..1 would hide it.
    if (static_sampler)
        for (auto& v : quad) v[2] += 1.0f;
    std::memcpy(p, quad, sizeof(quad));
    auto cb = UploadBuffer(*dev, 512, &p);
    const float xform[2][4] = {{-1, -1, 1, 2}, {0, -1, 1, 2}};   // xy offset, zw scale: left / right half
    std::memcpy(p, xform[0], 16);
    std::memcpy(static_cast<uint8_t*>(p) + 256, xform[1], 16);

    // Heaps: the SRV is written into a CPU-only heap and copied into the shader-visible one at index
    // 3 (table base 1 + range offset 1 + register t1); index 2 (t0) gets the same texture.
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 4;
    auto staging = dev->CreateDescriptorHeap(hd);
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    auto views = dev->CreateDescriptorHeap(hd);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    hd.NumDescriptors = 2;
    auto samplers = dev->CreateDescriptorHeap(hd);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    auto rtvs = dev->CreateDescriptorHeap(hd);
    assert(staging && views && samplers && rtvs);
    const uint32_t inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    assert(inc == 24 && views->GetDescriptorHandleIncrementSize() == 24);
    assert(views->GetGPUDescriptorHandleForHeapStart().ptr != 0 && staging->GetGPUDescriptorHandleForHeapStart().ptr == 0);
    dev->CreateShaderResourceView(tex.get(), nullptr, staging->GetCPUDescriptorHandleForHeapStart());
    dev->CopyDescriptorsSimple(1, views->GetCPUDescriptorHandleForHeapStart().Offset(3, inc),
                               staging->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    dev->CreateShaderResourceView(tex.get(), nullptr, views->GetCPUDescriptorHandleForHeapStart().Offset(2, inc));
    const D3D12GpuDescriptor* e = views->ResolveView(views->GetCPUDescriptorHandleForHeapStart().Offset(3, inc));
    assert(e && e->texture_view_id == tex->Texture()->resource_id && e->gpu_va == 0);
    D3D12_SAMPLER_DESC sd;
    sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    dev->CreateSampler(sd, samplers->GetCPUDescriptorHandleForHeapStart().Offset(1, 24));
    assert(samplers->ResolveView(samplers->GetCPUDescriptorHandleForHeapStart().Offset(1, 24))->gpu_va != 0);
    dev->CreateRenderTargetView(rt.get(), nullptr, rtvs->GetCPUDescriptorHandleForHeapStart());

    auto alloc = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto list = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), pso.get());
    list->CopyBufferToTexture(tex.get(), 0, texels.get(), 0, 256);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {tex.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1, &b);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    list->OMSetRenderTargets(1, &rtv, false, nullptr);
    const float black[4] = {0, 0, 0, 0};
    list->ClearRenderTargetView(rtv, black, 0, nullptr);
    D3D12_VIEWPORT vp;
    vp.Width = kW;
    vp.Height = kH;
    D3D12_RECT sc;
    sc.right = kW;
    sc.bottom = kH;
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), 6 * 16, 16};
    list->IASetVertexBuffers(0, 1, &vbv);
    const uint64_t drops_before = dev->Drops().Total();

    // No root signature yet: dropped and counted, never a draw over garbage addresses.
    list->DrawInstanced(6, 1, 0, 0);
    assert(dev->Drops().Counts().at(kDropNoRootSignature) == 1);
    // Another layout bound: dropped too.
    list->SetGraphicsRootSignature(other_root.get());
    list->DrawInstanced(6, 1, 0, 0);
    assert(dev->Drops().Counts().at(kDropRootSignatureMismatch) == 1);

    D3D12DescriptorHeap* hs[2] = {views.get(), samplers.get()};
    list->SetDescriptorHeaps(2, hs);
    list->SetGraphicsRootSignature(root.get());
    const float white[4] = {1, 1, 1, 1};
    list->SetGraphicsRoot32BitConstants(0, 4, white, 0);
    list->SetGraphicsRootConstantBufferView(1, cb->GetGPUVirtualAddress());
    list->SetGraphicsRootDescriptorTable(2, {views->GetGPUDescriptorHandleForHeapStart().ptr + 1 * inc});
    if (!static_sampler)
        list->SetGraphicsRootDescriptorTable(3, {samplers->GetGPUDescriptorHandleForHeapStart().ptr + 24});
    list->DrawInstanced(6, 1, 0, 0);   // left half, tint 1
    // Second draw: half red and the other CBV. The first keeps the arguments it was recorded with.
    const float half = 0.5f;
    uint32_t half_bits;
    std::memcpy(&half_bits, &half, 4);
    list->SetGraphicsRoot32BitConstant(0, half_bits, 0);
    list->SetGraphicsRootConstantBufferView(1, cb->GetGPUVirtualAddress() + 256);
    list->DrawInstanced(6, 1, 0, 0);   // right half
    list->DrawInstanced(6, 1, 0, 0);   // same arguments: no new copy
    assert(list->ArgumentBufferUploads() == 2);
    assert(dev->Drops().Total() == drops_before + 2);

    std::vector<uint32_t> px(kW * kH, 0xDEADBEEFu);
    list->ReadbackTextureForTest(rt.get(), px.data(), kW * 4);
    assert(list->Close() == S_OK);
    auto queue = dev->CreateCommandQueue(D3D12_COMMAND_QUEUE_DESC{});
    D3D12GraphicsCommandList* l = list.get();
    queue->ExecuteCommandLists(1, &l);
    dev->Gpu().Wait(queue->LastSubmitted());
    // Columns 0-1 / 4-5 sample the red texel, 2-3 / 6-7 the green one (point filter).
    const uint32_t want[kW] = {0xFF0000FFu, 0xFF0000FFu, 0xFF00FF00u, 0xFF00FF00u,
                               0xFF000080u, 0xFF000080u, 0xFF00FF00u, 0xFF00FF00u};
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const uint32_t got = px[y * kW + x], w = want[x];
            bool near = true;
            for (int c = 0; c < 32; c += 8)
                near &= std::abs(int((got >> c) & 0xFF) - int((w >> c) & 0xFF)) <= 1;
            if (!near) std::fprintf(stderr, "pixel %u,%u = %08x, want %08x\n", x, y, got, w);
            assert(near);
        }
    assert(dev->Gpu().GetFeedback().errors == 0);
    std::printf("[test_d3d12_msc] root binding: constants, root CBV, SRV table (unbounded), %s; "
                "per-draw versioning and pixels OK\n",
                static_sampler ? "static samplers" : "sampler table");
}

// One quad patch over the whole target through VS + HS + DS + PS (HLSL compiled here by DXC): every
// pixel is covered. The outer ring of a patch comes from the converter's tessellator tables; without
// them only the interior was drawn (AoMRT's terrain showed a black grid).
void TestTessellationDraw() {
    auto dxc = CreateDxcHlslCompiler("");
    if (!MetalShaderConverterLinked() || !dxc || !dxc->Available()) {
        std::printf("[test_d3d12_msc] no DXC or no Metal Shader Converter: tessellation draw skipped\n");
        return;
    }
    const char* source = R"(
struct V { float2 p : POSITION; };
struct F { float e[4] : SV_TessFactor; float i[2] : SV_InsideTessFactor; };
cbuffer C : register(b0) { float outer_factor; float inner_factor; };
V VSMain(V v) { return v; }
F Patch(InputPatch<V, 4> p) {
    F f;
    f.e[0] = f.e[1] = f.e[2] = f.e[3] = outer_factor;
    f.i[0] = f.i[1] = inner_factor;
    return f;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")]
[outputcontrolpoints(4)] [patchconstantfunc("Patch")]
V HSMain(InputPatch<V, 4> p, uint i : SV_OutputControlPointID) { return p[i]; }
[domain("quad")]
float4 DSMain(F f, float2 uv : SV_DomainLocation, const OutputPatch<V, 4> p) : SV_Position {
    return float4(lerp(lerp(p[0].p, p[1].p, uv.x), lerp(p[2].p, p[3].p, uv.x), uv.y), 0.5, 1);
}
float4 PSMain() : SV_Target { return float4(1, 1, 1, 1); }
)";
    auto compile = [&](const char* entry, const char* target) {
        HlslCompileRequest r;
        r.source = source;
        r.entry = entry;
        r.target = target;
        HlslCompileResult c = dxc->Compile(r);
        if (!c.ok) std::fprintf(stderr, "%s: %s\n", entry, c.messages.c_str());
        assert(c.ok);
        return c.code;
    };
    const auto vs = compile("VSMain", "vs_5_0"), hs = compile("HSMain", "hs_5_0");
    const auto ds = compile("DSMain", "ds_5_0"), ps = compile("PSMain", "ps_5_0");
    RootSignatureDesc rsd;
    rsd.version = kRootSignatureVersion1_1;
    rsd.flags = 0x1;   // ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
    RootParameter factors;
    factors.type = kRootParam32BitConstants;
    factors.num_32bit_values = 2;
    rsd.params = {factors};
    D3D12MetallibPipelineDesc md;
    md.root_signature = &rsd;
    D3D12PsoState& s = md.state;
    s.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    s.num_render_targets = 1;
    s.rtv_formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    s.sample_count = 1;
    s.blend[0].write_mask = 0xF;
    s.cull_mode = D3D12_CULL_MODE_NONE;
    s.num_elements = 1;
    s.elements[0] = {SemanticHash("POSITION"), 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, 0, 0};
    NormalizePsoState(&s);
    const DxilEmulation emu = PsoEmulation(s);
    auto tr = CreateMetalShaderConverterTranslator("");
    const DxilTranslation tv = tr->TranslateEmulated(vs.data(), vs.size(), d3d12::ShaderStage::Vertex, &rsd, emu);
    const DxilTranslation th = tr->TranslateEmulated(hs.data(), hs.size(), d3d12::ShaderStage::Hull, &rsd, emu);
    const DxilTranslation td = tr->TranslateEmulated(ds.data(), ds.size(), d3d12::ShaderStage::Domain, &rsd, emu);
    const DxilTranslation tp = tr->TranslateEmulated(ps.data(), ps.size(), d3d12::ShaderStage::Pixel, &rsd, emu);
    assert(tv.ok && th.ok && td.ok && tp.ok);
    md.vs = &tv;
    md.hs = &th;
    md.ds = &td;
    md.ps = &tp;
    md.other_stages = true;
    auto dev = D3D12Device::Create();
    if (!dev) return;
    std::unique_ptr<D3D12PipelineState> pso = dev->CreatePipelineStateFromMetallib(md);
    if (!pso->Usable()) std::fprintf(stderr, "%s\n", pso->UnusableReason().c_str());
    assert(pso->Usable() && pso->ControlPoints() == 4);
    auto root = dev->CreateRootSignature(rsd);
    constexpr uint32_t kN = 64;
    D3D12_HEAP_PROPERTIES def;
    D3D12_RESOURCE_DESC rd;
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rd.Height = kN;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    void* p = nullptr;
    auto vb = UploadBuffer(*dev, 32, &p);
    const float quad[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    std::memcpy(p, quad, sizeof(quad));
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    auto rtvs = dev->CreateDescriptorHeap(hd);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    auto queue = dev->CreateCommandQueue(D3D12_COMMAND_QUEUE_DESC{});
    const float cases[][2] = {{1, 1}, {4, 4}, {8, 3}, {3, 8}, {16, 16}};   // outer, inner
    for (const auto& f : cases) {
        auto rt = dev->CreateCommittedResource(def, 0, rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
        dev->CreateRenderTargetView(rt.get(), nullptr, rtv);
        auto alloc = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
        auto list = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), pso.get());
        list->OMSetRenderTargets(1, &rtv, false, nullptr);
        const float black[4] = {0, 0, 0, 0};
        list->ClearRenderTargetView(rtv, black, 0, nullptr);
        D3D12_VIEWPORT vp;
        vp.Width = vp.Height = kN;
        D3D12_RECT sc;
        sc.right = sc.bottom = kN;
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        list->IASetPrimitiveTopology(static_cast<D3D_PRIMITIVE_TOPOLOGY>(36));   // 4_CONTROL_POINT_PATCHLIST
        D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), 32, 8};
        list->IASetVertexBuffers(0, 1, &vbv);
        list->SetGraphicsRootSignature(root.get());
        list->SetGraphicsRoot32BitConstants(0, 2, f, 0);
        list->DrawInstanced(4, 1, 0, 0);
        std::vector<uint32_t> px(kN * kN, 0xDEADBEEFu);
        list->ReadbackTextureForTest(rt.get(), px.data(), kN * 4);
        assert(list->Close() == S_OK);
        D3D12GraphicsCommandList* l = list.get();
        queue->ExecuteCommandLists(1, &l);
        dev->Gpu().Wait(queue->LastSubmitted());
        size_t missing = 0;
        for (uint32_t v : px) missing += v != 0xFFFFFFFFu;
        if (missing) std::fprintf(stderr, "tessellation outer %g inner %g: %zu of %u pixels not covered\n", f[0], f[1], missing, kN * kN);
        assert(!missing);
    }
    // The vertices arrive through a long copy recorded just before the pass: the emulated stages (object and mesh)
    // must wait for it. They did not, and a new selection outline of AoMRT covered the screen for one frame.
    {
        constexpr uint64_t kBytes = 256ull << 20;
        const uint64_t at = kBytes - sizeof(quad);
        void* big = nullptr;
        auto src = UploadBuffer(*dev, kBytes, &big);
        std::memcpy(static_cast<uint8_t*>(big) + at, quad, sizeof(quad));
        D3D12_RESOURCE_DESC bd;
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kBytes;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        auto dst = dev->CreateCommittedResource(def, 0, bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
        auto rt = dev->CreateCommittedResource(def, 0, rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
        assert(dst && rt);
        dev->CreateRenderTargetView(rt.get(), nullptr, rtv);
        auto alloc = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
        auto list = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), pso.get());
        list->CopyBufferRegion(dst.get(), 0, src.get(), 0, kBytes);
        D3D12_RESOURCE_BARRIER rb{};
        rb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        rb.Transition.pResource = dst.get();
        rb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        rb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        rb.Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        list->ResourceBarrier(1, &rb);
        list->OMSetRenderTargets(1, &rtv, false, nullptr);
        const float black[4] = {0, 0, 0, 0};
        list->ClearRenderTargetView(rtv, black, 0, nullptr);
        D3D12_VIEWPORT vp;
        vp.Width = vp.Height = kN;
        D3D12_RECT sc;
        sc.right = sc.bottom = kN;
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        list->IASetPrimitiveTopology(static_cast<D3D_PRIMITIVE_TOPOLOGY>(36));
        D3D12_VERTEX_BUFFER_VIEW vbv{dst->GetGPUVirtualAddress() + at, sizeof(quad), 8};
        list->IASetVertexBuffers(0, 1, &vbv);
        list->SetGraphicsRootSignature(root.get());
        list->SetGraphicsRoot32BitConstants(0, 2, cases[0], 0);
        list->DrawInstanced(4, 1, 0, 0);
        std::vector<uint32_t> px(kN * kN, 0xDEADBEEFu);
        list->ReadbackTextureForTest(rt.get(), px.data(), kN * 4);
        assert(list->Close() == S_OK);
        D3D12GraphicsCommandList* l = list.get();
        queue->ExecuteCommandLists(1, &l);
        dev->Gpu().Wait(queue->LastSubmitted());
        size_t missing = 0;
        for (uint32_t v : px) missing += v != 0xFFFFFFFFu;
        if (missing) std::fprintf(stderr, "emulated draw after a copy: %zu of %u pixels read old vertices\n", missing, kN * kN);
        assert(!missing);
    }
    assert(dev->Drops().Total() == 0 && dev->Gpu().GetFeedback().errors == 0);
    std::printf("[test_d3d12_msc] tessellation draw: whole patch covered with 5 factor pairs OK\n");
}

// Many patches in one draw with every factor up to the maximum (64), with the control point size, partitioning and
// winding of AoMRT's terrain: all are drawn. The converter's object function clamps its mesh threadgroups to 1024, and
// the patches past that were missing (holes in the terrain close to the camera).
void TestTessellationManyPatches() {
    auto dxc = CreateDxcHlslCompiler("");
    if (!MetalShaderConverterLinked() || !dxc || !dxc->Available()) {
        std::printf("[test_d3d12_msc] no DXC or no Metal Shader Converter: many-patch tessellation skipped\n");
        return;
    }
    const char* source = R"(
struct V { float id : INSTANCE; float3 p : WORLD; float3 n : NORMAL; float4 u0 : USER0; float4 u1 : USER1; };
struct F { float e[4] : SV_TessFactor; float i[2] : SV_InsideTessFactor; };
cbuffer C : register(b0) { uint columns; float factor; };
V VSMain(uint id : SV_VertexID) {
    uint patch = id / 4;
    float2 c = float2(patch % columns, patch / columns) + float2((id & 3) == 1 || (id & 3) == 2, (id & 3) >= 2);
    V v;
    v.id = 0;
    v.p = float3(c / columns * 2 - 1, 0.5);
    v.n = 0; v.u0 = 0; v.u1 = 0;
    return v;
}
F Patch(InputPatch<V, 4> p) {
    F f;
    f.e[0] = f.e[1] = f.e[2] = f.e[3] = factor;
    f.i[0] = f.i[1] = factor;
    return f;
}
[domain("quad")] [partitioning("fractional_even")] [outputtopology("triangle_cw")]
[outputcontrolpoints(4)] [patchconstantfunc("Patch")] [maxtessfactor(64.0)]
V HSMain(InputPatch<V, 4> p, uint i : SV_OutputControlPointID) { return p[i]; }
struct D { float4 pos : SV_Position; float a : A; float3 n : NORMAL; float4 u0 : USER0; float4 u1 : USER1; };
[domain("quad")]
D DSMain(F f, float2 uv : SV_DomainLocation, const OutputPatch<V, 4> p) {
    D d;
    d.pos = float4(lerp(lerp(p[0].p, p[1].p, uv.x), lerp(p[3].p, p[2].p, uv.x), uv.y), 1);
    d.a = 1; d.n = p[0].n; d.u0 = p[1].u0; d.u1 = p[2].u1;
    return d;
}
float4 PSMain(D d) : SV_Target { return d.a + d.u0 + d.u1; }
)";
    auto compile = [&](const char* entry, const char* target) {
        HlslCompileRequest r;
        r.source = source;
        r.entry = entry;
        r.target = target;
        HlslCompileResult c = dxc->Compile(r);
        if (!c.ok) std::fprintf(stderr, "%s: %s\n", entry, c.messages.c_str());
        assert(c.ok);
        return c.code;
    };
    const auto vs = compile("VSMain", "vs_5_0"), hs = compile("HSMain", "hs_5_0");
    const auto ds = compile("DSMain", "ds_5_0"), ps = compile("PSMain", "ps_5_0");
    RootSignatureDesc rsd;
    rsd.version = kRootSignatureVersion1_1;
    RootParameter constants;
    constants.type = kRootParam32BitConstants;
    constants.num_32bit_values = 2;
    rsd.params = {constants};
    D3D12MetallibPipelineDesc md;
    md.root_signature = &rsd;
    D3D12PsoState& s = md.state;
    s.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    s.num_render_targets = 1;
    s.rtv_formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    s.sample_count = 1;
    s.blend[0].write_mask = 0xF;
    s.cull_mode = D3D12_CULL_MODE_NONE;
    NormalizePsoState(&s);
    const DxilEmulation emu = PsoEmulation(s);
    auto tr = CreateMetalShaderConverterTranslator("");
    const DxilTranslation tv = tr->TranslateEmulated(vs.data(), vs.size(), d3d12::ShaderStage::Vertex, &rsd, emu);
    const DxilTranslation th = tr->TranslateEmulated(hs.data(), hs.size(), d3d12::ShaderStage::Hull, &rsd, emu);
    const DxilTranslation td = tr->TranslateEmulated(ds.data(), ds.size(), d3d12::ShaderStage::Domain, &rsd, emu);
    const DxilTranslation tp = tr->TranslateEmulated(ps.data(), ps.size(), d3d12::ShaderStage::Pixel, &rsd, emu);
    assert(tv.ok && th.ok && td.ok && tp.ok);
    std::printf("[test_d3d12_msc] vs out %u, patches/object tg %u, threads/patch %u, max factor %g, prims/mesh tg %u\n",
                tv.emulation.vs_output_size, th.emulation.hs_patches_per_object_tg, th.emulation.hs_object_threads_per_patch,
                th.emulation.hs_max_tessellation_factor, td.emulation.ds_max_input_prims_per_mesh_tg);
    md.vs = &tv;
    md.hs = &th;
    md.ds = &td;
    md.ps = &tp;
    md.other_stages = true;
    auto dev = D3D12Device::Create();
    if (!dev) return;
    std::unique_ptr<D3D12PipelineState> pso = dev->CreatePipelineStateFromMetallib(md);
    if (!pso->Usable()) std::fprintf(stderr, "%s\n", pso->UnusableReason().c_str());
    assert(pso->Usable());
    auto root = dev->CreateRootSignature(rsd);
    constexpr uint32_t kN = 512;
    D3D12_HEAP_PROPERTIES def;
    D3D12_RESOURCE_DESC rd;
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rd.Height = kN;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    auto rtvs = dev->CreateDescriptorHeap(hd);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    auto queue = dev->CreateCommandQueue(D3D12_COMMAND_QUEUE_DESC{});
    size_t failed = 0;
    for (const uint32_t columns : {1u, 2u, 4u, 8u, 16u})
        for (const float factor : {1.0f, 2.0f, 7.3f, 16.0f, 24.0f, 32.0f, 40.0f, 48.0f, 56.0f, 60.5f, 64.0f, 200.0f}) {
            auto rt = dev->CreateCommittedResource(def, 0, rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
            dev->CreateRenderTargetView(rt.get(), nullptr, rtv);
            auto alloc = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
            auto list = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), pso.get());
            list->OMSetRenderTargets(1, &rtv, false, nullptr);
            const float black[4] = {0, 0, 0, 0};
            list->ClearRenderTargetView(rtv, black, 0, nullptr);
            D3D12_VIEWPORT vp;
            vp.Width = vp.Height = kN;
            D3D12_RECT sc;
            sc.right = sc.bottom = kN;
            list->RSSetViewports(1, &vp);
            list->RSSetScissorRects(1, &sc);
            list->IASetPrimitiveTopology(static_cast<D3D_PRIMITIVE_TOPOLOGY>(36));   // 4_CONTROL_POINT_PATCHLIST
            list->SetGraphicsRootSignature(root.get());
            list->SetGraphicsRoot32BitConstants(0, 1, &columns, 0);
            list->SetGraphicsRoot32BitConstants(0, 1, &factor, 1);
            list->DrawInstanced(columns * columns * 4, 1, 0, 0);
            std::vector<uint32_t> px(kN * kN, 0xDEADBEEFu);
            list->ReadbackTextureForTest(rt.get(), px.data(), kN * 4);
            assert(list->Close() == S_OK);
            D3D12GraphicsCommandList* l = list.get();
            queue->ExecuteCommandLists(1, &l);
            dev->Gpu().Wait(queue->LastSubmitted());
            size_t missing = 0;
            for (uint32_t v : px) missing += v != 0xFFFFFFFFu;
            if (missing) {
                ++failed;
                std::fprintf(stderr, "%u patches, factor %g: %zu of %u pixels not covered\n", columns * columns, factor, missing, kN * kN);
            }
        }
    assert(!failed);
    assert(dev->Drops().Total() == 0 && dev->Gpu().GetFeedback().errors == 0);
    std::printf("[test_d3d12_msc] tessellation of up to 256 patches with factors up to 64: all covered OK\n");
}

int main() {
    TestPsoList();
    TestRootBinding(false);
    TestRootBinding(true);
    TestTessellationDraw();
    TestTessellationManyPatches();
    std::unique_ptr<D3D12Device> dev = D3D12Device::Create();
    TestFormats(dev ? &dev->Gpu() : nullptr);
    TestConverter();
    TestEmulation();
    TestConverterGuard();
    if (!dev) {
        std::printf("[test_d3d12_msc] no Metal 4 device: GPU tests skipped\n");
        return 0;
    }
    TestDrops(*dev);
    TestArchiveStore();
    TestPipelineGuard();
    TestNoCopyAndFeedback();
    std::printf("[test_d3d12_msc] all tests passed\n");
    return 0;
}

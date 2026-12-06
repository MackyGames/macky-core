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
#include "macky/d3d12/dxil_translator.hpp"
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
        // Built (so it is archived), but not drawable until argument buffers are bound.
        assert(pso->FromMetallib() && pso->UnusableReason() == kDropNoArgumentBuffers);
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
        assert(pso->FromMetallib() && pso->UnusableReason() == kDropNoArgumentBuffers);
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
        assert(pso->UnusableReason() == kDropNoArgumentBuffers);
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

int main() {
    TestPsoList();
    std::unique_ptr<D3D12Device> dev = D3D12Device::Create();
    TestFormats(dev ? &dev->Gpu() : nullptr);
    TestConverter();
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

// Shader IR hash + AOT "Preparando shaders" pipeline, on the real Metal device (headless).

#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

#include "macky/shader_aot.hpp"
#include "macky/shader_ir.hpp"

using namespace macky;
namespace fs = std::filesystem;

namespace {

ir::IrProgram SampleProgram() {
    ir::IrProgram p;
    p.stage = ir::ShaderStage::Fragment;
    p.source_version = 0xFFFF0200u; // ps_2_0
    p.temp_count = 1;
    p.io.push_back({ir::IrRegFile::Input, 0, ir::IrSemantic::TexCoord, 0, 0x3});
    p.io.push_back({ir::IrRegFile::Output, 0, ir::IrSemantic::Color, 0, 0xF});
    p.samplers.push_back({0, ir::SamplerDim::Tex2D});
    p.constants.push_back({ir::IrRegFile::ConstFloat, 0, {{0x3f800000u, 0, 0, 0x3f000000u}}});

    ir::IrInstruction tex;
    tex.op = ir::IrOp::TexSample;
    tex.dst = {ir::IrRegFile::Temp, 0};
    tex.src[0] = {ir::IrRegFile::Input, 0};
    tex.src[1] = {ir::IrRegFile::Sampler, 0};
    tex.src_count = 2;
    tex.sampler = 0;
    p.code.push_back(tex);

    ir::IrInstruction mul;
    mul.op = ir::IrOp::Mul;
    mul.dst = {ir::IrRegFile::Output, 0};
    mul.src[0] = {ir::IrRegFile::Temp, 0};
    mul.src[1] = {ir::IrRegFile::ConstFloat, 0};
    mul.src[1].swizzle = {{3, 3, 3, 3}};
    mul.src_count = 2;
    mul.saturate = true;
    p.code.push_back(mul);
    return p;
}

void TestIrHash() {
    const ir::IrProgram a = SampleProgram();
    const ir::IrProgram b = SampleProgram();
    const uint64_t ha = ir::HashIrProgram(a);
    assert(ha == ir::HashIrProgram(a));
    assert(ha == ir::HashIrProgram(b));
    assert(ha != 0);

    ir::IrProgram c = SampleProgram();
    c.code[1].src[1].swizzle = {{0, 0, 0, 0}};
    assert(ir::HashIrProgram(c) != ha);
    ir::IrProgram d = SampleProgram();
    d.code[1].saturate = false;
    assert(ir::HashIrProgram(d) != ha);
    ir::IrProgram e = SampleProgram();
    e.samplers[0].dim = ir::SamplerDim::TexCube;
    assert(ir::HashIrProgram(e) != ha);
    // Unused source slots beyond src_count do not change the hash.
    ir::IrProgram f = SampleProgram();
    f.code[0].src[3].index = 99;
    assert(ir::HashIrProgram(f) == ha);
    std::printf("ir hash: %016llx ok\n", static_cast<unsigned long long>(ha));
}

void TestManifest(const fs::path& dir) {
    AotManifest m;
    m.AddShader({"00112233aabbccdd", "THIS IS MSL AND MUST NOT BE SAVED", "vs_main"});
    m.AddShader({"00112233aabbccdd", "dup", "vs_main"});
    m.AddShader({"ffeeddcc44332211", "float4 fragment_shader_source_marker;", "ps_main"});
    AotPipelineEntry p;
    p.vs_hash = "00112233aabbccdd";
    p.ps_hash = "ffeeddcc44332211";
    p.color_format = 80;
    p.depth_stencil_format = 260;
    p.sample_count = 4;
    p.blend_enabled = true;
    m.AddPipeline(p);
    m.AddPipeline(p);
    assert(m.shaders.size() == 2 && m.pipelines.size() == 1);

    const std::string path = (dir / "manifest.tsv").string();
    assert(m.Save(path));
    for (const auto& entry : fs::directory_iterator(dir)) {
        assert(entry.path().filename().string().find(".tmp") == std::string::npos); // tmp renamed away
    }

    std::ifstream in(path);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(text.find("MSL") == std::string::npos);
    assert(text.find("fragment_shader_source_marker") == std::string::npos);
    assert(text.find("00112233aabbccdd") != std::string::npos);

    AotManifest r;
    assert(r.Load(path));
    assert(r.fingerprint.empty());
    assert(r.shaders.size() == 2);
    assert(r.shaders[0].hash_hex == "00112233aabbccdd" && r.shaders[0].entry_point == "vs_main");
    assert(r.shaders[1].hash_hex == "ffeeddcc44332211" && r.shaders[1].entry_point == "ps_main");
    assert(r.pipelines.size() == 1 && r.pipelines[0].Key() == p.Key());
    assert(r.HasPipeline(p));

    // A foreign file is rejected, not half-loaded.
    const std::string bad = (dir / "bad.tsv").string();
    std::ofstream(bad) << "not a manifest\nS\tx\ty\n";
    AotManifest b;
    assert(!b.Load(bad) && b.shaders.empty());
    std::printf("manifest: ok\n");
}

const char* kVsMsl = R"(
#include <metal_stdlib>
using namespace metal;
struct VOut { float4 position [[position]]; float4 color; };
vertex VOut aot_vs(uint vid [[vertex_id]]) {
    const float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };
    VOut o;
    o.position = float4(p[vid], 0, 1);
    o.color = float4(p[vid] * 0.5 + 0.5, 0, 1);
    return o;
}
)";

const char* kPsMsl = R"(
#include <metal_stdlib>
using namespace metal;
struct VOut { float4 position [[position]]; float4 color; };
fragment float4 aot_ps(VOut in [[stage_in]]) { return in.color; }
)";

struct ProgressLog {
    size_t calls = 0, last_done = 0, last_total = 0;
    bool monotonic = true;
};

AotResult RunPrepare(ShaderAotPreparer& prep, const std::string& cache, ProgressLog& log) {
    const std::vector<AotShaderEntry> shaders = {
        {"a0a0a0a0a0a0a0a0", kVsMsl, "aot_vs"},
        {"b1b1b1b1b1b1b1b1", kPsMsl, "aot_ps"},
    };
    AotPipelineEntry pipe;
    pipe.vs_hash = "a0a0a0a0a0a0a0a0";
    pipe.ps_hash = "b1b1b1b1b1b1b1b1";
    pipe.color_format = 80;           // MTLPixelFormatBGRA8Unorm
    pipe.depth_stencil_format = 260;  // MTLPixelFormatDepth32Float_Stencil8
    pipe.sample_count = 1;
    pipe.blend_enabled = true;
    return prep.Prepare(shaders, {pipe}, cache, [&](size_t done, size_t total, const std::string&) {
        if (done != log.last_done + 1 || done > total || (log.calls && total != log.last_total)) log.monotonic = false;
        ++log.calls;
        log.last_done = done;
        log.last_total = total;
    });
}

void TestPrepare(const fs::path& dir) {
    ShaderAotPreparer prep;
    if (!prep.Available()) {
        std::printf("prepare: no Metal device, skipped\n");
        return;
    }
    const std::string cache = (dir / "shader_cache").string();

    ProgressLog log1;
    const AotResult r1 = RunPrepare(prep, cache, log1);
    for (const std::string& e : r1.error_messages) std::fprintf(stderr, "error: %s\n", e.c_str());
    assert(r1.errors == 0);
    assert(r1.shaders_compiled == 2 && r1.shaders_cached == 0);
    assert(r1.pipelines_compiled == 1);
    assert(log1.monotonic && log1.calls == 3 && log1.last_done == log1.last_total && log1.last_total == 3);
    const fs::path archive = fs::path(cache) / ShaderAotPreparer::kArchiveName;
    assert(r1.archive_path == archive.string());
    assert(fs::exists(archive) && fs::file_size(archive) > 0);
    assert(fs::exists(fs::path(cache) / ShaderAotPreparer::kPreparedName));
    const auto mtime1 = fs::last_write_time(archive);
    std::printf("prepare 1: compiled %zu shaders, %zu pipelines, archive %ju bytes\n", r1.shaders_compiled,
                r1.pipelines_compiled, static_cast<uintmax_t>(fs::file_size(archive)));

    // Second run on the same cache: everything comes from the archive, nothing is rewritten.
    ProgressLog log2;
    const AotResult r2 = RunPrepare(prep, cache, log2);
    for (const std::string& e : r2.error_messages) std::fprintf(stderr, "error: %s\n", e.c_str());
    assert(r2.errors == 0);
    assert(r2.shaders_compiled == 0 && r2.shaders_cached == 2);
    assert(r2.pipelines_compiled == 0 && r2.pipelines_cached == 1);
    assert(log2.monotonic && log2.last_done == log2.last_total && log2.last_total == 3);
    assert(r2.archive_path == archive.string());
    assert(fs::last_write_time(archive) == mtime1);
    std::printf("prepare 2: reused archive, %zu shaders + %zu pipelines cached\n", r2.shaders_cached,
                r2.pipelines_cached);

    // A corrupt archive is discarded and rebuilt, not trusted.
    std::ofstream(archive, std::ios::binary | std::ios::trunc) << "garbage";
    ProgressLog log3;
    const AotResult r3 = RunPrepare(prep, cache, log3);
    for (const std::string& e : r3.error_messages) std::fprintf(stderr, "error: %s\n", e.c_str());
    assert(r3.errors == 0 && r3.shaders_compiled == 2 && r3.pipelines_compiled == 1);
    assert(fs::file_size(archive) > 7);
    std::printf("prepare 3: corrupt archive rebuilt\n");
}

} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / ("macky_test_shader_aot_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    TestIrHash();
    TestManifest(dir);
    TestPrepare(dir);

    fs::remove_all(dir);
    std::printf("test_shader_aot: all passed\n");
    return 0;
}

// Shader IR hash + AOT "Preparando shaders" write-once segments, on the real Metal device (headless).

#undef NDEBUG
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "macky/shader_aot.hpp"
#include "macky/shader_prep.hpp"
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

AotPipelineEntry SamplePipeline(bool blend) {
    AotPipelineEntry pipe;
    pipe.vs_hash = "a0a0a0a0a0a0a0a0";
    pipe.ps_hash = "b1b1b1b1b1b1b1b1";
    pipe.color_format = 80;           // MTLPixelFormatBGRA8Unorm
    pipe.depth_stencil_format = 260;  // MTLPixelFormatDepth32Float_Stencil8
    pipe.sample_count = 1;
    pipe.blend_enabled = blend;
    return pipe;
}

AotResult RunPrepare(ShaderAotPreparer& prep, const std::string& cache, ProgressLog& log,
                     const std::vector<AotPipelineEntry>& pipes = {SamplePipeline(true)}) {
    const std::vector<AotShaderEntry> shaders = {
        {"a0a0a0a0a0a0a0a0", kVsMsl, "aot_vs"},
        {"b1b1b1b1b1b1b1b1", kPsMsl, "aot_ps"},
    };
    return prep.Prepare(shaders, pipes, cache, [&](size_t done, size_t total, const std::string&) {
        if (done != log.last_done + 1 || done > total || (log.calls && total != log.last_total)) log.monotonic = false;
        ++log.calls;
        log.last_done = done;
        log.last_total = total;
    });
}

void PrintErrors(const AotResult& r) {
    for (const std::string& e : r.error_messages) std::fprintf(stderr, "error: %s\n", e.c_str());
}

bool NoTmpLeft(const fs::path& dir) {
    if (!fs::exists(dir)) return true;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().filename().string().find(".tmp") != std::string::npos) return false;
    }
    return true;
}

// Segment files of one backend folder, sorted by name (each must have its .keys index).
std::vector<fs::path> Segments(const fs::path& dir, const char* ext) {
    std::vector<fs::path> v;
    if (!fs::exists(dir)) return v;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (e.path().extension() == ext) {
            assert(fs::exists(e.path().string() + ".keys"));
            v.push_back(e.path());
        }
    }
    std::sort(v.begin(), v.end());
    return v;
}

// The same steps on either backend: first build, cache hit, corrupt segment, new pipeline in a new
// write-once file, stamp mismatch, crash memory, pruning.
void TestPrepareBackend(ShaderAotPreparer& prep, const fs::path& dir, bool metal4) {
    const char* tag = metal4 ? "metal4" : "legacy";
    assert((prep.ResolvedBackend() == AotBackend::Metal4) == metal4);
    const fs::path cache = dir / (std::string("shader_cache_") + tag);
    const fs::path seg_dir = cache / (metal4 ? ShaderAotPreparer::kMetal4Dir : ShaderAotPreparer::kLegacyDir);
    const fs::path other_dir = cache / (metal4 ? ShaderAotPreparer::kLegacyDir : ShaderAotPreparer::kMetal4Dir);
    const char* ext = metal4 ? ShaderAotPreparer::kMetal4Ext : ShaderAotPreparer::kLegacyExt;

    // A pre-segment archive left by the old layout is removed.
    fs::create_directories(cache);
    std::ofstream(cache / "pipelines_mtl4.archive") << "old";
    std::ofstream(cache / "prepared.tsv") << "old";

    ProgressLog log1;
    const AotResult r1 = RunPrepare(prep, cache.string(), log1);
    PrintErrors(r1);
    assert(r1.errors == 0 && r1.metal4 == metal4);
    assert(r1.shaders_compiled == 2 && r1.shaders_cached == 0);
    assert(r1.pipelines_compiled == 1 && r1.pipelines_cached == 0 && r1.files_written == 1);
    assert(log1.monotonic && log1.calls == 3 && log1.last_done == log1.last_total && log1.last_total == 3);
    assert(r1.archive_dir == seg_dir.string());
    assert(Segments(seg_dir, ext).size() == 1 && fs::file_size(Segments(seg_dir, ext)[0]) > 0);
    assert(!fs::exists(other_dir)); // one backend never writes the other's folder
    assert(!fs::exists(cache / "pipelines_mtl4.archive") && !fs::exists(cache / "prepared.tsv"));
    assert(NoTmpLeft(seg_dir));
    const fs::path first = Segments(seg_dir, ext)[0];
    std::printf("[%s] prepare 1: compiled %zu shaders, %zu pipelines, segment %ju bytes\n", tag, r1.shaders_compiled,
                r1.pipelines_compiled, static_cast<uintmax_t>(fs::file_size(first)));

    // Second run: the index says it all, nothing compiles, nothing is written.
    const auto size1 = fs::file_size(first);
    ProgressLog log2;
    const AotResult r2 = RunPrepare(prep, cache.string(), log2);
    PrintErrors(r2);
    assert(r2.errors == 0 && r2.shaders_compiled == 0 && r2.shaders_cached == 2);
    assert(r2.pipelines_compiled == 0 && r2.pipelines_cached == 1 && r2.files_written == 0);
    assert(log2.monotonic && log2.last_done == log2.last_total && log2.last_total == 3);
    assert(Segments(seg_dir, ext).size() == 1 && fs::file_size(first) == size1);
    std::printf("[%s] prepare 2: %zu shaders + %zu pipelines from the index\n", tag, r2.shaders_cached, r2.pipelines_cached);

    // A corrupt segment never reaches Metal: discarded with its index, its pipeline rebuilt.
    std::ofstream(first, std::ios::binary | std::ios::trunc) << "garbage";
    ProgressLog log3;
    const AotResult r3 = RunPrepare(prep, cache.string(), log3);
    PrintErrors(r3);
    assert(r3.errors == 0 && r3.files_discarded == 1 && r3.pipelines_compiled == 1 && r3.files_written == 1);
    assert(r3.shaders_compiled == 2); // the pipeline needs live functions
    assert(Segments(seg_dir, ext).size() == 1 && fs::file_size(Segments(seg_dir, ext)[0]) > 7);
    assert(NoTmpLeft(seg_dir));
    std::printf("[%s] prepare 3: corrupt segment discarded and rebuilt\n", tag);

    // A new pipeline next to the cached one: only it compiles, into a NEW file; the old file is
    // never reopened for writing (same bytes, same mtime).
    const fs::path seg_a = Segments(seg_dir, ext)[0];
    const auto bytes_a = fs::file_size(seg_a);
    const auto mtime_a = fs::last_write_time(seg_a);
    ProgressLog log4;
    const AotResult r4 = RunPrepare(prep, cache.string(), log4, {SamplePipeline(true), SamplePipeline(false)});
    PrintErrors(r4);
    assert(r4.errors == 0 && r4.pipelines_compiled == 1 && r4.pipelines_cached == 1 && r4.files_written == 1);
    assert(log4.monotonic && log4.last_done == log4.last_total && log4.last_total == 4);
    assert(Segments(seg_dir, ext).size() == 2 && fs::file_size(seg_a) == bytes_a);
    (void)mtime_a; // touched as "used" (mtime = last use), never rewritten
    ProgressLog log5;
    const AotResult r5 = RunPrepare(prep, cache.string(), log5, {SamplePipeline(true), SamplePipeline(false)});
    PrintErrors(r5);
    assert(r5.errors == 0 && r5.shaders_compiled == 0 && r5.pipelines_compiled == 0 && r5.pipelines_cached == 2);
    std::printf("[%s] prepare 4-5: new pipeline in its own segment, then both cached\n", tag);

    // A stamp of another macOS build / GPU / translator discards that segment only.
    {
        const fs::path keys = Segments(seg_dir, ext)[1].string() + ".keys";
        std::ifstream in(keys);
        std::string first_line, rest, line;
        std::getline(in, first_line);
        while (std::getline(in, line)) rest += line + "\n";
        in.close();
        std::ofstream(keys, std::ios::trunc) << first_line << "-other-build\n" << rest;
    }
    ProgressLog log6;
    const AotResult r6 = RunPrepare(prep, cache.string(), log6, {SamplePipeline(true), SamplePipeline(false)});
    PrintErrors(r6);
    assert(r6.errors == 0 && r6.files_discarded == 1 && r6.pipelines_compiled == 1 && r6.pipelines_cached == 1);
    assert(Segments(seg_dir, ext).size() == 2);

    // Crash memory: a process that died compiling a pipeline leaves its marker; the next Prepare
    // turns it into a verdict for this OS build and skips that pipeline (no error, no compile).
    const AotPipelineEntry crashing = [] { AotPipelineEntry p = SamplePipeline(true); p.sample_count = 4; return p; }();
    const pid_t pid = ::fork();
    if (pid == 0) {
        prep::NegativeCache n;
        n.Open((seg_dir / "negative.tsv").string(), "x", "y");
        prep::CompileGuard g((seg_dir / "guard").string(), &n);
        prep::CompileGuard::Scope s = g.Begin(ShaderAotPreparer::GuardKey(crashing), "vs ps");
        ::_exit(9);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    ProgressLog log7;
    const AotResult r7 = RunPrepare(prep, cache.string(), log7, {SamplePipeline(true), crashing});
    PrintErrors(r7);
    assert(r7.errors == 0 && r7.pipelines_skipped == 1 && r7.pipelines_compiled == 0 && r7.pipelines_cached == 1);
    std::printf("[%s] prepare 7: crashed pipeline skipped on this OS build\n", tag);

    // Pruning: over the size cap, a segment this call did not use goes; the used one stays.
    AotPruneOptions tight;
    tight.max_bytes = 1;
    prep.SetPruneOptions(tight);
    ProgressLog log8;
    const AotResult r8 = RunPrepare(prep, cache.string(), log8, {SamplePipeline(true)});
    PrintErrors(r8);
    assert(r8.errors == 0 && r8.files_pruned == 1 && Segments(seg_dir, ext).size() == 1);
    prep.SetPruneOptions(AotPruneOptions{});
    ProgressLog log9;
    const AotResult r9 = RunPrepare(prep, cache.string(), log9, {SamplePipeline(true)});
    assert(r9.errors == 0 && r9.pipelines_cached == 1 && r9.pipelines_compiled == 0);
    std::printf("[%s] prepare 8-9: unused segment pruned, the used one kept\n", tag);
}

void TestPrepare(const fs::path& dir) {
    ShaderAotPreparer prep;
    if (!prep.Available()) {
        std::printf("prepare: no Metal device, skipped\n");
        return;
    }

    // Default backend: Metal 4 on macOS 26+ (MACKY_GPU_LEGACY unset).
    const char* legacy_env = std::getenv("MACKY_GPU_LEGACY");
    const std::string saved = legacy_env ? legacy_env : "";
    ::unsetenv("MACKY_GPU_LEGACY");
    const bool has_metal4 = prep.ResolvedBackend() == AotBackend::Metal4;
    if (has_metal4) {
        TestPrepareBackend(prep, dir, true);
    } else {
        std::printf("prepare: Metal 4 unavailable on this Mac, default is MTLBinaryArchive\n");
        prep.SetBackend(AotBackend::Metal4);
        ProgressLog log;
        const AotResult r = RunPrepare(prep, (dir / "shader_cache_forced").string(), log);
        assert(r.errors == 1 && r.archive_dir.empty()); // asked for, unavailable: error, no fallback
        prep.SetBackend(AotBackend::Auto);
    }

    // MACKY_GPU_LEGACY=1: the MTLBinaryArchive path.
    ::setenv("MACKY_GPU_LEGACY", "1", 1);
    TestPrepareBackend(prep, dir, false);
    ::unsetenv("MACKY_GPU_LEGACY");

    // Explicit backends override the environment default.
    prep.SetBackend(AotBackend::BinaryArchive);
    assert(prep.ResolvedBackend() == AotBackend::BinaryArchive);
    prep.SetBackend(AotBackend::Metal4);
    assert(prep.ResolvedBackend() == AotBackend::Metal4);

    // Both backends share one cache_dir without discarding each other's files.
    if (has_metal4) {
        const std::string shared = (dir / "shader_cache_shared").string();
        ProgressLog a, b, c;
        prep.SetBackend(AotBackend::Metal4);
        assert(RunPrepare(prep, shared, a).errors == 0);
        prep.SetBackend(AotBackend::BinaryArchive);
        assert(RunPrepare(prep, shared, b).errors == 0);
        prep.SetBackend(AotBackend::Metal4);
        const AotResult again = RunPrepare(prep, shared, c);
        assert(again.errors == 0 && again.pipelines_cached == 1 && again.pipelines_compiled == 0);
        std::printf("prepare: Metal 4 and MTLBinaryArchive caches coexist in one directory\n");
    }

    // Cancelled before it starts: nothing is written.
    {
        std::atomic<bool> cancel{true};
        prep::RunOptions run;
        run.cancel = &cancel;
        prep.SetRunOptions(run);
        ProgressLog log;
        const AotResult r = RunPrepare(prep, (dir / "shader_cache_cancel").string(), log);
        assert(r.cancelled && r.files_written == 0);
        prep.SetRunOptions(prep::RunOptions{});
    }
    prep.SetBackend(AotBackend::Auto);
    if (legacy_env) ::setenv("MACKY_GPU_LEGACY", saved.c_str(), 1);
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

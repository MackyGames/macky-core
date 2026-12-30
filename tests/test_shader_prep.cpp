// macky::prep: job runner, screen rule, manifest, negative cache, tool identity, crash memory and
// compile cap, D3D9 and DXIL prep paths. No game files: synthetic shaders and a fake converter.

#undef NDEBUG
#include "macky/prepare.hpp"
#include "macky/shader_prep.hpp"

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <thread>

namespace fs = std::filesystem;
using namespace macky;
using namespace macky::prep;

namespace {

fs::path g_root;

std::string Slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

size_t CountFiles(const fs::path& dir, const std::string& ext) {
    size_t n = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) if (e.path().extension() == ext) ++n;
    return n;
}

void TestMachineFacts() {
    assert(ActiveCpuCount() >= 1);
    const std::string os = OsBuild();
    assert(!os.empty() && os != "unknown" && os.find('\t') == std::string::npos);
    const std::string id = D3D9TranslatorIdentity();
    assert(id.rfind(std::to_string(D3D9ShaderTranslator::kTranslatorVersion) + "-", 0) == 0);
    assert(id.size() == std::to_string(D3D9ShaderTranslator::kTranslatorVersion).size() + 1 + 16);
    assert(Sha256Hex("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(Hex64(0xabc) == "0000000000000abc");
    std::printf("facts: %u cpus, os %s, translator %s\n", ActiveCpuCount(), os.c_str(), id.c_str());
}

void TestScreenRule() {
    ScreenRule r;
    assert(!r.Update(0.4, 1, 10));  // too early
    assert(!r.Update(0.6, 9, 10));  // 0.07 s left: would flash
    assert(!r.Update(0.6, 0, 10));  // no rate yet
    assert(r.Update(0.6, 1, 10));   // 5.4 s left
    assert(r.Update(0.7, 10, 10) && r.Shown()); // sticky
    std::printf("screen rule: ok\n");
}

void TestRunJobs() {
    { // every index once, fast: never shown
        std::vector<std::atomic<int>> hits(1000);
        bool called = false;
        RunOptions o;
        o.workers = 4;
        o.on_progress = [&](size_t, size_t) { called = true; };
        const RunResult r = RunJobs(hits.size(), [&](size_t i) { hits[i].fetch_add(1); }, o);
        for (auto& h : hits) assert(h.load() == 1);
        assert(r.done == 1000 && r.total == 1000 && !r.cancelled && !r.shown && !called && r.workers == 4);
    }
    { // slow enough: shown, callbacks only on the calling thread, last call closes it
        const std::thread::id me = std::this_thread::get_id();
        size_t calls = 0, last_done = 0, last_total = 0;
        bool other_thread = false;
        RunOptions o;
        o.workers = 2;
        o.on_progress = [&](size_t d, size_t t) {
            ++calls;
            last_done = d;
            last_total = t;
            if (std::this_thread::get_id() != me) other_thread = true;
        };
        const RunResult r = RunJobs(40, [](size_t) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }, o);
        assert(r.shown && calls >= 2 && !other_thread && last_done == 40 && last_total == 40);
        std::printf("run jobs: slow run shown, %zu progress calls in %.2f s\n", calls, r.seconds);
    }
    { // cancel: workers stop taking jobs
        std::atomic<bool> cancel{false};
        std::atomic<size_t> ran{0};
        RunOptions o;
        o.workers = 2;
        o.cancel = &cancel;
        const RunResult r = RunJobs(10000, [&](size_t i) {
            ran.fetch_add(1);
            if (i == 5) cancel = true;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }, o);
        assert(r.cancelled && r.done < 10000 && r.done == ran.load());
    }
    { // default workers = hw.activecpu (capped by the count)
        const RunResult r = RunJobs(1000, [](size_t) {});
        assert(r.workers == std::min<uint32_t>(ActiveCpuCount(), 1000));
    }
    std::printf("run jobs: ok\n");
}

void TestManifest() {
    assert(Manifest::CleanText("error at /Users/bob/game/x.hlsl:3: bad") == "error at <path> bad");
    assert(Manifest::CleanText("see '~/Library/a b'") == "see '<path> b'");
    assert(Manifest::CleanText("tab\there\nline") == "tab here line");
    assert(Manifest::CleanText("C:\\games\\x.dxil failed") == "<path> failed");
    assert(Manifest::CleanText("ratio 1/2 ok") == "ratio 1/2 ok"); // not a path
    assert(Manifest::CleanText(std::string(500, 'a')).size() == 200);
    assert(Manifest::CleanName("/Users/bob/AoM/game/render/a.hlslc") == "a.hlslc");
    assert(Manifest::CleanName("render\\shaders\\b.hlslc") == "render/shaders/b.hlslc");
    assert(Manifest::CleanName("./c.fx") == "c.fx");

    Manifest m;
    m.Add({"bbbb", "z.fx", "pixel", "ps_2_0", 40, Status::Ok, ""});
    m.Add({"aaaa", "a.fx", "vertex", "vs_1_1", 12, Status::Failed, "bad op at /Users/bob/x"});
    m.Add({"cccc", "", "pixel", "ps_1_1", 8, Status::Skipped, "templated"});
    m.Add({"bbbb", "z.fx", "pixel", "ps_2_0", 40, Status::Ok, ""}); // same hash: replaced, not doubled
    assert(m.Rows().size() == 3 && m.Count(Status::Ok) == 1 && m.Count(Status::Failed) == 1);
    const std::string text = m.Text();
    assert(text.find("/Users") == std::string::npos && text.find("<path>") != std::string::npos);
    // sorted by name: "" < "a.fx" < "z.fx"
    assert(text.find("cccc") < text.find("aaaa") && text.find("aaaa") < text.find("bbbb"));
    const fs::path p = g_root / "manifest.tsv";
    assert(m.Save(p.string()));
    Manifest r;
    assert(r.Load(p.string()) && r.Rows().size() == 3 && r.Text() == text);
    assert(r.Find("aaaa")->status == Status::Failed && r.Find("bbbb")->size == 40);
    std::ofstream(g_root / "foreign.tsv") << "hash\tname\nx\ty\n";
    Manifest f;
    assert(!f.Load((g_root / "foreign.tsv").string()) && f.Rows().empty());
    std::printf("manifest: ok\n");
}

void TestNegativeCache() {
    const std::string path = (g_root / "neg" / "negative.tsv").string();
    fs::create_directories(g_root / "neg");
    {
        NegativeCache n;
        assert(n.Open(path, "tr1", "toolA") && !n.WasReset() && n.Size() == 0);
        assert(n.Add("h1", NegativeKind::Failed, "unsupported op at /Users/bob/x"));
        assert(n.Add("h2", NegativeKind::Crash, "boom", "OTHERBUILD"));
        assert(n.Add("h3", NegativeKind::Crash, "boom"));
        assert(n.Add("h4", NegativeKind::Timeout, "slow"));
        // A refusal tied to an OS build (a Metal pipeline refused by that OS's compiler).
        assert(n.Add("h6", NegativeKind::Failed, "metal says no", OsBuild()));
        assert(n.Add("h7", NegativeKind::Failed, "metal says no", "OTHERBUILD"));
    }
    { // torn last line (a crash mid-append): the next append starts on its own line
        std::ofstream(path, std::ios::app) << "h9\tfai";
        NegativeCache n;
        assert(n.Open(path, "tr1", "toolA"));
        assert(n.Add("h5", NegativeKind::Failed, "x"));
    }
    {
        NegativeCache n;
        assert(n.Open(path, "tr1", "toolA") && !n.WasReset());
        assert(n.Find("h1") && n.Find("h1")->kind == NegativeKind::Failed && n.Find("h1")->reason == "unsupported op at <path>");
        assert(!n.Find("h2"));                                         // crash on another OS build: retried here
        assert(n.Find("h3") && n.Find("h3")->kind == NegativeKind::Crash && n.Find("h3")->os_build == OsBuild());
        assert(n.Find("h4") && n.Find("h4")->kind == NegativeKind::Timeout);
        assert(n.Find("h5") && !n.Find("h9"));
        assert(n.Find("h1")->os_build.empty());                         // a plain refusal: any build
        assert(n.Find("h6") && n.Find("h6")->os_build == OsBuild());
        assert(!n.Find("h7"));                                         // refused on another build: retried
    }
    { // a new translator version or tool resets it
        NegativeCache n;
        assert(n.Open(path, "tr2", "toolA") && n.WasReset() && n.Size() == 0 && !n.Find("h1"));
        NegativeCache m;
        assert(m.Open(path, "tr2", "toolB") && m.WasReset() && m.Size() == 0);
    }
    std::printf("negative cache: ok\n");
}

void TestToolIdentity() {
    const fs::path tool = g_root / "tool.bin";
    std::ofstream(tool) << "v1";
    const ToolIdentity a = IdentifyTool(tool.string());
    assert(a.found && a.Key().size() == 16);
    assert(IdentifyTool(tool.string()).Key() == a.Key());
    fs::last_write_time(tool, fs::last_write_time(tool) + std::chrono::seconds(5));
    assert(IdentifyTool(tool.string()).Key() == a.Key()); // another date, the same tool
    std::ofstream(tool) << "v2-longer";
    assert(IdentifyTool(tool.string()).Key() != a.Key());
    assert(!IdentifyTool((g_root / "missing").string()).found && IdentifyTool("").Key() == "none");
    // A program is known by its build, wherever it is and whoever signed it.
    const fs::path here = g_root / "copy", self = "/bin/ls";
    fs::copy_file(self, here);
    const ToolIdentity m = IdentifyTool(self.string());
    assert(m.found && m.build.size() % 32 == 0 && m.build != macky::prepare::Sha256FileHex(self.string()));
    std::ofstream(here, std::ios::app) << "signature";
    assert(IdentifyTool(here.string()).Key() == m.Key() && IdentifyTool("/bin/cat").Key() != m.Key());
    std::printf("tool identity: ok\n");
}

size_t Markers(const fs::path& dir) { return CountFiles(dir / "inflight", ".inflight"); }

void TestCompileGuard() {
    const fs::path dir = g_root / "guard";
    const std::string neg_path = (dir / "negative.tsv").string();
    fs::create_directories(dir);
    { // a scope leaves nothing behind
        NegativeCache n;
        n.Open(neg_path, "t", "tool");
        CompileGuard g(dir.string(), &n);
        {
            CompileGuard::Scope s = g.Begin("pipe-ok", "vs:1 ps:2");
            assert(s.Active() && Markers(dir) == 1);
            CompileGuard::Scope moved = std::move(s);
            assert(!s.Active() && moved.Active());
        }
        assert(Markers(dir) == 0);
        assert(g.RecoverCrashes().empty());
    }
    { // a child that dies mid-compile leaves its marker; while another process holds the folder
      // nothing is recovered; once alone, the marker becomes a crash verdict for this OS build.
        NegativeCache n;
        n.Open(neg_path, "t", "tool");
        auto holder = std::make_unique<CompileGuard>(dir.string(), &n); // "another live instance"
        const pid_t pid = ::fork();
        if (pid == 0) {
            NegativeCache cn;
            cn.Open(neg_path, "t", "tool");
            CompileGuard cg(dir.string(), &cn);
            CompileGuard::Scope s = cg.Begin("pipe-crash", "vs:aa ps:bb");
            ::_exit(3); // no destructors: the compile "crashed" the process
        }
        int status = 0;
        ::waitpid(pid, &status, 0);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 3 && Markers(dir) == 1);
        CompileGuard g(dir.string(), &n);
        assert(g.RecoverCrashes().empty() && Markers(dir) == 1); // holder is alive: its markers may be live
        holder.reset();
        const std::vector<std::string> keys = g.RecoverCrashes();
        assert(keys.size() == 1 && keys[0] == "pipe-crash" && Markers(dir) == 0);
        std::string why;
        assert(g.ShouldSkip("pipe-crash", &why) && why.find("crash") == 0 && why.find("vs:aa ps:bb") != std::string::npos);
        assert(!g.ShouldSkip("pipe-ok"));
        assert(g.Run("pipe-crash", "", [](CompileGuard::Done) { assert(false); }) == CompileGuard::Outcome::Skipped);
    }
    { // the cap: a compile that never answers is a timeout verdict; its late answer is ignored
        NegativeCache n;
        n.Open(neg_path, "t", "tool");
        CompileGuard g(dir.string(), &n);
        CompileGuard::Done late;
        std::string why;
        const auto t0 = std::chrono::steady_clock::now();
        assert(g.Run("pipe-slow", "vs:1", [&](CompileGuard::Done d) { late = d; }, &why, 0.2) == CompileGuard::Outcome::Timeout);
        assert(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2) && Markers(dir) == 0);
        late(true, ""); // after Run returned: harmless
        assert(g.ShouldSkip("pipe-slow", &why) && why.find("timeout") == 0);
        // Ok and Failed answers, from another thread.
        assert(g.Run("pipe-async", "vs:2", [](CompileGuard::Done d) {
            std::thread([d] { std::this_thread::sleep_for(std::chrono::milliseconds(20)); d(true, ""); }).detach();
        }) == CompileGuard::Outcome::Ok);
        assert(g.Run("pipe-bad", "vs:3", [](CompileGuard::Done d) { d(false, "nope"); }, &why) == CompileGuard::Outcome::Failed &&
               why == "nope" && !g.ShouldSkip("pipe-bad")); // a plain failure is the caller's call
    }
    std::printf("compile guard: crash memory and 60 s cap ok\n");
}

// vs_3_0: dcl_position v0; dcl_position o0; mov o0, v0 (the backend tests' PassthroughVs).
std::vector<uint32_t> PassthroughVsBytecode() {
    const auto ins = [](uint32_t op, uint32_t len) { return op | (len << 24); };
    const auto reg = [](uint32_t type, uint32_t num, uint32_t sw) {
        return 0x80000000u | ((type & 7u) << 28) | ((type & 0x18u) << 8) | (sw << 16) | num;
    };
    return {0xFFFE0300u, ins(31, 2), 0x80000000u, reg(1, 0, 0xF), ins(31, 2), 0x80000000u, reg(6, 0, 0xF),
            ins(1, 2), reg(6, 0, 0xF), reg(1, 0, 0xE4), 0x0000FFFFu};
}

const char* kRoofVs = R"(
    vs_1_1
    def c4, 0.25, -0.25, 0, 1
    dcl_position v0
    m4x4 oPos, v0, c0
    mad oT0.xy, v0, c4.xy, c4.zw
)";
const char* kBasicPs = R"(
    ps_2_0
    def c0, 0, 0.5, 1, 2
    dcl t0.xy
    dcl_2d s0
    texld r0, t0, s0
    mul r0.rgb, r0, c0.z
    mov oC0, r0
)";

void TestD3D9Prep() {
    const std::string cache = (g_root / "d3d9").string();
    std::vector<D3D9Input> in(5);
    in[0].name = "materials/roof.vs";
    in[0].asm_text = kRoofVs;
    in[1].name = "/Users/bob/Sims2/basic.ps"; // absolute: only the file name reaches the manifest
    in[1].asm_text = kBasicPs;
    in[2] = in[0];                              // duplicate: one row, one file
    in[3].name = "broken.ps";
    in[3].asm_text = "ps_2_0\n    frobnicate r0, r1\n";
    in[4].name = "passthrough.vs";
    in[4].bytecode = PassthroughVsBytecode();
    const std::string mpath = (g_root / "d3d9_manifest.tsv").string();
    D3D9Options o;
    o.cache_dir = cache;
    o.manifest_path = mpath;
    // Old translator folders: the newest 3 stay (current included); one used in the last hour stays.
    for (int i = 0; i < 4; ++i) {
        const fs::path d = fs::path(cache) / "msl" / ("old" + std::to_string(i));
        fs::create_directories(d);
        fs::last_write_time(d, fs::file_time_type::clock::now() - std::chrono::hours(48 + i));
    }
    fs::create_directories(fs::path(cache) / "msl" / "recent");

    Manifest m1;
    const PrepStats s1 = PrepareD3D9(in, o, &m1);
    std::printf("d3d9 prep cold: %zu unique, %zu produced, %zu failed, %zu pruned, %.3f s\n", s1.unique, s1.produced, s1.failed,
                s1.pruned_dirs, s1.run.seconds);
    assert(s1.inputs == 5 && s1.unique == 4 && s1.produced == 3 && s1.failed == 1 && s1.cached == 0);
    assert(s1.pruned_dirs == 3 && fs::exists(fs::path(cache) / "msl" / "recent") && fs::exists(fs::path(cache) / "msl" / "old0"));
    const fs::path dir = D3D9MslDir(cache);
    assert(CountFiles(dir, ".metal") == 3);
    assert(m1.Rows().size() == 4 && m1.Count(Status::Ok) == 3 && m1.Count(Status::Failed) == 1);
    const ManifestRow* roof = m1.Find(Hex64(D3D9ShaderTranslator::HashSource(kRoofVs)));
    assert(roof && roof->profile == "vs_1_1" && roof->stage == "vertex" && roof->name == "materials/roof.vs");
    const std::string mtext = Slurp(mpath);
    assert(mtext == m1.Text());
    assert(mtext.find("metal_stdlib") == std::string::npos && mtext.find("/Users") == std::string::npos); // metadata only
    assert(mtext.find("\tbasic.ps\t") != std::string::npos);
    const std::string vs_msl = Slurp(dir / (Hex64(D3D9ShaderTranslator::HashSource(kRoofVs)) + ".metal"));
    assert(vs_msl.rfind("// macky-prep d3d9 ", 0) == 0 && vs_msl.find("metal_stdlib") != std::string::npos);

    // Warm: one header line read per shader, the failure comes from the negative cache.
    Manifest m2;
    const PrepStats s2 = PrepareD3D9(in, o, &m2);
    std::printf("d3d9 prep warm: %zu cached, %zu negative in %.4f s\n", s2.cached, s2.negative, s2.run.seconds);
    assert(s2.produced == 0 && s2.cached == 3 && s2.negative == 1 && s2.failed == 0);
    assert(m2.Text() == m1.Text()); // same inputs, same manifest bytes

    // A damaged output is produced again.
    { std::ofstream(dir / (Hex64(D3D9ShaderTranslator::HashSource(kRoofVs)) + ".metal"), std::ios::trunc) << "junk"; }
    assert(PrepareD3D9(in, o).produced == 1);

    // Cancelled before any job: no rows for unfinished work.
    std::atomic<bool> cancel{true};
    D3D9Options oc = o;
    oc.manifest_path.clear();
    oc.run.cancel = &cancel;
    Manifest mc;
    const PrepStats sc = PrepareD3D9(in, oc, &mc);
    assert(sc.run.cancelled && mc.Rows().empty());

    // With a compile check: Metal compiles every new MSL; a refusal becomes a negative entry.
    D3D9Options oc2;
    oc2.cache_dir = (g_root / "d3d9_compile").string();
    std::atomic<int> compiles{0};
    oc2.compile = [&](const std::string& msl, const std::string& entry) {
        ++compiles;
        return CompileMslWithMetal(msl, entry);
    };
    const PrepStats s3 = PrepareD3D9(in, oc2);
    assert(s3.produced == 3 && s3.failed == 1 && compiles == 3);
    D3D9Options oc3 = oc2;
    oc3.cache_dir = (g_root / "d3d9_refuse").string();
    oc3.compile = [](const std::string&, const std::string&) { return ConvertResult{false, false, "refused at /Users/x"}; };
    const PrepStats s4 = PrepareD3D9(in, oc3);
    assert(s4.produced == 0 && s4.failed == 4);
    oc3.compile = [](const std::string&, const std::string&) { return ConvertResult{true, false, ""}; };
    assert(PrepareD3D9(in, oc3).negative == 4); // the tool identity (metal-<os build>) did not change
    std::printf("d3d9 prep: ok\n");
}

// A converter double: "converts" by copying, refuses containers that start with 'X'.
class FakeConverter : public DxilConverter {
public:
    std::string id = "fake-1";
    bool available = true;
    std::atomic<int> calls{0};
    bool Available() const override { return available; }
    std::string Identity() const override { return id; }
    ConvertResult Convert(const DxilInput& in, const std::string& out) override {
        ++calls;
        if (!in.container.empty() && in.container[0] == 'X') return {false, false, "unsupported intrinsic in /Users/bob/x.dxil"};
        std::ofstream(out, std::ios::binary).write(reinterpret_cast<const char*>(in.container.data()), in.container.size());
        return {true, false, ""};
    }
};

DxilInput Dxil(const std::string& name, const std::string& bytes) {
    DxilInput d;
    d.name = name;
    d.stage = "ps";
    d.profile = "6.6";
    d.container.assign(bytes.begin(), bytes.end());
    return d;
}

void TestDxilPrep() {
    const std::string cache = (g_root / "dxil").string();
    std::vector<DxilInput> in = {Dxil("a.hlslc", "DXBC-a"), Dxil("b.hlslc", "DXBC-b"), Dxil("c.hlslc", "XDBC-bad"),
                                 Dxil("a2.hlslc", "DXBC-a")};
    FakeConverter conv;
    DxilOptions o;
    o.cache_dir = cache;
    o.manifest_path = (g_root / "dxil_manifest.tsv").string();
    Manifest m;
    const PrepStats s1 = PrepareDxil(in, conv, o, &m);
    assert(s1.unique == 3 && s1.produced == 2 && s1.failed == 1 && conv.calls == 3);
    assert(CountFiles(DxilMetallibDir(cache, conv), ".metallib") == 2);
    const ManifestRow* bad = m.Find(Sha256Hex("XDBC-bad", 8));
    assert(bad && bad->status == Status::Failed && bad->reason == "unsupported intrinsic in <path>");
    assert(Slurp(o.manifest_path).find("DXBC") == std::string::npos); // hashes, never bytes

    conv.calls = 0;
    const PrepStats s2 = PrepareDxil(in, conv, o);
    assert(s2.cached == 2 && s2.negative == 1 && s2.produced == 0 && conv.calls == 0);

    conv.id = "fake-2"; // a new converter: new folder, old refusals retried
    const PrepStats s3 = PrepareDxil(in, conv, o);
    assert(s3.produced == 2 && s3.failed == 1 && conv.calls == 3);

    conv.available = false;
    Manifest mu;
    const PrepStats s4 = PrepareDxil(in, conv, o, &mu);
    assert(s4.produced == 0 && mu.Count(Status::Skipped) == 3);

    // The CLI converter, with a stand-in script for metal-shaderconverter.
    const fs::path script = g_root / "fake-msc";
    {
        std::ofstream f(script);
        f << "#!/bin/sh\n"
             "in=\"$1\"; out=\"$3\"\n"
             "case \"$4\" in --minimum-os-build-version=15.0.0) ;; *) echo \"bad args $4\" >&2; exit 2;; esac\n"
             "if grep -q BAD \"$in\"; then echo \"error: unsupported thing in /Users/x/y.dxil\" >&2; echo \"Compilation failed\" >&2; exit 1; fi\n"
             "if grep -q SLOW \"$in\"; then sleep 5; fi\n"
             "cp \"$in\" \"$out\"\n";
    }
    ::chmod(script.c_str(), 0755);
    assert(MscCliConverter::Find(script.string()) == script.string());
    assert(MscCliConverter::Find((g_root / "nope").string()).empty());
    MscCliConverter cli(script.string(), MscCliConverter::kDefaultMinOs, 1.0);
    assert(cli.Available() && cli.Identity().find(IdentifyTool(script.string()).Key()) != std::string::npos);
    std::vector<DxilInput> cin = {Dxil("ok.hlslc", "DXBC-ok"), Dxil("bad.hlslc", "DXBC-BAD"), Dxil("slow.hlslc", "DXBC-SLOW")};
    DxilOptions co;
    co.cache_dir = (g_root / "dxil_cli").string();
    Manifest cm;
    const PrepStats c1 = PrepareDxil(cin, cli, co, &cm);
    assert(c1.produced == 1 && c1.failed == 1 && c1.timed_out == 1);
    assert(cm.Find(Sha256Hex("DXBC-BAD", 8))->reason == "error: unsupported thing in <path>");
    assert(cm.Find(Sha256Hex("DXBC-SLOW", 9))->status == Status::Timeout);
    for (const auto& e : fs::directory_iterator(DxilMetallibDir(co.cache_dir, cli))) {
        const std::string n = e.path().filename().string();
        assert(n.find(".in.dxil") == std::string::npos && n.find(".tmp") == std::string::npos); // nothing left behind
    }
    const PrepStats c2 = PrepareDxil(cin, cli, co);
    assert(c2.cached == 1 && c2.negative == 2);
    std::printf("dxil prep: fake converter and CLI converter ok\n");
}

} // namespace

int main() {
    g_root = fs::temp_directory_path() / ("macky_test_shader_prep_" + std::to_string(::getpid()));
    fs::remove_all(g_root);
    fs::create_directories(g_root);
    TestMachineFacts();
    TestScreenRule();
    TestRunJobs();
    TestManifest();
    TestNegativeCache();
    TestToolIdentity();
    TestCompileGuard();
    TestD3D9Prep();
    TestDxilPrep();
    fs::remove_all(g_root);
    std::printf("test_shader_prep: all passed\n");
    return 0;
}

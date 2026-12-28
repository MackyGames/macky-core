// "Preparing the game" (macky/prepare.hpp): decisions, atomic activation, toolchain detection,
// coverage merge and the build job's progress, with a fake helper. No UI, no game, no clang.
#include "macky/prepare.hpp"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace macky::prepare;

static void Write(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
static std::string Read(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static DecisionInput Base() {
    DecisionInput in;
    in.exe_sha256 = "aa";
    in.bundle_coverage = "cov1";
    in.has_coverage = true;
    in.abi = 7;
    in.image_hash = 99;
    in.module_exists = true;
    in.meta_present = true;
    in.meta.exe_sha256 = "aa";
    in.meta.bundle_coverage = "cov1";
    in.meta.abi = 7;
    return in;
}

static void TestDecide() {
    Decision d = Decide(Base());
    assert(d.reason == Reason::UpToDate && !d.recompile && d.module_usable);

    DecisionInput in = Base();
    in.module_exists = in.meta_present = false;
    d = Decide(in);
    assert(d.reason == Reason::NoModule && d.recompile && !d.module_usable);
    in.has_coverage = false;  // nothing to build from
    d = Decide(in);
    assert(d.reason == Reason::NoCoverage && !d.recompile && !d.module_usable);

    in = Base(); in.meta.exe_sha256 = "bb";
    d = Decide(in);
    assert(d.reason == Reason::ExeChanged && d.recompile && !d.module_usable);
    in = Base(); in.meta.abi = 6;
    d = Decide(in);
    assert(d.reason == Reason::AbiChanged && d.recompile && !d.module_usable);
    // other coverage / seed flag: the old module still works, rebuild in the background
    in = Base(); in.meta.bundle_coverage = "old";
    d = Decide(in);
    assert(d.reason == Reason::CoverageChanged && d.recompile && d.module_usable);
    in = Base(); in.seed_flag = true;
    d = Decide(in);
    assert(d.reason == Reason::SeedFlag && d.recompile && d.module_usable);

    // legacy module (no .meta): adopted only if ABI and image hash match
    in = Base(); in.meta_present = false; in.probe.ok = true; in.probe.abi = 7; in.probe.image_hash = 99;
    d = Decide(in);
    assert(d.reason == Reason::AdoptedLegacy && !d.recompile && d.module_usable);
    in.seed_flag = true;
    d = Decide(in);
    assert(d.reason == Reason::SeedFlag && d.recompile && d.module_usable);
    in.seed_flag = false; in.probe.image_hash = 1;
    d = Decide(in);
    assert(d.reason == Reason::ExeChanged && d.recompile && !d.module_usable);
    in.probe.image_hash = 99; in.probe.abi = 1;
    assert(Decide(in).reason == Reason::AbiChanged);
    in.probe.ok = false;
    assert(Decide(in).reason == Reason::UnreadableModule);
}

static void TestToolchain() {
    ToolchainProbe p;
    p.developer_dir = [](std::string*) { return false; };
    p.exists = [](const std::string&) { return false; };
    ToolchainInfo t = DetectToolchain(&p);
    assert(!t.available && !t.why_not.empty());  // nothing selected, no Command Line Tools
    p.developer_dir = [](std::string* d) { *d = "/Library/Developer/CommandLineTools"; return true; };
    p.exists = [](const std::string& path) { return path.find("clang++") == std::string::npos ? true : false; };
    assert(!DetectToolchain(&p).available);  // dir selected but no clang++
    p.exists = [](const std::string& path) { return path.find("SDKs") == std::string::npos && path.find("Platforms") == std::string::npos; };
    assert(!DetectToolchain(&p).available);  // clang++ but no SDK
    p.exists = [](const std::string&) { return true; };
    t = DetectToolchain(&p);
    assert(t.available && t.cxx == "/Library/Developer/CommandLineTools/usr/bin/clang++");
    assert(t.sdkroot == "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk");

    // Full Xcode selected: clang++ lives in its default toolchain and needs SDKROOT (macky-core#107).
    const std::string xcode = "/Applications/Xcode.app/Contents/Developer";
    p.developer_dir = [xcode](std::string* d) { *d = xcode; return true; };
    p.exists = [xcode](const std::string& path) {
        return path == xcode + "/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++" ||
               path == xcode + "/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk";
    };
    t = DetectToolchain(&p);
    assert(t.available && t.developer_dir == xcode);
    assert(t.cxx == xcode + "/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++");
    assert(t.sdkroot == xcode + "/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk");

    // Xcode selected but its toolchain is unusable, Command Line Tools installed: they are used.
    p.exists = [](const std::string& path) { return path.rfind("/Library/Developer/CommandLineTools/", 0) == 0; };
    t = DetectToolchain(&p);
    assert(t.available && t.cxx == "/Library/Developer/CommandLineTools/usr/bin/clang++");

    // Nothing selected but Command Line Tools installed: they are used too.
    p.developer_dir = [](std::string*) { return false; };
    t = DetectToolchain(&p);
    assert(t.available && t.developer_dir == "/Library/Developer/CommandLineTools");

    // Neither: the reason names the selected folder.
    p.developer_dir = [xcode](std::string* d) { *d = xcode; return true; };
    p.exists = [](const std::string&) { return false; };
    t = DetectToolchain(&p);
    assert(!t.available && t.why_not == "clang++ not found in " + xcode);
}

static void TestProgress() {
    Stage s; uint32_t d, t;
    assert(ParseProgressLine("MACKY_PROGRESS compile 12 146", &s, &d, &t) && s == Stage::Compiling && d == 12 && t == 146);
    assert(ParseProgressLine("MACKY_PROGRESS analyze 0 1", &s, &d, &t) && s == Stage::Analyzing);
    assert(!ParseProgressLine("  compiled 3/4", &s, &d, &t));
    assert(!ParseProgressLine("MACKY_PROGRESS bogus 1 2", &s, &d, &t));
    assert(ProgressFraction(Stage::Analyzing, 1, 1) > 0.079f && ProgressFraction(Stage::Compiling, 0, 10) > 0.079f);
    assert(ProgressFraction(Stage::Compiling, 10, 10) > 0.949f && ProgressFraction(Stage::Linking, 1, 1) > 0.999f);
    assert(ProgressFraction(Stage::Compiling, 5, 10) < ProgressFraction(Stage::Compiling, 6, 10));
}

static void TestCoverage(const fs::path& tmp) {
    Write(tmp / "a/exec.bin", std::string("\x01\x00\x80", 3));
    Write(tmp / "a/edges.txt", "call 1 2\nbr 3 4\n");
    Write(tmp / "b/exec.bin", std::string("\x02\x00\x00", 3));
    Write(tmp / "b/edges.txt", "br 3 4\nret 5 6\n");
    Write(tmp / "c/exec.bin", "xx");  // another size: skipped
    MergedCoverage m = MergeCoverage({(tmp / "a").string(), (tmp / "b").string(), (tmp / "c").string(), ""}, (tmp / "m").string());
    assert(m.ok && m.sources_used == 2 && m.instructions == 3);
    assert(Read(tmp / "m/exec.bin") == std::string("\x03\x00\x80", 3));
    assert(Read(tmp / "m/edges.txt") == "call 1 2\nbr 3 4\nret 5 6\n");
    assert(!MergeCoverage({(tmp / "none").string()}, (tmp / "m2").string()).ok);
    assert(CoverageFingerprint((tmp / "a").string()) != CoverageFingerprint((tmp / "b").string()));
    assert(CoverageFingerprint((tmp / "a").string()) == CoverageFingerprint((tmp / "a").string()));
    assert(CoverageFingerprint((tmp / "zz").string()).empty());
    assert(BundleCoverageDir(tmp.string(), "a") == (tmp / "a").string() && BundleCoverageDir(tmp.string(), "q").empty());
}

static void TestActivation(const fs::path& tmp) {
    const std::string mod = (tmp / "act/m.dylib").string();
    Write(mod, "old");
    ModuleMeta old; old.exe_sha256 = "aa"; old.abi = 7; old.bundle_coverage = "c0";
    WriteMeta(MetaPath(mod), old);
    // pending without .meta (killed before it was written): discarded, old module untouched
    Write(mod + ".pending", "new");
    assert(!Preparer::ActivatePending(mod, "aa", 7));
    assert(!fs::exists(mod + ".pending") && Read(mod) == "old");
    // pending of another exe / ABI: discarded
    ModuleMeta pm; pm.exe_sha256 = "bb"; pm.abi = 7;
    Write(mod + ".pending", "new"); WriteMeta(MetaPath(mod + ".pending"), pm);
    assert(!Preparer::ActivatePending(mod, "aa", 7) && Read(mod) == "old" && !fs::exists(MetaPath(mod + ".pending")));
    pm.exe_sha256 = "aa"; pm.abi = 8;
    Write(mod + ".pending", "new"); WriteMeta(MetaPath(mod + ".pending"), pm);
    assert(!Preparer::ActivatePending(mod, "aa", 7) && Read(mod) == "old");
    // good pending: promoted, both files move, nothing left behind
    pm.abi = 7; pm.bundle_coverage = "c1";
    Write(mod + ".pending", "new"); WriteMeta(MetaPath(mod + ".pending"), pm);
    assert(Preparer::ActivatePending(mod, "aa", 7));
    ModuleMeta got;
    assert(Read(mod) == "new" && ReadMeta(MetaPath(mod), &got) && got.bundle_coverage == "c1" && got.abi == 7);
    assert(!fs::exists(mod + ".pending") && !fs::exists(MetaPath(mod + ".pending")));
    assert(!Preparer::ActivatePending(mod, "aa", 7));  // nothing pending: no-op
}

// A fake macky_recomp: prints progress, writes --out, optionally fails.
static std::string FakeHelper(const fs::path& tmp, bool fail) {
    const fs::path h = tmp / (fail ? "fake_fail.sh" : "fake_ok.sh");
    Write(h,
          "#!/bin/sh\n"
          "while [ $# -gt 0 ]; do case \"$1\" in --out) out=\"$2\"; shift;; --coverage) cov=\"$2\"; shift;; esac; shift; done\n"
          "[ -f \"$cov/exec.bin\" ] || exit 3\n"
          "echo 'MACKY_PROGRESS analyze 0 1'; echo 'MACKY_PROGRESS analyze 1 1'\n"
          "echo 'MACKY_PROGRESS compile 1 2'; echo 'MACKY_PROGRESS compile 2 2'\n" +
              std::string(fail ? "echo 'boom: compile failed' >&2; exit 1\n" : "echo 'MACKY_PROGRESS link 0 1'; printf module > \"$out\"; echo 'MACKY_PROGRESS link 1 1'\n"));
    fs::permissions(h, fs::perms::owner_all);
    return h.string();
}

static Options MakeOptions(const fs::path& tmp, const std::string& name, const std::string& helper) {
    Options o;
    o.game_id = "Test";
    o.state_dir = (tmp / name / "state").string();
    o.exe_path = (tmp / name / "game.exe").string();
    Write(o.exe_path, "MZ-not-a-real-exe");
    o.helper_path = helper;
    o.bundle_coverage_root = (tmp / name / "bundle").string();
    o.local_coverage_dir = (tmp / name / "local").string();
    o.module_path = o.state_dir + "/native.dylib";
    o.abi = [] { return 7u; };
    o.image_hash = [] { return 99u; };
    o.seed_flag = [] { return false; };
    o.clear_seed_flag = [] {};
    o.detect_toolchain = [] { ToolchainInfo t; t.available = true; t.cxx = "/usr/bin/true"; return t; };
    o.probe = [](const std::string&) { return ModuleProbe{}; };
    return o;
}

static void TestPreparer(const fs::path& tmp) {
    const std::string ok = FakeHelper(tmp, false), bad = FakeHelper(tmp, true);

    // 1. First run, bundle coverage, tools present: must wait, builds, promotes, loads.
    {
        Options o = MakeOptions(tmp, "p1", ok);
        const std::string sha = Sha256FileHex(o.exe_path);
        Write(fs::path(o.bundle_coverage_root) / sha / "exec.bin", std::string("\xff", 1));
        Preparer p(o);
        Plan plan = p.Evaluate();
        assert(plan.exe_sha256 == sha && plan.decision.reason == Reason::NoModule && plan.must_wait && plan.build_possible);
        assert(plan.module_to_load.empty());
        std::vector<Progress> seen;
        assert(p.Start([&](const Progress& pr) { seen.push_back(pr); }));
        assert(!p.Start());  // already running
        assert(p.Finish());
        Progress end = p.Poll();
        assert(end.finished && end.success && end.fraction == 1.0f);
        bool saw_compile = false;
        for (auto& s : seen) saw_compile |= s.stage == Stage::Compiling && s.total == 2;
        assert(saw_compile);
        assert(p.ModuleToLoad() == o.module_path && Read(o.module_path) == "module");
        ModuleMeta m;
        assert(ReadMeta(MetaPath(o.module_path), &m) && m.exe_sha256 == sha && m.abi == 7 && m.instructions == 8);
        // 2. Next start: up to date, nothing to do.
        Preparer p2(o);
        Plan pl2 = p2.Evaluate();
        assert(pl2.decision.reason == Reason::UpToDate && !pl2.decision.recompile && pl2.module_to_load == o.module_path);
        // 3. Seed flag: old module loads now, build runs in the background and waits for the next start.
        Options of = o;
        of.seed_flag = [] { return true; };
        Preparer p3(of);
        Plan pl3 = p3.Evaluate();
        assert(pl3.decision.reason == Reason::SeedFlag && !pl3.must_wait && pl3.module_to_load == o.module_path);
        assert(p3.Start());
        p3.Cancel();
        // (a cancelled build leaves no pending module)
        Write(of.module_path, "module");  // unchanged anyway
        assert(!fs::exists(of.module_path + ".pending") || !fs::exists(MetaPath(of.module_path + ".pending")));
    }
    // 4. Background build: finished but not promoted until the next Evaluate.
    {
        Options o = MakeOptions(tmp, "p4", ok);
        const std::string sha = Sha256FileHex(o.exe_path);
        Write(fs::path(o.local_coverage_dir) / "exec.bin", std::string("\x0f", 1));
        Write(o.module_path, "oldmodule");
        ModuleMeta m; m.exe_sha256 = sha; m.abi = 7; m.bundle_coverage = "";
        WriteMeta(MetaPath(o.module_path), m);
        bool cleared = false;
        o.seed_flag = [] { return true; };
        o.clear_seed_flag = [&] { cleared = true; };
        Preparer p(o);
        Plan plan = p.Evaluate();
        assert(plan.decision.reason == Reason::SeedFlag && !plan.must_wait);
        assert(p.Start());
        while (p.Building()) usleep(10000);
        assert(!p.Finish());  // background: not hot-swapped
        assert(Read(o.module_path) == "oldmodule" && Read(o.module_path + ".pending") == "module" && !cleared);
        Preparer next(o);
        next.Evaluate();  // next start promotes it and clears the flag
        assert(Read(o.module_path) == "module" && cleared && !fs::exists(o.module_path + ".pending"));
    }
    // 5. No toolchain: interpreter, explained; with an older valid module it is still used.
    {
        Options o = MakeOptions(tmp, "p5", ok);
        Write(fs::path(o.local_coverage_dir) / "exec.bin", "x");
        o.detect_toolchain = [] { ToolchainInfo t; t.why_not = "no developer directory"; return t; };
        Preparer p(o);
        Plan plan = p.Evaluate();
        assert(plan.tools_missing && plan.interpreter_only && !plan.must_wait && !plan.build_possible && plan.module_to_load.empty());
        assert(!p.Start());
    }
    // 6. No coverage anywhere: nothing to build from, interpreter, tools not blamed.
    {
        Options o = MakeOptions(tmp, "p6", ok);
        Preparer p(o);
        Plan plan = p.Evaluate();
        assert(plan.decision.reason == Reason::NoCoverage && plan.interpreter_only && !plan.tools_missing);
    }
    // 6b. whole_program needs no coverage: builds with the extra arguments only, and leaves no objects behind.
    {
        const fs::path h = tmp / "fake_static.sh";
        Write(h, "#!/bin/sh\nst=0\n"
                 "while [ $# -gt 0 ]; do case \"$1\" in --out) out=\"$2\"; shift;; --work-dir) work=\"$2\"; shift;; "
                 "--coverage) exit 4;; --static) st=1;; esac; shift; done\n"
                 "[ $st = 1 ] || exit 5\nmkdir -p \"$work\" && echo obj > \"$work/a.o\"\nprintf module > \"$out\"\n");
        fs::permissions(h, fs::perms::owner_all);
        Options o = MakeOptions(tmp, "p6b", h.string());
        o.recomp_args = {"--static"};
        o.whole_program = true;
        Preparer p(o);
        Plan plan = p.Evaluate();
        assert(plan.decision.reason == Reason::NoModule && plan.must_wait && plan.build_possible);
        assert(p.Start() && p.Finish());
        assert(p.ModuleToLoad() == o.module_path && Read(o.module_path) == "module");
        for (const auto& it : fs::directory_iterator(fs::path(o.state_dir) / "prepare"))
            assert(it.path().filename().string().rfind("work", 0) != 0);
        Plan next = Preparer(o).Evaluate();
        assert(next.decision.reason == Reason::UpToDate && next.module_to_load == o.module_path);
    }
    // 7. No helper (outside a bundle): interpreter.
    {
        Options o = MakeOptions(tmp, "p7", "");
        Write(fs::path(o.local_coverage_dir) / "exec.bin", "x");
        Plan plan = Preparer(o).Evaluate();
        assert(plan.interpreter_only && !plan.build_possible);
    }
    // 8. Failing build: reports the error, nothing promoted, no meta.
    {
        Options o = MakeOptions(tmp, "p8", bad);
        Write(fs::path(o.local_coverage_dir) / "exec.bin", "x");
        Preparer p(o);
        assert(p.Evaluate().must_wait && p.Start());
        assert(!p.Finish());
        Progress pr = p.Poll();
        assert(pr.finished && !pr.success && pr.error.find("code 1") != std::string::npos);
        assert(!fs::exists(o.module_path) && !fs::exists(MetaPath(o.module_path + ".pending")));
    }
    // 9. Cancel kills the child quickly.
    {
        Options o = MakeOptions(tmp, "p9", "");
        const fs::path slow = tmp / "slow.sh";
        Write(slow, "#!/bin/sh\nsleep 30\n");
        fs::permissions(slow, fs::perms::owner_all);
        o.helper_path = slow.string();
        Write(fs::path(o.local_coverage_dir) / "exec.bin", "x");
        Preparer p(o);
        p.Evaluate();
        assert(p.Start());
        const auto t0 = std::chrono::steady_clock::now();
        p.Cancel();
        assert(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
        assert(p.Poll().finished && !p.Poll().success);
    }
}

int main() {
    const fs::path tmp = fs::temp_directory_path() / ("macky_prepare_test_" + std::to_string(::getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    assert(Sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    TestDecide();
    TestToolchain();
    TestProgress();
    TestCoverage(tmp);
    TestActivation(tmp);
    TestPreparer(tmp);
    fs::remove_all(tmp);
    std::cout << "test_prepare OK\n";
    return 0;
}

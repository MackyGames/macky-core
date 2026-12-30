// "Preparing the game": the first run without pain, generic for every MackyGames game.
//
// The app identifies the exe by SHA-256, picks the coverage map (the one shipped in the bundle,
// Resources/coverage/<sha>/, merged with the local one) and rebuilds the ARM64 native module with
// macky_recomp (a helper inside the bundle) into ~/Library/Application Support/MackyGames/<Game>/.
// Only metadata ships with the repo/bundle (coverage = addresses and edges); the .dylib is always
// built on the user's Mac from their own exe, never packaged.
//
// Design (taken from NX2Apple's "prepare step", docs/development.md and macky-core/docs/nx2apple-estudio.md):
// something derived from the user's own copy is rebuilt only when its key changes, off the critical
// path when an older valid one exists, and published atomically so a half-written file is never loaded.
//
// Flow (the game's main() drives it; sims2-mac/src/prepare_screen.cpp is the reference):
//   Preparer p(options);
//   Plan plan = p.Evaluate();          // fast: sha, activates a finished background build, decides
//   if (plan.must_wait) { p.Start(); ...poll p.Poll() drawing a progress screen...; p.Finish(); }
//   else if (plan.build_possible && plan.recompile) p.Start();   // background, activates NEXT start
//   load p.ModuleToLoad() ("" = interpreter)
//
// Decisions (see Decide, pure and unit tested):
//   - no module / module of another exe or ABI  -> the game cannot use it: first run waits for the
//     build (progress screen) unless the user picks "play now (slower)", which runs the interpreter
//     and keeps building in the background for the next start;
//   - module of an older bundle coverage, or the seed's recompilar.flag -> the old module is valid:
//     the game starts with it and the new one builds in the background, never hot-swapped: it is
//     promoted (atomic rename) at the next start;
//   - no Command Line Tools -> no build; the game runs with the interpreter (or the old module) and
//     the screen explains why they are needed and offers `xcode-select --install`;
//   - a module without a .meta (built by hand with macky_recomp) is adopted when its ABI and image
//     hash match this runtime and exe, and rebuilt only if the seed flag asks for it.
// Local coverage (it grows every play) never triggers a rebuild by itself: that would recompile on
// every start. It is merged into the next build, whatever triggered it.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace macky::prepare {

// ---- hashing ----
std::string Sha256Hex(const std::string& data);
std::string Sha256FileHex(const std::string& path);  // "" if unreadable

// ---- coverage ----
// <root>/<sha>/ when it holds an exec.bin, else "".
std::string BundleCoverageDir(const std::string& root, const std::string& exe_sha256);
// SHA-256 over exec.bin + edges.txt of `dir` ("" without exec.bin).
std::string CoverageFingerprint(const std::string& dir);
struct MergedCoverage {
    bool ok = false;
    std::string error;
    std::string dir;           // out_dir
    size_t sources_used = 0;   // folders merged (those with an exec.bin of the same size)
    uint64_t instructions = 0; // set bits of the merged exec.bin
};
// Union of exec.bin (bitwise OR; a folder whose size differs from the first is skipped) and
// edges.txt (deduplicated, first-seen order) of `dirs` into out_dir, written atomically.
MergedCoverage MergeCoverage(const std::vector<std::string>& dirs, const std::string& out_dir);

// ---- the module's sidecar ----
struct ModuleMeta {
    std::string exe_sha256;
    std::string bundle_coverage;  // fingerprint of the bundle coverage it was built with ("" = none)
    uint32_t abi = 0;             // X86StaticLifter::ModuleAbiVersion() of the runtime that built it
    uint64_t instructions = 0;    // coverage instructions merged into it
    uint64_t built_unix = 0;
};
std::string MetaPath(const std::string& module_path);  // <module>.meta
bool ReadMeta(const std::string& path, ModuleMeta* out);
bool WriteMeta(const std::string& path, const ModuleMeta& meta);  // atomic

struct ModuleProbe {  // what the .dylib says about itself (dlopen + macky_module_* exports)
    bool ok = false;
    uint32_t abi = 0, image_hash = 0;
    std::string error;
};
ModuleProbe ProbeModule(const std::string& dylib_path);

// ---- decision (pure) ----
enum class Reason {
    UpToDate,          // valid module for this exe, ABI and bundle coverage
    AdoptedLegacy,     // no .meta, but ABI and image hash match: kept as is
    NoModule,
    ExeChanged,        // .meta of another exe, or a legacy module whose image hash differs
    AbiChanged,        // the runtime's module ABI moved on
    CoverageChanged,   // the bundle ships a different coverage map than the one it was built from
    SeedFlag,          // recompilar.flag: the signed seed brought new coverage
    NoCoverage,        // nothing to build from yet (the game records coverage while it plays)
    UnreadableModule,  // exists but dlopen/exports failed
};
const char* ReasonName(Reason r);

struct DecisionInput {
    std::string exe_sha256;
    std::string bundle_coverage;  // fingerprint, "" = the bundle has none for this exe
    bool has_coverage = false;    // bundle or local coverage exists
    uint32_t abi = 0, image_hash = 0;
    bool seed_flag = false;
    bool module_exists = false;
    bool meta_present = false;
    ModuleMeta meta;
    ModuleProbe probe;            // only read when module_exists && !meta_present
};
struct Decision {
    Reason reason = Reason::NoModule;
    bool recompile = false;       // a build should run (still needs the toolchain)
    bool module_usable = false;   // the module on disk can be loaded right now
};
Decision Decide(const DecisionInput& in);

// ---- toolchain (Apple Command Line Tools) ----
struct ToolchainInfo {
    bool available = false;
    std::string developer_dir;  // xcode-select -p, or the Command Line Tools when that folder has no compiler
    std::string cxx;            // clang++ inside developer_dir (never the /usr/bin shim: it opens Apple's installer):
                                // usr/bin/ (Command Line Tools) or Toolchains/XcodeDefault.xctoolchain/usr/bin/ (Xcode)
    std::string sdkroot;        // macOS SDK for that clang++ (SDKROOT): Xcode's toolchain clang++ does not find it alone
    std::string why_not;        // short reason when unavailable
};
struct ToolchainProbe {  // injectable for tests
    std::function<bool(std::string* developer_dir)> developer_dir;  // xcode-select -p
    std::function<bool(const std::string& path)> exists;
};
ToolchainInfo DetectToolchain(const ToolchainProbe* probe = nullptr);
// Starts Apple's installer (`xcode-select --install`; the user approves it in Apple's window).
// Returns false if the command could not be launched.
bool RequestToolchainInstall();

// ---- the build job: macky_recomp as a low-priority child process ----
enum class Stage { Idle, Analyzing, Compiling, Linking, Done };
struct Progress {
    Stage stage = Stage::Idle;
    uint32_t done = 0, total = 0;  // within the stage (units compiled / total)
    float fraction = 0.0f;         // whole build, 0..1
    double elapsed_s = 0.0;
    double eta_s = -1.0;           // < 0 = unknown yet
    bool finished = false, success = false;
    std::string error;
};
// One line of macky_recomp --progress: "MACKY_PROGRESS <analyze|compile|link> <done> <total>".
bool ParseProgressLine(const std::string& line, Stage* stage, uint32_t* done, uint32_t* total);
float ProgressFraction(Stage stage, uint32_t done, uint32_t total);  // weights: 8 % analyze, 87 % compile, 5 % link

struct JobSpec {
    std::string helper;        // macky_recomp
    std::string exe;
    std::string coverage_dir;  // merged; "" = none (x64)
    std::string out;
    std::string work_dir;      // kept between builds: unchanged chunks are not recompiled
    std::vector<std::string> extra_args;  // e.g. --lift-section .securom
    unsigned jobs = 0;         // 0 = number of cores
    int nice = 10;
    std::string cxx;           // CXX for the helper ("" = leave the environment alone)
    std::string sdkroot;       // SDKROOT for the helper ("" = leave the environment alone)
};
using ProgressFn = std::function<void(const Progress&)>;  // called from the reader thread

class RecompJob {
public:
    RecompJob();
    ~RecompJob();  // cancels a running build
    RecompJob(const RecompJob&) = delete;
    RecompJob& operator=(const RecompJob&) = delete;
    // `on_exit(success)` runs on the reader thread after the child ended (before finished=true is visible).
    bool Start(const JobSpec& spec, ProgressFn on_progress = nullptr, std::function<void(bool)> on_exit = nullptr);
    Progress Poll() const;
    void Wait();
    void Cancel();  // SIGTERM to the child's process group (clang included) and waits
    bool Running() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- a module the guest maps in memory (X86HybridExecutor::SetMemoryModuleTranslator) ----
struct MemoryModuleBuild {
    std::string state_dir;     // the result goes to <state_dir>/decrypted/mem-<code hash>-<ABI>.dylib
    std::string helper_path;   // macky_recomp
    std::function<ToolchainInfo()> detect_toolchain;  // tests; empty = DetectToolchain
};
// The module for that code: the one built before, or a new one (about 2 s for SteamStub's 112 KB; blocks). ""
// with the reason in the log when it cannot be built: the interpreter runs it. Everything stays on this Mac, in
// the folder of the decrypted snapshots; the PE file and the C++ made from it are deleted when the build ends.
std::string TranslateMemoryModule(const MemoryModuleBuild& build, const std::vector<uint8_t>& pe_file, uint32_t code_hash);

// ---- orchestration ----
struct Options {
    std::string game_id;                // log lines
    std::string state_dir;              // ~/Library/Application Support/MackyGames/<Game>
    std::string exe_path;
    std::string helper_path;            // macky_recomp inside the bundle ("" = cannot build)
    std::string bundle_coverage_root;   // Resources/coverage ("" = none)
    std::string local_coverage_dir;     // the folder the recorder writes (and the seed merges into)
    std::string module_path;            // where the module lives (state_dir/<name>.dylib)
    std::vector<std::string> recomp_args;
    // The build finds the code by itself (recomp_args has --static), so it needs no coverage; when there is some it
    // is added. For an exe nobody has coverage of, such as one whose code only exists decrypted on this Mac. Its
    // objects (hundreds of MB, made from that code) are deleted once the module is built.
    bool whole_program = false;
    unsigned jobs = 0;
    int nice = 10;
    // Hooks for tests; empty = the real thing.
    std::function<ToolchainInfo()> detect_toolchain;
    std::function<ModuleProbe(const std::string&)> probe;
    std::function<uint32_t()> abi;              // default X86StaticLifter::ModuleAbiVersion()
    std::function<uint32_t()> image_hash;       // default ImageCodeHash of exe_path
    std::function<bool()> seed_flag;            // default seed::RecompileFlagSet(state_dir)
    std::function<void()> clear_seed_flag;      // default seed::ClearRecompileFlag(state_dir)
};

struct Plan {
    Decision decision;
    std::string exe_sha256;
    ToolchainInfo toolchain;
    bool build_possible = false;  // toolchain, helper and coverage are all there
    bool must_wait = false;       // recompile needed, no usable module, build possible: show the progress screen
    bool interpreter_only = false;  // nothing usable and nothing buildable (no tools / no coverage / no helper)
    bool tools_missing = false;     // a build is needed and only the Command Line Tools are missing
    std::string module_to_load;   // usable now ("" = interpreter)
    std::string note;             // one line for the log
};

class Preparer {
public:
    explicit Preparer(Options options);
    ~Preparer();
    // Promotes a finished background build (at start only, never while the game runs), identifies
    // the exe, decides. Idempotent.
    Plan Evaluate();
    // Starts the build chosen by Evaluate(). Merges coverage first. false: not possible / already running.
    bool Start(ProgressFn on_progress = nullptr);
    Progress Poll() const;
    // After a foreground build ended successfully: promotes it, so ModuleToLoad() returns it.
    // A background build is left pending (promoted at the next start). Returns true if promoted.
    bool Finish();
    void Cancel();
    bool Building() const;
    const std::string& ModuleToLoad() const { return module_to_load_; }
    const Plan& GetPlan() const { return plan_; }
    // The hand-off between builds: <module>.pending + <module>.pending.meta -> <module> + <module>.meta.
    // Public for tests. Pending output of another exe or ABI is discarded. Returns true if promoted.
    static bool ActivatePending(const std::string& module_path, const std::string& exe_sha256, uint32_t abi);
private:
    Options o_;
    Plan plan_;
    uint32_t abi_ = 0;
    std::string module_to_load_;
    RecompJob job_;
    bool foreground_ = false;
    MergedCoverage merged_;
    std::string bundle_cov_fp_;
};

}  // namespace macky::prepare

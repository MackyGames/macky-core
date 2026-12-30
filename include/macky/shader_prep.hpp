#pragma once

// macky::prep: the one "Preparing the game" module every game uses (D3D9 now, D3D12 next).
// Pure C++17 header; implementation in src/shader_prep/. Guide in Spanish:
// docs/preparacion-y-cache.md.
//
// What a game does (see the doc for the whole flow):
//   1. Read its own containers (DBPF, BAR, ...) with the readers in macky/formats and turn every
//      shader into a D3D9Input (asm text or bytecode) or a DxilInput (DXIL container).
//   2. Call PrepareD3D9() / PrepareDxil() on every start. There is no "done" stamp: a warm start
//      only checks that each output file exists and costs milliseconds (NX2Apple, "The prepare
//      step": a stamp would skip the step exactly when the system dropped the cache).
//   3. Show its "Preparing the game" screen only from RunOptions::on_progress: it is called only
//      once ScreenRule says the step is slow enough to deserve one.
//
// Pieces any other cache can reuse (the Metal backend and the D3D12 path use them too):
//   RunJobs        parallel runner: hw.activecpu workers at user-initiated QoS, cancel, progress.
//   Manifest       the metadata TSV that may be committed (hashes, names, status; never bytes).
//   NegativeCache  inputs that failed, keyed by (input hash, translator version, tool identity).
//   ToolIdentity   which build of an external converter this is, as a cache-key digest.
//   CompileGuard   crash memory around risky compiles + the 60 s cap for async compiles.
//
// Files on disk (all under the game's cache dir in ~/Library/Application Support/MackyGames/<Game>/,
// never inside the .app, never committed except the manifest):
//   <cache>/msl/<translator id>/<hash>.metal     D3D9 path output (one MSL file per shader)
//   <cache>/msl/<translator id>/negative.tsv     D3D9 failures
//   <cache>/metallib/<converter id>/<key>.metallib + negative.tsv   DXIL path output (an in-process
//                                                converter keeps the outputs in its own cache)
//   <dir>/inflight/*.inflight                    CompileGuard markers (exist only mid-compile)
//   <manifest_path>                              Manifest (committable)
// Old <translator id> / <converter id> folders are pruned: the newest 3 stay, and never one
// used in the last hour (PruneVersionDirs).

#include "macky/d3d9_shader_translator.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace macky::prep {

// ---- Machine and build facts ---------------------------------------------------------------

uint32_t ActiveCpuCount();   // sysctl hw.activecpu (at least 1)
std::string OsBuild();       // sysctl kern.osversion, e.g. "25A354" ("unknown" if unreadable)
// Identity of the D3D9 translator: "<kTranslatorVersion>-<16 hex>", the hex being a SHA-256 of
// its sources computed by CMake at build time (cmake/translator_identity.cmake), so any change to
// the translator invalidates cached MSL without anyone bumping a constant.
std::string D3D9TranslatorIdentity();
std::string Sha256Hex(const void* data, size_t size); // 64 lowercase hex digits
std::string Hex64(uint64_t v);                         // 16 lowercase hex digits

// ---- "Preparing the game" screen rule -------------------------------------------------------
//
// NX2Apple (kb: macky-core:nx2apple/pipelines-and-prewarm#the-prepare-step): the screen appears
// only past 0.5 s and only while 0.3 s or more remain at the current rate, so it never flashes
// up and goes. Once shown it stays until the step ends.
class ScreenRule {
public:
    static constexpr double kMinElapsedSeconds = 0.5;
    static constexpr double kMinRemainingSeconds = 0.3;
    // Feed the elapsed time and progress; returns whether the screen shows (sticky).
    bool Update(double elapsed_seconds, size_t done, size_t total);
    bool Shown() const { return shown_; }

private:
    bool shown_ = false;
};

// ---- Parallel job runner --------------------------------------------------------------------

struct RunOptions {
    uint32_t workers = 0; // 0 = ActiveCpuCount() (the game draws nothing meanwhile)
    // Called on the calling thread only (never from a worker), and only once ScreenRule shows the
    // screen; a last call with done == total closes it. A UI hops to its own thread from here.
    std::function<void(size_t done, size_t total)> on_progress;
    // Set to true from any thread to stop: workers finish the job in hand and take no other.
    const std::atomic<bool>* cancel = nullptr;
    std::chrono::milliseconds poll{40}; // how often the calling thread checks progress
};

struct RunResult {
    size_t done = 0, total = 0;
    uint32_t workers = 0;
    bool cancelled = false;
    bool shown = false; // the screen rule showed the screen at some point
    double seconds = 0.0;
};

// Runs job(0..count-1) on RunOptions::workers threads at QOS_CLASS_USER_INITIATED. Each index runs
// once (unless cancelled). Blocks until all are done or cancelled.
RunResult RunJobs(size_t count, const std::function<void(size_t index)>& job, const RunOptions& options = {});

// ---- Manifest (committable metadata) --------------------------------------------------------
//
// One row per unique input. Holds only what is safe to commit: content hashes, the game's own
// relative asset name, stage, profile, input size, status and a short reason. Never shader text,
// bytecode, absolute paths or anything personal: CleanName() keeps a relative name and reduces an
// absolute one to its file name; CleanText() replaces absolute paths with "<path>".
enum class Status : uint8_t {
    Ok,      // translated / converted (or already in the cache: the outcome is what matters)
    Failed,  // the translator or converter refused it (reason says why)
    Crash,   // the compile took the process down on this OS build (CompileGuard)
    Timeout, // the compile ran past the cap (CompileGuard::kCapSeconds)
    Skipped, // the game decided not to feed it (templated, unsupported container...)
};
const char* StatusName(Status s); // "ok", "failed", "crash", "timeout", "skipped"
bool ParseStatus(std::string_view text, Status* out);

struct ManifestRow {
    std::string hash;    // content hash of the input (D3D9: HashBytecode/HashSource; DXIL: SHA-256)
    std::string name;    // the game's relative asset name ("" when the container has none)
    std::string stage;   // "vertex", "pixel", "vs", "ps", "cs", ...
    std::string profile; // "vs_1_1", "ps_3_0", "6.6", ...
    uint64_t size = 0;   // input bytes
    Status status = Status::Ok;
    std::string reason;  // empty for ok
};

class Manifest {
public:
    static constexpr const char* kHeader = "# macky-prep-manifest 1";
    static constexpr const char* kColumns = "hash\tname\tstage\tprofile\tsize\tstatus\treason";

    // Cleans the row; a row with the same hash replaces the earlier one.
    void Add(ManifestRow row);
    const std::vector<ManifestRow>& Rows() const { return rows_; }
    const ManifestRow* Find(const std::string& hash) const;
    size_t Count(Status s) const;
    // Header, column line, rows sorted by (name, hash): the same inputs give the same bytes.
    std::string Text() const;
    bool Save(const std::string& path) const; // tmp + fsync + rename
    bool Load(const std::string& path);       // false (and empty) on a foreign or damaged file

    static std::string CleanText(std::string_view s, size_t max_len = 200);
    static std::string CleanName(std::string_view s);

private:
    std::vector<ManifestRow> rows_;
    std::unordered_map<std::string, size_t> index_;
};

// ---- Negative cache -------------------------------------------------------------------------
//
// Inputs that failed, so the next start skips them (VIvid keeps the refusal with its reason under
// the same key: kb macky-core:vivid/shader-translation#translation-cache-keys-and-refusals). The
// file's header names the translator version and the tool identity it was written for; either one
// changing resets the file, so a fixed translator or a new converter retries everything. Crash and
// timeout entries also carry the OS build and apply only on that build (an OS update retries); so
// do the refusals a caller ties to a build (Metal pipeline refusals: the OS's compiler said no).
// Thread-safe. Each Add is one O_APPEND write: a crash leaves whole lines.
enum class NegativeKind : uint8_t { Failed, Crash, Timeout };
const char* NegativeKindName(NegativeKind k);

struct NegativeEntry {
    NegativeKind kind = NegativeKind::Failed;
    std::string os_build; // "" = any build (a Failed entry unless its caller tied it to one build)
    std::string reason;
};

// The reason a caller shows for a key it skips because of a remembered verdict: a crash or a
// timeout reads "crashed compiler (remembered)" / "compile timed out (remembered)", a refusal keeps
// its own reason (so a PSO dropped for it is counted under the same text on every start).
std::string RememberedReason(const NegativeEntry& e);

class NegativeCache {
public:
    // Reads `path` (absent is fine). Returns false only when the file cannot be created.
    bool Open(const std::string& path, const std::string& translator_version, const std::string& tool_identity);
    bool WasReset() const { return reset_; } // an older file of another version / tool was discarded
    // The entry for `key` that applies on this OS build, if any.
    std::optional<NegativeEntry> Find(const std::string& key) const;
    // os_build "": OsBuild() for Crash/Timeout, any build for Failed. A Failed entry with an
    // os_build (e.g. OsBuild() for a pipeline Metal's compiler refused) applies only on that build.
    bool Add(const std::string& key, NegativeKind kind, const std::string& reason,
             const std::string& os_build = "");
    size_t Size() const;
    const std::string& Path() const { return path_; }

private:
    mutable std::mutex mu_;
    std::string path_, os_;
    bool reset_ = false;
    std::unordered_map<std::string, NegativeEntry> entries_;
};

// ---- External tool identity -----------------------------------------------------------------
//
// Which build of a tool produced a cached output (Metal Shader Converter's CLI or dylib), for the cache key. A
// Mach-O file says it itself (LC_UUID, one per build: it stays the same when the file is copied into an app, signed
// again or restored with another date, and changes with every release); any other file goes by its contents.
// Apple leaves the dylib's own version at 0.0.0, so that cannot be used.
struct ToolIdentity {
    std::string path;   // resolved (symlinks followed); never part of the key
    std::string build;  // the UUIDs of its slices, or the SHA-256 of the file
    bool found = false;
    std::string Key() const; // 16 hex digest of `build`; "none" when not found
};
ToolIdentity IdentifyTool(const std::string& path);

// ---- Crash memory and compile cap -----------------------------------------------------------
//
// A compile that crashes Metal's compiler service (or an in-process converter) takes the game
// down with it, and would do it again on every start. CompileGuard remembers it (VIvid disk.rs /
// gfx.rs; NX2Apple prebuild_failed.tsv; kb macky-core:vivid/gpu-pipelines-and-memory
// #pipelines-off-the-render-thread-prewarm-and-warm-up):
//
//   CompileGuard guard(cache_dir + "/guard", &negative);  // negative: where verdicts go
//   guard.RecoverCrashes();                                // once, before the first compile
//   if (guard.ShouldSkip(key)) { ...skip, count... }
//   {
//       auto scope = guard.Begin(key, "vs:<hash> ps:<hash>"); // marker on disk
//       ...synchronous compile...
//   }                                                      // marker removed
//
// A marker still on disk at the next start means that compile killed the process: it becomes a
// "crash" entry for the marker's OS build (kern.osversion). Markers carry the key, the OS build
// and the stages. Async compiles with the cap:
//
//   auto r = guard.Run(key, stages, [&](CompileGuard::Done done) {
//       [device newRenderPipelineStateWithDescriptor:pd completionHandler:^(id s, NSError* e) {
//           ...keep s...; done(s != nil, e ? e.localizedDescription.UTF8String : "");
//       }];
//   });
//
// Run() waits up to cap_seconds (default 60 s); past it the key gets a "timeout" entry for this OS
// build and Run returns Timeout; a late done() is ignored safely. Non-blocking callers (a render
// thread that polls a pending compile) keep a Scope alive in their completion block and call
// RecordTimeout() themselves. Thread-safe. Keys are any text without tabs or newlines (use a hex
// digest of the pipeline / shader identity).
class CompileGuard {
public:
    static constexpr double kCapSeconds = 60.0;

    CompileGuard(std::string dir, NegativeCache* negative);
    ~CompileGuard();
    CompileGuard(const CompileGuard&) = delete;
    CompileGuard& operator=(const CompileGuard&) = delete;

    // Turns markers left by a dead process into "crash" entries and removes them. Only when no
    // other live process shares `dir` (an exclusive flock on <dir>/.lock, then kept shared):
    // otherwise its markers are live compiles and nothing is touched. Returns the keys recovered.
    std::vector<std::string> RecoverCrashes();
    // A crash / timeout / failure verdict for `key` applies on this OS build.
    bool ShouldSkip(const std::string& key, std::string* reason = nullptr) const;

    class Scope {
    public:
        Scope() = default;
        Scope(Scope&& o) noexcept : path_(std::move(o.path_)) { o.path_.clear(); }
        Scope& operator=(Scope&& o) noexcept;
        ~Scope() { Release(); }
        void Release(); // removes the marker (idempotent)
        bool Active() const { return !path_.empty(); }

    private:
        friend class CompileGuard;
        std::string path_;
    };
    // Writes the marker (key, OS build, stages). An inactive Scope if the marker cannot be written.
    Scope Begin(const std::string& key, const std::string& stages);

    enum class Outcome { Ok, Failed, Timeout, Skipped };
    using Done = std::function<void(bool ok, const std::string& reason)>;
    // Skipped: ShouldSkip was true (start never called). Failed: done(false, reason); the reason is
    // NOT recorded (the caller decides whether a failure is permanent).
    Outcome Run(const std::string& key, const std::string& stages, const std::function<void(Done)>& start,
                std::string* reason = nullptr, double cap_seconds = kCapSeconds);
    void RecordTimeout(const std::string& key, double seconds);

    const std::string& Dir() const { return dir_; }
    NegativeCache* Negative() const { return negative_; }

private:
    std::string dir_;
    NegativeCache* negative_;
    int lock_fd_ = -1;
    std::atomic<uint64_t> seq_{0};
};

// ---- Version folders ------------------------------------------------------------------------
//
// <parent>/<id>/ folders of an older translator or converter: keeps the newest `keep` folders by
// mtime (`current` always among them: it is touched first), and never removes one modified in the
// last `min_age` (another instance may still use it). Returns the folders removed.
size_t PruneVersionDirs(const std::string& parent, const std::string& current, size_t keep = 3,
                        std::chrono::seconds min_age = std::chrono::hours(1));

// ---- Common result --------------------------------------------------------------------------

struct PrepStats {
    size_t inputs = 0;      // entries given
    size_t unique = 0;      // after removing duplicates (same hash)
    size_t produced = 0;    // translated / converted now
    size_t cached = 0;      // output already on disk (warm start)
    size_t failed = 0;      // refused now (recorded in the negative cache)
    size_t negative = 0;    // skipped: a negative entry already said it fails / crashes / times out
    size_t crashed = 0;     // markers of a crashed earlier run recovered at start
    size_t timed_out = 0;   // ran past the cap now
    size_t pruned_dirs = 0; // old version folders removed
    RunResult run;
};

// Outcome of one conversion / compile (D3D9 compile check, DXIL converter).
struct ConvertResult {
    bool ok = false;
    bool timed_out = false;
    std::string reason; // why it failed (the converter's own words, last useful line)
};

// ---- D3D9 path ------------------------------------------------------------------------------
//
// Input: shaders the game extracted, as asm text (Sims 2 materials) or bytecode (what
// CreateVertexShader gets). Output: <cache>/msl/<translator id>/<hash>.metal, each starting with
// one comment line "// macky-prep d3d9 <hash> <stage> <profile> <entry>" followed by the MSL, whose
// function is named `macky_<hash>`. Hash: HashBytecode for bytecode, HashSource for asm (16 hex).
struct D3D9Input {
    std::string name;                   // the game's relative name (manifest only)
    D3D9ShaderStage stage = D3D9ShaderStage::Unknown; // optional: the translator finds it
    std::string profile;                // optional: the translator finds it
    std::string asm_text;               // either this...
    std::vector<uint32_t> bytecode;     // ...or this (bytecode wins when both are set)
};

struct D3D9Options {
    std::string cache_dir;     // required
    std::string manifest_path; // "" = no file (rows still go to *manifest)
    RunOptions run;
    // Optional check that each new MSL compiles (CompileMslWithMetal below, or a test double).
    // Runs inside a CompileGuard scope (crash memory); a refusal or a timeout is a negative entry.
    std::function<ConvertResult(const std::string& msl, const std::string& entry)> compile;
};

PrepStats PrepareD3D9(const std::vector<D3D9Input>& inputs, const D3D9Options& options, Manifest* manifest = nullptr);
std::string D3D9MslDir(const std::string& cache_dir); // <cache>/msl/<D3D9TranslatorIdentity()>
// Compiles MSL with the default Metal device (IEEE-safe maths, like the backend) through
// newLibraryWithSource:options:completionHandler:, waiting at most `cap_seconds` (timed_out then).
ConvertResult CompileMslWithMetal(const std::string& msl, const std::string& entry,
                                    double cap_seconds = CompileGuard::kCapSeconds);

// ---- DXIL path ------------------------------------------------------------------------------
//
// Input: DXIL containers (DXBC with a DXIL part) the game extracted. Output:
// <cache>/metallib/<converter id>/<key>.metallib, converted in parallel through a DxilConverter
// (key: DxilConverter::Key, the SHA-256 of the container by default), or the converter's own cache
// when it OwnsOutput(). The negative file and the crash markers live in that folder either way.
struct DxilInput {
    std::string name;    // the game's relative name (manifest only)
    std::string stage;   // "vs", "ps", "cs", ... (manifest only)
    std::string profile; // shader model, e.g. "6.6" (manifest only)
    std::vector<uint8_t> container;
    std::string root_signature; // optional path to a root signature JSON (CLI --root-signature)
    // Optional serialized root signature (the RTS0 blob the game passed to CreateRootSignature),
    // for in-process converters (d3d12::DxilTranslatorConverter). Part of their key.
    std::vector<uint8_t> root_signature_blob;
};

// The seam between the prep step and a converter: MscCliConverter runs the metal-shaderconverter
// CLI; d3d12::DxilTranslatorConverter (macky/d3d12/dxil_prep_converter.hpp) runs the D3D12
// frontend's own translator (libmetalirconverter, in process) and fills the cache the game reads.
class DxilConverter {
public:
    virtual ~DxilConverter() = default;
    virtual bool Available() const = 0;
    // Everything that changes the output: tool identity (ToolIdentity::Key) plus options. It names
    // the output folder and the negative cache, so changing it never serves an old metallib.
    virtual std::string Identity() const = 0;
    // Called from several workers at once: must be thread-safe. Writes `output_path` on success
    // (unless OwnsOutput()).
    virtual ConvertResult Convert(const DxilInput& input, const std::string& output_path) = 0;
    // True when Convert runs inside this process (a crash there kills the game): the prep step then
    // wraps it in CompileGuard. The CLI runs in a child process and reports its own crash.
    virtual bool InProcess() const { return false; }
    // The name of `input`'s output, of its negative entry and of its crash marker; inputs with the
    // same key are prepared once. Default: the SHA-256 of the container. A converter whose output
    // also depends on the stage or the root signature returns the key its runtime cache uses, so
    // what is prepared is what the game asks for later. "" = cannot key it (skipped, with a reason).
    virtual std::string Key(const DxilInput& input) const;
    // True when the converter keeps its outputs in its own cache (the one the game reads): Convert
    // then ignores output_path, and a warm start asks Cached() instead of looking for a file.
    virtual bool OwnsOutput() const { return false; }
    virtual bool Cached(const DxilInput& input) const {
        (void)input;
        return false;
    }
};

class MscCliConverter : public DxilConverter {
public:
    static constexpr const char* kDefaultMinOs = "15.0.0"; // MSC 4.x: globallycoherent UAV atomics
    // cli_path "" = Find(). timeout_seconds: a conversion past it is killed and recorded "timeout".
    explicit MscCliConverter(std::string cli_path = "", std::string min_os = kDefaultMinOs,
                             double timeout_seconds = 300.0);
    // $MACKY_MSC_BIN, then PATH, then /usr/local/bin, /opt/metal-shaderconverter/bin,
    // /opt/homebrew/bin (the places aomretold-mac's tools/prepare_shaders.py looks). "" if none.
    static std::string Find(const std::string& explicit_path = "");
    bool Available() const override { return tool_.found; }
    std::string Identity() const override;
    ConvertResult Convert(const DxilInput& input, const std::string& output_path) override;
    const std::string& Path() const { return tool_.path; }

private:
    ToolIdentity tool_;
    std::string min_os_;
    double timeout_;
};

struct DxilOptions {
    std::string cache_dir;     // required
    std::string manifest_path; // "" = no file
    RunOptions run;
};

PrepStats PrepareDxil(const std::vector<DxilInput>& inputs, DxilConverter& converter, const DxilOptions& options,
                      Manifest* manifest = nullptr);
// <cache>/metallib/<converter id>: the identity itself when it is a short file-safe name (the
// CLI's "msc-<hex>-os<ver>"), otherwise "id-<16 hex of its SHA-256>" (an identity that carries a
// library path never becomes a folder name).
std::string DxilMetallibDir(const std::string& cache_dir, const DxilConverter& converter);

// ---- Small file helpers shared by the caches ------------------------------------------------

bool WriteFileAtomic(const std::string& path, const std::string& data, bool full_sync = false);
bool ReadFile(const std::string& path, std::string* out);

} // namespace macky::prep

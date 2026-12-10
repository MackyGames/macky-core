#pragma once

// "Preparing shaders": ahead-of-time compilation of every known shader and pipeline into a
// local pipeline archive, so nothing compiles during play (PLAN.md, "Shaders: everything is
// translated at install time"). Pure C++17 header; the Metal side lives in src/render_core/shader_aot.mm.
//
// Two backends, same contract (AotBackend):
//   Metal 4 (default on macOS 26+ with an MTLGPUFamilyMetal4 device): MTL4Compiler with an
//     MTL4PipelineDataSetSerializer that captures the binaries, written as an MTL4Archive
//     (the format GpuCompiler::OpenArchive in gpu_metal4.mm reads).
//   MTLBinaryArchive (macOS < 26, or MACKY_GPU_LEGACY=1, the switch metal_backend.mm uses).
//
// Files (always under ~/Library/Application Support/..., never inside the .app), one folder per
// backend so both can share a cache_dir:
//   <cache_dir>/aot_mtl4/   (Metal 4)  and  <cache_dir>/aot_legacy/   (MTLBinaryArchive)
//     NNNNN-<count>.mtl4archive | .binarchive : write-once segment files of at most kPerFile
//                         pipelines. A file is never opened to be extended: new pipelines go to a
//                         new file (VIvid measured that appending to a loaded archive and writing it
//                         again loses pipelines; NX2Apple / MacNativeGames keep 8 per file, since
//                         Metal's memory grows almost with the square of the pipelines per archive).
//     <segment>.keys    : index of the segment (one AotPipelineEntry::Key() per line) behind a stamp
//                         line: backend, macOS build, GPU and D3D9 translator identity. A stamp that
//                         does not match, a missing index or a file that is not a Metal fat binary
//                         discards the segment (it is never handed to Metal: a damaged file crashes
//                         inside it). Lookups trust the index, so a warm Prepare compiles nothing.
//     validated.keys    : shaders that compiled and pipelines that compiled but no archive can hold
//                         (depth-only), behind the same stamp, so a warm start does not redo them.
//     negative.tsv, guard/ : prep::NegativeCache + prep::CompileGuard (crash memory per pipeline).
//   Pruning after every Prepare: a segment none of whose pipelines this call asked for is removed
//   once older than AotPruneOptions::max_age, and the oldest such segments go while the folder is
//   over max_bytes. Segments that served a pipeline are touched (mtime = last use).
// Segments depend on GPU and macOS: never committed nor shared.
// The community manifest (<game>-mac/shaders/manifest.tsv) uses the same AotManifest format
// without fingerprint: hashes and pipeline state only, never MSL nor bytecode.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace prep {
struct RunOptions;
} // namespace prep

struct AotShaderEntry {
    std::string hash_hex;    // 16 hex digits (HashIrProgram / HashBytecode)
    std::string msl_source;  // translated MSL; in memory only, never written by this module
    std::string entry_point; // function name inside msl_source
};

// Pixel formats are raw MTLPixelFormat values (0 = none), so this header stays Metal-free.
// Open: the runtime pipeline key (metal_backend.mm) also includes vertex layout, blend factors
// and write mask; until AotPipelineEntry carries them, an archive entry only matches runtime
// pipelines that use the defaults chosen here (see shader_aot.mm, BuildDescriptor).
struct AotPipelineEntry {
    std::string vs_hash;
    std::string ps_hash; // "" = depth-only pipeline (compiled, not archivable)
    uint32_t color_format = 80;          // MTLPixelFormatBGRA8Unorm
    uint32_t depth_stencil_format = 0;   // e.g. 260 = MTLPixelFormatDepth32Float_Stencil8
    uint32_t sample_count = 1;
    bool blend_enabled = false;

    std::string Key() const; // stable text key, used to dedupe and to match prepared.tsv
};

struct AotManifestShader {
    std::string hash_hex;
    std::string entry_point;
};

struct AotManifest {
    static constexpr uint32_t kFormat = 1;

    std::string fingerprint; // device + OS for a local prepared.tsv; "" for the community one
    std::vector<AotManifestShader> shaders;
    std::vector<AotPipelineEntry> pipelines;

    void AddShader(const AotShaderEntry& s); // keeps hash + entry point only, deduped
    void AddPipeline(const AotPipelineEntry& p); // deduped by Key()
    bool HasShader(const std::string& hash_hex) const;
    bool HasPipeline(const AotPipelineEntry& p) const;

    // TSV. Save writes <path>.tmp.<pid>, fsyncs it and renames it over <path>: a crash leaves
    // the old file or the new one, never half. Load returns false (and leaves *this empty) on a
    // missing file, a foreign header or a malformed line.
    bool Save(const std::string& path) const;
    bool Load(const std::string& path);
};

// Called as work finishes, serialized (never two at once) but possibly from worker threads.
// `done` grows by one per call up to `total`; a UI must hop to its own thread.
using AotProgressCallback = std::function<void(size_t done, size_t total, const std::string& label)>;

struct AotResult {
    size_t shaders_compiled = 0;
    size_t shaders_cached = 0;   // already in the loaded archive, not compiled again
    size_t pipelines_compiled = 0;
    size_t pipelines_cached = 0;
    size_t errors = 0;
    std::vector<std::string> error_messages;
    size_t pipelines_skipped = 0; // a crash / timeout verdict for this OS build (CompileGuard)
    size_t files_written = 0;     // new segment files
    size_t files_discarded = 0;   // segments dropped at load (stamp, index or header mismatch)
    size_t files_pruned = 0;      // segments removed by AotPruneOptions
    bool metal4 = false;          // the Metal 4 backend did the work
    bool cancelled = false;       // RunOptions::cancel stopped it (nothing half-written)
    std::string archive_dir;      // <cache_dir>/aot_mtl4 or aot_legacy ("" on an early error)
};

struct AotPruneOptions {
    uint64_t max_bytes = 512ull << 20;                         // per backend folder
    std::chrono::hours max_age = std::chrono::hours(24 * 30); // unused this long: removed
};

enum class AotBackend : uint32_t {
    Auto = 0,          // Metal 4 when available, unless MACKY_GPU_LEGACY=1
    BinaryArchive = 1, // always MTLBinaryArchive
    Metal4 = 2,        // Metal 4 or an error ("Metal 4 unavailable"), never a silent fallback
};

class ShaderAotPreparer {
public:
    ShaderAotPreparer();  // uses MTLCreateSystemDefaultDevice()
    ~ShaderAotPreparer();
    ShaderAotPreparer(const ShaderAotPreparer&) = delete;
    ShaderAotPreparer& operator=(const ShaderAotPreparer&) = delete;

    bool Available() const; // false when there is no Metal device

    void SetBackend(AotBackend backend); // read by each Prepare() call (default Auto)
    // What the next Prepare() will use: BinaryArchive or Metal4 (never Auto). Metal4 when it
    // was requested but is unavailable, so that Prepare() fails instead of falling back.
    AotBackend ResolvedBackend() const;

    void SetPruneOptions(const AotPruneOptions& prune);
    // Workers and cancel of the parallel steps (prep::RunJobs); default: hw.activecpu, no cancel.
    void SetRunOptions(const prep::RunOptions& run);

    AotResult Prepare(const std::vector<AotShaderEntry>& shaders,
                      const std::vector<AotPipelineEntry>& pipelines,
                      const std::string& cache_dir,
                      AotProgressCallback on_progress = nullptr);

    // The CompileGuard / NegativeCache key of a pipeline (16 hex digits of its Key()).
    static std::string GuardKey(const AotPipelineEntry& p);

    static constexpr uint32_t kPerFile = 8;
    static constexpr const char* kMetal4Dir = "aot_mtl4";
    static constexpr const char* kLegacyDir = "aot_legacy";
    static constexpr const char* kMetal4Ext = ".mtl4archive";
    static constexpr const char* kLegacyExt = ".binarchive";

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace macky

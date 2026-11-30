#pragma once

// "Preparando shaders": ahead-of-time compilation of every known shader and pipeline into a
// local pipeline archive, so nothing compiles during play (PLAN.md, "Shaders: todo se traduce
// al instalar"). Pure C++17 header; the Metal side lives in src/render_core/shader_aot.mm.
//
// Two backends, same contract (AotBackend):
//   Metal 4 (default on macOS 26+ with an MTLGPUFamilyMetal4 device): MTL4Compiler with an
//     MTL4PipelineDataSetSerializer that captures the binaries, written as an MTL4Archive
//     (the format GpuCompiler::OpenArchive in gpu_metal4.mm reads).
//   MTLBinaryArchive (macOS < 26, or MACKY_GPU_LEGACY=1, the switch metal_backend.mm uses).
//
// Files in cache_dir (always ~/Library/Application Support/..., never inside the .app):
//   pipelines.metallib     : MTLBinaryArchive with the GPU binaries (legacy backend).
//   prepared.tsv           : AotManifest of what that archive already holds, plus the
//                            device/OS fingerprint it was built for. A fingerprint mismatch
//                            (other Mac, macOS update) discards the archive and starts over.
//   pipelines_mtl4.archive : MTL4Archive (Metal 4 backend). Written whole each time a new
//                            pipeline appears (tmp + F_FULLFSYNC + rename), with every pipeline
//                            of that Prepare() call: pipelines a previous call archived but this
//                            one does not list are dropped from it.
//   prepared_mtl4.tsv      : the AotManifest of pipelines_mtl4.archive.
// Archives and manifests depend on GPU and macOS: never committed nor shared. Both backends can
// share one cache_dir without discarding each other's files.
// The community manifest (<juego>-mac/shaders/manifest.tsv) uses the same AotManifest format
// without fingerprint: hashes and pipeline state only, never MSL nor bytecode.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace macky {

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
    bool metal4 = false;         // the Metal 4 backend did the work
    // cache_dir/pipelines_mtl4.archive (Metal 4) or cache_dir/pipelines.metallib ("" if
    // nothing could be written)
    std::string archive_path;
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

    AotResult Prepare(const std::vector<AotShaderEntry>& shaders,
                      const std::vector<AotPipelineEntry>& pipelines,
                      const std::string& cache_dir,
                      AotProgressCallback on_progress = nullptr);

    static constexpr const char* kArchiveName = "pipelines.metallib";
    static constexpr const char* kPreparedName = "prepared.tsv";
    static constexpr const char* kMetal4ArchiveName = "pipelines_mtl4.archive";
    static constexpr const char* kMetal4PreparedName = "prepared_mtl4.tsv";

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace macky

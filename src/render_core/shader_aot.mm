// "Preparando shaders": AOT compile into an MTL4Archive (Metal 4, macOS 26+) or a
// MTLBinaryArchive (legacy) (see include/macky/shader_aot.hpp).
// Objective-C++ with ARC (-fobjc-arc), like metal_backend.mm. Built without
// -mmacosx-version-min=26.0: every Metal 4 symbol stays behind API_AVAILABLE / @available.

#include "macky/shader_aot.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace macky {

namespace {

constexpr const char* kManifestHeader = "# macky-aot-manifest";

std::vector<std::string> SplitTabs(const std::string& line) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t tab = line.find('\t', start);
        out.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
        if (tab == std::string::npos) break;
        start = tab + 1;
    }
    return out;
}

bool ParseU32(const std::string& s, uint32_t& out) {
    if (s.empty() || s.size() > 10) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (v > 0xFFFFFFFFull) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

// Hashes and entry points are written into a TSV: reject anything that would break a line.
bool SafeField(const std::string& s) {
    return s.find_first_of("\t\r\n") == std::string::npos;
}

// tmp in the same directory (rename is atomic only within one filesystem), fsync, rename.
bool WriteFileAtomic(const std::string& path, const std::string& data) {
    const std::string tmp = path + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    const char* p = data.data();
    size_t left = data.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(tmp.c_str());
            return false;
        }
        p += n;
        left -= static_cast<size_t>(n);
    }
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    if (!synced || ::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

void FsyncPath(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

std::string NsError(NSError* e, const char* fallback) {
    return e ? std::string(e.localizedDescription.UTF8String) : std::string(fallback);
}

bool HasDepth(MTLPixelFormat f) {
    return f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float ||
           f == MTLPixelFormatDepth32Float_Stencil8; // 24-bit depth formats: not on Apple Silicon
}

bool HasStencil(MTLPixelFormat f) {
    return f == MTLPixelFormatStencil8 || f == MTLPixelFormatDepth32Float_Stencil8 ||
           f == MTLPixelFormatX32_Stencil8;
}

MTLVertexFormat VertexFormatFor(MTLDataType t, uint32_t& size) {
    switch (t) {
        case MTLDataTypeFloat: size = 4; return MTLVertexFormatFloat;
        case MTLDataTypeFloat2: size = 8; return MTLVertexFormatFloat2;
        case MTLDataTypeFloat3: size = 12; return MTLVertexFormatFloat3;
        case MTLDataTypeFloat4: size = 16; return MTLVertexFormatFloat4;
        case MTLDataTypeInt: size = 4; return MTLVertexFormatInt;
        case MTLDataTypeInt2: size = 8; return MTLVertexFormatInt2;
        case MTLDataTypeInt3: size = 12; return MTLVertexFormatInt3;
        case MTLDataTypeInt4: size = 16; return MTLVertexFormatInt4;
        case MTLDataTypeUInt: size = 4; return MTLVertexFormatUInt;
        case MTLDataTypeUInt2: size = 8; return MTLVertexFormatUInt2;
        case MTLDataTypeUInt3: size = 12; return MTLVertexFormatUInt3;
        case MTLDataTypeUInt4: size = 16; return MTLVertexFormatUInt4;
        default: size = 0; return MTLVertexFormatInvalid;
    }
}

// Runs fn(i) for i in [0, count) on min(cores, count) threads.
template <typename Fn>
void ParallelFor(size_t count, Fn fn) {
    if (count == 0) return;
    const size_t cores = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t workers = std::min(cores, count);
    std::atomic<size_t> next{0};
    auto run = [&] {
        for (size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1)) {
            @autoreleasepool { fn(i); }
        }
    };
    std::vector<std::thread> pool;
    pool.reserve(workers - 1);
    for (size_t w = 1; w < workers; ++w) pool.emplace_back(run);
    run();
    for (std::thread& t : pool) t.join();
}

// Vertex layout packed from the function's own stage_in attributes in buffer 0 (the default
// both backends use until AotPipelineEntry carries the layout, see shader_aot.hpp). nil when
// the function takes no vertex attributes.
MTLVertexDescriptor* PackedVertexDescriptor(id<MTLFunction> vs) {
    NSArray<MTLVertexAttribute*>* attrs = vs.vertexAttributes;
    if (attrs.count == 0) return nil;
    MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
    uint32_t offset = 0;
    for (MTLVertexAttribute* a in attrs) {
        if (!a.active) continue;
        uint32_t size = 0;
        const MTLVertexFormat fmt = VertexFormatFor(a.attributeType, size);
        if (fmt == MTLVertexFormatInvalid) continue;
        vd.attributes[a.attributeIndex].format = fmt;
        vd.attributes[a.attributeIndex].offset = offset;
        vd.attributes[a.attributeIndex].bufferIndex = 0;
        offset += size;
    }
    if (offset == 0) return nil;
    vd.layouts[0].stride = offset;
    return vd;
}

// Same options as metal_backend.mm (NewMslCompileOptions): IEEE-safe maths, no fma fusion.
MTLCompileOptions* SafeMathCompileOptions() {
    MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
    if (@available(macOS 15.0, *)) {
        opts.mathMode = MTLMathModeSafe;
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
    }
    return opts;
}

bool LegacyRequested() {
    const char* env = std::getenv("MACKY_GPU_LEGACY");
    return env && std::strcmp(env, "1") == 0;
}

// Prepare() input with invalid entries reported and duplicates dropped.
struct DedupedInput {
    std::vector<const AotShaderEntry*> shaders;
    std::unordered_map<std::string, size_t> shader_index;
    std::vector<const AotPipelineEntry*> pipelines;
};

template <typename Fail>
DedupedInput Dedupe(const std::vector<AotShaderEntry>& shaders_in, const std::vector<AotPipelineEntry>& pipelines_in,
                    Fail fail) {
    DedupedInput in;
    for (const AotShaderEntry& s : shaders_in) {
        if (s.hash_hex.empty() || !SafeField(s.hash_hex) || !SafeField(s.entry_point)) {
            fail("invalid shader hash/entry point '" + s.hash_hex + "'");
            continue;
        }
        if (in.shader_index.emplace(s.hash_hex, in.shaders.size()).second) in.shaders.push_back(&s);
    }
    std::unordered_set<std::string> pipeline_keys;
    for (const AotPipelineEntry& p : pipelines_in) {
        if (pipeline_keys.insert(p.Key()).second) in.pipelines.push_back(&p);
    }
    return in;
}

// tmp in the same directory, F_FULLFSYNC (fsync alone leaves the data in the drive cache), then
// rename: a crash leaves the old archive or the new one, never half (as gpu_metal4.mm,
// GpuCompiler::SerializeArchive).
bool FullSyncAndRename(const std::string& tmp, const std::string& path, std::string& error) {
    const int fd = ::open(tmp.c_str(), O_RDONLY);
    const bool synced = fd >= 0 && ::fcntl(fd, F_FULLFSYNC) == 0;
    if (fd >= 0) ::close(fd);
    if (!synced) {
        error = "F_FULLFSYNC " + tmp + ": " + std::strerror(errno);
        return false;
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        error = "rename " + tmp + " -> " + path + ": " + std::strerror(errno);
        return false;
    }
    return true;
}

// "archive <size> <fnv1a64 hex>" of the file at path, or "archive none" when it does not exist
// (or cannot be read: then it never matches a stamp written after a successful serialize).
std::string ArchiveStamp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "archive none";
    uint64_t h = 0xcbf29ce484222325ull;
    uint64_t size = 0;
    char buf[1 << 16];
    while (in) {
        in.read(buf, sizeof(buf));
        const std::streamsize n = in.gcount();
        for (std::streamsize i = 0; i < n; ++i) {
            h ^= static_cast<uint8_t>(buf[i]);
            h *= 0x100000001b3ull;
        }
        size += static_cast<uint64_t>(n);
    }
    if (in.bad()) return "archive unreadable";
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(h));
    return "archive " + std::to_string(size) + " " + hex;
}

// ---- Metal 4 backend -----------------------------------------------------------------------
//
// One MTL4Compiler whose MTL4PipelineDataSetSerializer (CaptureBinaries) records every
// pipeline it builds; serializeAsArchiveAndFlushToURL writes them as an MTL4Archive. The
// previous archive, when trusted, is a lookupArchives entry of the compile tasks, so pipelines
// it already holds come back without a backend compile and are captured again: the new archive
// is complete even though the serializer starts empty in every process.
// Depth-only pipelines are built by a second compiler without serializer: the legacy archive
// broke on them (see the MTLBinaryArchive path below) and they compile again at runtime anyway.

API_AVAILABLE(macos(26.0))
MTL4RenderPipelineDescriptor* BuildMetal4Descriptor(const AotPipelineEntry& p, id<MTLLibrary> vs_lib, id<MTLFunction> vs,
                                                    id<MTLLibrary> ps_lib, id<MTLFunction> ps) {
    MTL4RenderPipelineDescriptor* pd = [MTL4RenderPipelineDescriptor new];
    MTL4LibraryFunctionDescriptor* vfd = [MTL4LibraryFunctionDescriptor new];
    vfd.library = vs_lib;
    vfd.name = vs.name;
    pd.vertexFunctionDescriptor = vfd;
    if (ps) {
        MTL4LibraryFunctionDescriptor* ffd = [MTL4LibraryFunctionDescriptor new];
        ffd.library = ps_lib;
        ffd.name = ps.name;
        pd.fragmentFunctionDescriptor = ffd;
    }
    pd.vertexDescriptor = PackedVertexDescriptor(vs);
    pd.rasterSampleCount = std::max<uint32_t>(1, p.sample_count);
    const auto color = static_cast<MTLPixelFormat>(p.color_format);
    MTL4RenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[0];
    ca.pixelFormat = color;
    if (color != MTLPixelFormatInvalid && p.blend_enabled) {
        ca.blendingState = MTL4BlendStateEnabled;
        ca.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        ca.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        ca.rgbBlendOperation = MTLBlendOperationAdd;
        ca.sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        ca.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        ca.alphaBlendOperation = MTLBlendOperationAdd;
    } else {
        ca.blendingState = MTL4BlendStateDisabled;
    }
    // Metal 4 pipelines take depth/stencil formats from the render pass (gpu_metal4.mm), so
    // depth_stencil_format only takes part in Key().
    return pd;
}

template <typename Fail>
API_AVAILABLE(macos(26.0))
void PrepareMetal4(id<MTLDevice> device, const std::string& fingerprint, const DedupedInput& in,
                   const std::string& cache_dir, const AotProgressCallback& on_progress, std::mutex& mu,
                   AotResult& res, Fail fail) {
    res.metal4 = true;
    const std::string archive_path = cache_dir + "/" + ShaderAotPreparer::kMetal4ArchiveName;
    const std::string prepared_path = cache_dir + "/" + ShaderAotPreparer::kMetal4PreparedName;
    std::error_code ec;

    // The manifest fingerprint also carries the size and FNV-1a of the archive it describes.
    // -[MTLDevice newArchiveWithURL:error:] does not fail cleanly on a damaged file: one that
    // lacks the fat-binary header (0xCBFEBABE) crashes inside Metal with EXC_BAD_ACCESS in
    // objc realizeClassWithoutSwift (macOS 27.2, reproduced with a 7-byte "garbage" file; a
    // truncated archive with its header does return an NSError). So a file that does not match
    // byte for byte what this module wrote is never handed to Metal.
    auto stamp = [&] { return fingerprint + " | " + ArchiveStamp(archive_path); };

    // ---- Existing cache: trusted only if prepared_mtl4.tsv matches this device/OS and the
    // archive bytes, and Metal opens the archive. Anything else is discarded and rebuilt.
    AotManifest prepared;
    id<MTL4Archive> old_archive = nil;
    bool trusted = prepared.Load(prepared_path) && prepared.fingerprint == stamp();
    if (trusted && std::filesystem::exists(archive_path, ec)) {
        NSError* err = nil;
        old_archive = [device newArchiveWithURL:[NSURL fileURLWithPath:@(archive_path.c_str())] error:&err];
        trusted = old_archive != nil;
    }
    if (!trusted) {
        prepared = AotManifest{};
        std::filesystem::remove(archive_path, ec);
        std::filesystem::remove(prepared_path, ec);
    }

    // ---- Plan. Nothing new: no compiler work and the archive is left untouched. A new pipeline:
    // the archive is rewritten with every listed pipeline (cached ones come from old_archive).
    const auto& shaders = in.shaders;
    const auto& pipelines = in.pipelines;
    const bool rewrite = std::any_of(pipelines.begin(), pipelines.end(),
                                     [&](const AotPipelineEntry* p) { return !prepared.HasPipeline(*p); });
    std::vector<bool> shader_needed(shaders.size(), false);
    for (size_t i = 0; i < shaders.size(); ++i) shader_needed[i] = !prepared.HasShader(shaders[i]->hash_hex);
    std::vector<bool> pipe_was_cached(pipelines.size(), false);
    for (size_t k = 0; k < pipelines.size(); ++k) {
        pipe_was_cached[k] = prepared.HasPipeline(*pipelines[k]);
        if (!rewrite) continue;
        for (const std::string* h : {&pipelines[k]->vs_hash, &pipelines[k]->ps_hash}) {
            auto it = in.shader_index.find(*h);
            if (it != in.shader_index.end()) shader_needed[it->second] = true;
        }
    }

    const size_t total = shaders.size() + pipelines.size();
    size_t done = 0;
    auto progress = [&](const std::string& label) { // call with mu held
        ++done;
        if (on_progress) on_progress(done, total, label);
    };
    std::vector<size_t> shader_todo;
    {
        std::lock_guard<std::mutex> lock(mu);
        for (size_t i = 0; i < shaders.size(); ++i) {
            if (shader_needed[i]) {
                shader_todo.push_back(i);
            } else {
                ++res.shaders_cached;
                progress("shader " + shaders[i]->hash_hex + " (cached)");
            }
        }
        for (size_t k = 0; k < pipelines.size(); ++k) {
            if (!pipe_was_cached[k]) continue;
            ++res.pipelines_cached;
            if (!rewrite) progress("pipeline " + pipelines[k]->Key() + " (cached)");
        }
    }
    if (!rewrite && shader_todo.empty()) {
        if (std::filesystem::exists(archive_path, ec)) res.archive_path = archive_path;
        return;
    }

    // ---- Compilers.
    NSError* err = nil;
    MTL4PipelineDataSetSerializerDescriptor* sd = [MTL4PipelineDataSetSerializerDescriptor new];
    sd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
    id<MTL4PipelineDataSetSerializer> serializer = [device newPipelineDataSetSerializerWithDescriptor:sd];
    MTL4CompilerDescriptor* cd = [MTL4CompilerDescriptor new];
    cd.label = @"macky.aot.compiler";
    cd.pipelineDataSetSerializer = serializer;
    id<MTL4Compiler> compiler = serializer ? [device newCompilerWithDescriptor:cd error:&err] : nil;
    MTL4CompilerDescriptor* cd_plain = [MTL4CompilerDescriptor new];
    cd_plain.label = @"macky.aot.compiler.depth_only";
    id<MTL4Compiler> plain = compiler ? [device newCompilerWithDescriptor:cd_plain error:&err] : nil;
    if (!serializer || !compiler || !plain) {
        std::lock_guard<std::mutex> lock(mu);
        fail("cannot create MTL4Compiler: " + NsError(err, serializer ? "unknown" : "no pipeline serializer"));
        return;
    }
    MTL4CompilerTaskOptions* task_options = [MTL4CompilerTaskOptions new];
    if (old_archive) task_options.lookupArchives = @[ old_archive ];
    MTLCompileOptions* compile_options = SafeMathCompileOptions();

    // ---- Shader libraries, in parallel (MTL4Compiler is thread-safe).
    std::vector<id<MTLLibrary>> libraries(shaders.size(), nil);
    std::vector<id<MTLFunction>> functions(shaders.size(), nil);
    ParallelFor(shader_todo.size(), [&](size_t k) {
        const size_t i = shader_todo[k];
        const AotShaderEntry& s = *shaders[i];
        MTL4LibraryDescriptor* ld = [MTL4LibraryDescriptor new];
        ld.source = [[NSString alloc] initWithBytes:s.msl_source.data()
                                             length:s.msl_source.size()
                                           encoding:NSUTF8StringEncoding];
        ld.options = compile_options;
        ld.name = [NSString stringWithFormat:@"macky.aot.%s", s.hash_hex.c_str()];
        NSError* lerr = nil;
        id<MTLLibrary> lib = ld.source ? [compiler newLibraryWithDescriptor:ld error:&lerr] : nil;
        id<MTLFunction> fn = lib ? [lib newFunctionWithName:@(s.entry_point.c_str())] : nil;
        std::lock_guard<std::mutex> lock(mu);
        if (fn) {
            libraries[i] = lib;
            functions[i] = fn;
            ++res.shaders_compiled;
            prepared.AddShader(s);
        } else {
            fail("shader " + s.hash_hex + ": " +
                 (lib ? "entry point '" + s.entry_point + "' not found" : NsError(lerr, "compile failed")));
        }
        progress("shader " + s.hash_hex);
    });
    if (!rewrite) { // only new shaders: validated and recorded, the archive does not change
        prepared.fingerprint = stamp();
        if (!prepared.Save(prepared_path)) fail("cannot write " + prepared_path);
        if (std::filesystem::exists(archive_path, ec)) res.archive_path = archive_path;
        return;
    }

    // ---- Render pipelines, in parallel. The new archive holds exactly what compiles now.
    prepared.pipelines.clear();
    std::vector<MTL4RenderPipelineDescriptor*> archived_desc(pipelines.size(), nil);
    size_t archived = 0;
    ParallelFor(pipelines.size(), [&](size_t k) {
        const AotPipelineEntry& p = *pipelines[k];
        auto idx = [&](const std::string& h) -> long {
            auto it = in.shader_index.find(h);
            return it == in.shader_index.end() ? -1 : static_cast<long>(it->second);
        };
        const long vi = idx(p.vs_hash);
        const long pi = p.ps_hash.empty() ? -1 : idx(p.ps_hash);
        id<MTLFunction> vs = vi >= 0 ? functions[vi] : nil;
        id<MTLFunction> ps = pi >= 0 ? functions[pi] : nil;
        std::string problem;
        if (!vs || vs.functionType != MTLFunctionTypeVertex) {
            problem = "vertex shader " + p.vs_hash + " missing, failed or not a vertex function";
        } else if (!p.ps_hash.empty() && (!ps || ps.functionType != MTLFunctionTypeFragment)) {
            problem = "fragment shader " + p.ps_hash + " missing, failed or not a fragment function";
        }
        MTL4RenderPipelineDescriptor* pd =
            problem.empty() ? BuildMetal4Descriptor(p, libraries[vi], vs, pi >= 0 ? libraries[pi] : nil, ps) : nil;
        id<MTLRenderPipelineState> state = nil;
        if (pd) {
            NSError* perr = nil;
            state = [(ps ? compiler : plain) newRenderPipelineStateWithDescriptor:pd
                                                              compilerTaskOptions:task_options
                                                                            error:&perr];
            if (!state) problem = NsError(perr, "pipeline compile failed");
        }
        std::lock_guard<std::mutex> lock(mu);
        if (state) {
            if (!pipe_was_cached[k]) ++res.pipelines_compiled;
            prepared.AddPipeline(p);
            if (ps) {
                archived_desc[k] = pd;
                ++archived;
            }
        } else {
            fail("pipeline " + p.Key() + ": " + problem);
        }
        progress("pipeline " + p.Key() + (pipe_was_cached[k] ? " (cached)" : ""));
    });

    // ---- Persist: archive first, then prepared_mtl4.tsv, so the manifest never claims a
    // pipeline the archive on disk lacks. Nothing archivable: no archive at all.
    bool archive_ok = true;
    if (archived > 0) {
        const std::string tmp = archive_path + ".tmp." + std::to_string(::getpid());
        ::unlink(tmp.c_str());
        NSError* ser_err = nil;
        std::string why;
        if (![serializer serializeAsArchiveAndFlushToURL:[NSURL fileURLWithPath:@(tmp.c_str())] error:&ser_err]) {
            archive_ok = false;
            fail("serialize " + archive_path + ": " + NsError(ser_err, "unknown"));
        } else if (!FullSyncAndRename(tmp, archive_path, why)) {
            archive_ok = false;
            fail(why);
        }
        if (!archive_ok) ::unlink(tmp.c_str());
    } else {
        std::filesystem::remove(archive_path, ec);
    }

    // ---- Check what was written: every archived pipeline must come back from the new file
    // without the compiler, or the manifest would promise a hit that never happens.
    if (archive_ok && archived > 0) {
        NSError* open_err = nil;
        id<MTL4Archive> written = [device newArchiveWithURL:[NSURL fileURLWithPath:@(archive_path.c_str())]
                                                      error:&open_err];
        if (!written) {
            archive_ok = false;
            fail("reopen " + archive_path + ": " + NsError(open_err, "unknown"));
        } else {
            for (size_t k = 0; k < pipelines.size(); ++k) {
                if (!archived_desc[k]) continue;
                NSError* look_err = nil;
                if (![written newRenderPipelineStateWithDescriptor:archived_desc[k] error:&look_err]) {
                    archive_ok = false;
                    fail("pipeline " + pipelines[k]->Key() + " missing from " + archive_path + ": " +
                         NsError(look_err, "lookup failed"));
                }
            }
        }
        if (!archive_ok) std::filesystem::remove(archive_path, ec);
    }
    if (archive_ok) {
        prepared.fingerprint = stamp(); // the archive now on disk
        if (!prepared.Save(prepared_path)) fail("cannot write " + prepared_path);
    } else {
        std::filesystem::remove(prepared_path, ec); // next run starts over
    }
    if (std::filesystem::exists(archive_path, ec)) res.archive_path = archive_path;
}

} // namespace

// ---- AotPipelineEntry / AotManifest --------------------------------------------------------

std::string AotPipelineEntry::Key() const {
    std::ostringstream s;
    s << vs_hash << '|' << ps_hash << '|' << color_format << '|' << depth_stencil_format << '|'
      << sample_count << '|' << (blend_enabled ? 1 : 0);
    return s.str();
}

void AotManifest::AddShader(const AotShaderEntry& s) {
    if (HasShader(s.hash_hex)) return;
    shaders.push_back({s.hash_hex, s.entry_point});
}

void AotManifest::AddPipeline(const AotPipelineEntry& p) {
    if (!HasPipeline(p)) pipelines.push_back(p);
}

bool AotManifest::HasShader(const std::string& hash_hex) const {
    return std::any_of(shaders.begin(), shaders.end(),
                       [&](const AotManifestShader& s) { return s.hash_hex == hash_hex; });
}

bool AotManifest::HasPipeline(const AotPipelineEntry& p) const {
    const std::string key = p.Key();
    return std::any_of(pipelines.begin(), pipelines.end(),
                       [&](const AotPipelineEntry& q) { return q.Key() == key; });
}

// Format (one record per line, tab separated):
//   # macky-aot-manifest\t<format>
//   F\t<fingerprint>                                   (optional, local manifests only)
//   S\t<hash_hex>\t<entry_point>
//   P\t<vs_hash>\t<ps_hash>\t<color>\t<depth_stencil>\t<samples>\t<blend 0|1>
bool AotManifest::Save(const std::string& path) const {
    std::ostringstream out;
    out << kManifestHeader << '\t' << kFormat << '\n';
    if (!fingerprint.empty()) {
        if (!SafeField(fingerprint)) return false;
        out << "F\t" << fingerprint << '\n';
    }
    for (const AotManifestShader& s : shaders) {
        if (!SafeField(s.hash_hex) || !SafeField(s.entry_point)) return false;
        out << "S\t" << s.hash_hex << '\t' << s.entry_point << '\n';
    }
    for (const AotPipelineEntry& p : pipelines) {
        if (!SafeField(p.vs_hash) || !SafeField(p.ps_hash)) return false;
        out << "P\t" << p.vs_hash << '\t' << p.ps_hash << '\t' << p.color_format << '\t'
            << p.depth_stencil_format << '\t' << p.sample_count << '\t' << (p.blend_enabled ? 1 : 0) << '\n';
    }
    std::error_code ec;
    const std::filesystem::path parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    return WriteFileAtomic(path, out.str());
}

bool AotManifest::Load(const std::string& path) {
    *this = AotManifest{};
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    if (!std::getline(in, line)) return false;
    {
        const std::vector<std::string> h = SplitTabs(line);
        uint32_t fmt = 0;
        if (h.size() != 2 || h[0] != kManifestHeader || !ParseU32(h[1], fmt) || fmt != kFormat) return false;
    }
    AotManifest m;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> f = SplitTabs(line);
        if (f[0] == "F" && f.size() == 2) {
            m.fingerprint = f[1];
        } else if (f[0] == "S" && f.size() == 3 && !f[1].empty()) {
            m.shaders.push_back({f[1], f[2]});
        } else if (f[0] == "P" && f.size() == 7 && !f[1].empty()) {
            AotPipelineEntry p;
            p.vs_hash = f[1];
            p.ps_hash = f[2];
            uint32_t blend = 0;
            if (!ParseU32(f[3], p.color_format) || !ParseU32(f[4], p.depth_stencil_format) ||
                !ParseU32(f[5], p.sample_count) || !ParseU32(f[6], blend) || blend > 1) {
                return false;
            }
            p.blend_enabled = blend != 0;
            m.pipelines.push_back(p);
        } else {
            return false;
        }
    }
    *this = std::move(m);
    return true;
}

// ---- ShaderAotPreparer ---------------------------------------------------------------------

struct ShaderAotPreparer::Impl {
    id<MTLDevice> device = nil;
    AotBackend backend = AotBackend::Auto;

    bool Metal4Available() const {
        if (!device) return false;
        if (@available(macOS 26.0, *)) return [device supportsFamily:MTLGPUFamilyMetal4];
        return false;
    }

    AotBackend Resolve() const {
        if (backend == AotBackend::Metal4) return AotBackend::Metal4;
        if (backend == AotBackend::Auto && !LegacyRequested() && Metal4Available()) return AotBackend::Metal4;
        return AotBackend::BinaryArchive;
    }

    // Device + OS: an archive built for another GPU or macOS version is useless (and may be
    // rejected or, worse, silently miss), so prepared.tsv is only trusted when this matches.
    std::string Fingerprint() const {
        NSString* os = [[NSProcessInfo processInfo] operatingSystemVersionString];
        std::string fp = std::string(device.name.UTF8String) + " | " + os.UTF8String + " | aot" +
                         std::to_string(AotManifest::kFormat);
        std::replace(fp.begin(), fp.end(), '\t', ' ');
        std::replace(fp.begin(), fp.end(), '\n', ' ');
        return fp;
    }

    // Defaults for state AotPipelineEntry does not carry yet (open, see shader_aot.hpp):
    // vertex layout packed from the function's own stage_in attributes in buffer 0, write mask
    // all, and with blend on the classic SRCALPHA / INVSRCALPHA add.
    MTLRenderPipelineDescriptor* BuildDescriptor(const AotPipelineEntry& p, id<MTLFunction> vs, id<MTLFunction> ps) {
        MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.vertexFunction = vs;
        pd.fragmentFunction = ps;
        pd.rasterSampleCount = std::max<uint32_t>(1, p.sample_count);

        if (MTLVertexDescriptor* vd = PackedVertexDescriptor(vs)) pd.vertexDescriptor = vd;

        const auto color = static_cast<MTLPixelFormat>(p.color_format);
        MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[0];
        ca.pixelFormat = color;
        if (color != MTLPixelFormatInvalid && p.blend_enabled) {
            ca.blendingEnabled = YES;
            ca.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            ca.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            ca.rgbBlendOperation = MTLBlendOperationAdd;
            ca.sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha;
            ca.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            ca.alphaBlendOperation = MTLBlendOperationAdd;
        }
        const auto ds = static_cast<MTLPixelFormat>(p.depth_stencil_format);
        if (HasDepth(ds)) pd.depthAttachmentPixelFormat = ds;
        if (HasStencil(ds)) pd.stencilAttachmentPixelFormat = ds;
        return pd;
    }
};

ShaderAotPreparer::ShaderAotPreparer() : impl_(std::make_unique<Impl>()) {
    impl_->device = MTLCreateSystemDefaultDevice();
}

ShaderAotPreparer::~ShaderAotPreparer() = default;

bool ShaderAotPreparer::Available() const { return impl_->device != nil; }

void ShaderAotPreparer::SetBackend(AotBackend backend) { impl_->backend = backend; }

AotBackend ShaderAotPreparer::ResolvedBackend() const { return impl_->Resolve(); }

AotResult ShaderAotPreparer::Prepare(const std::vector<AotShaderEntry>& shaders_in,
                                     const std::vector<AotPipelineEntry>& pipelines_in,
                                     const std::string& cache_dir,
                                     AotProgressCallback on_progress) {
    AotResult res;
    std::mutex mu; // guards res, prepared, archive adds, progress
    auto fail = [&](const std::string& msg) {
        ++res.errors;
        res.error_messages.push_back(msg);
    };

    @autoreleasepool {
        id<MTLDevice> device = impl_->device;
        if (!device) {
            fail("no Metal device");
            return res;
        }
        std::error_code ec;
        std::filesystem::create_directories(cache_dir, ec);
        if (ec) {
            fail("cannot create " + cache_dir + ": " + ec.message());
            return res;
        }
        const DedupedInput in = Dedupe(shaders_in, pipelines_in, fail);

        if (impl_->Resolve() == AotBackend::Metal4) {
            if (@available(macOS 26.0, *)) {
                if (impl_->Metal4Available()) {
                    PrepareMetal4(device, impl_->Fingerprint() + " | mtl4", in, cache_dir, on_progress, mu, res, fail);
                    return res;
                }
            }
            fail("Metal 4 unavailable (needs macOS 26 and an MTLGPUFamilyMetal4 device)");
            return res;
        }

        // ---- MTLBinaryArchive (macOS < 26 or MACKY_GPU_LEGACY=1).
        const std::string archive_path = cache_dir + "/" + kArchiveName;
        const std::string prepared_path = cache_dir + "/" + kPreparedName;
        const std::string fingerprint = impl_->Fingerprint();

        // ---- Existing cache: trusted only if prepared.tsv matches this device/OS and Metal
        // accepts the archive. Anything else is discarded and rebuilt from scratch.
        AotManifest prepared;
        id<MTLBinaryArchive> archive = nil;
        MTLBinaryArchiveDescriptor* ad = [[MTLBinaryArchiveDescriptor alloc] init];
        NSError* error = nil;
        if (prepared.Load(prepared_path) && prepared.fingerprint == fingerprint &&
            std::filesystem::exists(archive_path, ec)) {
            ad.url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:archive_path.c_str()]];
            archive = [device newBinaryArchiveWithDescriptor:ad error:&error];
        }
        if (!archive) {
            prepared = AotManifest{};
            std::filesystem::remove(archive_path, ec);
            std::filesystem::remove(prepared_path, ec);
            ad.url = nil;
            error = nil;
            archive = [device newBinaryArchiveWithDescriptor:ad error:&error];
            if (!archive) {
                fail("cannot create MTLBinaryArchive: " + NsError(error, "unknown"));
                return res;
            }
        }
        prepared.fingerprint = fingerprint;

        const std::vector<const AotShaderEntry*>& shaders = in.shaders;
        const std::unordered_map<std::string, size_t>& shader_index = in.shader_index;
        const std::vector<const AotPipelineEntry*>& pipelines = in.pipelines;

        // ---- What is missing: pipelines not in prepared.tsv, and every shader not in it or
        // needed to build one of those pipelines (a pipeline needs live MTLFunctions).
        std::vector<const AotPipelineEntry*> pipe_todo;
        std::vector<bool> shader_needed(shaders.size(), false);
        for (size_t i = 0; i < shaders.size(); ++i) shader_needed[i] = !prepared.HasShader(shaders[i]->hash_hex);
        size_t pipes_cached = 0;
        for (const AotPipelineEntry* p : pipelines) {
            if (prepared.HasPipeline(*p)) {
                ++pipes_cached;
                continue;
            }
            pipe_todo.push_back(p);
            for (const std::string* h : {&p->vs_hash, &p->ps_hash}) {
                auto it = shader_index.find(*h);
                if (it != shader_index.end()) shader_needed[it->second] = true;
            }
        }

        const size_t total = shaders.size() + pipelines.size();
        size_t done = 0;
        auto progress = [&](const std::string& label) { // call with mu held
            ++done;
            if (on_progress) on_progress(done, total, label);
        };

        std::vector<size_t> shader_todo;
        {
            std::lock_guard<std::mutex> lock(mu);
            for (size_t i = 0; i < shaders.size(); ++i) {
                if (shader_needed[i]) {
                    shader_todo.push_back(i);
                } else {
                    ++res.shaders_cached;
                    progress("shader " + shaders[i]->hash_hex + " (cached)");
                }
            }
            for (const AotPipelineEntry* p : pipelines) {
                if (prepared.HasPipeline(*p)) progress("pipeline " + p->Key() + " (cached)");
            }
            res.pipelines_cached = pipes_cached;
        }

        // ---- Shader libraries, in parallel (MTLDevice compile calls are thread-safe).
        std::vector<id<MTLFunction>> functions(shaders.size(), nil);
        ParallelFor(shader_todo.size(), [&](size_t k) {
            const size_t i = shader_todo[k];
            const AotShaderEntry& s = *shaders[i];
            MTLCompileOptions* opts = SafeMathCompileOptions();
            NSError* err = nil;
            id<MTLLibrary> lib = [device newLibraryWithSource:[NSString stringWithUTF8String:s.msl_source.c_str()]
                                                      options:opts
                                                        error:&err];
            id<MTLFunction> fn =
                lib ? [lib newFunctionWithName:[NSString stringWithUTF8String:s.entry_point.c_str()]] : nil;
            std::lock_guard<std::mutex> lock(mu);
            if (fn) {
                functions[i] = fn;
                ++res.shaders_compiled;
                prepared.AddShader(s);
            } else {
                fail("shader " + s.hash_hex + ": " +
                     (lib ? "entry point '" + s.entry_point + "' not found" : NsError(err, "compile failed")));
            }
            progress("shader " + s.hash_hex);
        });

        // ---- Render pipelines, in parallel; archive adds serialized under mu.
        size_t archived = 0;
        ParallelFor(pipe_todo.size(), [&](size_t k) {
            const AotPipelineEntry& p = *pipe_todo[k];
            auto fn_for = [&](const std::string& h) -> id<MTLFunction> {
                auto it = shader_index.find(h);
                return it == shader_index.end() ? nil : functions[it->second];
            };
            id<MTLFunction> vs = fn_for(p.vs_hash);
            id<MTLFunction> ps = p.ps_hash.empty() ? nil : fn_for(p.ps_hash);
            std::string problem;
            if (!vs || vs.functionType != MTLFunctionTypeVertex) {
                problem = "vertex shader " + p.vs_hash + " missing, failed or not a vertex function";
            } else if (!p.ps_hash.empty() && (!ps || ps.functionType != MTLFunctionTypeFragment)) {
                problem = "fragment shader " + p.ps_hash + " missing, failed or not a fragment function";
            }
            MTLRenderPipelineDescriptor* pd = problem.empty() ? impl_->BuildDescriptor(p, vs, ps) : nil;
            id<MTLRenderPipelineState> state = nil;
            if (pd) {
                NSError* err = nil;
                state = [device newRenderPipelineStateWithDescriptor:pd error:&err];
                if (!state) problem = NsError(err, "pipeline compile failed");
            }
            std::lock_guard<std::mutex> lock(mu);
            if (state) {
                ++res.pipelines_compiled;
                // Only vertex+fragment pipelines go into the archive: a depth-only descriptor
                // is accepted by the add but breaks the whole serialize (metal_backend.mm,
                // AddToArchive, Sims 2 live log). Those still compiled; they are recorded so
                // they are not retried, and compile again at runtime.
                if (ps) {
                    NSError* add_err = nil;
                    if ([archive addRenderPipelineFunctionsWithDescriptor:pd error:&add_err]) {
                        ++archived;
                        prepared.AddPipeline(p);
                    } else {
                        fail("pipeline " + p.Key() + " not archived: " + NsError(add_err, "unknown"));
                    }
                } else {
                    prepared.AddPipeline(p);
                }
            } else {
                fail("pipeline " + p.Key() + ": " + problem);
            }
            progress("pipeline " + p.Key());
        });

        // ---- Persist: archive first, then prepared.tsv, so prepared.tsv never claims a
        // pipeline the archive on disk lacks. Never an empty serialize ("Nothing to serialize").
        bool archive_ok = true;
        if (archived > 0) {
            const std::string tmp = archive_path + ".tmp." + std::to_string(::getpid());
            ::unlink(tmp.c_str());
            NSError* ser_err = nil;
            if ([archive serializeToURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp.c_str()]]
                                  error:&ser_err]) {
                FsyncPath(tmp);
                if (::rename(tmp.c_str(), archive_path.c_str()) != 0) {
                    archive_ok = false;
                    fail("rename " + tmp + " -> " + archive_path + ": " + std::strerror(errno));
                }
            } else {
                archive_ok = false;
                fail("serialize " + archive_path + ": " + NsError(ser_err, "unknown"));
            }
            if (!archive_ok) ::unlink(tmp.c_str());
        }
        if (archive_ok && !prepared.Save(prepared_path)) fail("cannot write " + prepared_path);
        if (std::filesystem::exists(archive_path, ec)) res.archive_path = archive_path;
    }
    return res;
}

} // namespace macky

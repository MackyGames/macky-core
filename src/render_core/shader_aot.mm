// "Preparando shaders": AOT compile into write-once MTL4Archive (Metal 4, macOS 26+) or
// MTLBinaryArchive (legacy) segment files with a .keys index (see include/macky/shader_aot.hpp).
// Objective-C++ with ARC (-fobjc-arc), like metal_backend.mm. Built without
// -mmacosx-version-min=26.0: every Metal 4 symbol stays behind API_AVAILABLE / @available.

#include "macky/shader_aot.hpp"
#include "macky/shader_prep.hpp"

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

// ---- Metal 4 descriptors ------------------------------------------------------------------
//
// Metal 4 pipelines take depth/stencil formats from the render pass (gpu_metal4.mm), so
// depth_stencil_format only takes part in Key().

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

// ---- MTLBinaryArchive descriptors ----------------------------------------------------------
//
// Defaults for state AotPipelineEntry does not carry yet (open, see shader_aot.hpp):
// vertex layout packed from the function's own stage_in attributes in buffer 0, write mask
// all, and with blend on the classic SRCALPHA / INVSRCALPHA add.
MTLRenderPipelineDescriptor* BuildLegacyDescriptor(const AotPipelineEntry& p, id<MTLFunction> vs, id<MTLFunction> ps) {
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

// tmp in the same directory, F_FULLFSYNC (fsync alone leaves the data in the drive cache), then
// rename: a crash leaves no segment or a whole one, never half (as gpu_metal4.mm,
// GpuCompiler::SerializeArchive).
bool FullSyncAndRename(const std::string& tmp, const std::string& path, std::string& error) {
    const int fd = ::open(tmp.c_str(), O_RDONLY);
    const bool synced = fd >= 0 && ::fcntl(fd, F_FULLFSYNC) == 0;
    if (fd >= 0) ::close(fd);
    if (!synced) {
        error = "F_FULLFSYNC failed: " + std::string(std::strerror(errno));
        return false;
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        error = "rename failed: " + std::string(std::strerror(errno));
        return false;
    }
    return true;
}

// Header of a Metal fat binary (what both MTL4Archive and MTLBinaryArchive serialize to). A file
// that is not one crashes -[MTLDevice newArchiveWithURL:] / newBinaryArchiveWithDescriptor: with
// EXC_BAD_ACCESS inside Metal (macOS 27.2, reproduced with a 7-byte "garbage" file), so it never
// gets that far. Same check as metal_backend.mm (ArchiveFileOk).
bool ArchiveFileOk(const std::string& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const uint64_t size = static_cast<uint64_t>(f.tellg());
    unsigned char hdr[8];
    f.seekg(0);
    if (size < 28 || !f.read(reinterpret_cast<char*>(hdr), 8)) return false;
    const uint32_t magic = (hdr[0] << 24) | (hdr[1] << 16) | (hdr[2] << 8) | hdr[3];
    const uint32_t narch = (hdr[4] << 24) | (hdr[5] << 16) | (hdr[6] << 8) | hdr[7];
    const bool wide = magic == 0xCAFEBABFu;
    if ((magic != 0xCBFEBABEu && magic != 0xCAFEBABEu && !wide) || narch == 0 || narch > 8) return false;
    const uint32_t entry = wide ? 32u : 20u;
    for (uint32_t i = 0; i < narch; ++i) {
        unsigned char a[32];
        if (!f.read(reinterpret_cast<char*>(a), entry)) return false;
        auto be = [&a](int o) {
            return (static_cast<uint64_t>(a[o]) << 24) | (static_cast<uint64_t>(a[o + 1]) << 16) |
                   (static_cast<uint64_t>(a[o + 2]) << 8) | a[o + 3];
        };
        const uint64_t off = wide ? ((be(8) << 32) | be(12)) : be(8);
        const uint64_t len = wide ? ((be(16) << 32) | be(20)) : be(12);
        if (off + len > size || len == 0) return false;
    }
    return true;
}

bool EndsWith(const std::string& s, const char* suf) {
    const size_t l = std::strlen(suf);
    return s.size() >= l && s.compare(s.size() - l, l, suf) == 0;
}

// ---- Segment store --------------------------------------------------------------------------
//
// One backend folder: write-once segment files, each with its .keys index (stamp line, then one
// AotPipelineEntry::Key() per line), plus validated.keys. The design of metal_backend.mm's
// "Pipeline archive store" (NX2Apple: small archives with a .keys index, a lookup asks only the
// file that holds the pipeline), applied to the AOT step.
struct Segment {
    std::string path;
    std::vector<std::string> keys;
    uint64_t size = 0;
    std::filesystem::file_time_type mtime;
    bool used = false, dead = false;
};

class SegmentStore {
public:
    SegmentStore(std::string dir, std::string ext, std::string stamp)
        : dir_(std::move(dir)), ext_(std::move(ext)), stamp_(std::move(stamp)) {}

    void Load() {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::create_directories(dir_, ec);
        std::vector<std::string> names;
        for (const auto& e : fs::directory_iterator(dir_, ec)) names.push_back(e.path().filename().string());
        std::sort(names.begin(), names.end());
        for (const std::string& n : names) {
            const std::string path = dir_ + "/" + n;
            if (n == "validated.keys" || n == "negative.tsv" || n == "guard") continue;
            if (EndsWith(n, ".keys")) {
                if (!fs::exists(path.substr(0, path.size() - 5), ec)) fs::remove(path, ec); // index without a file
                continue;
            }
            if (!EndsWith(n, ext_.c_str())) { // .tmp leftovers of a crash mid-write, strangers
                if (!fs::is_directory(path, ec)) fs::remove(path, ec);
                continue;
            }
            Segment seg;
            seg.path = path;
            std::ifstream idx(path + ".keys");
            std::string line;
            bool ok = idx && std::getline(idx, line) && line == stamp_;
            while (ok && std::getline(idx, line)) {
                if (!line.empty()) seg.keys.push_back(line);
            }
            if (ok && seg.keys.empty()) ok = false;
            if (ok && !ArchiveFileOk(path)) ok = false;
            if (!ok) { // another OS build / GPU / translator, damaged index or file: gone, rebuilt from the list
                fs::remove(path, ec);
                fs::remove(path + ".keys", ec);
                ++discarded;
                continue;
            }
            seg.size = fs::file_size(path, ec);
            seg.mtime = fs::last_write_time(path, ec);
            seq_ = std::max(seq_, static_cast<uint32_t>(std::strtoul(n.c_str(), nullptr, 10)) + 1u);
            const size_t at = segs_.size();
            for (const std::string& k : seg.keys) where_[k] = at; // the newest file wins a duplicate
            segs_.push_back(std::move(seg));
        }
        // validated.keys: same stamp, else started over.
        std::ifstream v(dir_ + "/validated.keys");
        std::string line;
        if (v && std::getline(v, line) && line == stamp_) {
            while (std::getline(v, line)) {
                if (line.size() > 2 && line[1] == '\t' && line[0] == 'S') ok_shaders_.insert(line.substr(2));
                else if (line.size() > 2 && line[1] == '\t' && line[0] == 'P') ok_pipes_.insert(line.substr(2));
            }
        } else {
            prep::WriteFileAtomic(dir_ + "/validated.keys", stamp_ + "\n");
        }
    }

    bool HoldsPipeline(const std::string& key) const { return where_.count(key) || ok_pipes_.count(key); }
    bool ShaderValidated(const std::string& hash) const { return ok_shaders_.count(hash) != 0; }
    void MarkUsed(const std::string& key) {
        auto it = where_.find(key);
        if (it != where_.end()) segs_[it->second].used = true;
    }

    // Appends "S\t<hash>" / "P\t<key>" lines in one O_APPEND write.
    void AppendValidated(const std::vector<std::string>& shaders, const std::vector<std::string>& pipes) {
        std::string text;
        for (const std::string& s : shaders) { if (ok_shaders_.insert(s).second) text += "S\t" + s + "\n"; }
        for (const std::string& p : pipes) { if (ok_pipes_.insert(p).second) text += "P\t" + p + "\n"; }
        if (text.empty()) return;
        const int fd = ::open((dir_ + "/validated.keys").c_str(), O_WRONLY | O_APPEND | O_CREAT, 0644);
        if (fd < 0) return;
        (void)::write(fd, text.data(), text.size());
        ::close(fd);
    }

    // The next segment's path and its tmp. Commit() after the caller serialized into tmp.
    std::string NextPath(size_t count) {
        char name[48];
        std::snprintf(name, sizeof(name), "%05u-%zu", seq_++, count);
        return dir_ + "/" + name + ext_;
    }

    // tmp holds a serialized, verified archive: rename it into place, then write its index.
    bool Commit(const std::string& tmp, const std::string& path, const std::vector<std::string>& keys, std::string& error) {
        if (!FullSyncAndRename(tmp, path, error)) return false;
        std::string index = stamp_ + "\n";
        for (const std::string& k : keys) index += k + "\n";
        if (!prep::WriteFileAtomic(path + ".keys", index)) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            error = "cannot write the index";
            return false;
        }
        Segment seg;
        seg.path = path;
        seg.keys = keys;
        std::error_code ec;
        seg.size = std::filesystem::file_size(path, ec);
        seg.mtime = std::filesystem::file_time_type::clock::now();
        seg.used = true;
        const size_t at = segs_.size();
        for (const std::string& k : keys) where_[k] = at;
        segs_.push_back(std::move(seg));
        return true;
    }

    // Segments this Prepare used are touched; the others go once too old, then oldest first while
    // the folder is over the size cap. Returns how many were removed.
    size_t Prune(const AotPruneOptions& opt) {
        namespace fs = std::filesystem;
        const auto now = fs::file_time_type::clock::now();
        std::error_code ec;
        uint64_t total = 0;
        std::vector<size_t> unused;
        for (size_t i = 0; i < segs_.size(); ++i) {
            Segment& s = segs_[i];
            if (s.dead) continue;
            total += s.size;
            if (s.used) {
                fs::last_write_time(s.path, now, ec);
                s.mtime = now;
            } else {
                unused.push_back(i);
            }
        }
        std::sort(unused.begin(), unused.end(), [&](size_t a, size_t b) { return segs_[a].mtime < segs_[b].mtime; });
        size_t removed = 0;
        for (size_t i : unused) {
            Segment& s = segs_[i];
            const bool too_old = now - s.mtime > opt.max_age;
            if (!too_old && total <= opt.max_bytes) continue;
            fs::remove(s.path, ec);
            fs::remove(s.path + ".keys", ec);
            for (const std::string& k : s.keys) {
                auto it = where_.find(k);
                if (it != where_.end() && it->second == i) where_.erase(it);
            }
            total -= std::min(total, s.size);
            s.dead = true;
            ++removed;
        }
        return removed;
    }

    size_t discarded = 0;

private:
    std::string dir_, ext_, stamp_;
    std::vector<Segment> segs_;
    std::unordered_map<std::string, size_t> where_;
    std::unordered_set<std::string> ok_shaders_, ok_pipes_;
    uint32_t seq_ = 0;
};

// Pre-segment layout (one archive rewritten whole + prepared*.tsv in cache_dir): removed once.
void RemoveOldLayout(const std::string& cache_dir) {
    std::error_code ec;
    for (const char* n : {"pipelines.metallib", "prepared.tsv", "pipelines_mtl4.archive", "prepared_mtl4.tsv"}) {
        std::filesystem::remove(cache_dir + "/" + n, ec);
    }
}

uint64_t Fnv1a64(const std::string& s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c : s) { h ^= c; h *= 0x100000001b3ull; }
    return h;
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
    AotPruneOptions prune;
    uint32_t workers = 0;
    const std::atomic<bool>* cancel = nullptr;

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

    // Backend + macOS build + GPU + translator: a segment of another combination is useless (Metal
    // rejects it or, worse, silently misses), and an AotPipelineEntry names shaders by a hash of
    // the D3D9 program, not of the MSL, so a translator change must start over too.
    std::string Stamp(bool metal4) const {
        std::string s = std::string("# macky-aot-archive 2 ") + (metal4 ? "mtl4" : "legacy") + " | " + prep::OsBuild() +
                        " | " + device.name.UTF8String + " | tr " + prep::D3D9TranslatorIdentity();
        for (char& c : s) if (c == '\t' || c == '\n') c = ' ';
        return s;
    }

    prep::RunOptions Run() const {
        prep::RunOptions o;
        o.workers = workers;
        o.cancel = cancel;
        return o;
    }
};

ShaderAotPreparer::ShaderAotPreparer() : impl_(std::make_unique<Impl>()) {
    impl_->device = MTLCreateSystemDefaultDevice();
}

ShaderAotPreparer::~ShaderAotPreparer() = default;

bool ShaderAotPreparer::Available() const { return impl_->device != nil; }

void ShaderAotPreparer::SetBackend(AotBackend backend) { impl_->backend = backend; }

AotBackend ShaderAotPreparer::ResolvedBackend() const { return impl_->Resolve(); }

void ShaderAotPreparer::SetPruneOptions(const AotPruneOptions& prune) { impl_->prune = prune; }

void ShaderAotPreparer::SetRunOptions(const prep::RunOptions& run) {
    impl_->workers = run.workers;
    impl_->cancel = run.cancel;
}

std::string ShaderAotPreparer::GuardKey(const AotPipelineEntry& p) {
    return prep::Hex64(Fnv1a64(p.Key()));
}

// Plan: pipelines an index (or validated.keys) holds are cached and cost nothing; a crash / timeout
// verdict for this OS build skips a pipeline; the rest compile in parallel, each archivable one in
// a group of kPerFile whose segment is written once after every compile has returned (serializing
// while another thread compiles crashed Metal for NX2Apple and metal_backend.mm). A new segment is
// reopened and every pipeline it should hold is looked up in it before it is committed, so an
// index never promises a hit that does not happen.
AotResult ShaderAotPreparer::Prepare(const std::vector<AotShaderEntry>& shaders_in,
                                     const std::vector<AotPipelineEntry>& pipelines_in,
                                     const std::string& cache_dir,
                                     AotProgressCallback on_progress) {
    AotResult res;
    std::mutex mu; // guards res, progress and the per-item results below
    auto fail = [&](const std::string& msg) { // call with mu held (or before any worker runs)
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
        const bool metal4 = impl_->Resolve() == AotBackend::Metal4;
        if (metal4 && !impl_->Metal4Available()) {
            fail("Metal 4 unavailable (needs macOS 26 and an MTLGPUFamilyMetal4 device)");
            return res;
        }
        bool m4_api = false;
        if (@available(macOS 26.0, *)) m4_api = true;
        if (metal4 && !m4_api) {
            fail("Metal 4 unavailable (needs macOS 26)");
            return res;
        }
        res.metal4 = metal4;
        RemoveOldLayout(cache_dir);
        const std::string dir = cache_dir + "/" + (metal4 ? kMetal4Dir : kLegacyDir);
        SegmentStore store(dir, metal4 ? kMetal4Ext : kLegacyExt, impl_->Stamp(metal4));
        store.Load();
        res.files_discarded = store.discarded;
        res.archive_dir = dir;
        prep::NegativeCache negative;
        negative.Open(dir + "/negative.tsv", prep::D3D9TranslatorIdentity(), metal4 ? "mtl4" : "legacy");
        prep::CompileGuard guard(dir + "/guard", &negative);
        guard.RecoverCrashes();

        const auto& shaders = in.shaders;
        const auto& pipelines = in.pipelines;
        enum class Plan { Cached, Skipped, Todo };
        std::vector<Plan> plan(pipelines.size(), Plan::Todo);
        std::vector<bool> shader_needed(shaders.size(), false);
        for (size_t i = 0; i < shaders.size(); ++i) shader_needed[i] = !store.ShaderValidated(shaders[i]->hash_hex);
        for (size_t k = 0; k < pipelines.size(); ++k) {
            const AotPipelineEntry& p = *pipelines[k];
            if (store.HoldsPipeline(p.Key())) {
                plan[k] = Plan::Cached;
                store.MarkUsed(p.Key());
                continue;
            }
            if (guard.ShouldSkip(GuardKey(p))) {
                plan[k] = Plan::Skipped;
                continue;
            }
            for (const std::string* h : {&p.vs_hash, &p.ps_hash}) {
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
        std::vector<size_t> shader_todo, pipe_todo;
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
                if (plan[k] == Plan::Cached) {
                    ++res.pipelines_cached;
                    progress("pipeline " + pipelines[k]->Key() + " (cached)");
                } else if (plan[k] == Plan::Skipped) {
                    ++res.pipelines_skipped;
                    progress("pipeline " + pipelines[k]->Key() + " (skipped: crash / timeout verdict)");
                } else {
                    pipe_todo.push_back(k);
                }
            }
        }
        const prep::RunOptions run = impl_->Run();

        // ---- Compilers. Metal 4: libraries and depth-only pipelines on a plain compiler; each
        // group of archivable pipelines on its own compiler whose serializer captures exactly
        // that group (one segment). Legacy: MTLDevice calls (thread-safe).
        NSError* err = nil;
        id<MTL4Compiler> plain = nil;
        MTL4CompilerTaskOptions* task_options = nil;
        if (metal4) {
            if (@available(macOS 26.0, *)) {
                MTL4CompilerDescriptor* cd = [MTL4CompilerDescriptor new];
                cd.label = @"macky.aot.compiler";
                plain = [device newCompilerWithDescriptor:cd error:&err];
                task_options = [MTL4CompilerTaskOptions new];
            }
            if (!plain) {
                fail("cannot create MTL4Compiler: " + NsError(err, "unknown"));
                return res;
            }
        }
        MTLCompileOptions* compile_options = SafeMathCompileOptions();

        // ---- Shader libraries, in parallel.
        std::vector<id<MTLLibrary>> libraries(shaders.size(), nil);
        std::vector<id<MTLFunction>> functions(shaders.size(), nil);
        std::vector<std::string> shaders_ok;
        prep::RunResult rr = prep::RunJobs(shader_todo.size(), [&](size_t j) {
            @autoreleasepool {
                const size_t i = shader_todo[j];
                const AotShaderEntry& s = *shaders[i];
                NSString* src = [[NSString alloc] initWithBytes:s.msl_source.data()
                                                         length:s.msl_source.size()
                                                       encoding:NSUTF8StringEncoding];
                NSError* lerr = nil;
                id<MTLLibrary> lib = nil;
                if (src && metal4) {
                    if (@available(macOS 26.0, *)) {
                        MTL4LibraryDescriptor* ld = [MTL4LibraryDescriptor new];
                        ld.source = src;
                        ld.options = compile_options;
                        ld.name = [NSString stringWithFormat:@"macky.aot.%s", s.hash_hex.c_str()];
                        lib = [plain newLibraryWithDescriptor:ld error:&lerr];
                    }
                } else if (src) {
                    lib = [device newLibraryWithSource:src options:compile_options error:&lerr];
                }
                id<MTLFunction> fn = lib ? [lib newFunctionWithName:@(s.entry_point.c_str())] : nil;
                std::lock_guard<std::mutex> lock(mu);
                if (fn) {
                    libraries[i] = lib;
                    functions[i] = fn;
                    ++res.shaders_compiled;
                    shaders_ok.push_back(s.hash_hex);
                } else {
                    fail("shader " + s.hash_hex + ": " +
                         (lib ? "entry point '" + s.entry_point + "' not found" : NsError(lerr, "compile failed")));
                }
                progress("shader " + s.hash_hex);
            }
        }, run);
        store.AppendValidated(shaders_ok, {});
        if (rr.cancelled) {
            res.cancelled = true;
            return res;
        }

        // ---- Plan the pipelines: archivable ones (vertex + fragment) in groups of kPerFile.
        auto shader_at = [&](const std::string& h) -> long {
            auto it = in.shader_index.find(h);
            return it == in.shader_index.end() ? -1 : static_cast<long>(it->second);
        };
        struct PipeJob {
            size_t k = 0;
            long vi = -1, pi = -1;
            long group = -1;       // segment group (-1: depth-only, not archivable)
            std::string problem;
            id<MTLRenderPipelineState> state = nil;
            MTLRenderPipelineDescriptor* legacy_pd = nil;
            id metal4_pd = nil;    // MTL4RenderPipelineDescriptor (kept for the lookup check)
        };
        std::vector<PipeJob> jobs;
        size_t archivable = 0;
        for (size_t k : pipe_todo) {
            const AotPipelineEntry& p = *pipelines[k];
            PipeJob j;
            j.k = k;
            j.vi = shader_at(p.vs_hash);
            j.pi = p.ps_hash.empty() ? -1 : shader_at(p.ps_hash);
            id<MTLFunction> vs = j.vi >= 0 ? functions[j.vi] : nil;
            id<MTLFunction> ps = j.pi >= 0 ? functions[j.pi] : nil;
            if (!vs || vs.functionType != MTLFunctionTypeVertex) {
                j.problem = "vertex shader " + p.vs_hash + " missing, failed or not a vertex function";
            } else if (!p.ps_hash.empty() && (!ps || ps.functionType != MTLFunctionTypeFragment)) {
                j.problem = "fragment shader " + p.ps_hash + " missing, failed or not a fragment function";
            }
            // Only vertex+fragment pipelines go into an archive: a depth-only descriptor is accepted
            // by the add but breaks the whole serialize (metal_backend.mm, Archivable).
            if (j.problem.empty() && ps) j.group = static_cast<long>(archivable++ / kPerFile);
            jobs.push_back(std::move(j));
        }
        const size_t groups = (archivable + kPerFile - 1) / kPerFile;
        std::vector<id> group_serializer(groups, nil); // id<MTL4PipelineDataSetSerializer>
        std::vector<id> group_compiler(groups, nil);   // id<MTL4Compiler>
        if (metal4) {
            if (@available(macOS 26.0, *)) {
                for (size_t g = 0; g < groups; ++g) {
                    MTL4PipelineDataSetSerializerDescriptor* sd = [MTL4PipelineDataSetSerializerDescriptor new];
                    // Binaries only: with descriptor capture as well it writes no archive and
                    // reports no error (NX2Apple, kb nx2apple/pipelines-and-prewarm#pipeline-archive-files).
                    sd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
                    id<MTL4PipelineDataSetSerializer> ser = [device newPipelineDataSetSerializerWithDescriptor:sd];
                    MTL4CompilerDescriptor* cd = [MTL4CompilerDescriptor new];
                    cd.label = [NSString stringWithFormat:@"macky.aot.segment.%zu", g];
                    cd.pipelineDataSetSerializer = ser;
                    NSError* cerr = nil;
                    id<MTL4Compiler> c = ser ? [device newCompilerWithDescriptor:cd error:&cerr] : nil;
                    if (!c) {
                        fail("cannot create a segment compiler: " + NsError(cerr, ser ? "unknown" : "no pipeline serializer"));
                        return res;
                    }
                    group_serializer[g] = ser;
                    group_compiler[g] = c;
                }
            }
        }

        // ---- Render pipelines, in parallel, each inside the crash guard.
        rr = prep::RunJobs(jobs.size(), [&](size_t ji) {
            @autoreleasepool {
                PipeJob& j = jobs[ji];
                const AotPipelineEntry& p = *pipelines[j.k];
                id<MTLRenderPipelineState> state = nil;
                std::string problem = j.problem;
                if (problem.empty()) {
                    prep::CompileGuard::Scope scope = guard.Begin(GuardKey(p), "vs:" + p.vs_hash + " ps:" + p.ps_hash);
                    NSError* perr = nil;
                    if (metal4) {
                        if (@available(macOS 26.0, *)) {
                            MTL4RenderPipelineDescriptor* pd = BuildMetal4Descriptor(
                                p, libraries[j.vi], functions[j.vi], j.pi >= 0 ? libraries[j.pi] : nil, j.pi >= 0 ? functions[j.pi] : nil);
                            id<MTL4Compiler> c = j.group >= 0 ? (id<MTL4Compiler>)group_compiler[j.group] : plain;
                            state = [c newRenderPipelineStateWithDescriptor:pd compilerTaskOptions:task_options error:&perr];
                            j.metal4_pd = pd;
                        }
                    } else {
                        MTLRenderPipelineDescriptor* pd =
                            BuildLegacyDescriptor(p, functions[j.vi], j.pi >= 0 ? functions[j.pi] : nil);
                        state = [device newRenderPipelineStateWithDescriptor:pd error:&perr];
                        j.legacy_pd = pd;
                    }
                    if (!state) problem = NsError(perr, "pipeline compile failed");
                }
                std::lock_guard<std::mutex> lock(mu);
                j.state = state;
                if (!state) fail("pipeline " + p.Key() + ": " + problem);
                progress("pipeline " + p.Key());
            }
        }, run);
        if (rr.cancelled) {
            res.cancelled = true; // nothing is written for a step the game stopped
            return res;
        }

        // ---- Legacy: each group's archive collects its pipelines (in parallel across groups).
        std::vector<id<MTLBinaryArchive>> legacy_archive(groups, nil);
        if (!metal4) {
            prep::RunJobs(groups, [&](size_t g) {
                @autoreleasepool {
                    MTLBinaryArchiveDescriptor* ad = [[MTLBinaryArchiveDescriptor alloc] init];
                    NSError* aerr = nil;
                    id<MTLBinaryArchive> ar = [device newBinaryArchiveWithDescriptor:ad error:&aerr];
                    for (PipeJob& j : jobs) {
                        if (!ar || j.group != static_cast<long>(g) || !j.state) continue;
                        NSError* add_err = nil;
                        if (![ar addRenderPipelineFunctionsWithDescriptor:j.legacy_pd error:&add_err]) {
                            std::lock_guard<std::mutex> lock(mu);
                            fail("pipeline " + pipelines[j.k]->Key() + " not archived: " + NsError(add_err, "unknown"));
                            j.state = nil;
                        }
                    }
                    legacy_archive[g] = ar;
                }
            }, run);
        }

        // ---- Write each group as a new segment, one at a time (every compile has returned).
        std::vector<std::string> depth_only_ok;
        for (const PipeJob& j : jobs) {
            if (j.state && j.group < 0) {
                depth_only_ok.push_back(pipelines[j.k]->Key());
                ++res.pipelines_compiled;
            }
        }
        store.AppendValidated({}, depth_only_ok);
        for (size_t g = 0; g < groups; ++g) {
            @autoreleasepool {
                std::vector<PipeJob*> members;
                std::vector<std::string> keys;
                for (PipeJob& j : jobs) {
                    if (j.group == static_cast<long>(g) && j.state) {
                        members.push_back(&j);
                        keys.push_back(pipelines[j.k]->Key());
                    }
                }
                if (members.empty()) continue;
                const std::string path = store.NextPath(members.size());
                const std::string tmp = path + ".tmp";
                ::unlink(tmp.c_str());
                NSURL* url = [NSURL fileURLWithPath:@(tmp.c_str())];
                NSError* ser_err = nil;
                bool ok = false;
                if (metal4) {
                    if (@available(macOS 26.0, *)) {
                        ok = [(id<MTL4PipelineDataSetSerializer>)group_serializer[g] serializeAsArchiveAndFlushToURL:url error:&ser_err];
                    }
                } else {
                    ok = [legacy_archive[g] serializeToURL:url error:&ser_err];
                }
                std::string why = ok ? "" : "serialize: " + NsError(ser_err, "unknown");
                // Check what was written: every pipeline must come back from the new file alone.
                if (ok && !ArchiveFileOk(tmp)) {
                    ok = false;
                    why = "the serialized file is not a Metal archive";
                }
                if (ok) {
                    NSError* open_err = nil;
                    if (metal4) {
                        if (@available(macOS 26.0, *)) {
                            id<MTL4Archive> written = [device newArchiveWithURL:url error:&open_err];
                            if (!written) { ok = false; why = "reopen: " + NsError(open_err, "unknown"); }
                            for (PipeJob* j : members) {
                                if (!ok) break;
                                NSError* look_err = nil;
                                if (![written newRenderPipelineStateWithDescriptor:(MTL4RenderPipelineDescriptor*)j->metal4_pd error:&look_err]) {
                                    ok = false;
                                    why = "pipeline " + pipelines[j->k]->Key() + " missing from the segment: " + NsError(look_err, "lookup failed");
                                }
                            }
                        }
                    } else {
                        MTLBinaryArchiveDescriptor* ad = [[MTLBinaryArchiveDescriptor alloc] init];
                        ad.url = url;
                        id<MTLBinaryArchive> written = [device newBinaryArchiveWithDescriptor:ad error:&open_err];
                        if (!written) { ok = false; why = "reopen: " + NsError(open_err, "unknown"); }
                        for (PipeJob* j : members) {
                            if (!ok) break;
                            MTLRenderPipelineDescriptor* pd = [j->legacy_pd copy];
                            pd.binaryArchives = @[ written ];
                            NSError* look_err = nil;
                            if (![device newRenderPipelineStateWithDescriptor:pd
                                                                      options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                   reflection:nil
                                                                        error:&look_err]) {
                                ok = false;
                                why = "pipeline " + pipelines[j->k]->Key() + " missing from the segment: " + NsError(look_err, "lookup failed");
                            }
                        }
                    }
                }
                if (ok && !store.Commit(tmp, path, keys, why)) ok = false;
                if (!ok) {
                    ::unlink(tmp.c_str());
                    fail("segment " + std::filesystem::path(path).filename().string() + ": " + why);
                    continue;
                }
                ++res.files_written;
                res.pipelines_compiled += members.size();
            }
        }
        res.files_pruned = store.Prune(impl_->prune);
    }
    return res;
}

} // namespace macky

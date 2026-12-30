// HLSL -> DXIL with Microsoft's DirectX Shader Compiler loaded at runtime (hlsl_compiler.hpp).
//
// DXC is not linked: libdxcompiler is opened with dlopen at the first compile and driven through
// DxcCreateInstance + IDxcCompiler3::Compile. The few COM interfaces used are declared here with the
// vtable layout of DXC's non-Windows build (include/dxc/WinAdapter.h: IUnknown has QueryInterface,
// AddRef, Release and no virtual destructor; HRESULT is a signed 32-bit int; LPCWSTR is wchar_t*).

#include "macky/d3d12/hlsl_compiler.hpp"

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifndef MACKY_DXC_LIB_PATH
#define MACKY_DXC_LIB_PATH ""
#endif

namespace macky::d3d12 {
namespace {

struct Guid {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
};
constexpr Guid kClsidDxcCompiler = {0x73e22d93, 0xe6ce, 0x47f3, {0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0}};
constexpr Guid kIidDxcCompiler3 = {0x228b4687, 0x5a6a, 0x4730, {0x90, 0x0c, 0x97, 0x02, 0xb2, 0x20, 0x3f, 0x54}};
constexpr Guid kIidDxcResult = {0x58346cda, 0xdde7, 0x4497, {0x94, 0x61, 0x6f, 0x87, 0xaf, 0x5e, 0x06, 0x59}};

using HResult = int32_t;

struct DxcUnknown {
    virtual HResult QueryInterface(const Guid& riid, void** ppv) = 0;
    virtual unsigned long AddRef() = 0;
    virtual unsigned long Release() = 0;
};
struct DxcBlob : DxcUnknown {
    virtual void* GetBufferPointer() = 0;
    virtual size_t GetBufferSize() = 0;
};
struct DxcBlobEncoding : DxcBlob {};
struct DxcOperationResult : DxcUnknown {
    virtual HResult GetStatus(HResult* status) = 0;
    virtual HResult GetResult(DxcBlob** result) = 0;
    virtual HResult GetErrorBuffer(DxcBlobEncoding** errors) = 0;
};
struct DxcBuffer {
    const void* ptr;
    size_t size;
    uint32_t encoding;
};
struct DxcCompiler3 : DxcUnknown {
    virtual HResult Compile(const DxcBuffer* source, const wchar_t** args, uint32_t arg_count, void* include_handler,
                            const Guid& riid, void** result) = 0;
};
using DxcCreateInstanceFn = HResult (*)(const Guid& clsid, const Guid& iid, void** ppv);

constexpr uint32_t kDxcCpUtf8 = 65001;

template <class T>
struct ComPtr {
    T* p = nullptr;
    ~ComPtr() { if (p) p->Release(); }
};

std::wstring Widen(const std::string& s) {
    // Arguments are ASCII in practice (names, numbers); other bytes pass through as code units.
    std::wstring w;
    w.reserve(s.size());
    for (unsigned char c : s) w.push_back(static_cast<wchar_t>(c));
    return w;
}

uint64_t Fnv(uint64_t h, const void* data, size_t n) {
    const auto* b = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
uint64_t FnvStr(uint64_t h, const std::string& s) {
    const uint64_t n = s.size();
    h = Fnv(h, &n, sizeof(n));
    return Fnv(h, s.data(), s.size());
}

// Cache file: "MKHC" u32 version, u32 message bytes, u32 code bytes, messages, code.
constexpr char kCacheMagic[4] = {'M', 'K', 'H', 'C'};
constexpr uint32_t kCacheVersion = 1;

class DxcHlslCompiler final : public HlslCompiler {
public:
    DxcHlslCompiler(std::string cache_dir, std::string lib) : cache_dir_(std::move(cache_dir)), lib_(std::move(lib)) {
        struct stat st{};
        if (!lib_.empty() && ::stat(lib_.c_str(), &st) == 0) {
            available_ = true;
            char buf[64];
            std::snprintf(buf, sizeof(buf), "|%lld|%lld", static_cast<long long>(st.st_size),
                          static_cast<long long>(st.st_mtime));
            identity_ = "dxc:" + lib_ + buf;
        } else {
            identity_ = "dxc:unavailable";
        }
    }
    ~DxcHlslCompiler() override {
        if (compiler_) compiler_->Release();
        // The library stays loaded: DXC registers process-wide state (LLVM statics) on load.
    }

    bool Available() const override { return available_; }
    std::string Identity() const override { return identity_; }
    uint64_t DxcCompiles() const override { return dxc_compiles_.load(); }

    HlslCompileResult Compile(const HlslCompileRequest& req) override {
        HlslCompileResult r;
        if (!MapD3DCompileTarget(req.target, &r.dxc_target)) {
            r.messages = "D3DCompile: target '" + req.target + "' is not supported by DXC (no DXIL equivalent)\n";
            return r;
        }
        r.key = Key(req, r.dxc_target);
        if (LoadCached(r)) return r;
        if (!available_) {
            r.messages = "D3DCompile: DirectX Shader Compiler not available (set MACKY_DXC_LIB)\n";
            return r;
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (!Load(r.messages)) return r;
        std::vector<std::wstring> wargs;
        if (!req.source_name.empty()) wargs.push_back(Widen(req.source_name));
        for (const std::string& a : DxcArgumentsFor(req, r.dxc_target)) wargs.push_back(Widen(a));
        std::vector<const wchar_t*> argv;
        for (const auto& w : wargs) argv.push_back(w.c_str());
        DxcBuffer src{req.source.data(), req.source.size(), kDxcCpUtf8};
        ComPtr<DxcOperationResult> res;
        ++dxc_compiles_;
        HResult hr = compiler_->Compile(&src, argv.data(), static_cast<uint32_t>(argv.size()), nullptr, kIidDxcResult,
                                        reinterpret_cast<void**>(&res.p));
        if (hr < 0 || !res.p) {
            char b[96];
            std::snprintf(b, sizeof(b), "D3DCompile: IDxcCompiler3::Compile failed (0x%08x)\n", static_cast<uint32_t>(hr));
            r.messages = b;
            return r;
        }
        HResult status = 0;
        res.p->GetStatus(&status);
        {
            ComPtr<DxcBlobEncoding> err;
            if (res.p->GetErrorBuffer(&err.p) >= 0 && err.p && err.p->GetBufferSize()) {
                const char* m = static_cast<const char*>(err.p->GetBufferPointer());
                size_t n = err.p->GetBufferSize();
                while (n && m[n - 1] == '\0') --n;
                r.messages.assign(m, n);
            }
        }
        if (status < 0) return r;
        ComPtr<DxcBlob> obj;
        if (res.p->GetResult(&obj.p) < 0 || !obj.p || !obj.p->GetBufferSize()) {
            if (r.messages.empty()) r.messages = "D3DCompile: DXC returned no object\n";
            return r;
        }
        const auto* b = static_cast<const uint8_t*>(obj.p->GetBufferPointer());
        r.code.assign(b, b + obj.p->GetBufferSize());
        r.ok = true;
        Store(r);
        return r;
    }

private:
    uint64_t Key(const HlslCompileRequest& req, const std::string& dxc_target) const {
        uint64_t h = 1469598103934665603ull;
        h = FnvStr(h, identity_);
        h = FnvStr(h, req.source);
        h = FnvStr(h, req.source_name);
        for (const HlslDefine& d : req.defines) { h = FnvStr(h, d.name); h = FnvStr(h, d.value); }
        h = FnvStr(h, req.entry);
        h = FnvStr(h, req.target);
        h = FnvStr(h, dxc_target);
        h = Fnv(h, &req.flags1, 4);
        h = Fnv(h, &req.flags2, 4);
        h = Fnv(h, &kCacheVersion, 4);
        return h;
    }
    std::string CachePath(uint64_t key) const {
        char name[32];
        std::snprintf(name, sizeof(name), "/%016llx.mkhc", static_cast<unsigned long long>(key));
        return cache_dir_ + name;
    }
    bool LoadCached(HlslCompileResult& r) const {
        if (cache_dir_.empty()) return false;
        FILE* f = std::fopen(CachePath(r.key).c_str(), "rb");
        if (!f) return false;
        char magic[4];
        uint32_t hdr[3] = {};
        bool ok = std::fread(magic, 1, 4, f) == 4 && std::memcmp(magic, kCacheMagic, 4) == 0 &&
                  std::fread(hdr, 4, 3, f) == 3 && hdr[0] == kCacheVersion && hdr[2] > 0 && hdr[1] < (16u << 20) &&
                  hdr[2] < (64u << 20);
        std::string msg;
        std::vector<uint8_t> code;
        if (ok) {
            msg.resize(hdr[1]);
            code.resize(hdr[2]);
            ok = (hdr[1] == 0 || std::fread(msg.data(), 1, hdr[1], f) == hdr[1]) &&
                 std::fread(code.data(), 1, hdr[2], f) == hdr[2];
        }
        std::fclose(f);
        if (!ok) return false;
        r.ok = true;
        r.from_cache = true;
        r.messages = std::move(msg);
        r.code = std::move(code);
        return true;
    }
    void Store(const HlslCompileResult& r) const {
        if (cache_dir_.empty()) return;
        // mkdir -p of the cache folder.
        for (size_t i = 1; i <= cache_dir_.size(); ++i)
            if (i == cache_dir_.size() || cache_dir_[i] == '/') ::mkdir(cache_dir_.substr(0, i).c_str(), 0755);
        const std::string path = CachePath(r.key), tmp = path + ".tmp";
        FILE* f = std::fopen(tmp.c_str(), "wb");
        if (!f) return;
        const uint32_t hdr[3] = {kCacheVersion, static_cast<uint32_t>(r.messages.size()), static_cast<uint32_t>(r.code.size())};
        bool ok = std::fwrite(kCacheMagic, 1, 4, f) == 4 && std::fwrite(hdr, 4, 3, f) == 3 &&
                  std::fwrite(r.messages.data(), 1, r.messages.size(), f) == r.messages.size() &&
                  std::fwrite(r.code.data(), 1, r.code.size(), f) == r.code.size();
        ok = std::fclose(f) == 0 && ok;
        if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) ::unlink(tmp.c_str());
    }
    bool Load(std::string& err) {
        if (compiler_) return true;
        if (load_failed_) { err = load_error_; return false; }
        load_failed_ = true;
        void* h = ::dlopen(lib_.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            load_error_ = std::string("D3DCompile: dlopen ") + lib_ + ": " + ::dlerror() + "\n";
        } else if (auto fn = reinterpret_cast<DxcCreateInstanceFn>(::dlsym(h, "DxcCreateInstance")); !fn) {
            load_error_ = "D3DCompile: DxcCreateInstance not exported by " + lib_ + "\n";
        } else if (HResult hr = fn(kClsidDxcCompiler, kIidDxcCompiler3, reinterpret_cast<void**>(&compiler_));
                   hr < 0 || !compiler_) {
            char b[96];
            std::snprintf(b, sizeof(b), "D3DCompile: DxcCreateInstance(IDxcCompiler3) failed (0x%08x)\n",
                          static_cast<uint32_t>(hr));
            load_error_ = b;
            compiler_ = nullptr;
        } else {
            load_failed_ = false;
            std::fprintf(stderr, "[d3dcompile] DirectX Shader Compiler loaded: %s\n", lib_.c_str());
            return true;
        }
        std::fprintf(stderr, "[d3dcompile] %s", load_error_.c_str());
        err = load_error_;
        return false;
    }

    std::string cache_dir_, lib_, identity_;
    bool available_ = false;
    std::mutex mu_;
    DxcCompiler3* compiler_ = nullptr;
    bool load_failed_ = false;
    std::string load_error_;
    std::atomic<uint64_t> dxc_compiles_{0};
};

} // namespace

bool MapD3DCompileTarget(const std::string& target, std::string* dxc_target) {
    // <stage>_<major>_<minor>[_level_9_x]
    static const char* kStages[] = {"vs", "ps", "gs", "hs", "ds", "cs", "lib", "as", "ms"};
    if (target.rfind("rootsig_1_", 0) == 0) { *dxc_target = target; return true; }
    const size_t u = target.find('_');
    if (u == std::string::npos || u + 3 >= target.size()) return false;
    const std::string stage = target.substr(0, u);
    bool known = false;
    for (const char* s : kStages) known = known || stage == s;
    if (!known) return false;
    const char major = target[u + 1], minor = target[u + 3];
    if (target[u + 2] != '_' || major < '1' || major > '9' || !((minor >= '0' && minor <= '9') || minor == 'x')) return false;
    if (major >= '6') {
        if (minor == 'x' && stage != "lib") return false;
        *dxc_target = stage + "_" + major + "_" + minor;
        return true;
    }
    if (stage == "lib" || stage == "as" || stage == "ms") return false;   // no SM < 6 form exists
    *dxc_target = stage + "_6_0";
    return true;
}

std::vector<std::string> DxcArgumentsFor(const HlslCompileRequest& req, const std::string& dxc_target) {
    std::vector<std::string> a;
    if (!req.entry.empty() && dxc_target.rfind("rootsig_", 0) != 0) { a.push_back("-E"); a.push_back(req.entry); }
    a.push_back("-T");
    a.push_back(dxc_target);
    for (const HlslDefine& d : req.defines) {
        a.push_back("-D");
        a.push_back(d.name + "=" + (d.value.empty() ? std::string("1") : d.value));
    }
    // Sources written for FXC (SM < 6): HLSL 2018 keeps FXC's semantics (non-short-circuit
    // logical operators on vectors, no templates) that DXC's default 2021 changed.
    const size_t u = req.target.find('_');
    if (u != std::string::npos && u + 1 < req.target.size() && req.target[u + 1] < '6' && req.target.rfind("rootsig_", 0) != 0) {
        a.push_back("-HV");
        a.push_back("2018");
    }
    const uint32_t f = req.flags1;
    // D3DCOMPILE_* (d3dcompiler.h) -> dxc option.
    if (f & (1u << 0)) { a.push_back("-Zi"); a.push_back("-Qembed_debug"); }   // DEBUG
    // (1 << 1) SKIP_VALIDATION: ignored, the DXIL stays validated and signed.
    if (f & (1u << 2)) a.push_back("-Od");                                     // SKIP_OPTIMIZATION
    if (f & (1u << 3)) a.push_back("-Zpr");                                    // PACK_MATRIX_ROW_MAJOR
    if (f & (1u << 4)) a.push_back("-Zpc");                                    // PACK_MATRIX_COLUMN_MAJOR
    // (1 << 5) PARTIAL_PRECISION, (1 << 6..8) FORCE_*_SOFTWARE_NO_OPT: no DXIL meaning.
    if (f & (1u << 9)) a.push_back("-Gfa");                                    // AVOID_FLOW_CONTROL
    if (f & (1u << 10)) a.push_back("-Gfp");                                   // PREFER_FLOW_CONTROL
    if (f & (1u << 11)) a.push_back("-Ges");                                   // ENABLE_STRICTNESS
    if (f & (1u << 12)) a.push_back("-Gec");                                   // ENABLE_BACKWARDS_COMPATIBILITY
    if (f & (1u << 13)) a.push_back("-Gis");                                   // IEEE_STRICTNESS
    if (!(f & (1u << 2))) {
        switch (f & ((1u << 14) | (1u << 15))) {                               // OPTIMIZATION_LEVEL0..3
            case (1u << 14): a.push_back("-O0"); break;
            case (1u << 14) | (1u << 15): a.push_back("-O2"); break;
            case (1u << 15): a.push_back("-O3"); break;
            default: break;                                                    // LEVEL1 (0): DXC's default -O3
        }
    }
    if (f & (1u << 18)) a.push_back("-WX");                                    // WARNINGS_ARE_ERRORS
    if (f & (1u << 19)) a.push_back("-res_may_alias");                         // RESOURCES_MAY_ALIAS
    // (1 << 20) ENABLE_UNBOUNDED_DESCRIPTOR_TABLES: always on in DXIL.
    if (f & (1u << 21)) a.push_back("-all_resources_bound");                   // ALL_RESOURCES_BOUND
    // (1 << 22) DEBUG_NAME_FOR_SOURCE, (1 << 23) DEBUG_NAME_FOR_BINARY: PDB naming, not used.
    return a;
}

std::string DxcLibraryPath() {
    struct stat st{};
    if (const char* e = std::getenv("MACKY_DXC_LIB"); e && *e) return ::stat(e, &st) == 0 ? std::string(e) : std::string();
    const std::string built = MACKY_DXC_LIB_PATH;
    return !built.empty() && ::stat(built.c_str(), &st) == 0 ? built : std::string();
}

std::unique_ptr<HlslCompiler> CreateDxcHlslCompiler(const std::string& cache_dir, const std::string& lib_path) {
    return std::make_unique<DxcHlslCompiler>(cache_dir, lib_path.empty() ? DxcLibraryPath() : lib_path);
}

} // namespace macky::d3d12

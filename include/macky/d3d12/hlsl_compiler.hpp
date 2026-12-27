#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace macky::d3d12 {

// HLSL -> DXIL at runtime: the native side of d3dcompiler_47.dll!D3DCompile (pure C++17).
//
// A few D3D12 games compile small HLSL sources while they run (AoM Retold: the Dear ImGui DX12
// backend, vs_5_0 / ps_5_0, from 0x14177741f). On Windows that is FXC (DXBC); the D3D12 bridge only
// consumes DXIL (Metal Shader Converter), so the compile goes to Microsoft's DirectX Shader Compiler
// (libdxcompiler, built for macOS from github.com/microsoft/DirectXShaderCompiler) loaded with
// dlopen. DXC only emits shader model 6.0 and later, so SM 2.0..5.1 targets are raised to 6.0 and
// compiled with HLSL 2018 rules (the closest to FXC's): a documented deviation, the bytecode is
// DXIL where Windows returns DXBC, which the bridge accepts in every D3D12_SHADER_BYTECODE.
//
// Library: $MACKY_DXC_LIB, else the CMake option MACKY_DXC_LIB (path baked at build time). Without
// it Available() is false and the caller keeps the import unsupported (a clear wall, no crash).
// Cache: every successful compile is kept as "<cache_dir>/<key>.mkhc" (key = FNV-1a 64 of the
// compiler identity, source, defines, entry, target and flags), so a second run does not load DXC.

struct HlslDefine {
    std::string name;
    std::string value;   // "" for a bare define (D3D_SHADER_MACRO with a null Definition -> "1")
};

struct HlslCompileRequest {
    std::string source;
    std::string source_name;   // pSourceName (error messages only); may be empty
    std::vector<HlslDefine> defines;
    std::string entry;         // pEntrypoint
    std::string target;        // pTarget as the game wrote it ("vs_5_0")
    uint32_t flags1 = 0;       // D3DCOMPILE_*
    uint32_t flags2 = 0;       // D3DCOMPILE_EFFECT_* (ignored: no effects)
};

struct HlslCompileResult {
    bool ok = false;
    std::vector<uint8_t> code;   // DXIL container (DXBC-format, DXIL part, signed when DXC validates)
    std::string messages;        // errors on failure, warnings on success (UTF-8, may be empty)
    std::string dxc_target;      // the target actually given to DXC ("vs_6_0")
    bool from_cache = false;
    uint64_t key = 0;
};

// The DXC target for a D3DCompile target: "vs_5_0" -> "vs_6_0" (any SM below 6.0), SM 6.x and
// "rootsig_1_x" unchanged. False for targets DXC cannot produce (fx_*, tx_*, unknown).
bool MapD3DCompileTarget(const std::string& target, std::string* dxc_target);

// The DXC command line for a request (without the source name): -E, -T, -D, -HV 2018 for SM < 6
// targets and the D3DCOMPILE_* flags DXC has an equivalent for. Exposed for tests.
std::vector<std::string> DxcArgumentsFor(const HlslCompileRequest& req, const std::string& dxc_target);

class HlslCompiler {
public:
    virtual ~HlslCompiler() = default;
    // A DXC library is configured and exists on disk (it is only loaded at the first real compile).
    virtual bool Available() const = 0;
    // Library path + size + mtime: part of every cache key.
    virtual std::string Identity() const = 0;
    // Thread-safe (one DXC instance behind a mutex).
    virtual HlslCompileResult Compile(const HlslCompileRequest& req) = 0;
    // Compiles that loaded and ran DXC (not served from the cache).
    virtual uint64_t DxcCompiles() const = 0;
};

// The DXC library path this process uses: $MACKY_DXC_LIB (non-empty), else the build-time path.
// "" when neither exists.
std::string DxcLibraryPath();

// `cache_dir` empty: no disk cache. `lib_path` empty: DxcLibraryPath().
std::unique_ptr<HlslCompiler> CreateDxcHlslCompiler(const std::string& cache_dir, const std::string& lib_path = "");

} // namespace macky::d3d12

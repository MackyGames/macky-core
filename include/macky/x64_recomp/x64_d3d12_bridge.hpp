#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace macky {

namespace d3d12 {
class DxilTranslator;
class HlslCompiler;
}

/**
 * Guest COM bridge for d3d12.dll and dxgi.dll on X64HybridExecutor (PE32+ games, Windows x64 ABI).
 *
 * Registers the exports
 *   d3d12.dll: D3D12CreateDevice (also by ordinal #101), D3D12GetDebugInterface (#102),
 *              D3D12SerializeRootSignature, D3D12SerializeVersionedRootSignature
 *   dxgi.dll:  CreateDXGIFactory, CreateDXGIFactory1, CreateDXGIFactory2
 *   d3dcompiler_47.dll: D3DCompile, D3DCompile2 (HLSL -> DXIL SM 6.0 with DXC, only when a DXC library
 *              is available; d3d12/hlsl_compiler.hpp)
 *   amd_ags_x64.dll: agsInitialize (AGS_NO_AMD_DRIVER_INSTALLED, null context), agsCheckDriverVersion (undefined)
 * and hands the guest real COM objects: a guest heap block whose first qword is a vtable of
 * import trampolines ("macky.d3d12!<Interface>::<Method>"), one per method in d3d12.h / dxgi*.h
 * order. Each method reads its arguments with the x64 ABI (RCX = this, RDX, R8, R9, then the
 * stack above the 32-byte shadow space; floats in XMM<n>; UDT returns of C++ methods through a
 * hidden pointer in RDX) and forwards to the native C++17 slice (macky::d3d12 / macky::dxgi over
 * render_core/gpu, Metal 4). QueryInterface answers the real IIDs of the interfaces each object
 * implements; AddRef/Release keep real reference counts (children hold their device).
 *
 * Ordinals: AoMRT_s.exe imports d3d12.dll #101 and #102 by ordinal. Their identity comes from the
 * reimplementation (Wine/vkd3d d3d12.dll export table, CrossOver 25: 101 = D3D12CreateDevice,
 * 102 = D3D12GetDebugInterface), matching d3d12.lib; the calling code of AoMRT is encrypted on
 * disk, so the executable could not be checked statically.
 *
 * What the slice does not support yet answers the documented HRESULT for that case or E_NOTIMPL
 * and is logged once per method as "pending" (counted in PendingCalls()); nothing is faked.
 *
 * Register after LoadPe / Reset (the vtables live in guest memory and are built on the first
 * export call; a Reset in between makes the bridge rebuild them and forget earlier objects).
 */
struct X64D3d12BridgeConfig {
    // CAMetalLayer for a guest HWND (IDXGIFactory2::CreateSwapChainForHwnd). nullptr or an empty
    // callback: headless swap chain (Present only rotates the back buffer index; logged).
    std::function<void*(uint64_t hwnd)> layer_for_hwnd;
    // Highest D3D_FEATURE_LEVEL the device reports. Default 11_0, the minimum D3D12 itself
    // requires: no higher level is claimed until the slice can back it (raise it per game once
    // the features that level needs are implemented).
    uint32_t max_feature_level = 0xb000;
    // DXIL -> Metal translator used at pipeline state creation. nullptr: the bridge creates
    // d3d12::CreateDefaultDxilTranslator(shader_cache_dir).
    std::shared_ptr<d3d12::DxilTranslator> translator;
    // HLSL compiler behind D3DCompile. nullptr: d3d12::CreateDxcHlslCompiler with the D3DCompile cache
    // ($MACKY_D3DCOMPILE_CACHE, else <shader_cache_dir>/d3dcompile, else ~/Library/Caches/macky/d3dcompile).
    std::shared_ptr<d3d12::HlslCompiler> hlsl_compiler;
    // Disk cache root for translated shaders: ~/Library/Application Support/MackyGames/<Game>
    // (never inside the .app). Empty: memory cache only.
    std::string shader_cache_dir;
    // "Preparing the game" inside D3D12CreateDevice: pipelines done of the total. Any thread, in no order.
    std::function<void(uint32_t done, uint32_t total)> on_prepare;
    // That step ended: how many pipelines failed (D3D12PrepareStats::Failed). Guest thread.
    std::function<void(uint32_t failed)> on_prepared;
    // The first frame the game shows (a Present that worked). Guest thread.
    std::function<void()> on_first_present;
    // Print every bridged call (diagnostics).
    bool trace = false;
};

class X64D3d12Bridge {
public:
    virtual ~X64D3d12Bridge() = default;
    // Calls to methods or cases the slice does not implement yet, by "Interface::Method[ detail]".
    virtual const std::map<std::string, uint64_t>& PendingCalls() const = 0;
    // Live bridged COM objects (reference count > 0).
    virtual size_t LiveObjects() const = 0;
    // Reference count of a bridged object (0 if va is not one).
    virtual uint32_t RefCount(uint64_t va) const = 0;
    // Draws and dispatches the live devices dropped so far (D3D12DropCounter totals).
    virtual uint64_t DroppedDraws() const = 0;
};

// Registers the exports above on `ex` and returns the bridge (kept alive by the handlers too).
std::shared_ptr<X64D3d12Bridge> RegisterX64D3d12Bridge(X64HybridExecutor& ex, const X64D3d12BridgeConfig& config = {});

} // namespace macky

// Guest COM bridge for d3d12.dll / dxgi.dll (x64_d3d12_bridge): every call below is made the way
// x64 game code makes it, by a hand-assembled guest stub that loads RCX/RDX/R8/R9 (+XMM3), puts
// the remaining arguments above the 32-byte shadow space and CALLs through the object's vtable
// (mov rax, [rcx]; call [rax + 8 * slot]) or an export trampoline.

#include "macky/d3d12/d3d12_root_signature.hpp"
#include "macky/d3d12/dxil_translator.hpp"
#include "macky/d3d12/hlsl_compiler.hpp"
#include "macky/x64_recomp/x64_d3d12_bridge.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_user32_windows.hpp"

#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <unistd.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64RunResult;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000;
constexpr uint64_t kData = 0x20000;
constexpr uint64_t kDataSize = 0x40000;

constexpr uint32_t S_OK = 0, S_FALSE = 1;
constexpr uint32_t E_NOTIMPL = 0x80004001u, E_NOINTERFACE = 0x80004002u, E_INVALIDARG = 0x80070057u;
constexpr uint32_t DXGI_ERROR_INVALID_CALL = 0x887A0001u, DXGI_ERROR_NOT_FOUND = 0x887A0002u;
constexpr uint32_t DXGI_ERROR_UNSUPPORTED = 0x887A0004u, DXGI_ERROR_SDK_COMPONENT_MISSING = 0x887A002Du;

using Iid = std::array<uint8_t, 16>;
Iid MakeIid(uint32_t d1, uint16_t d2, uint16_t d3, std::array<uint8_t, 8> d4) {
    Iid r{};
    std::memcpy(r.data(), &d1, 4);
    std::memcpy(r.data() + 4, &d2, 2);
    std::memcpy(r.data() + 6, &d3, 2);
    std::memcpy(r.data() + 8, d4.data(), 8);
    return r;
}
const Iid IID_IDXGIFactory4 = MakeIid(0x1bc6ea02, 0xef36, 0x464f, {0xbf, 0x0c, 0x21, 0xca, 0x39, 0xe5, 0x16, 0x8a});
const Iid IID_IDXGIFactory6 = MakeIid(0xc1b6694f, 0xff09, 0x44a9, {0xb0, 0x3c, 0x77, 0x90, 0x0a, 0x0a, 0x1d, 0x17});
const Iid IID_IDXGIFactory7 = MakeIid(0xa4966eed, 0x76db, 0x44da, {0x84, 0xc1, 0xee, 0x9a, 0x7a, 0xfb, 0x20, 0xa8});
const Iid IID_IDXGIFactory = MakeIid(0x7b7166ec, 0x21c7, 0x44ae, {0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69});
const Iid IID_IDXGIAdapter1 = MakeIid(0x29038f61, 0x3839, 0x4626, {0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05});
const Iid IID_IDXGISwapChain3 = MakeIid(0x94d99bdb, 0xf1f8, 0x4ab0, {0xb2, 0x36, 0x7d, 0xa0, 0x17, 0x0e, 0xda, 0xb1});
const Iid IID_ID3D12Device = MakeIid(0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7});
const Iid IID_ID3D12Device5 = MakeIid(0x8b4f173b, 0x2fea, 0x4b80, {0x8f, 0x58, 0x43, 0x07, 0x19, 0x1a, 0xb9, 0x5d});
const Iid IID_ID3D12CommandQueue = MakeIid(0x0ec870a6, 0x5d7e, 0x4c22, {0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed});
const Iid IID_ID3D12CommandAllocator = MakeIid(0x6102dee4, 0xaf59, 0x4b09, {0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24});
const Iid IID_ID3D12GraphicsCommandList = MakeIid(0x5b160d0f, 0xac1b, 0x4185, {0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55});
const Iid IID_ID3D12Fence = MakeIid(0x0a753dcf, 0xc4d8, 0x4b91, {0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76});
const Iid IID_ID3D12DescriptorHeap = MakeIid(0x8efb471d, 0x616c, 0x4f49, {0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51});
const Iid IID_ID3D12Resource = MakeIid(0x696442be, 0xa72e, 0x4059, {0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad});
const Iid IID_ID3D12RootSignature = MakeIid(0xc54a6b66, 0x72df, 0x4ee8, {0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14});
const Iid IID_ID3D12PipelineState = MakeIid(0x765a30f3, 0xf624, 0x4c6f, {0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45});
const Iid IID_ID3D12Heap = MakeIid(0x6b3b2502, 0x6e51, 0x45b3, {0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3});
const Iid IID_ID3D12QueryHeap = MakeIid(0x0d9658ae, 0xed45, 0x469e, {0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4});
const Iid IID_ID3D12CommandSignature = MakeIid(0xc36a797c, 0xec80, 0x4f0a, {0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1});
const Iid IID_IDXGIFactory5 = MakeIid(0x7632e1f5, 0xee65, 0x4dca, {0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d});
const Iid IID_IDXGIDebug = MakeIid(0x119e7452, 0xde9e, 0x40fe, {0x88, 0x06, 0x88, 0xf9, 0x0c, 0x12, 0xb4, 0x41});
const Iid IID_ID3D12Debug = MakeIid(0x344488b7, 0x6846, 0x474b, {0xb9, 0x89, 0xf0, 0x27, 0x44, 0x82, 0x45, 0xe0});

struct Guest {
    X64HybridExecutor ex;
    std::shared_ptr<macky::X64D3d12Bridge> bridge;
    uint64_t next = kData;

    explicit Guest(const macky::X64D3d12BridgeConfig& cfg = {}) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, kDataSize, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        bridge = macky::RegisterX64D3d12Bridge(ex, cfg);
    }

    uint64_t Alloc(size_t n) {
        const uint64_t va = next;
        next += (n + 15) & ~size_t(15);
        assert(next <= kData + kDataSize);
        std::vector<uint8_t> z(n, 0);
        ex.WriteMem(va, z.data(), n);
        return va;
    }
    uint64_t Put(const void* p, size_t n) {
        const uint64_t va = Alloc(n);
        ex.WriteMem(va, p, n);
        return va;
    }
    uint64_t Put(const Iid& iid) { return Put(iid.data(), iid.size()); }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }

    // Assembles and runs: sub rsp, 0x88; stack args; [movq xmm3]; RCX/RDX/R8/R9; call; add; ret.
    uint64_t Run(bool com, uint64_t target, int slot, const std::vector<uint64_t>& args, const float* xmm3) {
        std::vector<uint8_t> c;
        auto emit = [&c](std::initializer_list<uint8_t> b) { c.insert(c.end(), b); };
        auto imm32 = [&c](uint32_t v) { for (int i = 0; i < 4; ++i) c.push_back(static_cast<uint8_t>(v >> (8 * i))); };
        auto imm64 = [&c](uint64_t v) { for (int i = 0; i < 8; ++i) c.push_back(static_cast<uint8_t>(v >> (8 * i))); };
        emit({0x48, 0x81, 0xEC}); imm32(0x88);                       // sub rsp, 0x88
        for (size_t i = 4; i < args.size(); ++i) {
            emit({0x48, 0xB8}); imm64(args[i]);                      // mov rax, imm64
            emit({0x48, 0x89, 0x84, 0x24}); imm32(static_cast<uint32_t>(0x20 + 8 * (i - 4)));   // mov [rsp+d], rax
        }
        if (xmm3) {
            uint32_t bits;
            std::memcpy(&bits, xmm3, 4);
            emit({0x48, 0xB8}); imm64(bits);
            emit({0x66, 0x48, 0x0F, 0x6E, 0xD8});                    // movq xmm3, rax
        }
        const uint8_t mov_reg[4][2] = {{0x48, 0xB9}, {0x48, 0xBA}, {0x49, 0xB8}, {0x49, 0xB9}};
        for (size_t i = 0; i < 4 && i < args.size(); ++i) { emit({mov_reg[i][0], mov_reg[i][1]}); imm64(args[i]); }
        if (com) {
            emit({0x48, 0x8B, 0x01});                                // mov rax, [rcx]
            emit({0xFF, 0x90}); imm32(static_cast<uint32_t>(8 * slot));   // call [rax + 8*slot]
        } else {
            emit({0x48, 0xB8}); imm64(target);
            emit({0xFF, 0xD0});                                      // call rax
        }
        emit({0x48, 0x81, 0xC4}); imm32(0x88);                       // add rsp, 0x88
        emit({0xC3});
        assert(ex.WriteMem(kCode, c.data(), c.size()));
        X64RunResult r = ex.Run(kCode, 10000000);
        if (r.reason != X64StopReason::Returned) {
            std::fprintf(stderr, "stop %s: %s (%s!%s)\n", macky::X64StopReasonName(r.reason), r.error.c_str(),
                         r.import_dll.c_str(), r.import_function.c_str());
            assert(false);
        }
        return r.final_cpu.gpr[X64CpuState::RAX];
    }
    // COM method `slot` of `obj` (args exclude `this`). HRESULT-sized results are zero-extended.
    uint64_t Com(uint64_t obj, int slot, std::vector<uint64_t> args = {}, const float* xmm3 = nullptr) {
        args.insert(args.begin(), obj);
        return Run(true, 0, slot, args, xmm3);
    }
    uint32_t Hr(uint64_t obj, int slot, std::vector<uint64_t> args = {}, const float* xmm3 = nullptr) {
        return static_cast<uint32_t>(Com(obj, slot, std::move(args), xmm3));
    }
    uint64_t Export(const char* dll, const char* fn, const std::vector<uint64_t>& args) {
        return Run(false, ex.AddImportTrampoline(dll, fn), 0, args, nullptr);
    }
    // Creates through `slot` with (args..., riid, ppv) and returns the object.
    uint64_t Create(uint64_t obj, int slot, std::vector<uint64_t> args, const Iid& iid) {
        const uint64_t out = Alloc(8);
        args.push_back(Put(iid));
        args.push_back(out);
        const uint32_t hr = Hr(obj, slot, args);
        if (hr != S_OK) std::fprintf(stderr, "create slot %d -> 0x%08x\n", slot, hr);
        assert(hr == S_OK);
        return R64(out);
    }
    uint32_t Release(uint64_t obj) { return static_cast<uint32_t>(Com(obj, 2)); }
};

// Vtable slots (d3d12.h / dxgi*.h order).
namespace slot {
constexpr int QI = 0;   // AddRef = 1, Release = 2 (Guest::Release)
// IDXGIObject 3..6, IDXGIFactory*
constexpr int GetParent = 6, EnumAdapters1 = 12, CreateSwapChainForHwnd = 15, GetCreationFlags = 25,
              FactoryCheckFeatureSupport = 28, EnumAdapterByGpuPreference = 29;
constexpr int AdapterGetDesc1 = 10;
// ID3D12Device
constexpr int GetNodeCount = 7, CreateCommandQueue = 8, CreateCommandAllocator = 9, CreateGraphicsPipelineState = 10,
              CreateComputePipelineState = 11, CreateCommandList = 12, CheckFeatureSupport = 13, CreateDescriptorHeap = 14,
              GetDescriptorHandleIncrementSize = 15, CreateRootSignature = 16, CreateRenderTargetView = 20,
              CreateDepthStencilView = 21, CreateCommittedResource = 27, CreateHeap = 28, CreatePlacedResource = 29,
              CreateFence = 36, CreateQueryHeap = 39, CreateCommandSignature = 41, GetAdapterLuid = 43,
              CreateCommandList1 = 51, CreateCommittedResource1 = 53, CreateHeap1 = 54;
constexpr int SetName = 6;   // ID3D12Object
// ID3D12CommandQueue / Allocator / Fence / DescriptorHeap / Resource
constexpr int ExecuteCommandLists = 10, QueueSignal = 14, QueueGetDesc = 18;
constexpr int GetCompletedValue = 8, SetEventOnCompletion = 9;
constexpr int GetCPUDescriptorHandleForHeapStart = 9;
constexpr int Map = 8, ResourceGetDesc = 10, GetGPUVirtualAddress = 11;
// ID3D12GraphicsCommandList
constexpr int GetType = 8, Close = 9, Reset = 10, DrawInstanced = 12, Dispatch = 14, CopyBufferRegion = 15, ResourceBarrier = 26,
              ExecuteIndirect = 59, OMSetRenderTargets = 46, ClearDepthStencilView = 47, ClearRenderTargetView = 48;
// IDXGISwapChain3
constexpr int Present = 8, GetBuffer = 9, ResizeBuffers = 13, GetDesc1 = 18, GetCurrentBackBufferIndex = 36;
// ID3DBlob
constexpr int GetBufferPointer = 3, GetBufferSize = 4;
} // namespace slot

std::vector<uint8_t> BlobBytes(Guest& g, uint64_t blob) {
    const uint64_t p = g.Com(blob, slot::GetBufferPointer);
    const uint64_t n = g.Com(blob, slot::GetBufferSize);
    std::vector<uint8_t> v(n);
    g.ex.ReadMem(p, v.data(), n);
    return v;
}

void TestRootSignatureFormat() {
    using namespace macky::d3d12;
    RootSignatureDesc d;
    d.version = kRootSignatureVersion1_1;
    RootParameter table;
    table.ranges.push_back({kRangeSrv, 0xFFFFFFFFu, 0, 1, 0x1, 0});   // unbounded bindless SRVs
    table.ranges.push_back({kRangeCbv, 2, 3, 0, 0, kDescriptorRangeOffsetAppend});
    RootParameter consts;
    consts.type = kRootParam32BitConstants;
    consts.shader_register = 0;
    consts.num_32bit_values = 4;
    consts.visibility = 1;
    RootParameter cbv;
    cbv.type = kRootParamCbv;
    cbv.shader_register = 1;
    cbv.flags = 0x2;
    d.params = {table, consts, cbv};
    StaticSampler s;
    s.filter = 0x15;
    s.max_lod = 1000.0f;
    s.shader_register = 2;
    d.samplers = {s};
    d.flags = 0x1;
    std::vector<uint8_t> blob;
    std::string err;
    assert(SerializeRootSignature(d, blob, err));
    assert(DxbcChecksumValid(blob.data(), blob.size()));
    RootSignatureDesc back;
    assert(ParseRootSignature(blob.data(), blob.size(), back, err));
    assert(back.version == kRootSignatureVersion1_1 && back.flags == 0x1);
    assert(back.params.size() == 3 && back.params[0].ranges.size() == 2);
    assert(back.params[0].ranges[0].num_descriptors == 0xFFFFFFFFu && back.params[0].ranges[0].space == 1);
    assert(back.params[0].ranges[0].flags == 0x1 && back.params[0].ranges[1].offset == kDescriptorRangeOffsetAppend);
    assert(back.params[1].num_32bit_values == 4 && back.params[1].visibility == 1);
    assert(back.params[2].flags == 0x2 && back.params[2].shader_register == 1);
    assert(back.samplers.size() == 1 && back.samplers[0].max_lod == 1000.0f && back.samplers[0].shader_register == 2);
    // A corrupted byte breaks the checksum; truncation is refused by the parser.
    blob[blob.size() - 1] ^= 0xFF;
    assert(!DxbcChecksumValid(blob.data(), blob.size()));
    assert(!ParseRootSignature(blob.data(), 30, back, err));
    // Version 1.0 cannot carry range flags; a table cannot mix samplers with SRVs.
    d.version = kRootSignatureVersion1_0;
    assert(!SerializeRootSignature(d, blob, err));
    d.version = kRootSignatureVersion1_1;
    d.params[0].ranges.push_back({kRangeSampler, 1, 0, 0, 0, 0});
    assert(!SerializeRootSignature(d, blob, err));

    // Optional: the checksum against real DXIL containers (AoMRT's shader cache extracted outside
    // the repo). MACKY_DXIL_DIR = a folder of .dxil files.
    if (const char* dir = std::getenv("MACKY_DXIL_DIR")) {
        int ok = 0, total = 0;
        if (DIR* dp = opendir(dir)) {
            while (dirent* de = readdir(dp)) {
                const std::string n = de->d_name;
                if (n.size() < 5 || n.substr(n.size() - 5) != ".dxil") continue;
                std::ifstream f(std::string(dir) + "/" + n, std::ios::binary);
                std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), {});
                ++total;
                ok += DxbcChecksumValid(b.data(), b.size()) ? 1 : 0;
            }
            closedir(dp);
        }
        std::cout << "[x64_d3d12_bridge] DXBC checksum on " << total << " real DXIL containers: " << ok << " valid"
                  << std::endl;
        assert(ok == total);
    }
    std::cout << "[x64_d3d12_bridge] root signature RTS0 + DXBC checksum OK" << std::endl;
}

void TestBridge() {
    Guest g;
    auto& br = *g.bridge;

    // ---- DXGI factory and adapter ----
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory2", {1, g.Put(IID_IDXGIFactory4), out}) ==
           DXGI_ERROR_SDK_COMPONENT_MISSING);   // DXGI_CREATE_FACTORY_DEBUG without a debug layer
    assert(g.R64(out) == 0);
    // amd_ags_x64.dll (AoMRT calls it right after the factory): no Radeon driver on Apple's GPU, so agsInitialize reports
    // AGS_NO_AMD_DRIVER_INSTALLED (6) with a null context and leaves the GPU info alone; the driver check is undefined (2).
    {
        const uint64_t ctx = g.Alloc(8), info = g.Alloc(16);
        g.ex.WriteU64(ctx, 0xDEADBEEFull);
        g.ex.WriteU64(info, 0x1122334455667788ull);
        assert(g.Export("amd_ags_x64.dll", "agsInitialize", {0x00060001, 0, ctx, info}) == 6);
        assert(g.R64(ctx) == 0 && g.R64(info) == 0x1122334455667788ull);
        assert(g.Export("amd_ags_x64.dll", "agsCheckDriverVersion", {g.Put("23.1.1", 7), 0x17010100}) == 2);
    }
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    assert(factory && br.RefCount(factory) == 1);
    assert(g.Hr(factory, slot::QI, {g.Put(IID_IDXGIFactory6), out}) == S_OK && g.R64(out) == factory);
    assert(br.RefCount(factory) == 2 && g.Release(factory) == 1);
    assert(g.Hr(factory, slot::QI, {g.Put(IID_IDXGIFactory7), out}) == E_NOINTERFACE && g.R64(out) == 0);
    assert(g.Hr(factory, slot::GetCreationFlags) == 0);
    const uint64_t tearing = g.Alloc(4);   // PRESENT_ALLOW_TEARING: SyncInterval 0 turns vsync off
    assert(g.Hr(factory, slot::FactoryCheckFeatureSupport, {0, tearing, 4}) == S_OK && g.R32(tearing) == 1);

    assert(g.Hr(factory, slot::EnumAdapters1, {1, out}) == DXGI_ERROR_NOT_FOUND);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] no Metal 4 GPU: device tests skipped" << std::endl;
        return;
    }
    const uint64_t adapter = g.R64(out);
    const uint64_t desc1 = g.Alloc(312);
    assert(g.Hr(adapter, slot::AdapterGetDesc1, {desc1}) == S_OK);
    assert(g.R32(desc1 + 256) == 0x106B || std::getenv("MACKY_DXGI_VENDOR"));   // VendorId: Apple
    uint16_t c0 = 0;
    g.ex.ReadMem(desc1, &c0, 2);
    assert(c0 == 'A');                      // "Apple M..." in UTF-16
    assert(g.Hr(adapter, slot::GetParent, {g.Put(IID_IDXGIFactory), out}) == S_OK && g.R64(out) == factory);
    g.Release(factory);
    const uint64_t adapter2 = g.Create(factory, slot::EnumAdapterByGpuPreference, {0, 1}, IID_IDXGIAdapter1);
    assert(adapter2 && adapter2 != adapter);
    assert(g.Release(adapter2) == 0);

    // ---- D3D12 device ----
    assert(g.Export("d3d12.dll", "#102", {g.Put(IID_ID3D12Debug), out}) == DXGI_ERROR_SDK_COMPONENT_MISSING);
    assert(g.Export("d3d12.dll", "#101", {adapter, 0xc000, g.Put(IID_ID3D12Device), out}) == E_INVALIDARG);
    assert(g.Export("d3d12.dll", "#101", {adapter, 0xb000, g.Put(IID_ID3D12Device), 0}) == S_FALSE);
    const uint32_t dhr = static_cast<uint32_t>(g.Export("d3d12.dll", "#101", {adapter, 0xb000, g.Put(IID_ID3D12Device), out}));
    if (dhr == DXGI_ERROR_UNSUPPORTED) {
        std::cout << "[x64_d3d12_bridge] D3D12CreateDevice unsupported here: device tests skipped" << std::endl;
        return;
    }
    assert(dhr == S_OK);
    const uint64_t dev = g.R64(out);
    // One device per adapter: a second D3D12CreateDevice returns the live one.
    assert(g.Export("d3d12.dll", "D3D12CreateDevice", {0, 0xb000, g.Put(IID_ID3D12Device5), out}) == S_OK);
    assert(g.R64(out) == dev && br.RefCount(dev) == 2 && g.Release(dev) == 1);
    assert(g.Com(dev, slot::GetNodeCount) == 1);
    const uint64_t luid = g.Alloc(8);
    assert(g.Com(dev, slot::GetAdapterLuid, {luid}) == luid);   // UDT return: hidden pointer in RDX, echoed in RAX

    // CheckFeatureSupport
    const uint64_t fd = g.Alloc(32);
    g.ex.WriteU32(fd, 0x67);   // SHADER_MODEL: min(requested, translator's highest)
    const uint32_t sm = macky::d3d12::MetalShaderConverterLinked() ? 0x66 : 0x51;
    assert(g.Hr(dev, slot::CheckFeatureSupport, {7, fd, 4}) == S_OK && g.R32(fd) == sm);
    g.ex.WriteU32(fd, 2);
    assert(g.Hr(dev, slot::CheckFeatureSupport, {12, fd, 4}) == S_OK && g.R32(fd) == 2);     // ROOT_SIGNATURE 1.1
    g.ex.WriteU32(fd, 0);
    assert(g.Hr(dev, slot::CheckFeatureSupport, {1, fd, 16}) == S_OK && g.R32(fd + 8) == 1); // ARCHITECTURE: UMA
    const uint32_t levels[2] = {0xb000, 0xc000};
    const uint64_t lv = g.Put(levels, sizeof(levels));
    g.ex.WriteU32(fd, 2);
    g.ex.WriteU64(fd + 8, lv);
    assert(g.Hr(dev, slot::CheckFeatureSupport, {2, fd, 24}) == S_OK && g.R32(fd + 16) == 0xb000);
    assert(g.Hr(dev, slot::CheckFeatureSupport, {0, fd, 32}) == E_INVALIDARG);   // OPTIONS: wrong size (60)
    assert(g.Hr(dev, slot::CheckFeatureSupport, {8, fd, 20}) == E_INVALIDARG);   // OPTIONS1: wrong size (24)
    assert(br.PendingCalls().count("ID3D12Device::CheckFeatureSupport feature 0") == 0);   // no longer pending
    assert(g.Hr(dev, slot::CheckFeatureSupport, {9999, fd, 4}) == E_INVALIDARG);   // unknown feature
    assert(br.PendingCalls().count("ID3D12Device::CheckFeatureSupport feature 9999") == 1);
    // Batch 3 (TestResourcesBridge): an empty heap description and a placed resource without a heap
    // are the caller's errors now, not pending slots.
    const uint8_t no_heap[48] = {};
    assert(g.Hr(dev, slot::CreateHeap, {g.Put(no_heap, 48), g.Put(IID_ID3D12Heap), out}) == E_INVALIDARG);
    assert(g.Hr(dev, slot::CreateHeap1, {g.Put(no_heap, 48), 0, g.Put(IID_ID3D12Heap), out}) == E_INVALIDARG);
    assert(br.PendingCalls().count("ID3D12Device::CreateHeap") == 0 && g.R64(out) == 0);
    assert(g.Hr(dev, slot::CreatePlacedResource, {0, 0, 0, 0, 0, 0, 0}) == E_INVALIDARG);
    assert(br.PendingCalls().count("ID3D12Device10::CreatePlacedResource") == 0);

    // Queues of every type, allocator, list (CreateCommandList has two stack arguments).
    const uint32_t qdesc[4] = {0, 0, 0, 0};
    const uint64_t queue = g.Create(dev, slot::CreateCommandQueue, {g.Put(qdesc, 16)}, IID_ID3D12CommandQueue);
    const uint32_t qdesc_compute[4] = {2, 0, 0, 0}, qdesc_copy[4] = {3, 0, 0, 0}, qdesc_bundle[4] = {1, 0, 0, 0};
    const uint64_t cq = g.Create(dev, slot::CreateCommandQueue, {g.Put(qdesc_compute, 16)}, IID_ID3D12CommandQueue);
    const uint64_t xq = g.Create(dev, slot::CreateCommandQueue, {g.Put(qdesc_copy, 16)}, IID_ID3D12CommandQueue);
    assert(g.Hr(dev, slot::CreateCommandQueue, {g.Put(qdesc_bundle, 16), g.Put(IID_ID3D12CommandQueue), out}) == E_INVALIDARG);
    const uint64_t qd = g.Alloc(16);
    assert(g.Com(cq, slot::QueueGetDesc, {qd}) == qd && g.R32(qd) == 2);
    assert(br.RefCount(dev) == 4);   // the caller's reference + three queues
    const uint64_t alloc = g.Create(dev, slot::CreateCommandAllocator, {0}, IID_ID3D12CommandAllocator);
    const uint64_t list = g.Create(dev, slot::CreateCommandList, {0, 0, alloc, 0}, IID_ID3D12GraphicsCommandList);
    assert(g.Com(list, slot::GetType) == 0);
    assert(g.Hr(list, slot::Close) == S_OK);
    const uint64_t fence = g.Create(dev, slot::CreateFence, {0, 0}, IID_ID3D12Fence);

    // Upload -> readback copy through guest-mapped memory.
    const uint32_t upload_heap[5] = {2, 0, 0, 1, 1}, readback_heap[5] = {3, 0, 0, 1, 1};
    uint8_t buf_desc[56] = {};
    const uint32_t dim_buffer = 1;
    const uint64_t width = 256;
    const uint32_t one = 1;
    std::memcpy(buf_desc, &dim_buffer, 4);
    std::memcpy(buf_desc + 16, &width, 8);
    std::memcpy(buf_desc + 24, &one, 4);
    const uint16_t one16 = 1;
    std::memcpy(buf_desc + 28, &one16, 2);
    std::memcpy(buf_desc + 30, &one16, 2);
    std::memcpy(buf_desc + 36, &one, 4);   // SampleDesc.Count
    const uint32_t layout_row_major = 1;
    std::memcpy(buf_desc + 44, &layout_row_major, 4);
    const uint64_t bd = g.Put(buf_desc, sizeof(buf_desc));
    const uint64_t upload = g.Create(dev, slot::CreateCommittedResource, {g.Put(upload_heap, 20), 0, bd, 0xAC3, 0},
                                     IID_ID3D12Resource);
    const uint64_t readback = g.Create(dev, slot::CreateCommittedResource, {g.Put(readback_heap, 20), 0, bd, 0x400, 0},
                                       IID_ID3D12Resource);
    assert(g.Com(upload, slot::GetGPUVirtualAddress) != 0);
    const uint64_t rd = g.Alloc(56);
    assert(g.Com(upload, slot::ResourceGetDesc, {rd}) == rd && g.R64(rd + 16) == 256);
    assert(g.Hr(upload, slot::Map, {0, 0, out}) == S_OK);
    const uint64_t up_ptr = g.R64(out);
    assert(up_ptr);
    std::vector<uint8_t> pattern(256);
    for (size_t i = 0; i < pattern.size(); ++i) pattern[i] = static_cast<uint8_t>(i * 7 + 3);
    g.ex.WriteMem(up_ptr, pattern.data(), pattern.size());   // persistently mapped: no Unmap
    assert(g.Hr(list, slot::Reset, {alloc, 0}) == S_OK);
    g.Com(list, slot::CopyBufferRegion, {readback, 0, upload, 0, 256});
    assert(g.Hr(list, slot::Close) == S_OK);
    const uint64_t lists = g.Put(&list, 8);
    g.Com(queue, slot::ExecuteCommandLists, {1, lists});
    assert(g.Hr(queue, slot::QueueSignal, {fence, 1}) == S_OK);
    assert(g.Hr(fence, slot::SetEventOnCompletion, {1, 0}) == S_OK);   // NULL event: blocks
    assert(g.Com(fence, slot::GetCompletedValue) == 1);
    assert(g.Hr(readback, slot::Map, {0, 0, out}) == S_OK);
    std::vector<uint8_t> got(256);
    g.ex.ReadMem(g.R64(out), got.data(), got.size());
    assert(got == pattern);

    // SetEventOnCompletion with a Win32 event registered before the queue signal that reaches it.
    const uint64_t ev = g.Export("kernel32.dll", "CreateEventW", {0, 1, 0, 0});
    assert(ev);
    assert(g.Hr(fence, slot::SetEventOnCompletion, {2, ev}) == S_OK);
    assert(g.Export("kernel32.dll", "WaitForSingleObject", {ev, 0}) == 0x102);   // WAIT_TIMEOUT: not yet
    assert(g.Hr(queue, slot::QueueSignal, {fence, 2}) == S_OK);
    assert(g.Export("kernel32.dll", "WaitForSingleObject", {ev, 0}) == 0);       // WAIT_OBJECT_0

    // Render target + depth: descriptor heaps (UDT handle return), views, clears, barrier.
    const uint32_t rtv_heap_desc[4] = {2, 2, 0, 0}, dsv_heap_desc[4] = {3, 1, 0, 0};
    const uint64_t rtv_heap = g.Create(dev, slot::CreateDescriptorHeap, {g.Put(rtv_heap_desc, 16)}, IID_ID3D12DescriptorHeap);
    const uint64_t dsv_heap = g.Create(dev, slot::CreateDescriptorHeap, {g.Put(dsv_heap_desc, 16)}, IID_ID3D12DescriptorHeap);
    const uint64_t h_ret = g.Alloc(8);
    assert(g.Com(rtv_heap, slot::GetCPUDescriptorHandleForHeapStart, {h_ret}) == h_ret);
    const uint64_t rtv = g.R64(h_ret);
    assert(rtv != 0);
    assert(g.Com(dsv_heap, slot::GetCPUDescriptorHandleForHeapStart, {h_ret}) == h_ret);
    const uint64_t dsv = g.R64(h_ret);
    const uint32_t inc = static_cast<uint32_t>(g.Com(dev, slot::GetDescriptorHandleIncrementSize, {2}));
    assert(inc > 0);
    const uint32_t default_heap[5] = {1, 0, 0, 1, 1};
    uint8_t tex_desc[56] = {};
    const uint32_t dim_tex2d = 3, fmt_rgba8 = 28, fmt_d32 = 40, rt_flag = 1, ds_flag = 2;
    const uint64_t tex_w = 64;
    const uint32_t tex_h = 64;
    std::memcpy(tex_desc, &dim_tex2d, 4);
    std::memcpy(tex_desc + 16, &tex_w, 8);
    std::memcpy(tex_desc + 24, &tex_h, 4);
    std::memcpy(tex_desc + 28, &one16, 2);
    std::memcpy(tex_desc + 30, &one16, 2);
    std::memcpy(tex_desc + 32, &fmt_rgba8, 4);
    std::memcpy(tex_desc + 36, &one, 4);
    std::memcpy(tex_desc + 48, &rt_flag, 4);
    const float clear_rgba[5] = {0, 0.25f, 0.5f, 0.75f, 1.0f};   // {Format, Color[4]} of D3D12_CLEAR_VALUE
    uint8_t cv[20];
    std::memcpy(cv, &fmt_rgba8, 4);
    std::memcpy(cv + 4, clear_rgba + 1, 16);
    const uint64_t tex = g.Create(dev, slot::CreateCommittedResource,
                                  {g.Put(default_heap, 20), 0, g.Put(tex_desc, 56), 0x4, g.Put(cv, 20)}, IID_ID3D12Resource);
    std::memcpy(tex_desc + 32, &fmt_d32, 4);
    std::memcpy(tex_desc + 48, &ds_flag, 4);
    const uint64_t depth = g.Create(dev, slot::CreateCommittedResource,
                                    {g.Put(default_heap, 20), 0, g.Put(tex_desc, 56), 0x10, 0}, IID_ID3D12Resource);
    g.Com(dev, slot::CreateRenderTargetView, {tex, 0, rtv});
    g.Com(dev, slot::CreateDepthStencilView, {depth, 0, dsv});
    const size_t pending_before = br.PendingCalls().size();
    assert(g.Hr(list, slot::Reset, {alloc, 0}) == S_OK);
    const uint64_t rtvs = g.Put(&rtv, 8), dsvp = g.Put(&dsv, 8);
    g.Com(list, slot::OMSetRenderTargets, {1, rtvs, 0, dsvp});
    g.Com(list, slot::ClearRenderTargetView, {rtv, g.Put(clear_rgba + 1, 16), 0, 0});
    const float depth_value = 0.5f;
    g.Com(list, slot::ClearDepthStencilView, {dsv, 1, 0, 0, 0, 0}, &depth_value);
    uint8_t barrier[32] = {};
    std::memcpy(barrier + 8, &tex, 8);
    const uint32_t all = 0xFFFFFFFFu, st_rt = 0x4, st_src = 0x800;
    std::memcpy(barrier + 16, &all, 4);
    std::memcpy(barrier + 20, &st_rt, 4);
    std::memcpy(barrier + 24, &st_src, 4);
    g.Com(list, slot::ResourceBarrier, {1, g.Put(barrier, 32)});
    assert(g.Hr(list, slot::Close) == S_OK);
    g.Com(queue, slot::ExecuteCommandLists, {1, lists});
    assert(g.Hr(queue, slot::QueueSignal, {fence, 3}) == S_OK);
    assert(g.Hr(fence, slot::SetEventOnCompletion, {3, 0}) == S_OK);
    assert(br.PendingCalls().size() == pending_before);   // everything above is implemented

    // ---- swap chain (headless: no CAMetalLayer for the HWND) ----
    const uint32_t sc_desc[12] = {64, 64, 87, 0, 1, 0, 0x20, 2, 0, 4, 0, 0};
    assert(g.Hr(factory, slot::CreateSwapChainForHwnd, {queue, 0x1234, g.Put(sc_desc, 48), 0, 0, out}) == S_OK);
    const uint64_t sc1 = g.R64(out);
    const uint64_t sc = g.Create(sc1, slot::QI, {}, IID_IDXGISwapChain3);
    assert(sc == sc1 && g.Release(sc1) == 1);
    const uint64_t scd = g.Alloc(48);
    assert(g.Hr(sc, slot::GetDesc1, {scd}) == S_OK && g.R32(scd + 28) == 2);
    const uint64_t bb0 = g.Create(sc, slot::GetBuffer, {0}, IID_ID3D12Resource);
    assert(g.Create(sc, slot::GetBuffer, {0}, IID_ID3D12Resource) == bb0 && br.RefCount(bb0) == 2);
    assert(g.Hr(sc, slot::GetBuffer, {2, g.Put(IID_ID3D12Resource), out}) == DXGI_ERROR_INVALID_CALL);
    assert(g.Com(sc, slot::GetCurrentBackBufferIndex) == 0);
    assert(g.Hr(sc, slot::Present, {1, 0}) == S_OK);
    assert(g.Com(sc, slot::GetCurrentBackBufferIndex) == 1);
    assert(g.Hr(sc, slot::ResizeBuffers, {0, 128, 128, 0, 0}) == DXGI_ERROR_INVALID_CALL);   // buffer still held
    g.Release(bb0);
    assert(g.Release(bb0) == 0);
    assert(g.Hr(sc, slot::ResizeBuffers, {0, 128, 128, 0, 0}) == S_OK);

    // ---- root signatures through the exports and the device ----
    using namespace macky::d3d12;
    // D3D12_DESCRIPTOR_RANGE (1.0, 20 bytes): unbounded SRV table in space 1.
    const uint32_t range[5] = {kRangeSrv, 0xFFFFFFFFu, 0, 1, 0};
    const uint64_t range_va = g.Put(range, sizeof(range));
    uint8_t params[2][32] = {};
    const uint32_t t_table = 0, t_consts = 1, one_range = 1, b0 = 0, four = 4, vis_pixel = 5;
    std::memcpy(params[0], &t_table, 4);
    std::memcpy(params[0] + 8, &one_range, 4);
    std::memcpy(params[0] + 16, &range_va, 8);
    std::memcpy(params[1], &t_consts, 4);
    std::memcpy(params[1] + 8, &b0, 4);
    std::memcpy(params[1] + 16, &four, 4);
    std::memcpy(params[1] + 24, &vis_pixel, 4);
    const uint64_t params_va = g.Put(params, sizeof(params));
    uint8_t rs_desc[40] = {};
    const uint32_t two = 2, allow_ia = 1;
    std::memcpy(rs_desc, &two, 4);
    std::memcpy(rs_desc + 8, &params_va, 8);
    std::memcpy(rs_desc + 32, &allow_ia, 4);
    const uint64_t rs_desc_va = g.Put(rs_desc, sizeof(rs_desc));
    const uint64_t err_out = g.Alloc(8);
    assert(g.Export("d3d12.dll", "D3D12SerializeRootSignature", {rs_desc_va, 1, out, err_out}) == S_OK);
    const uint64_t blob = g.R64(out);
    assert(blob && g.R64(err_out) == 0);
    const std::vector<uint8_t> bytes = BlobBytes(g, blob);
    assert(DxbcChecksumValid(bytes.data(), bytes.size()));
    RootSignatureDesc parsed;
    std::string err;
    assert(ParseRootSignature(bytes.data(), bytes.size(), parsed, err));
    assert(parsed.params.size() == 2 && parsed.params[0].ranges[0].num_descriptors == 0xFFFFFFFFu);
    assert(parsed.params[1].num_32bit_values == 4 && parsed.params[1].visibility == 5 && parsed.flags == 1);
    // Version 1.1 through the non-versioned entry point is refused, with an error blob.
    assert(g.Export("d3d12.dll", "D3D12SerializeRootSignature", {rs_desc_va, 2, out, err_out}) == E_INVALIDARG);
    const uint64_t err_blob = g.R64(err_out);
    assert(err_blob && g.R64(out) == 0);
    assert(g.Release(err_blob) == 0);
    // Versioned 1.1 (ranges 24 bytes, root descriptor flags).
    const uint32_t range11[6] = {kRangeSrv, 0xFFFFFFFFu, 0, 1, 0x1, 0};
    const uint64_t range11_va = g.Put(range11, sizeof(range11));
    std::memcpy(params[0] + 16, &range11_va, 8);
    const uint64_t params11_va = g.Put(params, sizeof(params));
    uint8_t vdesc[48] = {};
    std::memcpy(vdesc, &two, 4);   // D3D_ROOT_SIGNATURE_VERSION_1_1
    std::memcpy(vdesc + 8, &two, 4);
    std::memcpy(vdesc + 16, &params11_va, 8);
    assert(g.Export("d3d12.dll", "D3D12SerializeVersionedRootSignature", {g.Put(vdesc, sizeof(vdesc)), out, 0}) == S_OK);
    const uint64_t blob11 = g.R64(out);
    const std::vector<uint8_t> bytes11 = BlobBytes(g, blob11);
    assert(ParseRootSignature(bytes11.data(), bytes11.size(), parsed, err));
    assert(parsed.version == kRootSignatureVersion1_1 && parsed.params[0].ranges[0].flags == 0x1);
    const uint64_t blob_ptr = g.Com(blob, slot::GetBufferPointer);
    const uint64_t root_sig = g.Create(dev, slot::CreateRootSignature, {0, blob_ptr, bytes.size()}, IID_ID3D12RootSignature);
    uint8_t junk[64] = {'D', 'X', 'B', 'C'};
    assert(g.Hr(dev, slot::CreateRootSignature, {0, g.Put(junk, 64), 64, g.Put(IID_ID3D12RootSignature), out}) == E_INVALIDARG);

    // ---- pipeline state: a shader the converter rejects does not fail the PSO (VIvid behaviour):
    // S_OK with an unusable PSO; its draws and dispatches are dropped and counted ----
    uint8_t pso[656] = {};
    std::memcpy(pso, &root_sig, 8);
    const uint64_t fake_dxil = g.Put(junk, 64), fake_len = 64;
    std::memcpy(pso + 8, &fake_dxil, 8);
    std::memcpy(pso + 16, &fake_len, 8);
    const uint64_t pso_out = g.Alloc(8);
    const uint32_t pso_hr = g.Hr(dev, slot::CreateGraphicsPipelineState, {g.Put(pso, sizeof(pso)), g.Put(IID_ID3D12PipelineState), pso_out});
    assert(pso_hr == S_OK && g.R64(pso_out) != 0);
    const uint64_t bad_pso = g.R64(pso_out);
    bool pso_pending = false;
    for (const auto& kv : br.PendingCalls())
        pso_pending |= kv.first.find("CreateGraphicsPipelineState created but cannot draw") != std::string::npos;
    assert(pso_pending);
    // Drawing and dispatching with it is dropped (counted by the frontend), never a crash.
    assert(g.Hr(list, slot::Reset, {alloc, bad_pso}) == S_OK);
    g.Com(list, slot::DrawInstanced, {3, 1, 0, 0});
    g.Com(list, slot::Dispatch, {1, 1, 1});
    assert(g.Hr(list, slot::Close) == S_OK);
    // Compute PSOs are created too (this DXIL is fake: unusable).
    uint8_t cso[56] = {};
    std::memcpy(cso, &root_sig, 8);
    std::memcpy(cso + 8, &fake_dxil, 8);
    std::memcpy(cso + 16, &fake_len, 8);
    assert(g.Hr(dev, slot::CreateComputePipelineState, {g.Put(cso, sizeof(cso)), g.Put(IID_ID3D12PipelineState), pso_out}) == S_OK);
    const uint64_t bad_cso = g.R64(pso_out);
    assert(bad_cso != 0);

    // ---- batch 5: queue Wait for a value nobody signaled yet, timestamps and clock calibration ----
    {
        constexpr int FenceSignal = 10, QueueWait = 15, QueueFrequency = 16, QueueCalibration = 17;
        constexpr int EndQuery = 53, ResolveQueryData = 54;
        const uint64_t wf = g.Create(dev, slot::CreateFence, {0, 0}, IID_ID3D12Fence);
        const uint64_t wf2 = g.Create(dev, slot::CreateFence, {0, 0}, IID_ID3D12Fence);
        assert(g.Hr(list, slot::Reset, {alloc, 0}) == S_OK);
        g.Com(list, slot::CopyBufferRegion, {readback, 0, upload, 0, 256});
        assert(g.Hr(list, slot::Close) == S_OK);
        assert(g.Hr(queue, QueueWait, {wf, 100}) == S_OK);          // value 100: only the CPU will signal it
        g.Com(queue, slot::ExecuteCommandLists, {1, g.Put(&list, 8)});
        assert(g.Hr(queue, slot::QueueSignal, {wf2, 1}) == S_OK);
        assert(g.Com(wf2, slot::GetCompletedValue) == 0);          // held behind the Wait
        assert(g.Hr(wf, FenceSignal, {100}) == S_OK);                // the CPU signal releases the queue
        assert(g.Hr(wf2, slot::SetEventOnCompletion, {1, 0}) == S_OK && g.Com(wf2, slot::GetCompletedValue) == 1);
        for (const auto& kv : br.PendingCalls()) assert(kv.first.find("CommandQueue::Wait") == std::string::npos);

        const uint64_t f64 = g.Alloc(8), gp = g.Alloc(8), cp = g.Alloc(8), qpc = g.Alloc(8);
        assert(g.Hr(queue, QueueFrequency, {f64}) == S_OK && g.R64(f64) == 10000000ull);
        g.Export("kernel32.dll", "QueryPerformanceCounter", {qpc});
        const uint64_t q1 = g.R64(qpc);
        assert(g.Hr(queue, QueueCalibration, {gp, cp}) == S_OK);
        g.Export("kernel32.dll", "QueryPerformanceCounter", {qpc});
        assert(g.R64(gp) == g.R64(cp) && g.R64(cp) > q1 && g.R64(cp) < g.R64(qpc));   // the guest's own clock

        const uint32_t ts_desc[3] = {1, 2, 0};   // TIMESTAMP, 2 queries
        const uint64_t qh = g.Create(dev, slot::CreateQueryHeap, {g.Put(ts_desc, 12)}, IID_ID3D12QueryHeap);
        assert(g.Hr(list, slot::Reset, {alloc, 0}) == S_OK);
        g.Com(list, EndQuery, {qh, 2, 0});
        g.Com(list, EndQuery, {qh, 2, 1});
        g.Com(list, ResolveQueryData, {qh, 2, 0, 2, readback, 0});
        assert(g.Hr(list, slot::Close) == S_OK);
        g.Com(queue, slot::ExecuteCommandLists, {1, g.Put(&list, 8)});
        assert(g.Hr(queue, slot::QueueSignal, {wf2, 2}) == S_OK);
        assert(g.Hr(wf2, slot::SetEventOnCompletion, {2, 0}) == S_OK);
        assert(g.Hr(readback, slot::Map, {0, 0, out}) == S_OK);
        uint64_t t[2];
        g.ex.ReadMem(g.R64(out), t, sizeof(t));
        assert(t[0] > g.R64(cp) && t[1] > t[0]);                   // increasing, after the calibration
        g.Release(qh);
        g.Release(wf2);
        g.Release(wf);
    }

    // ---- teardown: every reference released, every object gone ----
    for (uint64_t o : {bad_cso, bad_pso, blob, blob11, root_sig, sc, tex, depth, rtv_heap, dsv_heap, upload, readback, fence, list, alloc,
                       queue, cq, xq, adapter, factory})
        assert(g.Release(o) == 0);
    assert(br.RefCount(dev) == 1);
    assert(g.Release(dev) == 0);
    assert(br.LiveObjects() == 0);
    std::cout << "[x64_d3d12_bridge] DXGI + D3D12 COM bridge OK (" << br.PendingCalls().size()
              << " pending entries logged)" << std::endl;
}

// A root signature that covers every register of spaces 0..7 with one unbounded range per table
// (SRV, UAV, CBV, and samplers either as tables or as static samplers s0..s15 of space 0). Only a
// measuring device for the converter: the bridge always uses the game's own root signature.
macky::d3d12::RootSignatureDesc CatchAllRootSignature(bool static_samplers) {
    using namespace macky::d3d12;
    RootSignatureDesc d;
    d.version = kRootSignatureVersion1_1;
    d.flags = 0x1;   // ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
    for (uint32_t space = 0; space < 8; ++space) {
        for (uint32_t type : {kRangeSrv, kRangeUav, kRangeCbv, kRangeSampler}) {
            if (type == kRangeSampler && static_samplers) continue;
            RootParameter p;
            p.ranges.push_back({type, 0xFFFFFFFFu, 0, space, type == kRangeSampler ? 0u : 0x1u /*DESCRIPTORS_VOLATILE*/, 0});
            d.params.push_back(p);
        }
    }
    if (static_samplers) {
        for (uint32_t r = 0; r < 16; ++r) {
            StaticSampler s;
            s.filter = 0x15;   // MIN_MAG_MIP_LINEAR
            s.max_lod = 3.402823466e+38f;
            s.shader_register = r;
            d.samplers.push_back(s);
        }
    }
    return d;
}

macky::d3d12::ShaderStage StageFromName(const std::string& n) {
    using macky::d3d12::ShaderStage;
    if (n.find("_ps_") != std::string::npos) return ShaderStage::Pixel;
    if (n.find("_cs_") != std::string::npos) return ShaderStage::Compute;
    if (n.find("_hs_") != std::string::npos) return ShaderStage::Hull;
    if (n.find("_ds_") != std::string::npos) return ShaderStage::Domain;
    if (n.find("_gs_") != std::string::npos) return ShaderStage::Geometry;
    return ShaderStage::Vertex;
}

void TestMetalShaderConverter() {
    using namespace macky::d3d12;
    if (!MetalShaderConverterLinked()) {
        std::cout << "[x64_d3d12_bridge] Metal Shader Converter not linked: translator tests skipped" << std::endl;
        return;
    }
    char tmpl[] = "/tmp/macky_dxil_cache_XXXXXX";
    const char* cache = mkdtemp(tmpl);
    assert(cache);
    auto tr = CreateMetalShaderConverterTranslator(cache);
    assert(tr->Available() && tr->HighestShaderModel() == 0x66);
    const uint8_t junk[64] = {'D', 'X', 'B', 'C'};
    DxilTranslation t = tr->Translate(junk, sizeof(junk), ShaderStage::Vertex, nullptr);
    assert(!t.ok && t.error.find("IRCompilerAllocCompileAndLink") != std::string::npos);
    // Root signatures with and without static samplers are accepted by
    // IRRootSignatureCreateFromDescriptor (the failure moves on to the bogus DXIL).
    for (bool st : {false, true}) {
        const RootSignatureDesc rs = CatchAllRootSignature(st);
        t = tr->Translate(junk, sizeof(junk), ShaderStage::Pixel, &rs);
        assert(!t.ok && t.error.find("IRCompilerAllocCompileAndLink") != std::string::npos);
    }
    // The descriptor the translator builds equals the converter's own import of the D3D12 blob
    // (1.0 promoted to 1.1, unbounded ranges, root descriptors, static samplers).
    {
        RootSignatureDesc v10;
        RootParameter srv_table, smp_table, consts, cbv, uav;
        srv_table.ranges = {{kRangeSrv, 0xFFFFFFFFu, 0, 1, 0, 0}, {kRangeUav, 4, 0, 0, 0, kDescriptorRangeOffsetAppend}};
        smp_table.ranges = {{kRangeSampler, 8, 0, 0, 0, 0}};
        smp_table.visibility = 5;
        consts.type = kRootParam32BitConstants;
        consts.num_32bit_values = 3;
        cbv.type = kRootParamCbv;
        cbv.shader_register = 1;
        uav.type = kRootParamUav;
        uav.shader_register = 2;
        uav.space = 3;
        v10.params = {srv_table, smp_table, consts, cbv, uav};
        StaticSampler s;
        s.shader_register = 9;
        s.filter = 0x55;
        s.address_u = 3;
        s.max_lod = 12.0f;
        v10.samplers = {s};
        v10.flags = 0x1;
        RootSignatureDesc v11 = v10;  // copy
        v11.version = kRootSignatureVersion1_1;
        v11.params[0].ranges[0].flags = 0x8;   // DATA_STATIC_WHILE_SET_AT_EXECUTE
        v11.params[3].flags = 0x4;              // DATA_STATIC
        const RootSignatureDesc catch_all = CatchAllRootSignature(true);
        const std::vector<const RootSignatureDesc*> descs = {&v10, &v11, &catch_all};
        for (const RootSignatureDesc* d : descs) {
            const std::string mine = MetalShaderConverterRootSignatureJson(*d, false);
            const std::string apple = MetalShaderConverterRootSignatureJson(*d, true);
            if (mine != apple) std::printf("mine:  %s\napple: %s\n", mine.c_str(), apple.c_str());
            assert(!mine.empty() && mine == apple);
        }
    }

    // Real DXIL (AoMRT's shader cache extracted outside the repo): MACKY_DXIL_DIR.
    if (const char* dir = std::getenv("MACKY_DXIL_DIR")) {
        const RootSignatureDesc tables = CatchAllRootSignature(false), statics = CatchAllRootSignature(true);
        int total = 0, plain = 0, with_tables = 0, with_statics = 0, cached = 0;
        std::string first_ok;
        std::vector<uint8_t> first_lib;
        std::map<std::string, int> reasons;
        if (DIR* dp = opendir(dir)) {
            while (dirent* de = readdir(dp)) {
                const std::string n = de->d_name;
                if (n.size() < 5 || n.substr(n.size() - 5) != ".dxil") continue;
                std::ifstream f(std::string(dir) + "/" + n, std::ios::binary);
                std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), {});
                const ShaderStage stage = StageFromName(n);
                ++total;
                plain += tr->Translate(b.data(), b.size(), stage, nullptr).ok ? 1 : 0;
                const DxilTranslation a = tr->Translate(b.data(), b.size(), stage, &tables);
                if (a.ok) {
                    ++with_tables;
                    assert(a.metallib.size() > 4 && std::memcmp(a.metallib.data(), "MTLB", 4) == 0 && !a.entry.empty());
                    if (first_ok.empty()) { first_ok = std::string(dir) + "/" + n; first_lib = a.metallib; }
                } else {
                    ++reasons[a.error];
                }
                with_statics += tr->Translate(b.data(), b.size(), stage, &statics).ok ? 1 : 0;
            }
            closedir(dp);
        }
        std::printf("[x64_d3d12_bridge] MSC on %d real DXIL: %d without root signature, %d with sampler tables, "
                    "%d with static samplers\n", total, plain, with_tables, with_statics);
        for (const auto& kv : reasons) std::printf("    %5d x %s\n", kv.second, kv.first.c_str());
        // A fresh translator over the same cache directory reads the metallib back from disk.
        if (!first_ok.empty()) {
            auto again = CreateMetalShaderConverterTranslator(cache);
            std::ifstream f(first_ok, std::ios::binary);
            std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), {});
            const DxilTranslation c = again->Translate(b.data(), b.size(), StageFromName(first_ok), &tables);
            cached = c.ok && c.metallib == first_lib ? 1 : 0;
            assert(cached);
        }
    }
    std::cout << "[x64_d3d12_bridge] Metal Shader Converter translator OK" << std::endl;
}

// The game's path end to end through the COM bridge: root signature from a serialized blob (as AoM
// creates its global one with D3D12SerializeRootSignature), shader-visible heaps, SRV / CBV /
// sampler views, CopyDescriptorsSimple, a PSO from real DXIL (tests/fixtures/d3d12_root_binding),
// root constants, root CBV and two descriptor tables, then draws that the frontend does not drop.
// Pixels are checked in test_d3d12_msc (TestRootBinding); here the bridge plumbing is.
void TestRootBindingBridge() {
    using namespace macky::d3d12;
    if (!MetalShaderConverterLinked()) {
        std::cout << "[x64_d3d12_bridge] Metal Shader Converter not linked: root binding skipped" << std::endl;
        return;
    }
    Guest g;
    auto& br = *g.bridge;
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) return;
    const uint64_t adapter = g.R64(out);
    if (g.Export("d3d12.dll", "#101", {adapter, 0xb000, g.Put(IID_ID3D12Device), out}) != S_OK) return;
    const uint64_t dev = g.R64(out);
    constexpr int kCreateCbv = 17, kCreateSrv = 18, kCreateSampler = 22, kCopySimple = 24, kGpuStart = 10;
    constexpr int kTopology = 20, kViewports = 21, kScissors = 22, kSetPso = 25, kSetHeaps = 28, kSetGfxRs = 30,
                  kSetGfxTable = 32, kSetGfxConst = 34, kSetGfxConsts = 36, kSetGfxCbv = 38, kSetVbs = 44;

    const uint32_t qdesc[4] = {0, 0, 0, 0};
    const uint64_t queue = g.Create(dev, slot::CreateCommandQueue, {g.Put(qdesc, 16)}, IID_ID3D12CommandQueue);
    const uint64_t alloc = g.Create(dev, slot::CreateCommandAllocator, {0}, IID_ID3D12CommandAllocator);
    const uint64_t fence = g.Create(dev, slot::CreateFence, {0, 0}, IID_ID3D12Fence);

    // Root signature through a serialized blob.
    RootSignatureDesc rsd;
    rsd.version = kRootSignatureVersion1_1;
    rsd.flags = 0x1;
    RootParameter c, cbv, srv, smp;
    c.type = kRootParam32BitConstants;
    c.num_32bit_values = 4;
    cbv.type = kRootParamCbv;
    cbv.shader_register = 1;
    srv.visibility = smp.visibility = 5;
    srv.ranges.push_back({kRangeSrv, 0xFFFFFFFFu, 0, 0, 0x1, 1});
    smp.ranges.push_back({kRangeSampler, 1, 0, 0, 0, 0});
    rsd.params = {c, cbv, srv, smp};
    std::vector<uint8_t> blob;
    std::string err;
    assert(SerializeRootSignature(rsd, blob, err));
    const uint64_t root_sig =
        g.Create(dev, slot::CreateRootSignature, {0, g.Put(blob.data(), blob.size()), blob.size()}, IID_ID3D12RootSignature);

    // Heaps: views (4, shader visible), samplers (2, shader visible), CPU-only staging, RTVs (2).
    const uint32_t views_desc[4] = {0, 4, 1, 0}, smp_desc[4] = {1, 2, 1, 0}, staging_desc[4] = {0, 2, 0, 0},
                   rtv_desc[4] = {2, 2, 0, 0};
    const uint64_t views = g.Create(dev, slot::CreateDescriptorHeap, {g.Put(views_desc, 16)}, IID_ID3D12DescriptorHeap);
    const uint64_t samplers = g.Create(dev, slot::CreateDescriptorHeap, {g.Put(smp_desc, 16)}, IID_ID3D12DescriptorHeap);
    const uint64_t staging = g.Create(dev, slot::CreateDescriptorHeap, {g.Put(staging_desc, 16)}, IID_ID3D12DescriptorHeap);
    const uint64_t rtvs = g.Create(dev, slot::CreateDescriptorHeap, {g.Put(rtv_desc, 16)}, IID_ID3D12DescriptorHeap);
    const uint32_t inc = static_cast<uint32_t>(g.Com(dev, slot::GetDescriptorHandleIncrementSize, {0}));
    assert(inc == 24 && g.Com(dev, slot::GetDescriptorHandleIncrementSize, {1}) == 24);
    const uint32_t rtv_inc = static_cast<uint32_t>(g.Com(dev, slot::GetDescriptorHandleIncrementSize, {2}));
    const uint64_t h = g.Alloc(8);
    auto cpu = [&](uint64_t heap) { g.Com(heap, slot::GetCPUDescriptorHandleForHeapStart, {h}); return g.R64(h); };
    auto gpu = [&](uint64_t heap) { g.Com(heap, kGpuStart, {h}); return g.R64(h); };
    const uint64_t views_cpu = cpu(views), views_gpu = gpu(views), smp_cpu = cpu(samplers), smp_gpu = gpu(samplers);
    assert(views_gpu != 0 && smp_gpu != 0 && gpu(staging) == 0);

    // Resources: a 2x1 texture (cleared as a render target, then sampled), an 8x4 target, buffers.
    const uint32_t default_heap[5] = {1, 0, 0, 1, 1}, upload_heap[5] = {2, 0, 0, 1, 1};
    auto tex_desc = [&](uint64_t w, uint32_t hgt) {
        uint8_t d[56] = {};
        const uint32_t dim = 3, fmt = 28, one = 1, rt_flag = 1;
        const uint16_t one16 = 1;
        std::memcpy(d, &dim, 4);
        std::memcpy(d + 16, &w, 8);
        std::memcpy(d + 24, &hgt, 4);
        std::memcpy(d + 28, &one16, 2);
        std::memcpy(d + 30, &one16, 2);
        std::memcpy(d + 32, &fmt, 4);
        std::memcpy(d + 36, &one, 4);
        std::memcpy(d + 48, &rt_flag, 4);
        return g.Put(d, 56);
    };
    auto buf_desc = [&](uint64_t w) {
        uint8_t d[56] = {};
        const uint32_t dim = 1, one = 1, row_major = 1;
        const uint16_t one16 = 1;
        std::memcpy(d, &dim, 4);
        std::memcpy(d + 16, &w, 8);
        std::memcpy(d + 24, &one, 4);
        std::memcpy(d + 28, &one16, 2);
        std::memcpy(d + 30, &one16, 2);
        std::memcpy(d + 36, &one, 4);
        std::memcpy(d + 44, &row_major, 4);
        return g.Put(d, 56);
    };
    const uint64_t tex = g.Create(dev, slot::CreateCommittedResource, {g.Put(default_heap, 20), 0, tex_desc(2, 1), 0x4, 0},
                                  IID_ID3D12Resource);
    const uint64_t rt = g.Create(dev, slot::CreateCommittedResource, {g.Put(default_heap, 20), 0, tex_desc(8, 4), 0x4, 0},
                                 IID_ID3D12Resource);
    const uint64_t vb = g.Create(dev, slot::CreateCommittedResource, {g.Put(upload_heap, 20), 0, buf_desc(96), 0xAC3, 0},
                                 IID_ID3D12Resource);
    const uint64_t cb = g.Create(dev, slot::CreateCommittedResource, {g.Put(upload_heap, 20), 0, buf_desc(512), 0xAC3, 0},
                                 IID_ID3D12Resource);
    assert(g.Hr(vb, slot::Map, {0, 0, out}) == S_OK);
    const float quad[6][4] = {{0, 0, 0, 1}, {1, 0, 1, 1}, {0, 1, 0, 0}, {1, 0, 1, 1}, {1, 1, 1, 0}, {0, 1, 0, 0}};
    g.ex.WriteMem(g.R64(out), quad, sizeof(quad));
    assert(g.Hr(cb, slot::Map, {0, 0, out}) == S_OK);
    const float xform[4] = {-1, -1, 2, 2};
    g.ex.WriteMem(g.R64(out), xform, sizeof(xform));
    const uint64_t vb_va = g.Com(vb, slot::GetGPUVirtualAddress), cb_va = g.Com(cb, slot::GetGPUVirtualAddress);

    const size_t pending_before = br.PendingCalls().size();
    // Views: the SRV is written to the staging heap and copied; t0 gets one directly; a CBV in 0.
    const uint64_t staging_cpu = cpu(staging);
    g.Com(dev, kCreateSrv, {tex, 0, staging_cpu});
    g.Com(dev, kCopySimple, {1, views_cpu + 3 * inc, staging_cpu, 0});
    g.Com(dev, kCreateSrv, {tex, 0, views_cpu + 2 * inc});
    const uint64_t cbv_desc[2] = {cb_va, 256};
    g.Com(dev, kCreateCbv, {g.Put(cbv_desc, 16), views_cpu});
    uint8_t sd[52] = {};
    const uint32_t clamp = 3;
    for (int i = 0; i < 3; ++i) std::memcpy(sd + 4 + 4 * i, &clamp, 4);
    g.Com(dev, kCreateSampler, {g.Put(sd, 52), smp_cpu + 24});
    const uint64_t rtv_cpu = cpu(rtvs);
    g.Com(dev, slot::CreateRenderTargetView, {rt, 0, rtv_cpu});
    g.Com(dev, slot::CreateRenderTargetView, {tex, 0, rtv_cpu + rtv_inc});

    // PSO from the fixture DXIL with this root signature.
    const std::string dir = MACKY_D3D12_ROOT_BINDING_DIR;
    auto read = [](const std::string& p) {
        std::ifstream f(p, std::ios::binary);
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
    };
    const std::vector<uint8_t> vs = read(dir + "/root_binding_vs.dxil"), ps = read(dir + "/root_binding_ps.dxil");
    assert(!vs.empty() && !ps.empty());
    uint8_t pso[656] = {};
    const uint64_t vs_va = g.Put(vs.data(), vs.size()), ps_va = g.Put(ps.data(), ps.size());
    const uint64_t vs_len = vs.size(), ps_len = ps.size();
    std::memcpy(pso, &root_sig, 8);
    std::memcpy(pso + 8, &vs_va, 8);
    std::memcpy(pso + 16, &vs_len, 8);
    std::memcpy(pso + 24, &ps_va, 8);
    std::memcpy(pso + 32, &ps_len, 8);
    const uint32_t mask = 0xF, all = 0xFFFFFFFFu, solid = 3, none = 1, tri = 3, one = 1, rgba8 = 28, rg32f = 16;
    std::memcpy(pso + 128 + 36, &mask, 4);
    std::memcpy(pso + 448, &all, 4);
    std::memcpy(pso + 452, &solid, 4);
    std::memcpy(pso + 456, &none, 4);
    std::memcpy(pso + 452 + 24, &one, 4);   // DepthClipEnable
    uint8_t elems[2][32] = {};
    const uint64_t pos_name = g.Put("POSITION", 9), uv_name = g.Put("TEXCOORD", 9);
    const uint32_t eight = 8;
    std::memcpy(elems[0], &pos_name, 8);
    std::memcpy(elems[0] + 12, &rg32f, 4);
    std::memcpy(elems[1], &uv_name, 8);
    std::memcpy(elems[1] + 12, &rg32f, 4);
    std::memcpy(elems[1] + 20, &eight, 4);
    const uint64_t elems_va = g.Put(elems, sizeof(elems));
    const uint32_t two = 2;
    std::memcpy(pso + 552, &elems_va, 8);
    std::memcpy(pso + 560, &two, 4);
    std::memcpy(pso + 572, &tri, 4);
    std::memcpy(pso + 576, &one, 4);
    std::memcpy(pso + 580, &rgba8, 4);
    std::memcpy(pso + 616, &one, 4);
    const uint64_t pipeline = g.Create(dev, slot::CreateGraphicsPipelineState, {g.Put(pso, sizeof(pso))}, IID_ID3D12PipelineState);
    assert(br.PendingCalls().size() == pending_before);   // usable: no "created but cannot draw"

    // Record: clear the texture as a target, sample it into the 8x4 target with two draws.
    const uint64_t list = g.Create(dev, slot::CreateCommandList, {0, 0, alloc, pipeline}, IID_ID3D12GraphicsCommandList);
    const float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    g.Com(list, slot::ClearRenderTargetView, {rtv_cpu + rtv_inc, g.Put(color, 16), 0, 0});
    uint8_t barrier[32] = {};
    const uint32_t st_rt = 0x4, st_ps = 0x80;
    std::memcpy(barrier + 8, &tex, 8);
    std::memcpy(barrier + 16, &all, 4);
    std::memcpy(barrier + 20, &st_rt, 4);
    std::memcpy(barrier + 24, &st_ps, 4);
    g.Com(list, slot::ResourceBarrier, {1, g.Put(barrier, 32)});
    g.Com(list, slot::OMSetRenderTargets, {1, g.Put(&rtv_cpu, 8), 0, 0});
    const float vp[6] = {0, 0, 8, 4, 0, 1};
    const int32_t rect[4] = {0, 0, 8, 4};
    g.Com(list, kViewports, {1, g.Put(vp, 24)});
    g.Com(list, kScissors, {1, g.Put(rect, 16)});
    g.Com(list, kTopology, {4});
    const uint64_t vbv[2] = {vb_va, (16ull << 32) | 96};
    g.Com(list, kSetVbs, {0, 1, g.Put(vbv, 16)});
    const uint64_t heaps[2] = {views, samplers};
    g.Com(list, kSetHeaps, {2, g.Put(heaps, 16)});
    g.Com(list, kSetGfxRs, {root_sig});
    const float white[4] = {1, 1, 1, 1};
    g.Com(list, kSetGfxConsts, {0, 4, g.Put(white, 16), 0});
    g.Com(list, kSetGfxCbv, {1, cb_va});
    g.Com(list, kSetGfxTable, {2, views_gpu + inc});
    g.Com(list, kSetGfxTable, {3, smp_gpu + 24});
    g.Com(list, kSetPso, {pipeline});
    g.Com(list, slot::DrawInstanced, {6, 1, 0, 0});
    const float half = 0.5f;
    uint32_t half_bits;
    std::memcpy(&half_bits, &half, 4);
    g.Com(list, kSetGfxConst, {0, half_bits, 0});
    g.Com(list, slot::DrawInstanced, {6, 1, 0, 0});
    assert(g.Hr(list, slot::Close) == S_OK);
    g.Com(queue, slot::ExecuteCommandLists, {1, g.Put(&list, 8)});
    assert(g.Hr(queue, slot::QueueSignal, {fence, 1}) == S_OK);
    assert(g.Hr(fence, slot::SetEventOnCompletion, {1, 0}) == S_OK);
    for (const auto& kv : br.PendingCalls())
        if (kv.first.find("Root") != std::string::npos || kv.first.find("View") != std::string::npos ||
            kv.first.find("Descriptor") != std::string::npos || kv.first.find("Sampler") != std::string::npos)
            std::fprintf(stderr, "pending: %s\n", kv.first.c_str());
    assert(br.PendingCalls().size() == pending_before);
    assert(br.DroppedDraws() == 0);

    for (uint64_t o : {list, pipeline, tex, rt, vb, cb, views, samplers, staging, rtvs, root_sig, fence, alloc, queue})
        assert(g.Release(o) == 0);
    assert(g.Release(dev) == 0);
    g.Release(adapter);
    g.Release(factory);
    std::cout << "[x64_d3d12_bridge] root binding through COM (views, heaps, tables, constants, CBV): draws kept OK"
              << std::endl;
}

// Age of Mythology Retold's createDevice, in its order (docs/d3d12-aom-primera-imagen.md, "What AoM
// does up to the first Present"): factory and adapter, IDXGIFactory5 for ALLOW_TEARING, the
// device, the feature queries it aborts on, three queues, four named fences, one bindless root
// signature (1.0, unbounded tables) and the two command signatures. Nothing may be pending.
void TestAomCreateDevice() {
    using namespace macky::d3d12;
    Guest g;
    auto& br = *g.bridge;
    const uint64_t out = g.Alloc(8);

    // 1-2. CreateDXGIFactory1 + EnumAdapters1 + GetDesc1 (checkMinimumSpec), QI to IDXGIFactory5.
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] no Metal 4 GPU: AoM createDevice skipped" << std::endl;
        return;
    }
    const uint64_t adapter = g.R64(out);
    const uint64_t desc1 = g.Alloc(312);
    assert(g.Hr(adapter, slot::AdapterGetDesc1, {desc1}) == S_OK);
    assert(g.R32(desc1 + 256) == 0x106B || std::getenv("MACKY_DXGI_VENDOR"));
    assert(g.R64(desc1 + 272) > 0);   // DedicatedVideoMemory
    assert(g.Hr(factory, slot::QI, {g.Put(IID_IDXGIFactory5), out}) == S_OK && g.R64(out) == factory);
    const uint64_t tearing = g.Alloc(4);
    assert(g.Hr(factory, slot::FactoryCheckFeatureSupport, {0, tearing, 4}) == S_OK);   // PRESENT_ALLOW_TEARING
    g.Release(factory);
    // dxgi.dll imports the game has; no debug layer exists.
    assert(g.Export("dxgi.dll", "DXGIGetDebugInterface", {g.Put(IID_IDXGIDebug), out}) == DXGI_ERROR_SDK_COMPONENT_MISSING);
    assert(g.R64(out) == 0);

    // 3. D3D12CreateDevice through ordinal 101.
    const uint32_t dhr = static_cast<uint32_t>(g.Export("d3d12.dll", "#101", {adapter, 0xb000, g.Put(IID_ID3D12Device), out}));
    if (dhr == DXGI_ERROR_UNSUPPORTED) {
        std::cout << "[x64_d3d12_bridge] D3D12CreateDevice unsupported here: AoM createDevice skipped" << std::endl;
        return;
    }
    assert(dhr == S_OK);
    const uint64_t dev = g.R64(out);
    assert(g.Hr(dev, slot::QI, {g.Put(IID_ID3D12Device5), out}) == S_OK);
    g.Release(dev);

    // 4. CheckFeatureSupport. SHADER_MODEL asks 6.7 and gets the converter's highest (6.6 with MSC).
    const bool msc = MetalShaderConverterLinked();
    const uint64_t fd = g.Alloc(64);
    auto check = [&](uint32_t feature, uint32_t size) { return g.Hr(dev, slot::CheckFeatureSupport, {feature, fd, size}); };
    const uint32_t levels[4] = {0xb000, 0xb100, 0xc000, 0xc100};
    g.ex.WriteU32(fd, 4);
    g.ex.WriteU64(fd + 8, g.Put(levels, sizeof(levels)));
    assert(check(2, 24) == S_OK && g.R32(fd + 16) >= 0xb000);                                    // FEATURE_LEVELS
    g.ex.WriteU32(fd, 0x67);
    assert(check(7, 4) == S_OK && g.R32(fd) == (msc ? 0x66u : 0x51u));                           // SHADER_MODEL
    if (msc) assert(g.R32(fd) >= 0x65);   // AoM's shaders are SM 6.2 and 6.5
    assert(check(0, 60) == S_OK);                                                                 // OPTIONS
    assert(g.R32(fd + 16) == 3);          // ResourceBindingTier 3 (bindless, unbounded)
    assert(g.R32(fd) == 0 && g.R32(fd + 32) == 0 && g.R32(fd + 36) == 40 && g.R32(fd + 56) == 1);
    assert(check(8, 24) == S_OK);                                                                 // OPTIONS1
    assert(g.R32(fd) == (msc ? 1u : 0u) && g.R32(fd + 4) == 32 && g.R32(fd + 8) == 32);          // WaveOps, lanes
    assert(g.R32(fd + 16) == 1 && g.R32(fd + 20) == (msc ? 1u : 0u));                            // Int64ShaderOps
    assert(check(27, 12) == S_OK && g.R32(fd + 4) == 0 && g.R32(fd + 8) == 0);                    // OPTIONS5: no RT
    assert(check(18, 8) == S_OK && check(21, 20) == S_OK && check(32, 8) == S_OK);                // OPTIONS2/3/7
    assert(check(23, 12) == S_OK && g.R32(fd + 8) == (msc ? 1u : 0u));                            // OPTIONS4: 16-bit
    g.ex.WriteU32(fd, 0);
    assert(check(16, 20) == S_OK && g.R32(fd + 8) == 1 && g.R32(fd + 16) == 1);                   // ARCHITECTURE1
    g.ex.WriteU32(fd, 2);
    assert(check(12, 4) == S_OK && g.R32(fd) == 2);                                               // ROOT_SIGNATURE
    assert(check(6, 8) == S_OK && g.R32(fd) == 40 && g.R32(fd + 4) == 40);                        // GPU_VA_SUPPORT
    g.ex.WriteU32(fd, 28);   // R8G8B8A8_UNORM: 2D, sampled, render target, blendable, displayable
    assert(check(3, 12) == S_OK && (g.R32(fd + 4) & 0x8C220) == 0x8C220);                         // FORMAT_SUPPORT
    g.ex.WriteU32(fd, 45);   // D24_UNORM_S8_UINT: depth-stencil, never sampled directly
    assert(check(3, 12) == S_OK && (g.R32(fd + 4) & 0x10000) && !(g.R32(fd + 4) & 0x200));
    g.ex.WriteU32(fd, 57);   // R16_UINT: index buffer
    assert(check(3, 12) == S_OK && (g.R32(fd + 4) & 0x4));
    g.ex.WriteU32(fd, 0);
    assert(check(3, 12) == S_OK && g.R32(fd + 4) == 1);   // UNKNOWN: buffers
    g.ex.WriteU32(fd, 1);    // R32G32B32A32_TYPELESS: a resource format since batch 3
    assert(check(3, 12) == S_OK && (g.R32(fd + 4) & 0x20));
    g.ex.WriteU32(fd, 66);   // R1_UNORM: no resource of it can be created
    assert(check(3, 12) == 0x80004005u);
    g.ex.WriteU32(fd, 45);
    g.ex.WriteU32(fd + 4, 0);
    assert(check(5, 8) == S_OK && (g.R32(fd + 4) & 0xFF) == 2);                                   // FORMAT_INFO
    g.ex.WriteU32(fd, 28);
    assert(check(5, 8) == S_OK && (g.R32(fd + 4) & 0xFF) == 1);

    // 5. DIRECT, COMPUTE and COPY queues; fences "Main Direct", "Main Compute", "Force Sync", "Wait On Queue".
    uint64_t queues[3] = {};
    const uint32_t types[3] = {0, 2, 3};
    for (int i = 0; i < 3; ++i) {
        const uint32_t qd[4] = {types[i], 0, 0, 0};
        queues[i] = g.Create(dev, slot::CreateCommandQueue, {g.Put(qd, 16)}, IID_ID3D12CommandQueue);
    }
    uint64_t fences[4] = {};
    const char* fence_names[4] = {"Main Direct", "Main Compute", "Force Sync", "Wait On Queue"};
    for (int i = 0; i < 4; ++i) {
        fences[i] = g.Create(dev, slot::CreateFence, {0, 0}, IID_ID3D12Fence);
        std::vector<uint16_t> w(fence_names[i], fence_names[i] + std::strlen(fence_names[i]) + 1);
        assert(g.Hr(fences[i], slot::SetName, {g.Put(w.data(), 2 * w.size())}) == S_OK);
    }

    // 6. One global bindless root signature, version 1.0: unbounded SRV (space 1), UAV (space 2) and
    // sampler tables, eight root constants (b0) and a root CBV (b1).
    const uint32_t srv_range[5] = {kRangeSrv, 0xFFFFFFFFu, 0, 1, 0};
    const uint32_t uav_range[5] = {kRangeUav, 0xFFFFFFFFu, 0, 2, 0};
    const uint32_t smp_range[5] = {kRangeSampler, 0xFFFFFFFFu, 0, 0, 0};
    const uint64_t ranges[3] = {g.Put(srv_range, 20), g.Put(uav_range, 20), g.Put(smp_range, 20)};
    uint8_t params[5][32] = {};
    for (int i = 0; i < 3; ++i) {
        const uint32_t table = 0, one_range = 1;
        std::memcpy(params[i], &table, 4);
        std::memcpy(params[i] + 8, &one_range, 4);
        std::memcpy(params[i] + 16, &ranges[i], 8);
    }
    const uint32_t constants = 1, cbv = 2, b0 = 0, b1 = 1, eight = 8;
    std::memcpy(params[3], &constants, 4);
    std::memcpy(params[3] + 8, &b0, 4);
    std::memcpy(params[3] + 16, &eight, 4);
    std::memcpy(params[4], &cbv, 4);
    std::memcpy(params[4] + 8, &b1, 4);
    const uint64_t params_va = g.Put(params, sizeof(params));
    uint8_t rs_desc[40] = {};
    const uint32_t five = 5, allow_ia = 1;
    std::memcpy(rs_desc, &five, 4);
    std::memcpy(rs_desc + 8, &params_va, 8);
    std::memcpy(rs_desc + 32, &allow_ia, 4);
    const uint64_t err_out = g.Alloc(8);
    assert(g.Export("d3d12.dll", "D3D12SerializeRootSignature", {g.Put(rs_desc, 40), 1, out, err_out}) == S_OK);
    const uint64_t blob = g.R64(out);
    const uint64_t root_sig = g.Create(dev, slot::CreateRootSignature,
                                       {0, g.Com(blob, slot::GetBufferPointer), g.Com(blob, slot::GetBufferSize)},
                                       IID_ID3D12RootSignature);
    g.Release(blob);

    // 7. DispatchIndirect and DrawIndexedInstancedIndirect (no root signature needed).
    auto signature = [&](uint32_t stride, const std::vector<std::array<uint32_t, 4>>& args, uint64_t rs, uint32_t& hr) {
        const uint64_t args_va = g.Put(args.data(), 16 * args.size());
        uint8_t desc[24] = {};
        const auto n = static_cast<uint32_t>(args.size());
        std::memcpy(desc, &stride, 4);
        std::memcpy(desc + 4, &n, 4);
        std::memcpy(desc + 8, &args_va, 8);
        g.ex.WriteU64(out, 0);
        hr = g.Hr(dev, slot::CreateCommandSignature, {g.Put(desc, 24), rs, g.Put(IID_ID3D12CommandSignature), out});
        return g.R64(out);
    };
    uint32_t hr = 0;
    const uint64_t dispatch_sig = signature(12, {{2, 0, 0, 0}}, 0, hr);
    assert(hr == S_OK && dispatch_sig);
    const uint64_t draw_sig = signature(20, {{1, 0, 0, 0}}, 0, hr);
    assert(hr == S_OK && draw_sig);
    // Validation: a root constant needs the root signature; the draw goes last; the stride covers the arguments.
    assert(!signature(24, {{5, 3, 0, 1}, {1, 0, 0, 0}}, 0, hr) && hr == E_INVALIDARG);
    const uint64_t const_sig = signature(24, {{5, 3, 0, 1}, {1, 0, 0, 0}}, root_sig, hr);
    assert(hr == S_OK && const_sig && br.RefCount(root_sig) == 2);   // the signature holds its root signature
    assert(!signature(24, {{1, 0, 0, 0}, {5, 3, 0, 1}}, root_sig, hr) && hr == E_INVALIDARG);
    assert(!signature(16, {{1, 0, 0, 0}}, 0, hr) && hr == E_INVALIDARG);
    assert(!signature(12, {{2, 0, 0, 0}, {2, 0, 0, 0}}, 0, hr) && hr == E_INVALIDARG);

    // Query heaps (timestamps for the frame profiler) and the ID3D12Device4 entry points.
    const uint32_t qh_desc[3] = {1, 64, 0}, qh_empty[3] = {1, 0, 0};
    const uint64_t query_heap = g.Create(dev, slot::CreateQueryHeap, {g.Put(qh_desc, 12)}, IID_ID3D12QueryHeap);
    assert(g.Hr(dev, slot::CreateQueryHeap, {g.Put(qh_empty, 12), g.Put(IID_ID3D12QueryHeap), out}) == E_INVALIDARG);
    const uint64_t list1 = g.Create(dev, slot::CreateCommandList1, {0, 0, 0}, IID_ID3D12GraphicsCommandList);
    assert(g.Hr(list1, slot::Close) == 0x80004005u);   // created closed
    const uint64_t alloc = g.Create(dev, slot::CreateCommandAllocator, {0}, IID_ID3D12CommandAllocator);
    assert(g.Hr(list1, slot::Reset, {alloc, 0}) == S_OK && g.Hr(list1, slot::Close) == S_OK);
    const uint32_t default_heap[5] = {1, 0, 0, 1, 1};
    uint8_t buf_desc[56] = {};
    const uint32_t dim_buffer = 1, one = 1, row_major = 1;
    const uint64_t width = 4096;
    const uint16_t one16 = 1;
    std::memcpy(buf_desc, &dim_buffer, 4);
    std::memcpy(buf_desc + 16, &width, 8);
    std::memcpy(buf_desc + 24, &one, 4);     // Height
    std::memcpy(buf_desc + 28, &one16, 2);   // DepthOrArraySize
    std::memcpy(buf_desc + 30, &one16, 2);   // MipLevels
    std::memcpy(buf_desc + 36, &one, 4);     // SampleDesc.Count
    std::memcpy(buf_desc + 44, &row_major, 4);
    const uint64_t buffer = g.Create(dev, slot::CreateCommittedResource1,
                                     {g.Put(default_heap, 20), 0, g.Put(buf_desc, 56), 0, 0, 0}, IID_ID3D12Resource);
    // ExecuteIndirect(signature, MaxCommandCount, args, offset, count, offset) reaches the list (batch 4):
    // without a PSO it is dropped and counted, not a pending call.
    assert(g.Hr(list1, slot::Reset, {alloc, 0}) == S_OK);
    g.Com(list1, slot::ExecuteIndirect, {dispatch_sig, 4, buffer, 0, buffer, 64});
    assert(g.Hr(list1, slot::Close) == S_OK);

    if (!br.PendingCalls().empty()) {
        for (const auto& kv : br.PendingCalls()) std::fprintf(stderr, "pending: %s\n", kv.first.c_str());
        assert(false);
    }

    for (uint64_t o : {buffer, alloc, list1, query_heap, const_sig, draw_sig, dispatch_sig, root_sig}) g.Release(o);
    for (uint64_t f : fences) g.Release(f);
    for (uint64_t q : queues) g.Release(q);
    assert(g.Release(dev) == 0);
    assert(g.Release(adapter) == 0);
    assert(g.Release(factory) == 0);
    assert(br.LiveObjects() == 0);
    std::cout << "[x64_d3d12_bridge] AoM createDevice sequence OK (no pending calls)" << std::endl;
}

// Lote 2 (docs/d3d12-aom-primera-imagen.md): the DXGI surface AoM touches around createDevice and
// start: Adapter3 video memory, outputs and modes, the swap chain's latency object and resize,
// and the D3DKMT driver check it resolves through GetProcAddress on gdi32.dll.
const Iid IID_IDXGIAdapter3 = MakeIid(0x645967a4, 0x1392, 0x4310, {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd});
const Iid IID_IDXGIAdapter4 = MakeIid(0x3c8d99d1, 0x4fbf, 0x4181, {0xa8, 0x2c, 0xaf, 0x66, 0xbf, 0x7b, 0xd2, 0x4e});
const Iid IID_IDXGIOutput1 = MakeIid(0x00cddea8, 0x939b, 0x4b83, {0xa3, 0x40, 0xa6, 0x85, 0x22, 0x66, 0x66, 0xcc});
const Iid IID_IDXGIOutput6 = MakeIid(0x068346e8, 0xaaec, 0x4b84, {0xad, 0xd7, 0x13, 0x7f, 0x51, 0x3f, 0x77, 0xa1});
const Iid IID_IDXGISwapChain4 = MakeIid(0x3d585d5a, 0xbd4a, 0x489e, {0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb});

namespace slot2 {
// IDXGIAdapter4
constexpr int EnumOutputs = 7, AdapterGetDesc = 8, GetDesc2 = 11, QueryVideoMemoryInfo = 14,
              SetVideoMemoryReservation = 15, RegisterBudgetEvent = 16, UnregisterBudgetEvent = 17, GetDesc3 = 18;
// IDXGIOutput6
constexpr int OutGetDesc = 7, GetDisplayModeList = 8, FindClosestMatchingMode = 9, WaitForVBlank = 10,
              GetDisplayModeList1 = 19, FindClosestMatchingMode1 = 20, OutGetDesc1 = 27;
// IDXGISwapChain4
constexpr int SetFullscreenState = 10, GetFullscreenState = 11, SwapGetDesc = 12, GetContainingOutput = 15,
              SetMaximumFrameLatency = 31, GetMaximumFrameLatency = 32, GetFrameLatencyWaitableObject = 33,
              ResizeBuffers1 = 39, SetHDRMetaData = 40;
} // namespace slot2

constexpr uint32_t WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 0x102;
constexpr uint32_t STATUS_SUCCESS = 0, STATUS_INVALID_PARAMETER = 0xC000000Du, STATUS_BUFFER_TOO_SMALL = 0xC0000023u,
                   STATUS_NOT_SUPPORTED = 0xC00000BBu;

void TestDxgiSurface() {
    Guest g;
    auto& br = *g.bridge;
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    const uint64_t tearing = g.Alloc(4);
    assert(g.Hr(factory, slot::FactoryCheckFeatureSupport, {0, tearing, 4}) == S_OK && g.R32(tearing) == 1);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] no Metal 4 GPU: DXGI surface tests skipped" << std::endl;
        return;
    }
    const uint64_t adapter = g.R64(out);
    assert(g.Hr(adapter, slot::QI, {g.Put(IID_IDXGIAdapter3), out}) == S_OK && g.R64(out) == adapter);
    assert(g.Hr(adapter, slot::QI, {g.Put(IID_IDXGIAdapter4), out}) == S_OK && g.R64(out) == adapter);
    g.Release(adapter);
    g.Release(adapter);

    // ---- GetDesc1 / GetDesc2 / GetDesc3 and the LUID ----
    const uint64_t desc1 = g.Alloc(312), desc2 = g.Alloc(320), desc3 = g.Alloc(320);
    assert(g.Hr(adapter, slot::AdapterGetDesc1, {desc1}) == S_OK);
    assert(g.Hr(adapter, slot2::GetDesc2, {desc2}) == S_OK && g.Hr(adapter, slot2::GetDesc3, {desc3}) == S_OK);
    std::vector<uint8_t> b1(312), b2(320), b3(320);
    g.ex.ReadMem(desc1, b1.data(), b1.size());
    g.ex.ReadMem(desc2, b2.data(), b2.size());
    g.ex.ReadMem(desc3, b3.data(), b3.size());
    assert(std::memcmp(b1.data(), b2.data(), 308) == 0 && std::memcmp(b1.data(), b3.data(), 308) == 0);
    const uint32_t luid_low = g.R32(desc1 + 296), luid_high = g.R32(desc1 + 300);
    assert(luid_low != 0 || luid_high != 0);   // a real LUID, shared with D3DKMT below
    const uint64_t dedicated = g.R64(desc1 + 272), shared = g.R64(desc1 + 288);
    assert(dedicated > 0);

    // ---- QueryVideoMemoryInfo, PROVISIONAL (aomretold-mac/docs/vram-analisis.md §6): LOCAL = the
    // whole UMA pool, usage = currentAllocatedSize, usage + 256 MiB <= Budget <= WS (dedicated +
    // shared); NON_LOCAL all zero ----
    constexpr uint64_t kMiB = 1ull << 20;
    const uint64_t vm = g.Alloc(32);
    assert(g.Hr(adapter, slot2::QueryVideoMemoryInfo, {0, 0, vm}) == S_OK);
    const uint64_t budget = g.R64(vm), local_usage = g.R64(vm + 8);
    assert(local_usage > 0 && budget >= local_usage + 256 * kMiB && budget >= dedicated);
    assert(budget <= dedicated + shared + 64 * kMiB || budget == local_usage + 256 * kMiB);
    assert(g.R64(vm + 16) == budget && g.R64(vm + 24) == 0);
    assert(g.Hr(adapter, slot2::QueryVideoMemoryInfo, {0, 1, vm}) == S_OK);
    assert(g.R64(vm) == 0 && g.R64(vm + 8) == 0 && g.R64(vm + 16) == 0 && g.R64(vm + 24) == 0);
    assert(g.Hr(adapter, slot2::QueryVideoMemoryInfo, {1, 0, vm}) == E_INVALIDARG);
    assert(g.Hr(adapter, slot2::QueryVideoMemoryInfo, {0, 2, vm}) == E_INVALIDARG);
    assert(g.Hr(adapter, slot2::SetVideoMemoryReservation, {0, 0, 1ull << 50}) == DXGI_ERROR_INVALID_CALL);
    assert(g.Hr(adapter, slot2::SetVideoMemoryReservation, {0, 1, 1}) == DXGI_ERROR_INVALID_CALL);   // NON_LOCAL: nothing
    assert(g.Hr(adapter, slot2::SetVideoMemoryReservation, {0, 0, 64ull << 20}) == S_OK);
    assert(g.Hr(adapter, slot2::QueryVideoMemoryInfo, {0, 0, vm}) == S_OK && g.R64(vm + 24) == (64ull << 20));
    // The budget notification event is set at once (and never again: the Budget never drops below the usage).
    const uint64_t ev = g.Export("kernel32.dll", "CreateEventW", {0, 0, 0, 0});
    const uint64_t cookie = g.Alloc(4);
    assert(ev && g.Hr(adapter, slot2::RegisterBudgetEvent, {ev, cookie}) == S_OK && g.R32(cookie) != 0);
    assert(g.Export("kernel32.dll", "WaitForSingleObject", {ev, 0}) == WAIT_OBJECT_0);
    g.Com(adapter, slot2::UnregisterBudgetEvent, {g.R32(cookie)});
    std::cout << "[x64_d3d12_bridge] DXGI VRAM: dedicated " << (dedicated >> 20) << " MiB, shared " << (shared >> 20)
              << " MiB, LOCAL budget " << (budget >> 20) << " MiB, usage (currentAllocatedSize) " << (local_usage >> 20)
              << " MiB" << std::endl;

    // ---- EnumOutputs: every display, then DXGI_ERROR_NOT_FOUND ----
    std::vector<uint64_t> outputs;
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t hr = g.Hr(adapter, slot2::EnumOutputs, {i, out});
        if (hr == DXGI_ERROR_NOT_FOUND) { assert(g.R64(out) == 0); break; }
        assert(hr == S_OK);
        outputs.push_back(g.R64(out));
    }
    assert(!outputs.empty() && outputs.size() < 16);
    const uint64_t output = outputs[0];
    assert(g.Hr(output, slot::QI, {g.Put(IID_IDXGIOutput6), out}) == S_OK && g.R64(out) == output);
    g.Release(output);
    assert(g.Hr(output, slot::GetParent, {g.Put(IID_IDXGIAdapter1), out}) == S_OK && g.R64(out) == adapter);
    g.Release(adapter);
    const uint64_t od = g.Alloc(152);
    assert(g.Hr(output, slot2::OutGetDesc, {od}) == S_OK);
    uint16_t name[13] = {};
    g.ex.ReadMem(od, name, sizeof(name));
    const char* want_name = "\\\\.\\DISPLAY1";
    for (int i = 0; i < 12; ++i) assert(name[i] == static_cast<uint16_t>(want_name[i]));
    const int32_t left = static_cast<int32_t>(g.R32(od + 64)), top = static_cast<int32_t>(g.R32(od + 68));
    const int32_t right = static_cast<int32_t>(g.R32(od + 72)), bottom = static_cast<int32_t>(g.R32(od + 76));
    const uint32_t cur_w = static_cast<uint32_t>(right - left), cur_h = static_cast<uint32_t>(bottom - top);
    assert(cur_w > 0 && cur_h > 0 && g.R32(od + 80) == 1 && g.R32(od + 84) >= 1 && g.R64(od + 88) == 0x00010001u);
    assert(g.Hr(output, slot2::OutGetDesc1, {od}) == S_OK && g.R32(od + 96) == 8 && g.R32(od + 100) == 0);
    float white[2];
    g.ex.ReadMem(od + 128, white, 8);
    assert(white[0] > 0.31f && white[0] < 0.32f);   // D65

    // Modes in pixels: count, fetch, MORE_DATA when short, none for a non-scanout format.
    const uint64_t num = g.Alloc(4);
    assert(g.Hr(output, slot2::GetDisplayModeList, {87, 0, num, 0}) == S_OK);   // B8G8R8A8_UNORM
    const uint32_t nmodes = g.R32(num);
    assert(nmodes >= 1);
    const uint64_t modes = g.Alloc(32 * nmodes);
    assert(g.Hr(output, slot2::GetDisplayModeList, {87, 0, num, modes}) == S_OK && g.R32(num) == nmodes);
    bool has_current = false;
    for (uint32_t i = 0; i < nmodes; ++i) {
        const uint64_t m = modes + 28 * i;
        assert(g.R32(m) > 0 && g.R32(m + 4) > 0 && g.R32(m + 12) > 0 && g.R32(m + 16) == 87 && g.R32(m + 20) == 1);
        if (i) assert(g.R32(m) >= g.R32(m - 28));   // sorted by width
        has_current |= g.R32(m) == cur_w && g.R32(m + 4) == cur_h;
        // The current mode is the panel's native one (vram-analisis.md §6b): nothing above it.
        assert(g.R32(m) <= cur_w && g.R32(m + 4) <= cur_h);
    }
    assert(has_current);
    if (nmodes > 1) {
        g.ex.WriteU32(num, nmodes - 1);
        assert(g.Hr(output, slot2::GetDisplayModeList, {87, 0, num, modes}) == 0x887A0003u && g.R32(num) == nmodes - 1);
    }
    assert(g.Hr(output, slot2::GetDisplayModeList1, {28, 2, num, 0}) == S_OK && g.R32(num) == 3 * nmodes);   // + SCALING
    assert(g.Hr(output, slot2::GetDisplayModeList, {41, 0, num, 0}) == S_OK && g.R32(num) == 0);           // R32_FLOAT
    // FindClosestMatchingMode: all unspecified -> the current mode; 640x480@60 -> some listed mode.
    uint32_t want[8] = {0, 0, 0, 0, 87, 0, 0, 0};
    const uint64_t got = g.Alloc(32);
    assert(g.Hr(output, slot2::FindClosestMatchingMode, {g.Put(want, 28), got, 0}) == S_OK);
    assert(g.R32(got) == cur_w && g.R32(got + 4) == cur_h && g.R32(got + 16) == 87);
    const uint32_t want640[8] = {640, 480, 60, 1, 87, 0, 0, 0};
    assert(g.Hr(output, slot2::FindClosestMatchingMode1, {g.Put(want640, 32), got, 0}) == S_OK && g.R32(got) > 0);
    want[4] = 0;   // UNKNOWN format without a device
    assert(g.Hr(output, slot2::FindClosestMatchingMode, {g.Put(want, 28), got, 0}) == DXGI_ERROR_INVALID_CALL);
    // WaitForVBlank: at most one refresh period.
    const auto t0 = std::chrono::steady_clock::now();
    assert(g.Hr(output, slot2::WaitForVBlank) == S_OK);
    assert(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(60));

    // ---- device, queue and two swap chains (one with the frame latency waitable object) ----
    const uint32_t dhr = static_cast<uint32_t>(g.Export("d3d12.dll", "D3D12CreateDevice", {adapter, 0xb000, g.Put(IID_ID3D12Device), out}));
    if (dhr == DXGI_ERROR_UNSUPPORTED) {
        std::cout << "[x64_d3d12_bridge] D3D12CreateDevice unsupported here: swap chain tests skipped" << std::endl;
        return;
    }
    assert(dhr == S_OK);
    const uint64_t dev = g.R64(out);
    const uint32_t qdesc[4] = {0, 0, 0, 0};
    const uint64_t queue = g.Create(dev, slot::CreateCommandQueue, {g.Put(qdesc, 16)}, IID_ID3D12CommandQueue);
    uint32_t sc_desc[12] = {64, 64, 87, 0, 1, 0, 0x20, 2, 0, 4, 0, 0x40};   // FRAME_LATENCY_WAITABLE_OBJECT
    assert(g.Hr(factory, slot::CreateSwapChainForHwnd, {queue, 0x1234, g.Put(sc_desc, 48), 0, 0, out}) == S_OK);
    const uint64_t sc = g.R64(out);
    assert(g.Hr(sc, slot::QI, {g.Put(IID_IDXGISwapChain4), out}) == S_OK && g.R64(out) == sc);
    g.Release(sc);
    assert(g.Hr(sc, slot2::SetHDRMetaData, {0, 0, 0}) == S_OK);

    // Waitable object: count = latency (1), +1 per Present, +n when the latency grows.
    auto wait = [&g](uint64_t h) { return static_cast<uint32_t>(g.Export("kernel32.dll", "WaitForSingleObject", {h, 0})); };
    const uint64_t lat = g.Com(sc, slot2::GetFrameLatencyWaitableObject);
    assert(lat && wait(lat) == WAIT_OBJECT_0 && wait(lat) == WAIT_TIMEOUT);
    assert(g.Hr(sc, slot::Present, {0, 0}) == S_OK);
    assert(wait(lat) == WAIT_OBJECT_0 && wait(lat) == WAIT_TIMEOUT);
    assert(g.Hr(sc, slot::Present, {0, 1}) == S_OK && wait(lat) == WAIT_TIMEOUT);   // DXGI_PRESENT_TEST: no frame
    const uint64_t maxlat = g.Alloc(4);
    assert(g.Hr(sc, slot2::GetMaximumFrameLatency, {maxlat}) == S_OK && g.R32(maxlat) == 1);
    assert(g.Hr(sc, slot2::SetMaximumFrameLatency, {0}) == DXGI_ERROR_INVALID_CALL);
    assert(g.Hr(sc, slot2::SetMaximumFrameLatency, {3}) == S_OK);
    assert(wait(lat) == WAIT_OBJECT_0 && wait(lat) == WAIT_OBJECT_0 && wait(lat) == WAIT_TIMEOUT);
    assert(g.Hr(sc, slot2::GetMaximumFrameLatency, {maxlat}) == S_OK && g.R32(maxlat) == 3);
    // The game may close its handle; a new one still sees the frames.
    assert(g.Export("kernel32.dll", "CloseHandle", {lat}) == 1);
    const uint64_t lat2 = g.Com(sc, slot2::GetFrameLatencyWaitableObject);
    assert(lat2 && lat2 != lat && wait(lat2) == WAIT_TIMEOUT);
    assert(g.Hr(sc, slot::Present, {1, 0}) == S_OK && wait(lat2) == WAIT_OBJECT_0);

    // Fullscreen state is remembered; the Mac's display mode is not touched.
    const uint64_t fs = g.Alloc(4), scd = g.Alloc(72);
    assert(g.Hr(sc, slot2::SetFullscreenState, {1, 0}) == S_OK);
    assert(g.Hr(sc, slot2::GetFullscreenState, {fs, out}) == S_OK && g.R32(fs) == 1 && g.R64(out));
    assert(g.Release(g.R64(out)) == 0);
    assert(g.Hr(sc, slot2::SwapGetDesc, {scd}) == S_OK && g.R32(scd + 56) == 0);   // Windowed = FALSE
    assert(g.Hr(sc, slot2::SetFullscreenState, {0, 0}) == S_OK);
    assert(g.Hr(sc, slot2::GetFullscreenState, {fs, out}) == S_OK && g.R32(fs) == 0 && g.R64(out) == 0);
    assert(g.Hr(sc, slot2::GetContainingOutput, {out}) == S_OK && g.R64(out));
    assert(g.Release(g.R64(out)) == 0);

    // ResizeBuffers after GetBuffer + Release: refused while a buffer is held, then the new size.
    const uint64_t bb0 = g.Create(sc, slot::GetBuffer, {0}, IID_ID3D12Resource);
    const uint64_t bb1 = g.Create(sc, slot::GetBuffer, {1}, IID_ID3D12Resource);
    assert(g.Release(bb0) == 0);
    assert(g.Hr(sc, slot::ResizeBuffers, {0, 256, 128, 0, 0x40}) == DXGI_ERROR_INVALID_CALL);   // bb1 still held
    assert(g.Release(bb1) == 0);
    assert(g.Hr(sc, slot::ResizeBuffers, {0, 256, 128, 0, 0x40}) == S_OK);
    const uint64_t nb0 = g.Create(sc, slot::GetBuffer, {0}, IID_ID3D12Resource);
    const uint64_t rdesc = g.Alloc(56);
    assert(g.Com(nb0, slot::ResourceGetDesc, {rdesc}) == rdesc && g.R64(rdesc + 16) == 256 && g.R32(rdesc + 24) == 128);
    assert(g.Release(nb0) == 0);
    assert(g.Hr(sc, slot2::ResizeBuffers1, {0, 320, 200, 0, 0x40, 0, 0}) == S_OK);
    const uint64_t sc1d = g.Alloc(48);
    assert(g.Hr(sc, slot::GetDesc1, {sc1d}) == S_OK && g.R32(sc1d) == 320 && g.R32(sc1d + 4) == 200);

    // Without the flag: no waitable object, SetMaximumFrameLatency refused (Wine swapchain.c:2944).
    sc_desc[11] = 0;
    assert(g.Hr(factory, slot::CreateSwapChainForHwnd, {queue, 0x1234, g.Put(sc_desc, 48), 0, 0, out}) == S_OK);
    const uint64_t sc_plain = g.R64(out);
    assert(g.Com(sc_plain, slot2::GetFrameLatencyWaitableObject) == 0);
    assert(g.Hr(sc_plain, slot2::SetMaximumFrameLatency, {2}) == DXGI_ERROR_INVALID_CALL);

    for (uint64_t o : outputs) assert(g.Release(o) == 0);
    assert(g.Release(sc_plain) == 0);
    assert(g.Release(sc) == 0);
    assert(g.Release(queue) == 0);
    assert(g.Release(dev) == 0);
    assert(g.Release(adapter) == 0);
    assert(g.Release(factory) == 0);
    assert(br.LiveObjects() == 0);
    for (const auto& kv : br.PendingCalls())
        assert(kv.first.find("IDXGIAdapter4::") == std::string::npos && kv.first.find("IDXGIOutput6::") == std::string::npos &&
               kv.first.find("IDXGISwapChain4::") == std::string::npos);
    std::cout << "[x64_d3d12_bridge] DXGI surface OK: " << outputs.size() << " output(s), " << nmodes << " modes, current "
              << cur_w << "x" << cur_h << std::endl;
}

// IDXGIFactory::MakeWindowAssociation / GetWindowAssociation and DXGI's Alt+Enter, after Wine's
// test_window_association (dxgi/tests/dxgi.c:7200-7350, which passes on Windows): flags above
// DXGI_MWA_VALID are refused, GetWindowAssociation always hands back NULL, and a posted
// WM_SYSKEYDOWN(VK_RETURN, Alt) for the swap chain's window toggles its full screen state unless
// the swap chain's own factory associated that window with NO_WINDOW_CHANGES or NO_ALT_ENTER.
void TestWindowAssociation() {
    struct { int MakeWindowAssociation = 8, GetWindowAssociation = 9; } const mwa;   // IDXGIFactory slots
    constexpr uint32_t NO_WINDOW_CHANGES = 1, NO_ALT_ENTER = 2, NO_PRINT_SCREEN = 4, VALID = 7;
    constexpr uint32_t WM_KEYDOWN = 0x100, WM_SYSKEYDOWN = 0x104, VK_RETURN = 0x0D;
    Guest g;
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory), out}) == S_OK);
    const uint64_t factory2 = g.R64(out);
    assert(factory2 && factory2 != factory);

    // Two top-level windows whose procedure is DefWindowProcW itself.
    std::vector<uint8_t> wc(80, 0);
    const uint32_t cb = 80;
    std::memcpy(wc.data(), &cb, 4);
    const uint64_t def = g.ex.AddImportTrampoline("user32.dll", "DefWindowProcW");
    std::memcpy(wc.data() + 8, &def, 8);
    const char16_t cls[] = u"MwaTest";
    const uint64_t cls_va = g.Put(cls, sizeof(cls));
    std::memcpy(wc.data() + 64, &cls_va, 8);
    assert(g.Export("user32.dll", "RegisterClassExW", {g.Put(wc.data(), wc.size())}) != 0);
    auto create = [&]() {
        return g.Export("user32.dll", "CreateWindowExW", {0, cls_va, 0, 0x00CF0000u, 0, 0, 400, 200, 0, 0, 0, 0});
    };
    const uint64_t hwnd = create(), hwnd2 = create();
    assert(hwnd && hwnd2 && hwnd != hwnd2);
    const uint64_t got = g.Alloc(8);

    assert(g.Hr(factory, mwa.GetWindowAssociation, {0}) == DXGI_ERROR_INVALID_CALL);
    for (uint32_t i = 0; i <= VALID; ++i) {
        assert(g.Hr(factory, mwa.MakeWindowAssociation, {0, i}) == S_OK);
        assert(g.Hr(factory, mwa.MakeWindowAssociation, {hwnd, i}) == S_OK);
        g.ex.WriteU64(got, 0xdeadbeef);
        assert(g.Hr(factory, mwa.GetWindowAssociation, {got}) == S_OK && g.R64(got) == 0);
    }
    assert(g.Hr(factory, mwa.MakeWindowAssociation, {hwnd, VALID + 1}) == DXGI_ERROR_INVALID_CALL);
    assert(g.Hr(factory, mwa.MakeWindowAssociation, {hwnd, 0x80000000u}) == DXGI_ERROR_INVALID_CALL);

    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] no Metal 4 GPU: Alt+Enter tests skipped" << std::endl;
        return;
    }
    const uint64_t adapter = g.R64(out);
    const uint32_t dhr = static_cast<uint32_t>(g.Export("d3d12.dll", "D3D12CreateDevice", {adapter, 0xb000, g.Put(IID_ID3D12Device), out}));
    if (dhr == DXGI_ERROR_UNSUPPORTED) {
        std::cout << "[x64_d3d12_bridge] D3D12CreateDevice unsupported here: Alt+Enter tests skipped" << std::endl;
        return;
    }
    assert(dhr == S_OK);
    const uint64_t dev = g.R64(out);
    const uint32_t qdesc[4] = {0, 0, 0, 0};
    const uint64_t queue = g.Create(dev, slot::CreateCommandQueue, {g.Put(qdesc, 16)}, IID_ID3D12CommandQueue);

    // The host window: every transition reaches HostWindowHooks::set_fullscreen with the top-level window.
    std::vector<std::pair<uint64_t, bool>> host_calls;
    macky::win32wnd::HostWindowHooks hooks;
    hooks.set_fullscreen = [&host_calls](uint64_t h, bool on) { host_calls.emplace_back(h, on); };
    macky::X64WindowingOf(g.ex)->SetHost(hooks);

    const uint32_t sc_desc[12] = {64, 64, 87, 0, 1, 0, 0x20, 2, 0, 4, 0, 0};
    assert(g.Hr(factory, slot::CreateSwapChainForHwnd, {queue, hwnd, g.Put(sc_desc, 48), 0, 0, out}) == S_OK);
    const uint64_t sc = g.R64(out);
    const uint64_t fs = g.Alloc(4), msg = g.Alloc(48);
    auto fullscreen = [&]() {
        assert(g.Hr(sc, slot2::GetFullscreenState, {fs, out}) == S_OK);
        const bool on = g.R32(fs) != 0;
        assert(on == (g.R64(out) != 0));   // the output only while full screen
        if (g.R64(out)) assert(g.Release(g.R64(out)) == 0);
        return on;
    };
    // Posts the key to the window and pumps the queue (PeekMessageW PM_REMOVE until it is empty).
    const uint64_t alt_enter_lp = (0x1Cull << 16) | 0x20000001u;
    auto post_and_pump = [&](uint32_t message, uint64_t lp) {
        assert(g.Export("user32.dll", "PostMessageW", {hwnd, message, VK_RETURN, lp}) == 1);
        int n = 0;
        while (g.Export("user32.dll", "PeekMessageW", {msg, 0, 0, 0, 1}) != 0) {
            if (g.R32(msg + 8) == message) ++n;   // the game still gets the key
        }
        assert(n == 1);
    };

    assert(g.Hr(sc, slot2::SetFullscreenState, {1, 0}) == S_OK && fullscreen());
    assert(g.Hr(sc, slot2::SetFullscreenState, {0, 0}) == S_OK && !fullscreen());
    assert(host_calls.size() == 2 && host_calls[0] == std::make_pair(hwnd, true) && host_calls[1] == std::make_pair(hwnd, false));

    struct Case { uint32_t flag; bool expect_fullscreen; };
    const Case cases[] = {{0, true}, {0, false}, {NO_WINDOW_CHANGES, false}, {NO_WINDOW_CHANGES, false},
                          {NO_ALT_ENTER, false}, {NO_ALT_ENTER, false}, {NO_PRINT_SCREEN, true}, {NO_PRINT_SCREEN, false},
                          {0, true}, {0, false}};
    for (const Case& t : cases) {
        assert(g.Hr(factory, mwa.MakeWindowAssociation, {hwnd2, ~t.flag & VALID}) == S_OK);
        assert(g.Hr(factory, mwa.MakeWindowAssociation, {t.flag ? hwnd : 0, t.flag}) == S_OK);
        assert(g.Hr(factory, mwa.MakeWindowAssociation, {hwnd2, ~t.flag & VALID}) == S_OK);   // does not override
        assert(g.Hr(factory2, mwa.MakeWindowAssociation, {hwnd, ~t.flag & VALID}) == S_OK);   // other factory: no effect
        post_and_pump(WM_SYSKEYDOWN, alt_enter_lp);
        assert(fullscreen() == t.expect_fullscreen);
    }
    assert(!fullscreen());
    // Not Alt+Enter: Enter without the Alt context bit, or as a WM_KEYDOWN.
    post_and_pump(WM_SYSKEYDOWN, alt_enter_lp & ~0x20000000ull);
    post_and_pump(WM_KEYDOWN, alt_enter_lp);
    assert(!fullscreen());
    // PeekMessage(PM_NOREMOVE) does not report it; taking it off the queue toggles once.
    assert(g.Export("user32.dll", "PostMessageW", {hwnd, WM_SYSKEYDOWN, VK_RETURN, alt_enter_lp}) == 1);
    assert(g.Export("user32.dll", "PeekMessageW", {msg, 0, 0, 0, 0}) == 1 && !fullscreen());
    assert(g.Export("user32.dll", "PeekMessageW", {msg, 0, 0, 0, 0}) == 1 && !fullscreen());
    assert(g.Export("user32.dll", "PeekMessageW", {msg, 0, 0, 0, 1}) == 1 && fullscreen());
    assert(g.Hr(sc, slot2::SetFullscreenState, {0, 0}) == S_OK && !fullscreen());
    // A NULL window drops this factory's associations: Alt+Enter toggles again.
    assert(g.Hr(factory, mwa.MakeWindowAssociation, {hwnd, NO_ALT_ENTER}) == S_OK);
    post_and_pump(WM_SYSKEYDOWN, alt_enter_lp);
    assert(!fullscreen());
    assert(g.Hr(factory, mwa.MakeWindowAssociation, {0, 0}) == S_OK);
    post_and_pump(WM_SYSKEYDOWN, alt_enter_lp);
    assert(fullscreen());
    assert(g.Hr(sc, slot2::SetFullscreenState, {0, 0}) == S_OK && !fullscreen());
    for (const auto& c : host_calls) assert(c.first == hwnd);

    assert(g.Release(sc) == 0);
    assert(g.Release(queue) == 0);
    assert(g.Release(dev) == 0);
    assert(g.Release(adapter) == 0);
    assert(g.Release(factory) == 0);
    assert(g.Release(factory2) == 0);
    assert(g.bridge->LiveObjects() == 0);
    std::cout << "[x64_d3d12_bridge] window association + Alt+Enter OK (" << host_calls.size() << " host transitions)"
              << std::endl;
}

// AoM's driver check: LoadLibrary("gdi32.dll") (an import of the exe, so the module is loaded),
// GetProcAddress of D3DKMTEnumAdapters3 / 2 and D3DKMTQueryAdapterInfo, EnumAdapters3 first;
// LoadLibrary("Setupapi.dll") must fail so the game takes its other path.
void TestAomKmtSequence() {
    Guest g;
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] no Metal 4 GPU: D3DKMT sequence skipped" << std::endl;
        return;
    }
    const uint64_t adapter = g.R64(out);
    const uint64_t desc1 = g.Alloc(312);
    assert(g.Hr(adapter, slot::AdapterGetDesc1, {desc1}) == S_OK);

    auto cstr = [&g](const char* s) { return g.Put(s, std::strlen(s) + 1); };
    assert(g.Export("kernel32.dll", "LoadLibraryA", {cstr("Setupapi.dll")}) == 0);
    g.ex.AddLoaderModule("gdi32.dll");   // AoMRT_s.exe imports gdi32.dll
    const uint64_t gdi32 = g.Export("kernel32.dll", "LoadLibraryA", {cstr("gdi32.dll")});
    assert(gdi32);
    const uint64_t enum3 = g.Export("kernel32.dll", "GetProcAddress", {gdi32, cstr("D3DKMTEnumAdapters3")});
    const uint64_t enum2 = g.Export("kernel32.dll", "GetProcAddress", {gdi32, cstr("D3DKMTEnumAdapters2")});
    const uint64_t query = g.Export("kernel32.dll", "GetProcAddress", {gdi32, cstr("D3DKMTQueryAdapterInfo")});
    assert(enum3 && enum2 && query);
    auto call = [&g](uint64_t fn, uint64_t arg) { return static_cast<uint32_t>(g.Run(false, fn, 0, {arg}, nullptr)); };

    // EnumAdapters3: count, then the array; a short array is STATUS_BUFFER_TOO_SMALL.
    const uint64_t ea3 = g.Alloc(24), infos = g.Alloc(20 * 4);
    assert(call(enum3, ea3) == STATUS_SUCCESS && g.R32(ea3 + 8) == 1);
    g.ex.WriteU64(ea3 + 16, infos);
    g.ex.WriteU32(ea3 + 8, 0);
    assert(call(enum3, ea3) == STATUS_BUFFER_TOO_SMALL && g.R32(ea3 + 8) == 1);
    g.ex.WriteU32(ea3 + 8, 4);
    assert(call(enum3, ea3) == STATUS_SUCCESS && g.R32(ea3 + 8) == 1);
    const uint32_t handle = g.R32(infos);
    assert(handle != 0);
    assert(g.R32(infos + 4) == g.R32(desc1 + 296) && g.R32(infos + 8) == g.R32(desc1 + 300));   // DXGI's LUID
    assert(g.R32(infos + 12) >= 1);   // NumOfSources: the displays
    // EnumAdapters2 sees the same adapter.
    const uint64_t ea2 = g.Alloc(16), infos2 = g.Alloc(20);
    g.ex.WriteU32(ea2, 1);
    g.ex.WriteU64(ea2 + 8, infos2);
    assert(call(enum2, ea2) == STATUS_SUCCESS && g.R32(ea2) == 1 && g.R32(infos2) == handle);
    assert(g.R32(infos2 + 4) == g.R32(desc1 + 296));

    // QueryAdapterInfo: the usual four answer, the rest STATUS_NOT_SUPPORTED (each logged once).
    const uint64_t qai = g.Alloc(24), data = g.Alloc(2080);
    auto q = [&](uint32_t h, uint32_t type, uint32_t size) {
        g.ex.WriteU32(qai, h);
        g.ex.WriteU32(qai + 4, type);
        g.ex.WriteU64(qai + 8, data);
        g.ex.WriteU32(qai + 16, size);
        return call(query, qai);
    };
    g.ex.WriteU32(data, 3);   // KMTUMDVERSION_DX12
    assert(q(handle, 1, 524) == STATUS_SUCCESS && (g.R32(data + 4) & 0xFFFF) == 'C');            // UMDRIVERNAME
    assert(q(handle, 8, 2080) == STATUS_SUCCESS && (g.R32(data) & 0xFFFF) == 'A');               // ADAPTERREGISTRYINFO: "Apple..."
    assert(q(handle, 13, 4) == STATUS_SUCCESS && g.R32(data) >= 2000 && g.R32(data) <= 3100);   // DRIVERVERSION (WDDM 2.x)
    assert(q(handle, 15, 4) == STATUS_SUCCESS && (g.R32(data) & 0x3) == 0x3 && !(g.R32(data) & 0x4));   // render + display, not software
    assert(q(handle, 18, 8) == STATUS_NOT_SUPPORTED);                                // UMD_DRIVER_VERSION
    assert(q(handle, 13, 2) == STATUS_INVALID_PARAMETER);
    assert(q(handle + 4, 13, 4) == STATUS_INVALID_PARAMETER);
    // win32u carries the same entry points.
    g.ex.WriteU32(qai, handle);
    g.ex.WriteU32(qai + 4, 15);
    g.ex.WriteU32(qai + 16, 4);
    assert(g.Export("win32u.dll", "NtGdiDdDDIQueryAdapterInfo", {qai}) == STATUS_SUCCESS);
    assert(g.Export("win32u.dll", "D3DKMTEnumAdapters3", {ea3}) == STATUS_SUCCESS);

    assert(g.Release(adapter) == 0 && g.Release(factory) == 0);
    std::cout << "[x64_d3d12_bridge] AoM D3DKMT sequence OK (EnumAdapters3/2, QueryAdapterInfo 1/8/13/15, Setupapi NULL)"
              << std::endl;
}

// Batch 3 through the guest ABI (docs/d3d12-aom-primera-imagen.md, "Batch 3"): heaps, placed
// resources over the guest's UPLOAD memory, GetResourceAllocationInfo(1), GetCopyableFootprints
// and CopyTextureRegion both ways for a texture with mips. None of it may log "pending:".
void TestResourcesBridge() {
    Guest g;
    auto& br = *g.bridge;
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] no Metal 4 GPU: resource tests skipped" << std::endl;
        return;
    }
    const uint64_t adapter = g.R64(out);
    if (g.Export("d3d12.dll", "D3D12CreateDevice", {adapter, 0xb000, g.Put(IID_ID3D12Device), out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] D3D12CreateDevice unsupported here: resource tests skipped" << std::endl;
        return;
    }
    const uint64_t dev = g.R64(out);
    // Slots this test adds (d3d12.h order).
    constexpr int GetResourceAllocationInfo = 25, CreateReservedResource = 30, GetCopyableFootprints = 38,
                  GetResourceAllocationInfo1 = 56, HeapGetDesc = 8, CopyTextureRegion = 16, CopyResource = 17;

    // Guest structures.
    auto heap_desc = [&](uint64_t size, uint32_t type, uint32_t flags) {
        uint8_t b[48] = {};
        const uint32_t one = 1;
        std::memcpy(b, &size, 8);
        std::memcpy(b + 8, &type, 4);
        std::memcpy(b + 20, &one, 4);   // CreationNodeMask
        std::memcpy(b + 24, &one, 4);   // VisibleNodeMask
        std::memcpy(b + 40, &flags, 4);
        return g.Put(b, 48);
    };
    auto res_desc = [&](uint32_t dim, uint64_t w, uint32_t h, uint16_t mips, uint32_t fmt) {
        uint8_t b[56] = {};
        const uint32_t one = 1, row_major = dim == 1 ? 1u : 0u;
        const uint16_t one16 = 1;
        std::memcpy(b, &dim, 4);
        std::memcpy(b + 16, &w, 8);
        std::memcpy(b + 24, &h, 4);
        std::memcpy(b + 28, &one16, 2);
        std::memcpy(b + 30, &mips, 2);
        std::memcpy(b + 32, &fmt, 4);
        std::memcpy(b + 36, &one, 4);   // SampleDesc.Count
        std::memcpy(b + 44, &row_major, 4);
        return g.Put(b, 56);
    };
    auto sub_loc = [&](uint64_t res, uint32_t index) {
        uint8_t b[48] = {};
        std::memcpy(b, &res, 8);
        std::memcpy(b + 16, &index, 4);
        return g.Put(b, 48);
    };
    auto fp_loc = [&](uint64_t res, uint64_t layout) {   // layout: guest D3D12_PLACED_SUBRESOURCE_FOOTPRINT
        uint8_t b[48] = {};
        const uint32_t placed = 1;
        std::memcpy(b, &res, 8);
        std::memcpy(b + 8, &placed, 4);
        g.ex.ReadMem(layout, b + 16, 32);
        return g.Put(b, 48);
    };

    // Heaps: mixed buffers + textures is refused (ResourceHeapTier 1); GetDesc fills Alignment.
    assert(g.Hr(dev, slot::CreateHeap, {heap_desc(1 << 20, 1, 0), g.Put(IID_ID3D12Heap), out}) == E_INVALIDARG);
    assert(g.R64(out) == 0);
    const uint64_t up_heap = g.Create(dev, slot::CreateHeap, {heap_desc(1 << 20, 2, 0xC0)}, IID_ID3D12Heap);
    const uint64_t tex_heap = g.Create(dev, slot::CreateHeap1, {heap_desc(1 << 20, 1, 0x44), 0}, IID_ID3D12Heap);
    const uint64_t hd = g.Alloc(48);
    assert(g.Com(up_heap, HeapGetDesc, {hd}) == hd && g.R64(hd) == (1u << 20) && g.R32(hd + 8) == 2);
    assert(g.R64(hd + 32) == 65536 && g.R32(hd + 40) == 0xC0);

    // A 16x16 RGBA8 texture with its 5 mips: allocation info, footprints, placed in the texture heap.
    const uint64_t tdesc = res_desc(3, 16, 16, 0, 28);
    const uint64_t ai = g.Alloc(16), ai1 = g.Alloc(48);
    assert(g.Com(dev, GetResourceAllocationInfo, {ai, 0, 1, tdesc}) == ai);
    const uint64_t tex_size = g.R64(ai), tex_align = g.R64(ai + 8);
    assert(tex_size != ~0ull && tex_size >= 7684 && tex_align >= 65536 && tex_size % tex_align == 0);
    uint8_t two[112];
    g.ex.ReadMem(tdesc, two, 56);
    g.ex.ReadMem(res_desc(1, 1000, 1, 1, 0), two + 56, 56);
    assert(g.Com(dev, GetResourceAllocationInfo1, {ai, 0, 2, g.Put(two, 112), ai1}) == ai);
    assert(g.R64(ai1) == 0 && g.R64(ai1 + 16) == tex_size && g.R64(ai1 + 24) == tex_size && g.R64(ai1 + 40) == 65536);
    const uint64_t layouts = g.Alloc(5 * 32), rows = g.Alloc(5 * 4), sizes = g.Alloc(5 * 8), total = g.Alloc(8);
    g.Com(dev, GetCopyableFootprints, {tdesc, 0, 5, 0, layouts, rows, sizes, total});
    assert(g.R64(total) == 7684 && g.R32(layouts + 12) == 16 && g.R32(layouts + 24) == 256 && g.R32(rows) == 16);
    assert(g.R64(layouts + 32) == 4096 && g.R32(layouts + 32 + 12) == 8 && g.R64(sizes + 8) == 32);
    assert(g.R64(layouts + 4 * 32) == 7680 && g.R32(layouts + 4 * 32 + 12) == 1);
    g.Com(dev, GetCopyableFootprints, {tdesc, 4, 2, 0, layouts, 0, 0, total});   // past the last subresource
    assert(g.R64(total) == ~0ull);
    g.Com(dev, GetCopyableFootprints, {tdesc, 0, 5, 0, layouts, rows, sizes, total});
    const uint64_t tex = g.Create(dev, slot::CreatePlacedResource, {tex_heap, tex_align, tdesc, 0x400, 0}, IID_ID3D12Resource);
    assert(g.Hr(dev, slot::CreatePlacedResource, {tex_heap, 4096 + 512, tdesc, 0x400, 0, g.Put(IID_ID3D12Resource), out}) ==
           E_INVALIDARG);   // offset not aligned
    const uint64_t rd = g.Alloc(56);
    assert(g.Com(tex, slot::ResourceGetDesc, {rd}) == rd && (g.R32(rd + 28) >> 16) == 5);   // MipLevels filled in

    // Two placed buffers over the same bytes of the UPLOAD heap: one guest address, zero copies.
    const uint64_t bdesc = res_desc(1, 8192, 1, 1, 0);
    const uint64_t up_a = g.Create(dev, slot::CreatePlacedResource, {up_heap, 65536, bdesc, 0xAC3, 0}, IID_ID3D12Resource);
    const uint64_t up_b = g.Create(dev, slot::CreatePlacedResource, {up_heap, 65536, bdesc, 0xAC3, 0}, IID_ID3D12Resource);
    assert(br.RefCount(up_heap) == 3);   // the caller's reference + one per placed resource
    assert(g.Hr(up_a, slot::Map, {0, 0, out}) == S_OK);
    const uint64_t pa = g.R64(out);
    assert(g.Hr(up_b, slot::Map, {0, 0, out}) == S_OK && g.R64(out) == pa && pa);
    assert(g.Com(up_a, slot::GetGPUVirtualAddress) == g.Com(up_b, slot::GetGPUVirtualAddress));
    std::vector<uint8_t> pattern(8192);
    for (size_t i = 0; i < pattern.size(); ++i) pattern[i] = static_cast<uint8_t>(i * 5 + 17);
    g.ex.WriteMem(pa, pattern.data(), pattern.size());
    const uint32_t readback_heap[5] = {3, 0, 0, 1, 1};
    const uint64_t readback = g.Create(dev, slot::CreateCommittedResource, {g.Put(readback_heap, 20), 0, bdesc, 0x400, 0},
                                       IID_ID3D12Resource);
    const uint64_t copy = g.Create(dev, slot::CreatePlacedResource, {tex_heap, 2 * tex_align, tdesc, 0x400, 0},
                                   IID_ID3D12Resource);

    // Upload every mip through up_b, copy the texture whole (CopyResource), read every mip back.
    const uint32_t qdesc[4] = {0, 0, 0, 0};
    const uint64_t queue = g.Create(dev, slot::CreateCommandQueue, {g.Put(qdesc, 16)}, IID_ID3D12CommandQueue);
    const uint64_t alloc = g.Create(dev, slot::CreateCommandAllocator, {0}, IID_ID3D12CommandAllocator);
    const uint64_t list = g.Create(dev, slot::CreateCommandList, {0, 0, alloc, 0}, IID_ID3D12GraphicsCommandList);
    const uint64_t fence = g.Create(dev, slot::CreateFence, {0, 0}, IID_ID3D12Fence);
    auto transition = [&](uint64_t res, uint32_t before, uint32_t after) {
        uint8_t b[32] = {};
        const uint32_t all = 0xFFFFFFFFu;
        std::memcpy(b + 8, &res, 8);
        std::memcpy(b + 16, &all, 4);
        std::memcpy(b + 20, &before, 4);
        std::memcpy(b + 24, &after, 4);
        g.Com(list, slot::ResourceBarrier, {1, g.Put(b, 32)});
    };
    for (uint32_t i = 0; i < 5; ++i)
        g.Com(list, CopyTextureRegion, {sub_loc(tex, i), 0, 0, 0, fp_loc(up_b, layouts + 32 * i), 0});
    transition(tex, 0x400, 0x800);
    g.Com(list, CopyResource, {copy, tex});
    transition(copy, 0x400, 0x800);
    for (uint32_t i = 0; i < 5; ++i)
        g.Com(list, CopyTextureRegion, {fp_loc(readback, layouts + 32 * i), 0, 0, 0, sub_loc(copy, i), 0});
    assert(g.Hr(list, slot::Close) == S_OK);
    g.Com(queue, slot::ExecuteCommandLists, {1, g.Put(&list, 8)});
    assert(g.Hr(queue, slot::QueueSignal, {fence, 1}) == S_OK);
    assert(g.Hr(fence, slot::SetEventOnCompletion, {1, 0}) == S_OK);
    assert(g.Hr(readback, slot::Map, {0, 0, out}) == S_OK);
    std::vector<uint8_t> got(8192);
    g.ex.ReadMem(g.R64(out), got.data(), got.size());
    for (uint32_t i = 0; i < 5; ++i) {
        const uint64_t off = g.R64(layouts + 32 * i), row_size = g.R64(sizes + 8 * i);
        for (uint32_t r = 0; r < g.R32(rows + 4 * i); ++r)
            assert(std::memcmp(got.data() + off + r * 256, pattern.data() + off + r * 256, row_size) == 0);
    }

    // Tiled resources are not announced: CreateReservedResource stays a pending slot.
    assert(g.Hr(dev, CreateReservedResource, {tdesc, 0, 0, g.Put(IID_ID3D12Resource), out}) == E_NOTIMPL);
    for (const auto& kv : br.PendingCalls()) {
        const std::string& k = kv.first;
        assert(k.find("CreateHeap") == std::string::npos && k.find("CreatePlacedResource") == std::string::npos &&
               k.find("GetCopyableFootprints") == std::string::npos && k.find("CopyTextureRegion") == std::string::npos &&
               k.find("GetResourceAllocationInfo") == std::string::npos && k.find("CopyResource") == std::string::npos);
    }
    for (uint64_t o : {copy, readback, up_b, up_a, tex}) g.Release(o);
    assert(br.RefCount(up_heap) == 1 && g.Release(up_heap) == 0 && g.Release(tex_heap) == 0);
    std::cout << "[x64_d3d12_bridge] batch 3: heaps, placed aliases, footprints and texture copies OK" << std::endl;
}

// ID3D12Device6..10 and the debug-layer IIDs AoM asks for (wine/include/d3d12.idl,
// d3d12sdklayers.idl; ID3D12DebugCommandList from microsoft/DirectX-Headers). The device answers
// through Device10 with one vtable; the debug-layer interfaces are E_NOINTERFACE without a pending
// line because Windows answers the same when d3d12SDKLayers.dll is not loaded.
const Iid IID_ID3D12Device6 = MakeIid(0xc70b221b, 0x40e4, 0x4a17, {0x89, 0xaf, 0x02, 0x5a, 0x07, 0x27, 0xa6, 0xdc});
const Iid IID_ID3D12Device7 = MakeIid(0x5c014b53, 0x68a1, 0x4b9b, {0x8b, 0xd1, 0xdd, 0x60, 0x46, 0xb9, 0x35, 0x8b});
const Iid IID_ID3D12Device8 = MakeIid(0x9218e6bb, 0xf944, 0x4f7e, {0xa7, 0x5c, 0xb1, 0xb2, 0xc7, 0xb7, 0x01, 0xf3});
const Iid IID_ID3D12Device9 = MakeIid(0x4c80e962, 0xf032, 0x4f60, {0xbc, 0x9e, 0xeb, 0xc2, 0xcf, 0xa1, 0xd8, 0x3c});
const Iid IID_ID3D12Device10 = MakeIid(0x517f8718, 0xaa66, 0x49f9, {0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31});
const Iid IID_ID3D12InfoQueue = MakeIid(0x0742a90b, 0xc387, 0x483f, {0xb9, 0x46, 0x30, 0xa7, 0xe4, 0xe6, 0x14, 0x58});
const Iid IID_ID3D12DebugCommandList = MakeIid(0x09e0bf36, 0x54ac, 0x484f, {0x88, 0x47, 0x4b, 0xae, 0xea, 0xb6, 0x05, 0x3f});
const Iid IID_ID3D12GraphicsCommandList4 = MakeIid(0x8754318e, 0xd3a9, 0x4541, {0x98, 0xcf, 0x64, 0x5b, 0x50, 0xdc, 0x48, 0x74});
const Iid IID_ID3D12GraphicsCommandList5 = MakeIid(0x55050859, 0x4024, 0x474c, {0x87, 0xf5, 0x64, 0x72, 0xea, 0xee, 0x44, 0xea});

// A forced close: the executor goes away with everything the game created still alive. The device must be the last to go.
// A descriptor call looks its handles up among the live heaps only: with 20,000 more bridged objects alive (a loaded
// level's textures and buffers) it costs the same, and a released heap's handles are not found any more.
void TestDescriptorLookupScales() {
    Guest g;
    auto& br = *g.bridge;
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) return;
    if (g.Export("d3d12.dll", "#101", {g.R64(out), 0xb000, g.Put(IID_ID3D12Device), out}) != S_OK) return;
    const uint64_t dev = g.R64(out);
    const uint32_t desc[4] = {0, 8, 0, 0};
    const uint64_t pdesc = g.Put(desc, 16), h = g.Alloc(8);
    const uint64_t a = g.Create(dev, slot::CreateDescriptorHeap, {pdesc}, IID_ID3D12DescriptorHeap);
    const uint64_t b = g.Create(dev, slot::CreateDescriptorHeap, {pdesc}, IID_ID3D12DescriptorHeap);
    auto cpu = [&](uint64_t heap) { g.Com(heap, slot::GetCPUDescriptorHandleForHeapStart, {h}); return g.R64(h); };
    const uint64_t dst = cpu(a), src = cpu(b);
    const uint32_t inc = static_cast<uint32_t>(g.Com(dev, slot::GetDescriptorHandleIncrementSize, {0}));
    constexpr int kCopySimple = 24;
    auto best_us = [&] { // the fastest of 5 rounds of 200 calls
        double best = 1e9;
        for (int r = 0; r < 5; ++r) {
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 200; ++i) g.Com(dev, kCopySimple, {1, dst + inc * (i % 8), src + inc * (i % 8), 0});
            best = std::min(best, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
        }
        return best;
    };
    const double few = best_us();
    const uint64_t iid = g.Put(IID_ID3D12Fence);
    for (int i = 0; i < 20000; ++i) assert(g.Com(dev, slot::CreateFence, {0, 0, iid, out}) == S_OK);
    const double many = best_us();
    std::printf("[x64_d3d12_bridge] 200 CopyDescriptorsSimple: %.0f us, with 20000 more objects %.0f us\n", few, many);
    assert(many < 4 * few);
    auto missing = [&] {
        uint64_t n = 0;
        for (const auto& [name, count] : br.PendingCalls())
            if (name.find("CopyDescriptorsSimple") != std::string::npos) n += count;
        return n;
    };
    assert(missing() == 0);
    // One past the end of the higher heap: the two can be adjacent, and then the lower one's end is a valid handle.
    g.Com(dev, kCopySimple, {1, std::max(dst, src) + inc * 8, src, 0});
    assert(missing() == 1);
    assert(g.Release(b) == 0);
    g.Com(dev, kCopySimple, {1, dst, src, 0});
    assert(missing() == 2);
}

void TestForcedClose() {
    for (int round = 0; round < 8; ++round) { // the addresses, so the order of the object table, change every round
        Guest g;
        const uint64_t out = g.Alloc(8);
        assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
        if (g.Hr(g.R64(out), slot::EnumAdapters1, {0, out}) != S_OK ||
            g.Export("d3d12.dll", "D3D12CreateDevice", {g.R64(out), 0xb000, g.Put(IID_ID3D12Device), out}) != S_OK) {
            std::cout << "[x64_d3d12_bridge] no Metal 4 device: forced close skipped" << std::endl;
            return;
        }
        const uint64_t dev = g.R64(out);
        const uint32_t heap[5] = {1, 0, 0, 1, 1};   // D3D12_HEAP_TYPE_DEFAULT
        uint8_t desc[56] = {};                      // D3D12_RESOURCE_DESC: 4 x 4 RGBA8 texture
        const uint32_t dim = 3, h = 4, fmt = 28, samples = 1;
        const uint64_t w = 4;
        const uint16_t one = 1;
        std::memcpy(desc, &dim, 4);
        std::memcpy(desc + 16, &w, 8);
        std::memcpy(desc + 24, &h, 4);
        std::memcpy(desc + 28, &one, 2);
        std::memcpy(desc + 30, &one, 2);
        std::memcpy(desc + 32, &fmt, 4);
        std::memcpy(desc + 36, &samples, 4);
        const uint64_t heap_va = g.Put(heap, 20), desc_va = g.Put(desc, 56);
        for (int i = 0; i < 400; ++i) {
            g.ex.HeapAlloc(16 * (1 + (i * i * (2 * round + 1)) % 251), false);
            assert(g.Create(dev, slot::CreateCommittedResource, {heap_va, 0, desc_va, 0, 0}, IID_ID3D12Resource));
        }
        assert(g.bridge->LiveObjects() > 400);
    }
    std::cout << "[x64_d3d12_bridge] forced close with live objects OK" << std::endl;
}

void TestDeviceInterfaces() {
    Guest g;
    auto& br = *g.bridge;
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] no Metal 4 GPU: Device6..10 tests skipped" << std::endl;
        return;
    }
    const uint64_t adapter = g.R64(out);
    if (g.Export("d3d12.dll", "D3D12CreateDevice", {adapter, 0xb000, g.Put(IID_ID3D12Device), out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] D3D12CreateDevice unsupported here: Device6..10 tests skipped" << std::endl;
        return;
    }
    const uint64_t dev = g.R64(out);
    // Device slots past Device5 (d3d12.idl order: Device5 ends at 64).
    constexpr int SetBackgroundProcessingMode = 65, GetResourceAllocationInfo1 = 56, GetResourceAllocationInfo2 = 68,
                  CreateCommittedResource2 = 69, CreatePlacedResource1 = 70, GetCopyableFootprints = 38,
                  GetCopyableFootprints1 = 72, ShaderCacheControl = 74, CreateCommandQueue1 = 75,
                  CreateCommittedResource3 = 76;

    // QueryInterface: the same pointer for Device6..10, one reference each, balanced by Release.
    assert(br.RefCount(dev) == 1);
    for (const Iid* iid : {&IID_ID3D12Device6, &IID_ID3D12Device7, &IID_ID3D12Device8, &IID_ID3D12Device9,
                           &IID_ID3D12Device10}) {
        g.ex.WriteU64(out, 0);
        assert(g.Hr(dev, slot::QI, {g.Put(*iid), out}) == S_OK && g.R64(out) == dev);
        assert(br.RefCount(dev) == 2 && g.Release(dev) == 1);
    }
    // Debug-layer interfaces: E_NOINTERFACE, *ppv = NULL, no reference, no pending line.
    g.ex.WriteU64(out, 0xdead);
    assert(g.Hr(dev, slot::QI, {g.Put(IID_ID3D12InfoQueue), out}) == E_NOINTERFACE && g.R64(out) == 0);
    assert(br.RefCount(dev) == 1);
    const uint64_t alloc = g.Create(dev, slot::CreateCommandAllocator, {0}, IID_ID3D12CommandAllocator);
    const uint64_t list = g.Create(dev, slot::CreateCommandList, {0, 0, alloc, 0}, IID_ID3D12GraphicsCommandList);
    assert(g.Hr(list, slot::QI, {g.Put(IID_ID3D12GraphicsCommandList4), out}) == S_OK && g.R64(out) == list);
    assert(g.Release(list) == 1);
    g.ex.WriteU64(out, 0xdead);
    assert(g.Hr(list, slot::QI, {g.Put(IID_ID3D12DebugCommandList), out}) == E_NOINTERFACE && g.R64(out) == 0);
    assert(br.RefCount(list) == 1);
    for (const auto& kv : br.PendingCalls())
        assert(kv.first.find("{0742a90b") == std::string::npos && kv.first.find("{09e0bf36") == std::string::npos);
    // Type probes: ID3D12Resource asked of an allocator and a list is E_NOINTERFACE, *ppv = NULL,
    // no reference and no pending line (Windows: neither is a resource; AoM asks ~950 times).
    for (const uint64_t obj : {alloc, list}) {
        g.ex.WriteU64(out, 0xdead);
        assert(g.Hr(obj, slot::QI, {g.Put(IID_ID3D12Resource), out}) == E_NOINTERFACE && g.R64(out) == 0);
        assert(br.RefCount(obj) == 1);
    }
    for (const auto& kv : br.PendingCalls()) assert(kv.first.find("{696442be") == std::string::npos);
    // An interface the bridge does not have yet is still a pending line (CommandList5 here).
    assert(g.Hr(list, slot::QI, {g.Put(IID_ID3D12GraphicsCommandList5), out}) == E_NOINTERFACE);
    assert(br.PendingCalls().count("ID3D12GraphicsCommandList4::QueryInterface {55050859-4024-474c-87f5-6472eaee44ea}") == 1);
    assert(g.Hr(list, slot::Close) == S_OK);

    // D3D12_RESOURCE_DESC1 (64 bytes): DESC's fields + SamplerFeedbackMipRegion at +52.
    auto desc1 = [&](uint32_t dim, uint64_t w, uint32_t h, uint16_t mips, uint32_t fmt, uint32_t mip_region = 0) {
        uint8_t b[64] = {};
        const uint32_t one = 1, row_major = dim == 1 ? 1u : 0u;
        const uint16_t one16 = 1;
        std::memcpy(b, &dim, 4);
        std::memcpy(b + 16, &w, 8);
        std::memcpy(b + 24, &h, 4);
        std::memcpy(b + 28, &one16, 2);
        std::memcpy(b + 30, &mips, 2);
        std::memcpy(b + 32, &fmt, 4);
        std::memcpy(b + 36, &one, 4);
        std::memcpy(b + 44, &row_major, 4);
        std::memcpy(b + 52, &mip_region, 4);
        return g.Put(b, 64);
    };
    // GetResourceAllocationInfo2 walks DESC1 (stride 64) and agrees with GetResourceAllocationInfo1 (stride 56).
    const uint64_t tex1 = desc1(3, 16, 16, 0, 28), buf1 = desc1(1, 1000, 1, 1, 0);
    uint8_t two1[128], two[112];
    g.ex.ReadMem(tex1, two1, 64);
    g.ex.ReadMem(buf1, two1 + 64, 64);
    std::memcpy(two, two1, 56);
    std::memcpy(two + 56, two1 + 64, 56);
    std::memset(two + 52, 0, 4);
    std::memset(two + 108, 0, 4);
    const uint64_t ai = g.Alloc(16), ai1 = g.Alloc(48), bi = g.Alloc(16), bi1 = g.Alloc(48);
    assert(g.Com(dev, GetResourceAllocationInfo1, {ai, 0, 2, g.Put(two, 112), ai1}) == ai);
    assert(g.Com(dev, GetResourceAllocationInfo2, {bi, 0, 2, g.Put(two1, 128), bi1}) == bi);
    uint8_t a[64], b[64];
    g.ex.ReadMem(ai, a, 16);
    g.ex.ReadMem(bi, b, 16);
    assert(std::memcmp(a, b, 16) == 0 && g.R64(bi) != ~0ull);
    g.ex.ReadMem(ai1, a, 48);
    g.ex.ReadMem(bi1, b, 48);
    assert(std::memcmp(a, b, 48) == 0 && g.R64(bi1 + 24) == 65536);   // the buffer at offset 64 KiB

    // GetCopyableFootprints1 reads DESC1 as GetCopyableFootprints reads DESC.
    const uint64_t t0 = g.Alloc(8), t1 = g.Alloc(8);
    g.Com(dev, GetCopyableFootprints, {g.Put(two, 56), 0, 5, 0, 0, 0, 0, t0});
    g.Com(dev, GetCopyableFootprints1, {tex1, 0, 5, 0, 0, 0, 0, t1});
    assert(g.R64(t0) == 7684 && g.R64(t1) == 7684);

    // CreateCommittedResource2: a DESC1 buffer; a mip region (no sampler feedback) or a protected
    // session is E_INVALIDARG with *ppv = NULL.
    const uint32_t default_heap[5] = {1, 0, 0, 1, 1};
    const uint64_t hp = g.Put(default_heap, 20);
    const uint64_t buffer = g.Create(dev, CreateCommittedResource2, {hp, 0, desc1(1, 4096, 1, 1, 0), 0, 0, 0},
                                     IID_ID3D12Resource);
    const uint64_t rd = g.Alloc(56);
    assert(g.Com(buffer, slot::ResourceGetDesc, {rd}) == rd && g.R64(rd + 16) == 4096);
    g.ex.WriteU64(out, 0xdead);
    assert(g.Hr(dev, CreateCommittedResource2, {hp, 0, desc1(3, 16, 16, 1, 28, 4), 0, 0, 0, g.Put(IID_ID3D12Resource), out}) ==
           E_INVALIDARG && g.R64(out) == 0);
    g.ex.WriteU64(out, 0xdead);
    assert(g.Hr(dev, CreateCommittedResource2, {hp, 0, desc1(1, 4096, 1, 1, 0), 0, 0, 0x1234, g.Put(IID_ID3D12Resource), out}) ==
           E_INVALIDARG && g.R64(out) == 0);

    // CreatePlacedResource1 in a buffer heap keeps a reference on the heap.
    uint8_t hdesc[48] = {};
    const uint64_t hsize = 1 << 20;
    const uint32_t upload = 2, one = 1, buffers_only = 0xC0;
    std::memcpy(hdesc, &hsize, 8);
    std::memcpy(hdesc + 8, &upload, 4);
    std::memcpy(hdesc + 20, &one, 4);
    std::memcpy(hdesc + 24, &one, 4);
    std::memcpy(hdesc + 40, &buffers_only, 4);
    const uint64_t heap = g.Create(dev, slot::CreateHeap, {g.Put(hdesc, 48)}, IID_ID3D12Heap);
    const uint64_t placed = g.Create(dev, CreatePlacedResource1, {heap, 0, desc1(1, 8192, 1, 1, 0), 0xAC3, 0},
                                     IID_ID3D12Resource);
    assert(br.RefCount(heap) == 2);
    assert(g.Hr(placed, slot::Map, {0, 0, out}) == S_OK && g.R64(out) != 0);
    g.ex.WriteU64(out, 0xdead);
    assert(g.Hr(dev, CreatePlacedResource1, {heap, 0, desc1(1, 8192, 1, 1, 0, 2), 0xAC3, 0, g.Put(IID_ID3D12Resource), out}) ==
           E_INVALIDARG && g.R64(out) == 0);

    // CreateCommandQueue1: the creator ID is accepted; the queue reports its description.
    const uint32_t qdesc[4] = {2, 0, 0, 0};   // COMPUTE
    const uint64_t queue = g.Create(dev, CreateCommandQueue1, {g.Put(qdesc, 16), g.Put(IID_ID3D12Device10)},
                                    IID_ID3D12CommandQueue);
    const uint64_t qd = g.Alloc(16);
    assert(g.Com(queue, slot::QueueGetDesc, {qd}) == qd && g.R32(qd) == 2);

    // Methods with no Metal mapping are pending slots with E_NOTIMPL.
    assert(g.Hr(dev, SetBackgroundProcessingMode, {0, 0, 0, 0}) == E_NOTIMPL);
    assert(g.Hr(dev, ShaderCacheControl, {1, 1}) == E_NOTIMPL);
    assert(g.Hr(dev, CreateCommittedResource3, {hp, 0, desc1(1, 4096, 1, 1, 0), 0, 0, 0, 0, 0, g.Put(IID_ID3D12Resource), out}) ==
           E_NOTIMPL);
    assert(br.PendingCalls().count("ID3D12Device10::SetBackgroundProcessingMode") == 1);
    assert(br.PendingCalls().count("ID3D12Device10::GetResourceAllocationInfo2") == 0);
    assert(br.PendingCalls().count("ID3D12Device10::CreateCommandQueue1") == 0);

    for (uint64_t o : {queue, placed, buffer, list, alloc}) g.Release(o);
    assert(g.Release(heap) == 0);
    assert(g.Release(dev) == 0);
    assert(g.Release(adapter) == 0);
    assert(g.Release(factory) == 0);
    assert(br.LiveObjects() == 0);
    std::cout << "[x64_d3d12_bridge] Device6..10 QueryInterface and Device8/9 methods OK" << std::endl;
}

// ClearUnorderedAccessViewUint / Float through the guest vtable (AoM Retold calls the Float one
// 48 times; both were E_NOTIMPL): a raw buffer view cleared whole and through a rect, in order
// with the copies around it, and a float clear of it skipped (no format: invalid).
void TestUavClearBridge() {
    Guest g;
    auto& br = *g.bridge;
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] no Metal 4 GPU: UAV clear tests skipped" << std::endl;
        return;
    }
    const uint64_t adapter = g.R64(out);
    if (g.Export("d3d12.dll", "D3D12CreateDevice", {adapter, 0xb000, g.Put(IID_ID3D12Device), out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] D3D12CreateDevice unsupported here: UAV clear tests skipped" << std::endl;
        return;
    }
    const uint64_t dev = g.R64(out);
    constexpr int CreateUnorderedAccessView = 19, ClearUnorderedAccessViewUint = 49, ClearUnorderedAccessViewFloat = 50;
    constexpr uint32_t kWords = 64;
    auto buf_desc = [&](uint32_t flags) {
        uint8_t b[56] = {};
        const uint32_t dim = 1, one = 1, row_major = 1;
        const uint64_t w = kWords * 4;
        const uint16_t one16 = 1;
        std::memcpy(b, &dim, 4);
        std::memcpy(b + 16, &w, 8);
        std::memcpy(b + 24, &one, 4);
        std::memcpy(b + 28, &one16, 2);
        std::memcpy(b + 30, &one16, 2);
        std::memcpy(b + 36, &one, 4);   // SampleDesc.Count
        std::memcpy(b + 44, &row_major, 4);
        std::memcpy(b + 48, &flags, 4);
        return g.Put(b, 56);
    };
    const uint32_t default_heap[5] = {1, 0, 0, 1, 1}, upload_heap[5] = {2, 0, 0, 1, 1}, readback_heap[5] = {3, 0, 0, 1, 1};
    const uint64_t buf = g.Create(dev, slot::CreateCommittedResource, {g.Put(default_heap, 20), 0, buf_desc(0x4), 0x400, 0},
                                  IID_ID3D12Resource);
    const uint64_t up = g.Create(dev, slot::CreateCommittedResource, {g.Put(upload_heap, 20), 0, buf_desc(0), 0xAC3, 0},
                                 IID_ID3D12Resource);
    const uint64_t rb = g.Create(dev, slot::CreateCommittedResource, {g.Put(readback_heap, 20), 0, buf_desc(0), 0x400, 0},
                                 IID_ID3D12Resource);
    assert(g.Hr(up, slot::Map, {0, 0, out}) == S_OK);
    std::vector<uint32_t> pattern(kWords);
    for (uint32_t i = 0; i < kWords; ++i) pattern[i] = 0x01010101u * (i % 7 + 1);
    g.ex.WriteMem(g.R64(out), pattern.data(), kWords * 4);

    // CPU-only CBV_SRV_UAV heap; a raw view (R32_TYPELESS, RAW) of words [16, 48).
    const uint32_t heap_desc[4] = {0, 4, 0, 0};
    const uint64_t heap = g.Create(dev, slot::CreateDescriptorHeap, {g.Put(heap_desc, 16)}, IID_ID3D12DescriptorHeap);
    const uint64_t h_ret = g.Alloc(8);
    assert(g.Com(heap, slot::GetCPUDescriptorHandleForHeapStart, {h_ret}) == h_ret);
    const uint64_t cpu = g.R64(h_ret);
    uint8_t ud[40] = {};
    const uint32_t r32_typeless = 39, dim_buffer = 1, num = 32, raw_flag = 1;
    const uint64_t first = 16;
    std::memcpy(ud, &r32_typeless, 4);
    std::memcpy(ud + 4, &dim_buffer, 4);
    std::memcpy(ud + 8, &first, 8);
    std::memcpy(ud + 16, &num, 4);
    std::memcpy(ud + 32, &raw_flag, 4);
    g.Com(dev, CreateUnorderedAccessView, {buf, 0, g.Put(ud, 40), cpu});

    const uint32_t qdesc[4] = {0, 0, 0, 0};
    const uint64_t queue = g.Create(dev, slot::CreateCommandQueue, {g.Put(qdesc, 16)}, IID_ID3D12CommandQueue);
    const uint64_t alloc = g.Create(dev, slot::CreateCommandAllocator, {0}, IID_ID3D12CommandAllocator);
    const uint64_t list = g.Create(dev, slot::CreateCommandList, {0, 0, alloc, 0}, IID_ID3D12GraphicsCommandList);
    const uint64_t fence = g.Create(dev, slot::CreateFence, {0, 0}, IID_ID3D12Fence);
    const uint32_t values[4] = {0xCAFEF00Du, 1, 2, 3}, ones[4] = {0x55555555u, 0, 0, 0};
    const float fvalues[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const int32_t rect[4] = {4, 0, 8, 1};   // view elements [4, 8) = words [20, 24)
    g.Com(list, slot::CopyBufferRegion, {buf, 0, up, 0, kWords * 4});
    g.Com(list, ClearUnorderedAccessViewUint, {0, cpu, buf, g.Put(values, 16), 0, 0});
    g.Com(list, ClearUnorderedAccessViewUint, {0, cpu, buf, g.Put(ones, 16), 1, g.Put(rect, 16)});
    g.Com(list, ClearUnorderedAccessViewFloat, {0, cpu, buf, g.Put(fvalues, 16), 0, 0});
    g.Com(list, slot::CopyBufferRegion, {rb, 0, buf, 0, kWords * 4});
    assert(g.Hr(list, slot::Close) == S_OK);
    g.Com(queue, slot::ExecuteCommandLists, {1, g.Put(&list, 8)});
    assert(g.Hr(queue, slot::QueueSignal, {fence, 1}) == S_OK);
    assert(g.Hr(fence, slot::SetEventOnCompletion, {1, 0}) == S_OK);
    assert(g.Hr(rb, slot::Map, {0, 0, out}) == S_OK);
    std::vector<uint32_t> got(kWords);
    g.ex.ReadMem(g.R64(out), got.data(), kWords * 4);
    for (uint32_t i = 0; i < kWords; ++i) {
        uint32_t want = pattern[i];
        if (i >= 16 && i < 48) want = 0xCAFEF00Du;
        if (i >= 20 && i < 24) want = 0x55555555u;
        assert(got[i] == want);
    }
    for (const auto& kv : br.PendingCalls()) assert(kv.first.find("ClearUnorderedAccessView") == std::string::npos);
    for (uint64_t o : {fence, list, alloc, queue, heap, rb, up, buf}) g.Release(o);
    std::cout << "[x64_d3d12_bridge] ClearUnorderedAccessViewUint / Float on a raw buffer view OK" << std::endl;
}

// The identity every adapter query answers with (Esteban's rule, Lote 74): the real Apple GPU,
// never another brand and never zeros -- VendorId 0x106B and a DeviceId != 0, the same in GetDesc,
// GetDesc1, GetDesc2 and GetDesc3 and the same on a second enumeration, with the real VRAM. AoM
// Retold's checkMinimumSpec read VendorId = 0 / DeviceId = 0 and reported an unknown GPU.
void TestAdapterIdentity() {
    Guest g;
    const uint64_t out = g.Alloc(8);
    assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
    const uint64_t factory = g.R64(out);
    if (g.Hr(factory, slot::EnumAdapters1, {0, out}) != S_OK) {
        std::cout << "[x64_d3d12_bridge] no Metal 4 GPU: adapter identity test skipped" << std::endl;
        g.Release(factory);
        return;
    }
    const uint64_t adapter = g.R64(out);
    const uint64_t d0 = g.Alloc(304), d1 = g.Alloc(312), d2 = g.Alloc(320), d3 = g.Alloc(320);
    assert(g.Hr(adapter, slot2::AdapterGetDesc, {d0}) == S_OK);      // DXGI_ADAPTER_DESC (304)
    assert(g.Hr(adapter, slot::AdapterGetDesc1, {d1}) == S_OK);      // DXGI_ADAPTER_DESC1 (312)
    assert(g.Hr(adapter, slot2::GetDesc2, {d2}) == S_OK);
    assert(g.Hr(adapter, slot2::GetDesc3, {d3}) == S_OK);
    const uint32_t vendor = g.R32(d1 + 256), device = g.R32(d1 + 260);
    if (!std::getenv("MACKY_DXGI_VENDOR")) assert(vendor == 0x106B);   // the real Apple GPU
    assert(device != 0);                                               // never "unknown GPU"
    assert(g.R32(d0 + 256) == vendor && g.R32(d0 + 260) == device);
    assert(g.R32(d2 + 256) == vendor && g.R32(d2 + 260) == device);
    assert(g.R32(d3 + 256) == vendor && g.R32(d3 + 260) == device);
    assert(g.R64(d1 + 272) > 0 && g.R64(d1 + 288) > 0);   // real VRAM (dedicated + shared)
    // A second enumeration of the same GPU answers the same identity (deterministic DeviceId).
    assert(g.Hr(factory, slot::EnumAdapters1, {0, out}) == S_OK);
    const uint64_t adapter2 = g.R64(out);
    const uint64_t d1b = g.Alloc(312);
    assert(g.Hr(adapter2, slot::AdapterGetDesc1, {d1b}) == S_OK);
    assert(g.R32(d1b + 256) == vendor && g.R32(d1b + 260) == device);
    g.Release(adapter2);
    g.Release(adapter);
    g.Release(factory);
    std::printf("[x64_d3d12_bridge] adapter identity: VendorId 0x%04X DeviceId 0x%04X (Apple, deterministic)\n",
                vendor, device);
}

} // namespace

// Root signatures the game creates are kept as <dir>/<fnv64>.rts0 (AoM's global bindless root
// signature feeds PrepareDxil on the next launch). Count them, and check one is a parseable RTS0.
size_t CountRts0(const std::string& dir, std::string* first) {
    size_t n = 0;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() > 5 && name.compare(name.size() - 5, 5, ".rts0") == 0) {
                if (first && first->empty()) *first = dir + "/" + name;
                ++n;
            }
        }
        closedir(d);
    }
    return n;
}

// d3dcompiler_47.dll!D3DCompile with DXC: the two Dear ImGui 1.88 DX12 sources AoMRT compiles in
// ImGui_ImplDX12_CreateDeviceObjects (0x141777100; VS 733 B at 0x1442bc1e0, PS 446 B at 0x1442bc4d0,
// vs_5_0 / ps_5_0, flags 0, no name / defines / include). They must come back as DXIL the bridge turns
// into a usable PSO with ImGui's root signature; a second compiler over the same cache does not run
// DXC; an invalid source answers E_FAIL with the messages blob.
const char kImGuiVs[] =
    "cbuffer vertexBuffer : register(b0) { float4x4 ProjectionMatrix; };\n"
    "struct VS_INPUT { float2 pos : POSITION; float4 col : COLOR0; float2 uv  : TEXCOORD0; };\n"
    "struct PS_INPUT { float4 pos : SV_POSITION; float4 col : COLOR0; float2 uv  : TEXCOORD0; };\n"
    "PS_INPUT main(VS_INPUT input) { PS_INPUT output;\n"
    "  output.pos = mul( ProjectionMatrix, float4(input.pos.xy, 0.f, 1.f));\n"
    "  output.col = input.col; output.uv  = input.uv; return output; }\n";
const char kImGuiPs[] =
    "struct PS_INPUT { float4 pos : SV_POSITION; float4 col : COLOR0; float2 uv  : TEXCOORD0; };\n"
    "SamplerState sampler0 : register(s0);\n"
    "Texture2D texture0 : register(t0);\n"
    "float4 main(PS_INPUT input) : SV_Target {\n"
    "  float4 out_col = input.col * texture0.Sample(sampler0, input.uv); return out_col; }\n";

void TestD3DCompile() {
    using namespace macky::d3d12;
    std::string t;
    assert(MapD3DCompileTarget("vs_5_0", &t) && t == "vs_6_0");
    assert(MapD3DCompileTarget("ps_4_0_level_9_3", &t) && t == "ps_6_0");
    assert(MapD3DCompileTarget("cs_6_5", &t) && t == "cs_6_5");
    assert(!MapD3DCompileTarget("fx_5_0", &t) && !MapD3DCompileTarget("vs", &t) && !MapD3DCompileTarget("lib_5_0", &t));
    {
        HlslCompileRequest r;
        r.entry = "main";
        r.target = "ps_5_0";
        r.flags1 = (1u << 2) | (1u << 3) | (1u << 18);
        r.defines = {{"A", "2"}, {"B", ""}};
        const std::vector<std::string> a = DxcArgumentsFor(r, "ps_6_0");
        const std::vector<std::string> want = {"-E", "main", "-T", "ps_6_0", "-D", "A=2", "-D", "B=1", "-HV", "2018",
                                               "-Od", "-Zpr", "-WX"};
        assert(a == want);
    }
    if (DxcLibraryPath().empty()) {
        std::cout << "[x64_d3d12_bridge] DXC (libdxcompiler) not available: D3DCompile tests skipped" << std::endl;
        return;
    }
    char tmpl[] = "/tmp/macky_d3dcompile_XXXXXX";
    const std::string cache = mkdtemp(tmpl) ? std::string(tmpl) : std::string();
    assert(!cache.empty());
    std::vector<uint8_t> vs, ps;
    {
        macky::X64D3d12BridgeConfig cfg;
        auto hc = std::shared_ptr<HlslCompiler>(CreateDxcHlslCompiler(cache));
        assert(hc->Available());
        cfg.hlsl_compiler = hc;
        Guest g(cfg);
        auto compile = [&g](const char* src, const char* target, uint64_t defines, uint32_t* hr, uint64_t* err) {
            const uint64_t code_pp = g.Alloc(8), err_pp = g.Alloc(8);
            const uint64_t s = g.Put(src, std::strlen(src)), entry = g.Put("main", 5), tgt = g.Put(target, std::strlen(target) + 1);
            *hr = static_cast<uint32_t>(g.Export("d3dcompiler_47.dll", "D3DCompile",
                                                 {s, std::strlen(src), 0, defines, 0, entry, tgt, 0, 0, code_pp, err_pp}));
            *err = g.R64(err_pp);
            return g.R64(code_pp);
        };
        uint32_t hr = 0;
        uint64_t err = 0;
        const uint64_t vs_blob = compile(kImGuiVs, "vs_5_0", 0, &hr, &err);
        assert(hr == S_OK && vs_blob && err == 0);
        const uint64_t ps_blob = compile(kImGuiPs, "ps_5_0", 0, &hr, &err);
        assert(hr == S_OK && ps_blob && err == 0);
        vs = BlobBytes(g, vs_blob);
        ps = BlobBytes(g, ps_blob);
        for (const auto* b : {&vs, &ps}) {
            assert(b->size() > 32 && std::memcmp(b->data(), "DXBC", 4) == 0);
            bool signed_digest = false;   // DXC's validator fills the container digest (bytes 4..19)
            for (int i = 4; i < 20; ++i) signed_digest = signed_digest || (*b)[i] != 0;
            assert(signed_digest);
        }
        assert(hc->DxcCompiles() == 2);
        // ID3DBlob is a real COM object: QueryInterface(IID_ID3DBlob), AddRef, Release.
        {
            const Iid iid_blob = MakeIid(0x8ba5fb08, 0x5195, 0x40e2, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02});
            const uint64_t out = g.Alloc(8);
            assert(g.Hr(vs_blob, slot::QI, {g.Put(iid_blob), out}) == S_OK && g.R64(out) == vs_blob);
            assert(g.bridge->RefCount(vs_blob) == 2);
            assert(g.Release(vs_blob) == 1);
        }
        // Defines (D3D_SHADER_MACRO {Name, Definition}, null-terminated).
        {
            const uint64_t name = g.Put("COLOR_VALUE", 12), val = g.Put("float4(1, 0, 0, 1)", 19);
            const uint64_t macros[4] = {name, val, 0, 0};
            const uint64_t blob = compile("float4 main() : SV_Target { return COLOR_VALUE; }\n", "ps_5_0",
                                          g.Put(macros, sizeof(macros)), &hr, &err);
            assert(hr == S_OK && blob);
        }
        // Invalid source: E_FAIL, no code, the messages blob says why.
        const uint64_t bad = compile("float4 main() : SV_Target { return undefined_symbol; }\n", "ps_5_0", 0, &hr, &err);
        assert(hr == 0x80004005u && bad == 0 && err != 0);
        const std::vector<uint8_t> msg = BlobBytes(g, err);
        const std::string text(msg.begin(), msg.end());
        assert(text.find("undefined_symbol") != std::string::npos && text.find("error") != std::string::npos);

        // The DXIL reaches a usable PSO through the bridge with ImGui 1.88's root signature
        // (16 root constants b0 for the VS, one SRV table t0 for the PS, static sampler s0).
        if (MetalShaderConverterLinked()) {
            auto& br = *g.bridge;
            const uint64_t out = g.Alloc(8);
            assert(g.Export("dxgi.dll", "CreateDXGIFactory1", {g.Put(IID_IDXGIFactory4), out}) == S_OK);
            const uint64_t factory = g.R64(out);
            assert(g.Hr(factory, slot::EnumAdapters1, {0, out}) == S_OK);
            const uint64_t adapter = g.R64(out);
            assert(g.Export("d3d12.dll", "#101", {adapter, 0xb000, g.Put(IID_ID3D12Device), out}) == S_OK);
            const uint64_t dev = g.R64(out);
            RootSignatureDesc rsd;
            rsd.flags = 0x1 | 0x4 | 0x8 | 0x10;   // ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | DENY_HULL/DOMAIN/GEOMETRY
            RootParameter consts, table;
            consts.type = kRootParam32BitConstants;
            consts.num_32bit_values = 16;
            consts.visibility = 1;
            table.visibility = 5;
            table.ranges.push_back({kRangeSrv, 1, 0, 0, 0, 0});
            rsd.params = {consts, table};
            StaticSampler smp;
            smp.filter = 0x15;
            smp.comparison_func = 8;
            smp.visibility = 5;
            rsd.samplers = {smp};
            std::vector<uint8_t> blob;
            std::string serr;
            assert(SerializeRootSignature(rsd, blob, serr));
            const uint64_t root_sig =
                g.Create(dev, slot::CreateRootSignature, {0, g.Put(blob.data(), blob.size()), blob.size()}, IID_ID3D12RootSignature);
            const size_t pending_before = br.PendingCalls().size();
            uint8_t pso[656] = {};
            const uint64_t vs_va = g.Com(vs_blob, slot::GetBufferPointer), ps_va = g.Com(ps_blob, slot::GetBufferPointer);
            const uint64_t vs_len = vs.size(), ps_len = ps.size();
            std::memcpy(pso, &root_sig, 8);
            std::memcpy(pso + 8, &vs_va, 8);
            std::memcpy(pso + 16, &vs_len, 8);
            std::memcpy(pso + 24, &ps_va, 8);
            std::memcpy(pso + 32, &ps_len, 8);
            const uint32_t mask = 0xF, all = 0xFFFFFFFFu, solid = 3, none = 1, tri = 3, one = 1, rgba8 = 28, rg32f = 16;
            std::memcpy(pso + 128 + 36, &mask, 4);
            std::memcpy(pso + 448, &all, 4);
            std::memcpy(pso + 452, &solid, 4);
            std::memcpy(pso + 456, &none, 4);
            std::memcpy(pso + 452 + 24, &one, 4);
            // ImDrawVert: pos (R32G32_FLOAT) @0, uv (R32G32_FLOAT) @8, col (R8G8B8A8_UNORM) @16.
            uint8_t elems[3][32] = {};
            const uint64_t n_pos = g.Put("POSITION", 9), n_uv = g.Put("TEXCOORD", 9), n_col = g.Put("COLOR", 6);
            const uint32_t eight = 8, sixteen = 16;
            std::memcpy(elems[0], &n_pos, 8);
            std::memcpy(elems[0] + 12, &rg32f, 4);
            std::memcpy(elems[1], &n_uv, 8);
            std::memcpy(elems[1] + 12, &rg32f, 4);
            std::memcpy(elems[1] + 20, &eight, 4);
            std::memcpy(elems[2], &n_col, 8);
            std::memcpy(elems[2] + 12, &rgba8, 4);
            std::memcpy(elems[2] + 20, &sixteen, 4);
            const uint64_t elems_va = g.Put(elems, sizeof(elems));
            const uint32_t three = 3;
            std::memcpy(pso + 552, &elems_va, 8);
            std::memcpy(pso + 560, &three, 4);
            std::memcpy(pso + 572, &tri, 4);
            std::memcpy(pso + 576, &one, 4);
            std::memcpy(pso + 580, &rgba8, 4);
            std::memcpy(pso + 616, &one, 4);
            const uint64_t pipeline = g.Create(dev, slot::CreateGraphicsPipelineState, {g.Put(pso, sizeof(pso))}, IID_ID3D12PipelineState);
            assert(pipeline != 0);
            if (br.PendingCalls().size() != pending_before)
                for (const auto& kv : br.PendingCalls()) std::fprintf(stderr, "  pending %s x%llu\n", kv.first.c_str(), (unsigned long long)kv.second);
            assert(br.PendingCalls().size() == pending_before);   // usable: no "created but cannot draw"
            std::cout << "[x64_d3d12_bridge] D3DCompile ImGui VS/PS -> DXIL -> PSO OK (" << vs.size() << " + " << ps.size()
                      << " bytes)" << std::endl;
        }
    }
    {
        // Second run: a new compiler over the same cache serves both without DXC.
        macky::X64D3d12BridgeConfig cfg;
        auto hc = std::shared_ptr<HlslCompiler>(CreateDxcHlslCompiler(cache));
        cfg.hlsl_compiler = hc;
        Guest g(cfg);
        const uint64_t code_pp = g.Alloc(8);
        const uint64_t s = g.Put(kImGuiVs, std::strlen(kImGuiVs)), entry = g.Put("main", 5), tgt = g.Put("vs_5_0", 7);
        assert(g.Export("d3dcompiler_47.dll", "D3DCompile", {s, std::strlen(kImGuiVs), 0, 0, 0, entry, tgt, 0, 0, code_pp, 0}) == S_OK);
        assert(BlobBytes(g, g.R64(code_pp)) == vs && hc->DxcCompiles() == 0);
    }
    if (DIR* d = opendir(cache.c_str())) {
        while (dirent* e = readdir(d)) if (e->d_name[0] != '.') unlink((cache + "/" + e->d_name).c_str());
        closedir(d);
    }
    rmdir(cache.c_str());
    std::cout << "[x64_d3d12_bridge] D3DCompile (DXC) OK" << std::endl;
}

int main() {
    char rts0_tmpl[] = "/tmp/macky_rts0_XXXXXX";
    const std::string rts0_dir = mkdtemp(rts0_tmpl) ? std::string(rts0_tmpl) : std::string();
    assert(!rts0_dir.empty());
    setenv("MACKY_D3D12_RTS0_DIR", rts0_dir.c_str(), 1);
    TestRootSignatureFormat();
    TestMetalShaderConverter();
    TestBridge();
    TestRootBindingBridge();
    TestAomCreateDevice();
    TestDxgiSurface();
    TestWindowAssociation();
    TestAdapterIdentity();
    TestAomKmtSequence();
    TestResourcesBridge();
    TestDescriptorLookupScales();
    TestForcedClose();
    TestDeviceInterfaces();
    TestUavClearBridge();
    TestD3DCompile();
    {
        std::string first;
        const size_t n = CountRts0(rts0_dir, &first);
        assert(n >= 1);
        std::ifstream f(first, std::ios::binary);
        const std::vector<uint8_t> blob((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        macky::d3d12::RootSignatureDesc rs;
        std::string err;
        assert(macky::d3d12::ParseRootSignature(blob.data(), blob.size(), rs, err));
        std::cout << "[x64_d3d12_bridge] root signatures kept for the prepare step: " << n << " .rts0 file(s)" << std::endl;
        if (DIR* d = opendir(rts0_dir.c_str())) {
            while (dirent* e = readdir(d)) if (e->d_name[0] != '.') unlink((rts0_dir + "/" + e->d_name).c_str());
            closedir(d);
        }
        rmdir(rts0_dir.c_str());
    }
    std::cout << "[x64_d3d12_bridge] all tests passed" << std::endl;
    return 0;
}

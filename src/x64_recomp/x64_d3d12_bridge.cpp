// Guest COM bridge for d3d12.dll / dxgi.dll on the x64 executor (see x64_d3d12_bridge.hpp).
//
// Vtable slot order follows d3d12.h / dxgi.h / dxgi1_2..6.h exactly. Cross-checked against
// AoMRT_s.exe 0x14176e594..0x14176e633 (the one D3D12/DXGI call site stored unencrypted):
// CreateDXGIFactory1(IID_IDXGIFactory4), factory slot 15 (0x78) = CreateSwapChainForHwnd with six
// arguments, QueryInterface(IID_IDXGISwapChain3), device slot 14 (0x70) = CreateDescriptorHeap
// with IID_ID3D12DescriptorHeap, device slot 15 (0x78) = GetDescriptorHandleIncrementSize(RTV).
// Every IID below was found byte for byte in CrossOver 25's Wine d3d12.dll / dxgi.dll.

#include "macky/x64_recomp/x64_d3d12_bridge.hpp"

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/d3d12/d3d12_pso_list.hpp"
#include "macky/d3d12/d3d12_root_signature.hpp"
#include "macky/d3d12/dxil_translator.hpp"
#include "macky/d3d12/hlsl_compiler.hpp"
#include "macky/dxgi/dxgi_device.hpp"
#include "macky/dev_console.hpp"
#include "macky/win32_registry.hpp"
#include "macky/x64_recomp/x64_exceptions.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_user32_windows.hpp"
#include "../render_core/frontends/d3d12/d3d12_frame_trace.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace macky {

namespace {

using namespace macky::d3d12;

// Disk cache of D3DCompile results: $MACKY_D3DCOMPILE_CACHE ("0" = none), else <shader cache>/d3dcompile,
// else ~/Library/Caches/macky/d3dcompile (the game's HLSL and its DXIL; nothing leaves the Mac).
std::string D3DCompileCacheDir(const X64D3d12BridgeConfig& cfg) {
    if (const char* env = std::getenv("MACKY_D3DCOMPILE_CACHE"); env && *env) return std::strcmp(env, "0") == 0 ? std::string() : std::string(env);
    if (!cfg.shader_cache_dir.empty()) return cfg.shader_cache_dir + "/d3dcompile";
    const char* home = std::getenv("HOME");
    return home && *home ? std::string(home) + "/Library/Caches/macky/d3dcompile" : std::string();
}
using dxgi::DxgiAdapter;
using dxgi::DxgiFactory;
using dxgi::DxgiSwapChain;

// ---- HRESULTs -------------------------------------------------------------------------------
constexpr uint32_t kOk = 0u;
constexpr uint32_t kFalse = 1u;                       // S_FALSE
constexpr uint32_t kNotImpl = 0x80004001u;            // E_NOTIMPL
constexpr uint32_t kNoInterface = 0x80004002u;        // E_NOINTERFACE
constexpr uint32_t kPointer = 0x80004003u;            // E_POINTER
constexpr uint32_t kFail = 0x80004005u;               // E_FAIL
constexpr uint32_t kInvalidArg = 0x80070057u;         // E_INVALIDARG
constexpr uint32_t kOutOfMemory = 0x8007000Eu;        // E_OUTOFMEMORY
constexpr uint32_t kDxgiInvalidCall = 0x887A0001u;    // DXGI_ERROR_INVALID_CALL
constexpr uint32_t kDxgiNotFound = 0x887A0002u;       // DXGI_ERROR_NOT_FOUND
constexpr uint32_t kDxgiMoreData = 0x887A0003u;       // DXGI_ERROR_MORE_DATA
constexpr uint32_t kDxgiUnsupported = 0x887A0004u;    // DXGI_ERROR_UNSUPPORTED
constexpr uint32_t kDxgiSdkMissing = 0x887A002Du;     // DXGI_ERROR_SDK_COMPONENT_MISSING
constexpr uint32_t kAgsNoAmdDriver = 6;               // AGSReturnCode AGS_NO_AMD_DRIVER_INSTALLED (amd_ags.h, AGS 6.x)
constexpr uint32_t kAgsVersionUndefined = 2;          // AGSDriverVersionResult AGS_SOFTWAREVERSIONCHECK_UNDEFINED

constexpr const char* kDll = "macky.d3d12";
constexpr uint64_t kObjMagic = 0x3231443344594B4Dull;  // "MKYD3D12"

// ---- IIDs (GUID bytes as they sit in guest memory) ------------------------------------------
struct Iid {
    std::array<uint8_t, 16> b{};
    bool operator==(const Iid& o) const { return b == o.b; }
    bool operator<(const Iid& o) const { return b < o.b; }
};

constexpr Iid MakeIid(uint32_t d1, uint16_t d2, uint16_t d3, uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint8_t e,
                      uint8_t f, uint8_t g, uint8_t h) {
    return Iid{{static_cast<uint8_t>(d1), static_cast<uint8_t>(d1 >> 8), static_cast<uint8_t>(d1 >> 16),
                static_cast<uint8_t>(d1 >> 24), static_cast<uint8_t>(d2), static_cast<uint8_t>(d2 >> 8),
                static_cast<uint8_t>(d3), static_cast<uint8_t>(d3 >> 8), a, b, c, d, e, f, g, h}};
}

const Iid kIidUnknown = MakeIid(0x00000000, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
const Iid kIidD3D12Object = MakeIid(0xc4fec28f, 0x7966, 0x4e95, 0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8);
const Iid kIidDeviceChild = MakeIid(0x905db94b, 0xa00c, 0x4140, 0x9d, 0xf5, 0x2b, 0x64, 0xca, 0x9e, 0xa3, 0x57);
const Iid kIidPageable = MakeIid(0x63ee58fb, 0x1268, 0x4835, 0x86, 0xda, 0xf0, 0x08, 0xce, 0x62, 0xf0, 0xd6);
const Iid kIidRootSignature = MakeIid(0xc54a6b66, 0x72df, 0x4ee8, 0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14);
const Iid kIidResource = MakeIid(0x696442be, 0xa72e, 0x4059, 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad);
const Iid kIidCommandAllocator = MakeIid(0x6102dee4, 0xaf59, 0x4b09, 0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24);
const Iid kIidFence = MakeIid(0x0a753dcf, 0xc4d8, 0x4b91, 0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76);
const Iid kIidFence1 = MakeIid(0x433685fe, 0xe22b, 0x4ca0, 0xa8, 0xdb, 0xb5, 0xb4, 0xf4, 0xdd, 0x0e, 0x4a);
const Iid kIidPipelineState = MakeIid(0x765a30f3, 0xf624, 0x4c6f, 0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45);
const Iid kIidDescriptorHeap = MakeIid(0x8efb471d, 0x616c, 0x4f49, 0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51);
const Iid kIidCommandList = MakeIid(0x7116d91c, 0xe7e4, 0x47ce, 0xb8, 0xc6, 0xec, 0x81, 0x68, 0xf4, 0x37, 0xe5);
const Iid kIidGraphicsList = MakeIid(0x5b160d0f, 0xac1b, 0x4185, 0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55);
const Iid kIidGraphicsList1 = MakeIid(0x553103fb, 0x1fe7, 0x4557, 0xbb, 0x38, 0x94, 0x6d, 0x7d, 0x0e, 0x7c, 0xa7);
const Iid kIidGraphicsList2 = MakeIid(0x38c3e585, 0xff17, 0x412c, 0x91, 0x50, 0x4f, 0xc6, 0xf9, 0xd7, 0x2a, 0x28);
const Iid kIidGraphicsList3 = MakeIid(0x6fda83a7, 0xb84c, 0x4e38, 0x9a, 0xc8, 0xc7, 0xbd, 0x22, 0x01, 0x6b, 0x3d);
const Iid kIidGraphicsList4 = MakeIid(0x8754318e, 0xd3a9, 0x4541, 0x98, 0xcf, 0x64, 0x5b, 0x50, 0xdc, 0x48, 0x74);
const Iid kIidCommandQueue = MakeIid(0x0ec870a6, 0x5d7e, 0x4c22, 0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed);
const Iid kIidDevice = MakeIid(0x189819f1, 0x1db6, 0x4b57, 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7);
const Iid kIidDevice1 = MakeIid(0x77acce80, 0x638e, 0x4e65, 0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e);
const Iid kIidDevice2 = MakeIid(0x30baa41e, 0xb15b, 0x475c, 0xa0, 0xbb, 0x1a, 0xf5, 0xc5, 0xb6, 0x43, 0x28);
const Iid kIidDevice3 = MakeIid(0x81dadc15, 0x2bad, 0x4392, 0x93, 0xc5, 0x10, 0x13, 0x45, 0xc4, 0xaa, 0x98);
const Iid kIidDevice4 = MakeIid(0xe865df17, 0xa9ee, 0x46f9, 0xa4, 0x63, 0x30, 0x98, 0x31, 0x5a, 0xa2, 0xe5);
const Iid kIidDevice5 = MakeIid(0x8b4f173b, 0x2fea, 0x4b80, 0x8f, 0x58, 0x43, 0x07, 0x19, 0x1a, 0xb9, 0x5d);
// ID3D12Device6..10 (wine/include/d3d12.idl; the same IIDs sit in AoM's AoMRT_s.exe at file offset
// 0x480ee80 / 0x480ee90 and in its Agility SDK D3D12Core.dll).
const Iid kIidDevice6 = MakeIid(0xc70b221b, 0x40e4, 0x4a17, 0x89, 0xaf, 0x02, 0x5a, 0x07, 0x27, 0xa6, 0xdc);
const Iid kIidDevice7 = MakeIid(0x5c014b53, 0x68a1, 0x4b9b, 0x8b, 0xd1, 0xdd, 0x60, 0x46, 0xb9, 0x35, 0x8b);
const Iid kIidDevice8 = MakeIid(0x9218e6bb, 0xf944, 0x4f7e, 0xa7, 0x5c, 0xb1, 0xb2, 0xc7, 0xb7, 0x01, 0xf3);
const Iid kIidDevice9 = MakeIid(0x4c80e962, 0xf032, 0x4f60, 0xbc, 0x9e, 0xeb, 0xc2, 0xcf, 0xa1, 0xd8, 0x3c);
const Iid kIidDevice10 = MakeIid(0x517f8718, 0xaa66, 0x49f9, 0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31);
// Debug-layer interfaces (d3d12sdklayers.idl: Wine for InfoQueue / DebugDevice, microsoft/DirectX-Headers
// for ID3D12DebugCommandList*). They are implemented by d3d12SDKLayers.dll, not by the runtime: the
// Agility SDK D3D12Core.dll AoM ships does not even contain the ID3D12DebugCommandList IID. Without
// the debug layer (D3D12GetDebugInterface answers DXGI_ERROR_SDK_COMPONENT_MISSING here) Windows
// answers E_NOINTERFACE, so the bridge does the same without a "pending:" line (vkd3d's crosstest
// d3d12_crosstest.h:549 reads the same contract: InfoQueue needs d3d12sdklayers.dll).
const Iid kIidInfoQueue = MakeIid(0x0742a90b, 0xc387, 0x483f, 0xb9, 0x46, 0x30, 0xa7, 0xe4, 0xe6, 0x14, 0x58);
const Iid kIidInfoQueue1 = MakeIid(0x2852dd88, 0xb484, 0x4c0c, 0xb6, 0xb1, 0x67, 0x16, 0x85, 0x00, 0xe6, 0x00);
const Iid kIidDebugDevice = MakeIid(0x3febd6dd, 0x4973, 0x4787, 0x81, 0x94, 0xe4, 0x5f, 0x9e, 0x28, 0x92, 0x3e);
const Iid kIidDebugDevice1 = MakeIid(0xa9b71770, 0xd099, 0x4a65, 0xa6, 0x98, 0x3d, 0xee, 0x10, 0x02, 0x0f, 0x88);
const Iid kIidDebugDevice2 = MakeIid(0x60eccbc1, 0x378d, 0x4df1, 0x89, 0x4c, 0xf8, 0xac, 0x5c, 0xe4, 0xd7, 0xdd);
const Iid kIidDebugCommandList = MakeIid(0x09e0bf36, 0x54ac, 0x484f, 0x88, 0x47, 0x4b, 0xae, 0xea, 0xb6, 0x05, 0x3f);
const Iid kIidDebugCommandList1 = MakeIid(0x102ca951, 0x311b, 0x4b01, 0xb1, 0x1f, 0xec, 0xb8, 0x3e, 0x06, 0x1b, 0x37);
const Iid kIidDebugCommandList2 = MakeIid(0xaeb575cf, 0x4e06, 0x48be, 0xba, 0x3b, 0xc4, 0x50, 0xfc, 0x96, 0x65, 0x2e);
const Iid kIidDebugCommandList3 = MakeIid(0x197d5e15, 0x4d37, 0x4d34, 0xaf, 0x78, 0x72, 0x4c, 0xd7, 0x0f, 0xdb, 0x1f);
bool IsDebugLayerIid(const Iid& iid) {
    for (const Iid* x : {&kIidInfoQueue, &kIidInfoQueue1, &kIidDebugDevice, &kIidDebugDevice1, &kIidDebugDevice2,
                         &kIidDebugCommandList, &kIidDebugCommandList1, &kIidDebugCommandList2, &kIidDebugCommandList3})
        if (*x == iid) return true;
    return false;
}
const Iid kIidBlob = MakeIid(0x8ba5fb08, 0x5195, 0x40e2, 0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02);
const Iid kIidDxgiObject = MakeIid(0xaec22fb8, 0x76f3, 0x4639, 0x9b, 0xe0, 0x28, 0xeb, 0x43, 0xa6, 0x7a, 0x2e);
const Iid kIidDxgiDeviceSubObject = MakeIid(0x3d3e0379, 0xf9de, 0x4d58, 0xbb, 0x6c, 0x18, 0xd6, 0x29, 0x92, 0xf1, 0xa6);
const Iid kIidFactory = MakeIid(0x7b7166ec, 0x21c7, 0x44ae, 0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69);
const Iid kIidFactory1 = MakeIid(0x770aae78, 0xf26f, 0x4dba, 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87);
const Iid kIidFactory2 = MakeIid(0x50c83a1c, 0xe072, 0x4c48, 0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0);
const Iid kIidFactory3 = MakeIid(0x25483823, 0xcd46, 0x4c7d, 0x86, 0xca, 0x47, 0xaa, 0x95, 0xb8, 0x37, 0xbd);
const Iid kIidFactory4 = MakeIid(0x1bc6ea02, 0xef36, 0x464f, 0xbf, 0x0c, 0x21, 0xca, 0x39, 0xe5, 0x16, 0x8a);
const Iid kIidFactory5 = MakeIid(0x7632e1f5, 0xee65, 0x4dca, 0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d);
const Iid kIidFactory6 = MakeIid(0xc1b6694f, 0xff09, 0x44a9, 0xb0, 0x3c, 0x77, 0x90, 0x0a, 0x0a, 0x1d, 0x17);
const Iid kIidAdapter = MakeIid(0x2411e7e1, 0x12ac, 0x4ccf, 0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0);
const Iid kIidAdapter1 = MakeIid(0x29038f61, 0x3839, 0x4626, 0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05);
const Iid kIidSwapChain = MakeIid(0x310d36a0, 0xd2e7, 0x4c0a, 0xaa, 0x04, 0x6a, 0x9d, 0x23, 0xb8, 0x88, 0x6a);
const Iid kIidSwapChain1 = MakeIid(0x790a45f7, 0x0d42, 0x4876, 0x98, 0x3a, 0x0a, 0x55, 0xcf, 0xe6, 0xf4, 0xaa);
const Iid kIidSwapChain2 = MakeIid(0xa8be2ac4, 0x199f, 0x4946, 0xb3, 0x31, 0x79, 0x59, 0x9f, 0xb9, 0x8d, 0xe7);
const Iid kIidSwapChain3 = MakeIid(0x94d99bdb, 0xf1f8, 0x4ab0, 0xb2, 0x36, 0x7d, 0xa0, 0x17, 0x0e, 0xda, 0xb1);
// DXGI 1.2..1.6 and D3D12 interfaces of the later batches (docs/d3d12-aom-primera-imagen.md,
// "Lotes"). Values from Wine's dxgi1_2..6.idl / d3d12.idl.
const Iid kIidAdapter2 = MakeIid(0x0aa1ae0a, 0xfa0e, 0x4b84, 0x86, 0x44, 0xe0, 0x5f, 0xf8, 0xe5, 0xac, 0xb5);
const Iid kIidAdapter3 = MakeIid(0x645967a4, 0x1392, 0x4310, 0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd);
const Iid kIidAdapter4 = MakeIid(0x3c8d99d1, 0x4fbf, 0x4181, 0xa8, 0x2c, 0xaf, 0x66, 0xbf, 0x7b, 0xd2, 0x4e);
const Iid kIidSwapChain4 = MakeIid(0x3d585d5a, 0xbd4a, 0x489e, 0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb);
const Iid kIidOutput = MakeIid(0xae02eedb, 0xc735, 0x4690, 0x8d, 0x52, 0x5a, 0x8d, 0xc2, 0x02, 0x13, 0xaa);
const Iid kIidOutput1 = MakeIid(0x00cddea8, 0x939b, 0x4b83, 0xa3, 0x40, 0xa6, 0x85, 0x22, 0x66, 0x66, 0xcc);
const Iid kIidOutput2 = MakeIid(0x595e39d1, 0x2724, 0x4663, 0x99, 0xb1, 0xda, 0x96, 0x9d, 0xe2, 0x83, 0x64);
const Iid kIidOutput3 = MakeIid(0x8a6bb301, 0x7e7e, 0x41f4, 0xa8, 0xe0, 0x5b, 0x32, 0xf7, 0xf9, 0x9b, 0x18);
const Iid kIidOutput4 = MakeIid(0xdc7dca35, 0x2196, 0x414d, 0x9f, 0x53, 0x61, 0x78, 0x84, 0x03, 0x2a, 0x60);
const Iid kIidOutput5 = MakeIid(0x80a07424, 0xab52, 0x42eb, 0x83, 0x3c, 0x0c, 0x42, 0xfd, 0x28, 0x2d, 0x98);
const Iid kIidOutput6 = MakeIid(0x068346e8, 0xaaec, 0x4b84, 0xad, 0xd7, 0x13, 0x7f, 0x51, 0x3f, 0x77, 0xa1);
const Iid kIidHeap = MakeIid(0x6b3b2502, 0x6e51, 0x45b3, 0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3);
const Iid kIidHeap1 = MakeIid(0x572f7389, 0x2168, 0x49e3, 0x96, 0x93, 0xd6, 0xdf, 0x58, 0x71, 0xbf, 0x6d);
const Iid kIidQueryHeap = MakeIid(0x0d9658ae, 0xed45, 0x469e, 0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4);
const Iid kIidCommandSignature = MakeIid(0xc36a797c, 0xec80, 0x4f0a, 0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1);

// Concurrent mode: a host thread that waits for the GPU and tells the executor when a submission some guest wait depends on
// is done. The guest thread that asked for the event goes on meanwhile, as on Windows: a renderer registers it right after
// the Signal and only waits a frame later, so blocking it there would make the CPU and the GPU take turns.
class FenceWatch {
public:
    FenceWatch(X64HybridExecutor& ex, const gpu::GpuDevice& gpu) : ex_(ex), gpu_(gpu), thread_([this] { Loop(); }) {}
    ~FenceWatch() {
        {
            const std::lock_guard<std::mutex> lock(mu_);
            quit_.store(true, std::memory_order_relaxed);
        }
        cv_.notify_one();
        thread_.join();
    }
    FenceWatch(const FenceWatch&) = delete;
    FenceWatch& operator=(const FenceWatch&) = delete;
    void Arm(gpu::GpuTimeline t) {
        {
            const std::lock_guard<std::mutex> lock(mu_);
            armed_.insert(t);
        }
        cv_.notify_one();
    }
    // Something armed was reached since the last call.
    bool Take() { return due_.load(std::memory_order_relaxed) && due_.exchange(false, std::memory_order_acquire); }

private:
    void Loop() {
        std::unique_lock<std::mutex> lock(mu_);
        for (;;) {
            cv_.wait(lock, [this] { return quit_.load(std::memory_order_relaxed) || !armed_.empty(); });
            if (quit_.load(std::memory_order_relaxed)) return;
            const gpu::GpuTimeline t = *armed_.begin();
            lock.unlock();
            const bool reached = gpu_.WaitReached(t, 5); // short: an earlier one may be armed meanwhile, or the device lost
            if (reached) {
                due_.store(true, std::memory_order_release); // before the lock: a thread that blocks after it sees this
                ex_.HostEvent(quit_);
            }
            lock.lock();
            if (reached) armed_.erase(armed_.begin(), armed_.upper_bound(t));
        }
    }
    X64HybridExecutor& ex_;
    const gpu::GpuDevice& gpu_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::set<gpu::GpuTimeline> armed_;
    std::atomic<bool> quit_{false}, due_{false};
    std::thread thread_; // last: it uses all the others
};

// ---- Objects --------------------------------------------------------------------------------
enum class Kind : uint8_t {
    Factory, Adapter, Device, Queue, Allocator, List, Fence, DescHeap, RootSig, Pso, Resource, Blob, SwapChain,
    Output, Heap, QueryHeap, CommandSignature,
    Count_,   // number of kinds (size of vtbl_)
};

const char* KindInterface(Kind k) {
    switch (k) {
        case Kind::Factory: return "IDXGIFactory6";
        case Kind::Adapter: return "IDXGIAdapter4";
        case Kind::Device: return "ID3D12Device10";
        case Kind::Queue: return "ID3D12CommandQueue";
        case Kind::Allocator: return "ID3D12CommandAllocator";
        case Kind::List: return "ID3D12GraphicsCommandList4";
        case Kind::Fence: return "ID3D12Fence1";
        case Kind::DescHeap: return "ID3D12DescriptorHeap";
        case Kind::RootSig: return "ID3D12RootSignature";
        case Kind::Pso: return "ID3D12PipelineState";
        case Kind::Resource: return "ID3D12Resource";
        case Kind::Blob: return "ID3DBlob";
        case Kind::SwapChain: return "IDXGISwapChain4";
        case Kind::Output: return "IDXGIOutput6";
        case Kind::Heap: return "ID3D12Heap1";
        case Kind::QueryHeap: return "ID3D12QueryHeap";
        case Kind::CommandSignature: return "ID3D12CommandSignature";
        case Kind::Count_: break;
    }
    return "?";
}

// The interfaces each object answers in QueryInterface (one vtable: the most derived one).
std::vector<Iid> KindIids(Kind k) {
    const std::vector<Iid> d3d12_base = {kIidUnknown, kIidD3D12Object, kIidDeviceChild};
    auto with = [](std::vector<Iid> v, std::initializer_list<Iid> more) {
        v.insert(v.end(), more);
        return v;
    };
    switch (k) {
        case Kind::Factory:
            return {kIidUnknown, kIidDxgiObject, kIidFactory, kIidFactory1, kIidFactory2, kIidFactory3, kIidFactory4,
                    kIidFactory5, kIidFactory6};
        case Kind::Adapter:
            return {kIidUnknown, kIidDxgiObject, kIidAdapter, kIidAdapter1, kIidAdapter2, kIidAdapter3, kIidAdapter4};
        case Kind::SwapChain:
            return {kIidUnknown, kIidDxgiObject, kIidDxgiDeviceSubObject, kIidSwapChain, kIidSwapChain1,
                    kIidSwapChain2, kIidSwapChain3, kIidSwapChain4};
        case Kind::Device:
            return {kIidUnknown, kIidD3D12Object, kIidDevice, kIidDevice1, kIidDevice2, kIidDevice3, kIidDevice4,
                    kIidDevice5, kIidDevice6, kIidDevice7, kIidDevice8, kIidDevice9, kIidDevice10};
        case Kind::Queue: return with(d3d12_base, {kIidPageable, kIidCommandQueue});
        case Kind::Allocator: return with(d3d12_base, {kIidPageable, kIidCommandAllocator});
        case Kind::List:
            return with(d3d12_base, {kIidCommandList, kIidGraphicsList, kIidGraphicsList1, kIidGraphicsList2,
                                     kIidGraphicsList3, kIidGraphicsList4});
        case Kind::Fence: return with(d3d12_base, {kIidPageable, kIidFence, kIidFence1});
        case Kind::DescHeap: return with(d3d12_base, {kIidPageable, kIidDescriptorHeap});
        case Kind::RootSig: return with(d3d12_base, {kIidRootSignature});
        case Kind::Pso: return with(d3d12_base, {kIidPageable, kIidPipelineState});
        case Kind::Resource: return with(d3d12_base, {kIidPageable, kIidResource});
        case Kind::Blob: return {kIidUnknown, kIidBlob};
        case Kind::Output:
            return {kIidUnknown, kIidDxgiObject, kIidOutput, kIidOutput1, kIidOutput2, kIidOutput3, kIidOutput4,
                    kIidOutput5, kIidOutput6};
        case Kind::Heap: return with(d3d12_base, {kIidPageable, kIidHeap, kIidHeap1});
        case Kind::QueryHeap: return with(d3d12_base, {kIidPageable, kIidQueryHeap});
        case Kind::CommandSignature: return with(d3d12_base, {kIidPageable, kIidCommandSignature});
        case Kind::Count_: break;
    }
    return {kIidUnknown};
}

struct PrivateData {
    std::vector<uint8_t> bytes;
    uint64_t iface = 0;   // SetPrivateDataInterface: the guest interface (one reference held)
};

struct Obj {
    Kind kind = Kind::Blob;
    uint32_t refs = 1;
    uint64_t va = 0;
    std::vector<uint64_t> held;   // bridged objects this one keeps a reference on
    std::map<Iid, PrivateData> priv;

    // DXGI
    std::unique_ptr<DxgiFactory> factory;
    uint32_t factory_flags = 0;
    // IDXGIFactory::MakeWindowAssociation: DXGI_MWA_* flags per window of this factory (a window
    // never associated keeps DXGI's default, 0: Alt+Enter toggles its swap chain).
    std::map<uint64_t, uint32_t> mwa;
    std::unique_ptr<DxgiAdapter> adapter;
    std::unique_ptr<DxgiSwapChain> swap;
    uint64_t hwnd = 0;
    uint64_t swap_queue = 0, swap_device = 0, swap_factory = 0;
    uint64_t buffers[3]{};   // cached back buffer resource objects (weak: cleared on destroy)
    // Swap chain: SetFullscreenState as the game asked (the Mac's display mode never changes), and
    // the frame latency semaphore of DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT.
    bool fullscreen = false;
    uint64_t latency_sem = 0;      // guest HANDLE (kernel32 shim semaphore), 0 without the flag
    uint32_t max_latency = 0;
    // D3D12
    std::unique_ptr<D3D12Device> dev;
    uint64_t device = 0;     // owning device object (children)
    std::unique_ptr<D3D12CommandQueue> queue;
    std::unique_ptr<D3D12CommandAllocator> alloc;
    std::unique_ptr<D3D12GraphicsCommandList> list;
    std::unique_ptr<D3D12Fence> fence;
    uint32_t fence_flags = 0;
    std::unique_ptr<D3D12DescriptorHeap> heap;
    RootSignatureDesc root_sig;
    std::vector<uint8_t> root_sig_blob;
    std::unique_ptr<D3D12RootSignature> root_sig_obj;   // layout of the top-level argument buffer
    std::unique_ptr<D3D12PipelineState> pso;
    std::unique_ptr<D3D12Resource> res;
    uint64_t shadow = 0;     // guest address Map returns for an UPLOAD / READBACK buffer (see Map)
    uint64_t guest_block = 0;   // zero-copy: the guest heap block whose page-aligned part backs the MTLBuffer
    bool shadow_borrowed = false;   // placed buffer: `shadow` points into its heap's guest block (zero-copy, not freed)
    std::unique_ptr<D3D12Heap> mem_heap;   // ID3D12Heap (placed resources)
    uint64_t back_buffer_of = 0;
    uint32_t back_buffer_index = 0;
    // Blob
    uint64_t data = 0, size = 0;
    // Command list bindings the slice does not consume yet (kept for the translator path).
    uint64_t graphics_root_sig = 0;
    // ID3D12Heap / ID3D12QueryHeap / ID3D12CommandSignature: the guest descriptions as read
    // (D3D12_HEAP_DESC, D3D12_QUERY_HEAP_DESC; command signature: ByteStride + argument descs).
    std::vector<uint8_t> desc_bytes;
    std::unique_ptr<D3D12QueryHeap> qheap;   // ID3D12QueryHeap: timestamps and visibility slots
    std::vector<uint8_t> arg_descs;
    uint64_t root_sig_of = 0;   // command signature: the root signature it was created against
    // IDXGIOutput: index in the adapter's output list.
    uint32_t output_index = 0;
};

using Body = std::function<uint64_t(X64HybridExecutor& e)>;
using Impl = std::map<std::string, Body>;

// PCI vendor of Apple Inc. (the Mac's GPU): the id every API reports, never another brand
// (Esteban's rule: never fake NVIDIA/AMD, MACKY_DXGI_VENDOR is for tests only).
constexpr uint32_t kApplePciVendorId = 0x106Bu;
// Apple's AGX GPU falls off a scheduling cliff around 48-64 in-flight command buffers: queueing
// several frames of them stalls the driver (BareMetalVI #1035,
// knowledge/baremetalvi/metal-residency-and-encoding.md). The bridge only reports crossing it at
// a frame boundary; the pacing itself is added once a real run measures it (AoM is not presenting
// yet, docs/d3d12-aom-primera-imagen.md).
constexpr uint64_t kInFlightCliff = 48;

// A body that translated code may also run without the executor's lock (X64InlineArgs instead of the executor).
using FreeBody = std::function<uint64_t(const X64InlineArgs&)>;

// Host address of a bridged object or heap by guest address, read without a lock: one writer (under the executor's lock), any
// number of readers. Open addressing; a replaced table is kept, since a reader may still be inside it.
template <class T>
class PtrIndex {
public:
    PtrIndex() { Grow(1024); }
    T* Find(uint64_t key) const {
        const Table* const t = live_.load(std::memory_order_acquire);
        for (size_t i = Slot(key, t->mask);; i = (i + 1) & t->mask) {
            const uint64_t k = t->cells[i].key.load(std::memory_order_acquire);
            if (k == key) return t->cells[i].value.load(std::memory_order_acquire);
            if (!k) return nullptr;
        }
    }
    void Set(uint64_t key, T* value) {
        Table* t = tables_.back().get();
        if (2 * (t->used + 1) > t->mask) {
            Grow(4 * (live_count_ + 1) > t->mask ? 2 * (t->mask + 1) : t->mask + 1); // the same size only sheds the dead keys
            t = tables_.back().get();
        }
        Put(*t, key, value);
    }
    void Erase(uint64_t key) { // the key stays, without a value: the chains through it must hold
        Table& t = *tables_.back();
        for (size_t i = Slot(key, t.mask);; i = (i + 1) & t.mask) {
            const uint64_t k = t.cells[i].key.load(std::memory_order_relaxed);
            if (!k) return;
            if (k != key) continue;
            if (t.cells[i].value.exchange(nullptr, std::memory_order_acq_rel)) --live_count_;
            return;
        }
    }
    void Clear() {
        Table& t = *tables_.back();
        for (size_t i = 0; i <= t.mask; ++i) t.cells[i].value.store(nullptr, std::memory_order_release);
        live_count_ = 0;
    }

private:
    struct Cell {
        std::atomic<uint64_t> key{0};
        std::atomic<T*> value{nullptr};
    };
    struct Table {
        std::unique_ptr<Cell[]> cells;
        size_t mask = 0, used = 0;
    };
    static size_t Slot(uint64_t key, size_t mask) { return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 32) & mask; }
    void Put(Table& t, uint64_t key, T* value) {
        for (size_t i = Slot(key, t.mask);; i = (i + 1) & t.mask) {
            const uint64_t k = t.cells[i].key.load(std::memory_order_relaxed);
            if (k && k != key) continue;
            if (!t.cells[i].value.exchange(value, std::memory_order_acq_rel)) ++live_count_;
            if (!k) { ++t.used; t.cells[i].key.store(key, std::memory_order_release); }
            return;
        }
    }
    void Grow(size_t size) {
        auto n = std::make_unique<Table>();
        n->cells = std::make_unique<Cell[]>(size);
        n->mask = size - 1;
        live_count_ = 0;
        if (!tables_.empty()) {
            const Table& o = *tables_.back();
            for (size_t i = 0; i <= o.mask; ++i)
                if (T* v = o.cells[i].value.load(std::memory_order_relaxed)) Put(*n, o.cells[i].key.load(std::memory_order_relaxed), v);
        }
        live_.store(n.get(), std::memory_order_release);
        tables_.push_back(std::move(n));
    }
    std::vector<std::unique_ptr<Table>> tables_;
    std::atomic<const Table*> live_{nullptr};
    size_t live_count_ = 0;
};

class Bridge final : public X64D3d12Bridge {
public:
    Bridge(X64HybridExecutor& ex, const X64D3d12BridgeConfig& cfg) : ex_(ex), cfg_(cfg) {
        translator_ = cfg.translator ? cfg.translator : std::shared_ptr<DxilTranslator>(CreateDefaultDxilTranslator(cfg.shader_cache_dir));
        hlsl_ = cfg.hlsl_compiler ? cfg.hlsl_compiler : std::shared_ptr<HlslCompiler>(CreateDxcHlslCompiler(D3DCompileCacheDir(cfg)));
        // MACKY_D3D12_STRICT_PSO=1: a PSO the slice cannot draw with fails creation (E_NOTIMPL) as
        // before, instead of succeeding and dropping its draws (debugging only).
        const char* strict = std::getenv("MACKY_D3D12_STRICT_PSO");
        strict_pso_ = strict && strict[0] == '1';
        if (!cfg.shader_cache_dir.empty()) {
            sources_ = DxilSourceStore(cfg.shader_cache_dir + "/dxil_src");
            pso_list_.Open(cfg.shader_cache_dir + "/pso_user_d3d12.tsv");
        }
    }
    ~Bridge() override {
        struct AtEnd { // after the summary, before the members
            Bridge& b;
            ~AtEnd() { b.DropAll(); }
        } at_end{*this};
        // Objects still alive at exit: write this session's pipelines and say what was pending.
        if (Obj* d = Find(live_device_)) {
            if (d->dev) d->dev->Gpu().Compiler().FlushArchiveStore();
        }
        PendingSummary(true);
    }

    const std::map<std::string, uint64_t>& PendingCalls() const override { return pending_; }
    size_t LiveObjects() const override { return objs_.size(); }
    uint64_t DroppedDraws() const override {
        uint64_t n = 0;
        for (const auto& kv : objs_)
            if (kv.second->kind == Kind::Device && kv.second->dev) n += kv.second->dev->Drops().Total();
        return n;
    }
    uint32_t RefCount(uint64_t va) const override {
        auto it = objs_.find(va);
        return it == objs_.end() ? 0u : it->second->refs;
    }

    void RegisterExports(const std::shared_ptr<Bridge>& self);

private:
    // ---- guest memory -------------------------------------------------------------------------
    uint32_t R32(uint64_t va) const { uint32_t v = 0; ex_.ReadU32(va, v); return v; }
    uint64_t R64(uint64_t va) const { uint64_t v = 0; ex_.ReadU64(va, v); return v; }
    float RF(uint64_t va) const { float f = 0; ex_.ReadMem(va, &f, 4); return f; }
    void W32(uint64_t va, uint32_t v) { ex_.WriteU32(va, v); }
    void W64(uint64_t va, uint64_t v) { ex_.WriteU64(va, v); }
    bool ReadIid(uint64_t va, Iid& out) const { return va && ex_.ReadMem(va, out.b.data(), 16); }
    static float Xmm(const X64CpuState& c, int i) { float f; std::memcpy(&f, c.ymm[i], 4); return f; }

    // ---- logging ------------------------------------------------------------------------------
    uint64_t Pending(const std::string& what, uint64_t hr = kNotImpl) {
        if (pending_[what]++ == 0)
            std::fprintf(stderr, "[x64 d3d12] pending: %s -> 0x%08llx\n", what.c_str(),
                         static_cast<unsigned long long>(hr));
        ++pending_total_;
        return hr;
    }
    // One line with the totals of PendingCalls(): every minute while new calls arrive, and at exit.
    void PendingSummary(bool final) {
        if (pending_total_ == 0 || (!final && pending_total_ == pending_at_summary_)) return;
        std::string top;
        std::vector<std::pair<uint64_t, std::string>> v;
        for (const auto& kv : pending_) v.emplace_back(kv.second, kv.first);
        std::sort(v.rbegin(), v.rend());
        for (size_t i = 0; i < v.size() && i < 5; ++i)
            top += (i ? "; " : "") + v[i].second + " x " + std::to_string(v[i].first);
        std::fprintf(stderr, "[x64 d3d12] %s: %llu calls to %zu pending entries (top: %s)\n",
                     final ? "pending summary at exit" : "pending summary", static_cast<unsigned long long>(pending_total_),
                     pending_.size(), top.c_str());
        pending_at_summary_ = pending_total_;
    }
    // Called at every Present: periodic summaries and archive segments (the guest is single-
    // threaded and the prepare step has finished, so no compile overlaps the flush).
    void OnPresent() {
        FreeRetiredGuestBlocks();
        NoteInFlightAtPresent();
        const auto now = std::chrono::steady_clock::now();
        if (now - last_flush_ >= std::chrono::seconds(30)) {
            last_flush_ = now;
            if (Obj* d = Find(live_device_))
                if (d->dev) d->dev->Gpu().Compiler().FlushArchiveStore();
        }
        if (now - last_pending_summary_ >= std::chrono::seconds(60)) {
            last_pending_summary_ = now;
            PendingSummary(false);
        }
        // Dev console (off: one relaxed load). Read here, on the guest thread, not from the UI timer.
        if (devconsole::CountersEnabled() && now - last_counters_ >= std::chrono::seconds(1)) {
            last_counters_ = now;
            const X64ExceptionStats st = X64ExceptionCounters(ex_);
            devconsole::PublishCounter("cpu.exceptions", static_cast<double>(st.delivered + st.raised));
        }
    }
    // MACKY_PERF_LOG=<s>: every <s> seconds of host time, the presents since the last line and how long the frames took.
    void NoteFrameTime() {
        static const double every_s = [] { const char* e = std::getenv("MACKY_PERF_LOG"); return e ? std::atof(e) : 0.0; }();
        if (every_s <= 0.0) return;
        const auto now = std::chrono::steady_clock::now();
        ++frames_;
        if (frame_last_.time_since_epoch().count() == 0) {
            frame_last_ = frame_window_ = now;
            return;
        }
        frame_ms_.push_back(std::chrono::duration<double, std::milli>(now - frame_last_).count());
        frame_last_ = now;
        const double dt = std::chrono::duration<double>(now - frame_window_).count();
        if (dt < every_s) return;
        std::sort(frame_ms_.begin(), frame_ms_.end());
        const size_t n = frame_ms_.size();
        std::fprintf(stderr, "[perf] frames #%llu: %zu in %.2fs = %.2f/s, frame ms p50=%.1f p95=%.1f max=%.1f\n",
                     static_cast<unsigned long long>(frames_), n, dt, static_cast<double>(n) / dt, frame_ms_[n / 2],
                     frame_ms_[std::min(n - 1, n * 95 / 100)], frame_ms_.back());
        frame_ms_.clear();
        frame_window_ = now;
    }
    // Frame boundary: submissions handed to Metal that the GPU has not finished yet (the timeline
    // of the last Submit minus the shared event's signaled value, both snapshots, no wait). The
    // first Present that crosses the AGX cliff says so once: that line is the measurement the
    // frame-boundary pacing at Present is waiting for, instead of a guessed limit.
    void NoteInFlightAtPresent() {
        if (inflight_logged_) return;
        Obj* d = Find(live_device_);
        if (!d || !d->dev) return;
        const gpu::GpuDevice& g = d->dev->Gpu();
        const uint64_t inflight = g.SubmittedValue() - g.CompletedValue();
        if (inflight <= kInFlightCliff) return;
        inflight_logged_ = true;
        std::fprintf(stderr,
                     "[x64 d3d12] Present: %llu submissions in flight, past the AGX cliff of ~%llu "
                     "(frame-boundary pacing pending; BareMetalVI #1035)\n",
                     static_cast<unsigned long long>(inflight),
                     static_cast<unsigned long long>(kInFlightCliff));
    }

    // ---- objects ------------------------------------------------------------------------------
    Obj* Find(uint64_t va) const { return va ? index_.Find(va) : nullptr; }   // also without the executor's lock
    Obj* Get(uint64_t va, Kind k) {
        Obj* o = Find(va);
        return o && o->kind == k ? o : nullptr;
    }
    Obj* New(Kind k, uint64_t device = 0) {
        EnsureVtables();
        const uint64_t va = ex_.HeapAlloc(32, true);
        if (!va) return nullptr;
        auto o = std::make_unique<Obj>();
        o->kind = k;
        o->va = va;
        W64(va, vtbl_[static_cast<size_t>(k)]);
        W64(va + 8, kObjMagic);
        Obj* p = o.get();
        objs_.emplace(va, std::move(o));
        index_.Set(va, p);
        if (device) { p->device = device; Hold(p, device); }
        return p;
    }
    void Hold(Obj* o, uint64_t other) {
        if (Obj* x = Find(other)) { ++x->refs; o->held.push_back(other); }
    }
    uint32_t AddRef(uint64_t va) {
        Obj* o = Find(va);
        return o ? ++o->refs : 0u;
    }
    uint32_t Release(uint64_t va);
    void Destroy(std::unique_ptr<Obj> o, bool guest_alive);
    void DropAll();   // host side only: the guest never released them (forced close, executor reset)
    bool Supports(Kind k, const Iid& iid) const {
        for (const Iid& x : KindIids(k))
            if (x == iid) return true;
        return false;
    }
    // COM QueryInterface: same pointer for every supported interface, one more reference.
    uint32_t QueryInterface(uint64_t self, uint64_t riid, uint64_t ppv) {
        if (!ppv) return kPointer;
        Obj* o = Find(self);
        Iid iid;
        if (o && ReadIid(riid, iid) && Supports(o->kind, iid)) {
            ++o->refs;
            W64(ppv, self);
            return kOk;
        }
        W64(ppv, 0);
        // A type probe (ID3D12Resource asked of an allocator, heap or list: AoM does it ~950 times)
        // is an interface the bridge has, on another kind: Windows answers E_NOINTERFACE, nothing
        // is missing. Only IIDs no kind implements are pending.
        if (o && ReadIid(riid, iid) && !IsDebugLayerIid(iid) && !AnyKindSupports(iid)) LogUnknownIid(o->kind, iid);
        return kNoInterface;
    }
    static bool AnyKindSupports(const Iid& iid) {
        for (uint8_t k = 0; k < static_cast<uint8_t>(Kind::Count_); ++k)
            for (const Iid& x : KindIids(static_cast<Kind>(k)))
                if (x == iid) return true;
        return false;
    }
    // Hands a freshly created object (refs == 1) to the guest as `riid` through `ppv`.
    // ppv == NULL: the D3D12 validation form (object dropped, S_FALSE).
    uint32_t Out(Obj* o, uint64_t riid, uint64_t ppv) {
        Iid iid;
        if (!ppv) { Release(o->va); return kFalse; }
        if (!ReadIid(riid, iid) || !Supports(o->kind, iid)) {
            if (ReadIid(riid, iid)) LogUnknownIid(o->kind, iid);
            W64(ppv, 0);
            Release(o->va);
            return kNoInterface;
        }
        W64(ppv, o->va);
        return kOk;
    }
    void LogUnknownIid(Kind k, const Iid& iid) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                      iid.b[3], iid.b[2], iid.b[1], iid.b[0], iid.b[5], iid.b[4], iid.b[7], iid.b[6], iid.b[8],
                      iid.b[9], iid.b[10], iid.b[11], iid.b[12], iid.b[13], iid.b[14], iid.b[15]);
        Pending(std::string(KindInterface(k)) + "::QueryInterface {" + buf + "}", kNoInterface);
    }
    // Guest COM call (AddRef / Release of an interface the bridge did not create, SetEvent).
    bool CallGuestFn(uint64_t fn, std::initializer_list<uint64_t> args, uint64_t* ret = nullptr) {
        const uint64_t r = ex_.CallGuest(fn, args);
        if (ex_.GuestCallFailed()) return false;
        if (ret) *ret = r;
        return true;
    }
    bool GuestAddRefRelease(uint64_t iface, int slot) {
        if (Find(iface)) { slot == 1 ? AddRef(iface) : Release(iface); return true; }
        const uint64_t vt = R64(iface);
        return vt && CallGuestFn(R64(vt + 8u * slot), {iface});
    }

    // ---- without the executor's lock ----------------------------------------------------------
    // D3D12 lets threads record at once, each on its own list, and create descriptors at once. Free registers a method that
    // translated code runs without the executor's lock: it only touches objects its caller owns, state with its own lock, and
    // what Find and HeapOf read. What it leaves to the locked version (Defer: a pending entry, an odd argument) comes before
    // any effect; so does every read of guest memory.
    template <class E> static void Defer(E&) {
        if constexpr (std::is_same_v<E, const X64InlineArgs>) throw X64InlineMiss{};
    }
    template <class E> static uint32_t Rd32(E& e, uint64_t va) { uint32_t v = 0; e.ReadU32(va, v); return v; }
    template <class E> static uint64_t Rd64(E& e, uint64_t va) { uint64_t v = 0; e.ReadU64(va, v); return v; }
    template <class F> void Free(Impl& m, const char* name, F f) {
        free_[name] = FreeBody(f);
        m[name] = std::move(f);
    }
    std::map<std::string, FreeBody> free_;   // of the interface being built (BuildVtable takes them)

    // ---- vtables ------------------------------------------------------------------------------
    void EnsureVtables();
    uint64_t BuildVtable(Kind k, const std::vector<std::string>& names, const Impl& impl);
    Body Wrap(const std::string& full, Body b);
    void BaseUnknown(Impl& m);
    void BaseD3D12Object(Impl& m);
    void BaseDxgiObject(Impl& m);
    uint64_t GetPrivate(uint64_t self, uint64_t guid, uint64_t size_va, uint64_t data);
    uint64_t SetPrivate(uint64_t self, uint64_t guid, uint64_t size, uint64_t data, uint64_t iface);
    Impl FactoryImpl();
    Impl AdapterImpl();
    Impl SwapChainImpl();
    Impl DeviceImpl();
    Impl QueueImpl();
    Impl AllocatorImpl();
    Impl ListImpl();
    Impl FenceImpl();
    Impl DescHeapImpl();
    Impl ResourceImpl();
    Impl BlobImpl();
    Impl OutputImpl();
    Impl HeapImpl();
    Impl QueryHeapImpl();
    Impl CommandSignatureImpl();

    // ---- exports ------------------------------------------------------------------------------
    uint64_t CreateFactory(uint32_t flags, uint64_t riid, uint64_t ppv);
    uint64_t CreateDevice(uint64_t adapter, uint32_t level, uint64_t riid, uint64_t ppv);
    uint64_t SerializeRootSig(uint64_t desc_va, uint32_t version, bool versioned, uint64_t blob_pp, uint64_t err_pp);
    uint64_t D3DCompile(X64HybridExecutor& e, bool v2);
    uint64_t NewBlob(const void* data, size_t size);

    // ---- helpers ------------------------------------------------------------------------------
    bool ReadRootSigDesc(uint64_t va, uint32_t version, RootSignatureDesc& out, std::string& err);
    uint64_t CreateSwapChain(uint64_t factory, uint64_t queue, uint64_t hwnd, const dxgi::DXGI_SWAP_CHAIN_DESC1& d,
                             uint64_t pp);
    uint64_t CreatePipelineState(uint64_t self, uint64_t desc, uint64_t riid, uint64_t ppv, bool compute);
    D3D12PsoState ReadGraphicsState(uint64_t desc);
    // DXGI_ADAPTER_DESC1 of an adapter object. MACKY_DXGI_VENDOR replaces VendorId for diagnosis
    // only, the same override every API applies (GpuVendorOverride, win32_registry.hpp).
    // Identity rule (Esteban): the real Apple GPU, and never zeros: DxgiAdapter fills VendorId but
    // leaves DeviceId at 0 (Metal publishes no PCI device id), which a game reads as an unknown
    // GPU (AoM Retold's checkMinimumSpec). Every GetDesc/GetDesc1/GetDesc2/GetDesc3 funnels through
    // here, so they all answer the same identity. VRAM is already the real working set.
    void AdapterDesc(const Obj& a, dxgi::DXGI_ADAPTER_DESC1& d) {
        a.adapter->GetDesc1(&d);
        if (!d.VendorId) d.VendorId = kApplePciVendorId;
        if (!d.DeviceId) d.DeviceId = dxgi::AppleGpuDeviceId(a.adapter->Name());
        if (const long vendor = GpuVendorOverride(); vendor >= 0) d.VendorId = static_cast<uint32_t>(vendor);
    }
    D3D12Resource* HostResource(uint64_t va) {
        Obj* o = Get(va, Kind::Resource);
        return o ? o->res.get() : nullptr;
    }
    // Zero-copy blocks whose MTLBuffer is gone once the GPU passes `t`.
    struct GuestFree {
        uint64_t va;
        gpu::GpuTimeline t;
    };
    std::vector<GuestFree> deferred_guest_free_;
    void FreeRetiredGuestBlocks();
    void FlushUploads();      // guest shadows -> Metal buffers (before a submission)
    void RefreshReadbacks();  // Metal buffers -> guest shadows (after GPU completion)
    bool FireFenceEvents();   // SetEventOnCompletion events whose value was reached
    // The live heap whose CPU handles cover [handle, handle + count), or nullptr.
    D3D12DescriptorHeap* HeapOf(uint64_t handle, uint32_t count = 1) {
        const HeapList& list = *heap_list_.load(std::memory_order_acquire);
        auto it = std::upper_bound(list.begin(), list.end(), static_cast<size_t>(handle),
                                   [](size_t h, const HeapList::value_type& x) { return h < x.first; });
        if (it == list.begin()) return nullptr;
        D3D12DescriptorHeap* h = std::prev(it)->second;
        return h->Contains({static_cast<size_t>(handle)}, count) ? h : nullptr;
    }
    // A CPU handle of a live CBV_SRV_UAV (sampler: SAMPLER) heap, or 0 (logged as pending).
    template <class E>
    size_t ViewHandle(E&, uint64_t handle, bool sampler, const char* method) {
        D3D12DescriptorHeap* h = HeapOf(handle);
        const auto want = sampler ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        if (!h || h->GetDesc().Type != want) {
            if constexpr (std::is_same_v<E, const X64InlineArgs>) throw X64InlineMiss{};
            Pending(std::string("ID3D12Device::") + method + " with a handle outside a live heap of the right type", 0);
            return 0;
        }
        return static_cast<size_t>(handle);
    }

    X64HybridExecutor& ex_;
    X64D3d12BridgeConfig cfg_;
    std::shared_ptr<DxilTranslator> translator_;
    std::shared_ptr<HlslCompiler> hlsl_;   // d3dcompiler_47.dll!D3DCompile (DXC, dlopen)
    bool strict_pso_ = false;
    D3D12PsoList pso_list_;          // <cache>/pso_user_d3d12.tsv (empty path: in memory only)
    DxilSourceStore sources_;        // <cache>/dxil_src
    std::shared_ptr<prep::CompileGuard> guard_;   // <cache>/d3d12_guard (opened with the first device)
    uint64_t pending_total_ = 0, pending_at_summary_ = 0;
    std::chrono::steady_clock::time_point last_flush_ = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_pending_summary_ = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_counters_{};
    std::chrono::steady_clock::time_point frame_last_{}, frame_window_{};   // NoteFrameTime
    std::vector<double> frame_ms_;
    uint64_t frames_ = 0;
    // Present: the AGX in-flight cliff was already reported (NoteInFlightAtPresent).
    bool inflight_logged_ = false;
    // Last GPU completion a readback sweep ran for (RefreshReadbacks): a GetCompletedValue poll in
    // a loop does not walk every bridged object when nothing new completed.
    gpu::GpuTimeline readback_swept_ = 0;
    std::unordered_map<uint64_t, std::unique_ptr<Obj>> objs_;
    // Live descriptor heaps by first CPU handle (heaps do not overlap): a renderer looks handles up thousands of times
    // per frame, among as many bridged objects as it has textures and buffers.
    std::map<size_t, D3D12DescriptorHeap*> desc_heaps_;
    // The same, as the sorted list HeapOf reads without the executor's lock. Lists it replaced are kept for the readers.
    using HeapList = std::vector<std::pair<size_t, D3D12DescriptorHeap*>>;
    std::deque<HeapList> heap_lists_{1};
    std::atomic<const HeapList*> heap_list_{&heap_lists_.front()};
    void PublishHeaps() { heap_list_.store(&heap_lists_.emplace_back(desc_heaps_.begin(), desc_heaps_.end()), std::memory_order_release); }
    PtrIndex<Obj> index_;   // objs_, for Find
    std::map<std::string, uint64_t> pending_;
    std::array<uint64_t, static_cast<size_t>(Kind::Count_)> vtbl_{};
    uint64_t vtbl_check_ = 0;   // trampoline of IUnknown::QueryInterface when the vtables were built
    uint64_t live_device_ = 0;  // D3D12CreateDevice returns the same device while it lives
    struct FenceEvent {
        uint64_t fence, value, event;
        bool watched = false;
    };
    std::vector<FenceEvent> fence_events_;
    std::unique_ptr<FenceWatch> fence_watch_;   // concurrent mode, from the first wait for the GPU on
    int fence_poller_ = -1;                     // whether the waits call PollFences (-1: not asked yet)
    // Has the watch report the submission that takes `f` to `value`. false: serial mode, or no wait could see the event.
    bool WatchFence(Obj* f, uint64_t value);
    void PollFences();
    std::weak_ptr<Bridge> self_;
    // DXGI outputs as last enumerated (IDXGIOutput objects index into it) and the budget
    // notification cookies (IDXGIAdapter3).
    std::vector<dxgi::DxgiOutputInfo> outputs_;
    uint32_t budget_cookie_ = 0;
    uint32_t vram_logged_ = 0;   // QueryVideoMemoryInfo groups already logged (bit per group)
    // D3DKMT (gdi32 / win32u): the adapter it describes and the query types already logged.
    std::unique_ptr<DxgiAdapter> kmt_adapter_;
    std::set<std::string> kmt_logged_;
    DxgiAdapter* KmtAdapter();
    uint64_t KmtEnumAdapters(uint64_t info_array, uint64_t count_va);
    uint64_t KmtQueryAdapterInfo(uint64_t desc);
    void RegisterKmtExports();
    // IDXGIOutput of output `index` (one more reference on `adapter`, its parent), or nullptr.
    Obj* NewOutput(uint64_t adapter, uint32_t index);
    // Full screen state of a swap chain: SetFullscreenState and DXGI's Alt+Enter take this path.
    void SetFullscreen(Obj* s, bool on);
    // DXGI's message hook (Alt+Enter on a swap chain's window), installed on the USER32 model
    // once a swap chain or a window association exists.
    void EnsureMessageHook();
    void OnGuestMessage(const win32wnd::Message& m);
    std::weak_ptr<X64Windowing> hooked_windowing_;
    // Wide string in guest memory (caller frees with ex_.HeapFree).
    uint64_t GuestWide(const std::string& s);
};

// ================================================================================================
// Object lifetime
// ================================================================================================

uint32_t Bridge::Release(uint64_t va) {
    auto it = objs_.find(va);
    if (it == objs_.end()) return 0;
    Obj* o = it->second.get();
    if (o->refs == 0) return 0;
    if (--o->refs) return o->refs;
    std::unique_ptr<Obj> owned = std::move(it->second);
    index_.Erase(va);
    objs_.erase(it);
    Destroy(std::move(owned), true);
    return 0;
}

// The order Destroy uses inside one object, across all of them: a texture or a list gives its memory back to the device,
// and in the order of the table the device could go first (SIGSEGV in GpuDevice::Destroy on every forced close).
void Bridge::DropAll() {
    fence_watch_.reset();   // it waits on the device
    auto all = [this](auto member) {
        for (auto& kv : objs_) ((*kv.second).*member).reset();
    };
    all(&Obj::list);
    all(&Obj::res);
    all(&Obj::mem_heap);
    all(&Obj::pso);
    all(&Obj::root_sig_obj);
    all(&Obj::alloc);
    all(&Obj::fence);
    desc_heaps_.clear();
    PublishHeaps();
    all(&Obj::heap);
    all(&Obj::queue);
    all(&Obj::swap);
    all(&Obj::dev);
    all(&Obj::adapter);
    all(&Obj::factory);
    index_.Clear();
    objs_.clear();
}

void Bridge::Destroy(std::unique_ptr<Obj> o, bool guest_alive) {
    if (o->kind == Kind::Device && live_device_ == o->va) {
        live_device_ = 0;
        fence_watch_.reset();
    }
    if (o->back_buffer_of) {
        if (Obj* sc = Find(o->back_buffer_of))
            for (uint64_t& b : sc->buffers)
                if (b == o->va) b = 0;
    }
    if (o->kind == Kind::Fence)
        fence_events_.erase(std::remove_if(fence_events_.begin(), fence_events_.end(),
                                           [&](const FenceEvent& f) { return f.fence == o->va; }),
                            fence_events_.end());
    // Host objects in dependency order (resources reference swap chains, lists their allocator).
    o->res.reset();
    o->mem_heap.reset();   // after its placed resources (they hold a reference on the heap object)
    o->pso.reset();
    o->list.reset();
    o->alloc.reset();
    o->fence.reset();
    if (o->heap) {
        desc_heaps_.erase(o->heap->GetCPUDescriptorHandleForHeapStart().ptr);
        PublishHeaps();
    }
    o->heap.reset();
    o->queue.reset();
    o->swap.reset();
    o->dev.reset();
    o->adapter.reset();
    o->factory.reset();
    if (guest_alive) {
        for (auto& kv : o->priv)
            if (kv.second.iface) GuestAddRefRelease(kv.second.iface, 2);
        if (o->guest_block) {
            // The MTLBuffer over this block is released after the next Submit completes: the block
            // stays allocated until the GPU is past it.
            Obj* dev = Find(o->device);
            const gpu::GpuTimeline t = dev && dev->dev ? dev->dev->Gpu().SubmittedValue() : 0;
            deferred_guest_free_.push_back({o->guest_block, t});
        } else if (o->shadow && !o->shadow_borrowed) {
            ex_.HeapFree(o->shadow);
        }
        if (o->data) ex_.HeapFree(o->data);
        if (o->latency_sem) CallGuestFn(ex_.AddImportTrampoline("kernel32.dll", "CloseHandle"), {o->latency_sem});
        W64(o->va, 0);   // a stale pointer now faults on its vtable instead of reaching a dead object
        ex_.HeapFree(o->va);
        for (uint64_t h : o->held) Release(h);
    }
}

// ================================================================================================
// Vtables
// ================================================================================================

Body Bridge::Wrap(const std::string& full, Body b) {
    if (!cfg_.trace) return b;
    return [full, b](X64HybridExecutor& e) {
        const uint64_t r = b(e);
        std::fprintf(stderr, "[x64 d3d12] %s(0x%llx, 0x%llx, 0x%llx) -> 0x%llx\n", full.c_str(),
                     static_cast<unsigned long long>(e.Arg(0)), static_cast<unsigned long long>(e.Arg(1)),
                     static_cast<unsigned long long>(e.Arg(2)), static_cast<unsigned long long>(r));
        return r;
    };
}

uint64_t Bridge::BuildVtable(Kind k, const std::vector<std::string>& names, const Impl& impl) {
    const uint64_t table = ex_.HeapAlloc(8 * names.size(), true);
    const std::string iface = KindInterface(k);
    std::weak_ptr<Bridge> weak = self_;
    for (size_t i = 0; i < names.size(); ++i) {
        const std::string full = iface + "::" + names[i];
        const uint64_t tramp = ex_.AddImportTrampoline(kDll, full);
        auto it = impl.find(names[i]);
        Body body;
        if (it != impl.end()) {
            body = Wrap(full, it->second);
        } else {
            body = [weak, full](X64HybridExecutor&) -> uint64_t {
                auto b = weak.lock();
                return b ? b->Pending(full) : kNotImpl;
            };
        }
        // A body returning ~0 asks to stop the run (a guest call it made failed).
        ex_.RegisterImport(std::string(kDll) + "!" + full, [body](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t r = body(e);
            if (e.GuestCallFailed()) return false;
            cpu.gpr[X64CpuState::RAX] = r;
            return true;
        });
        const auto fr = free_.find(names[i]);
        if (fr != free_.end() && it != impl.end() && !cfg_.trace && !d3d12::trace::Enabled())
            ex_.SetInlineImport(std::string(kDll) + "!" + full, [body = std::move(fr->second)](X64InlineCall& c) {
                try {
                    c.Ret(body(X64InlineArgs{c}));
                    return true;
                } catch (const X64InlineMiss&) {
                    return false;
                }
            });
        W64(table + 8 * i, tramp);
    }
    free_.clear();
    return table;
}

namespace names {
const std::vector<std::string> kUnknown = {"QueryInterface", "AddRef", "Release"};
const std::vector<std::string> kD3D12Object = {"GetPrivateData", "SetPrivateData", "SetPrivateDataInterface",
                                               "SetName"};
const std::vector<std::string> kDxgiObject = {"SetPrivateData", "SetPrivateDataInterface", "GetPrivateData",
                                              "GetParent"};

std::vector<std::string> Cat(std::initializer_list<const std::vector<std::string>*> parts) {
    std::vector<std::string> v;
    for (auto* p : parts) v.insert(v.end(), p->begin(), p->end());
    return v;
}

const std::vector<std::string> kFactory = {
    "EnumAdapters", "MakeWindowAssociation", "GetWindowAssociation", "CreateSwapChain", "CreateSoftwareAdapter",
    // IDXGIFactory1
    "EnumAdapters1", "IsCurrent",
    // IDXGIFactory2
    "IsWindowedStereoEnabled", "CreateSwapChainForHwnd", "CreateSwapChainForCoreWindow",
    "GetSharedResourceAdapterLuid", "RegisterStereoStatusWindow", "RegisterStereoStatusEvent",
    "UnregisterStereoStatus", "RegisterOcclusionStatusWindow", "RegisterOcclusionStatusEvent",
    "UnregisterOcclusionStatus", "CreateSwapChainForComposition",
    // IDXGIFactory3..6
    "GetCreationFlags", "EnumAdapterByLuid", "EnumWarpAdapter", "CheckFeatureSupport", "EnumAdapterByGpuPreference"};
const std::vector<std::string> kAdapter = {
    "EnumOutputs", "GetDesc", "CheckInterfaceSupport", "GetDesc1",
    // IDXGIAdapter2 / 3 / 4 (slots ready; QueryInterface to them opens with batch 2)
    "GetDesc2", "RegisterHardwareContentProtectionTeardownStatusEvent",
    "UnregisterHardwareContentProtectionTeardownStatus", "QueryVideoMemoryInfo", "SetVideoMemoryReservation",
    "RegisterVideoMemoryBudgetChangeNotificationEvent", "UnregisterVideoMemoryBudgetChangeNotification", "GetDesc3"};
const std::vector<std::string> kOutput = {
    "GetDesc", "GetDisplayModeList", "FindClosestMatchingMode", "WaitForVBlank", "TakeOwnership",
    "ReleaseOwnership", "GetGammaControlCapabilities", "SetGammaControl", "GetGammaControl", "SetDisplaySurface",
    "GetDisplaySurfaceData", "GetFrameStatistics",
    // IDXGIOutput1
    "GetDisplayModeList1", "FindClosestMatchingMode1", "GetDisplaySurfaceData1", "DuplicateOutput",
    // IDXGIOutput2..5
    "SupportsOverlays", "CheckOverlaySupport", "CheckOverlayColorSpaceSupport", "DuplicateOutput1",
    // IDXGIOutput6
    "GetDesc1", "CheckHardwareCompositionSupport"};
const std::vector<std::string> kSwapChain = {
    "GetDevice",   // IDXGIDeviceSubObject
    "Present", "GetBuffer", "SetFullscreenState", "GetFullscreenState", "GetDesc", "ResizeBuffers", "ResizeTarget",
    "GetContainingOutput", "GetFrameStatistics", "GetLastPresentCount",
    // IDXGISwapChain1
    "GetDesc1", "GetFullscreenDesc", "GetHwnd", "GetCoreWindow", "Present1", "IsTemporaryMonoSupported",
    "GetRestrictToOutput", "SetBackgroundColor", "GetBackgroundColor", "SetRotation", "GetRotation",
    // IDXGISwapChain2
    "SetSourceSize", "GetSourceSize", "SetMaximumFrameLatency", "GetMaximumFrameLatency",
    "GetFrameLatencyWaitableObject", "SetMatrixTransform", "GetMatrixTransform",
    // IDXGISwapChain3
    "GetCurrentBackBufferIndex", "CheckColorSpaceSupport", "SetColorSpace1", "ResizeBuffers1",
    // IDXGISwapChain4 (slot ready; QueryInterface to it opens with batch 2)
    "SetHDRMetaData"};
const std::vector<std::string> kDevice = {
    "GetNodeCount", "CreateCommandQueue", "CreateCommandAllocator", "CreateGraphicsPipelineState",
    "CreateComputePipelineState", "CreateCommandList", "CheckFeatureSupport", "CreateDescriptorHeap",
    "GetDescriptorHandleIncrementSize", "CreateRootSignature", "CreateConstantBufferView",
    "CreateShaderResourceView", "CreateUnorderedAccessView", "CreateRenderTargetView", "CreateDepthStencilView",
    "CreateSampler", "CopyDescriptors", "CopyDescriptorsSimple", "GetResourceAllocationInfo",
    "GetCustomHeapProperties", "CreateCommittedResource", "CreateHeap", "CreatePlacedResource",
    "CreateReservedResource", "CreateSharedHandle", "OpenSharedHandle", "OpenSharedHandleByName", "MakeResident",
    "Evict", "CreateFence", "GetDeviceRemovedReason", "GetCopyableFootprints", "CreateQueryHeap",
    "SetStablePowerState", "CreateCommandSignature", "GetResourceTiling", "GetAdapterLuid",
    // ID3D12Device1
    "CreatePipelineLibrary", "SetEventOnMultipleFenceCompletion", "SetResidencyPriority",
    // ID3D12Device2
    "CreatePipelineState",
    // ID3D12Device3
    "OpenExistingHeapFromAddress", "OpenExistingHeapFromFileMapping", "EnqueueMakeResident",
    // ID3D12Device4
    "CreateCommandList1", "CreateProtectedResourceSession", "CreateCommittedResource1", "CreateHeap1",
    "CreateReservedResource1", "GetResourceAllocationInfo1",
    // ID3D12Device5
    "CreateLifetimeTracker", "RemoveDevice", "EnumerateMetaCommands", "EnumerateMetaCommandParameters",
    "CreateMetaCommand", "CreateStateObject", "GetRaytracingAccelerationStructurePrebuildInfo",
    "CheckDriverMatchingIdentifier",
    // ID3D12Device6
    "SetBackgroundProcessingMode",
    // ID3D12Device7
    "AddToStateObject", "CreateProtectedResourceSession1",
    // ID3D12Device8
    "GetResourceAllocationInfo2", "CreateCommittedResource2", "CreatePlacedResource1",
    "CreateSamplerFeedbackUnorderedAccessView", "GetCopyableFootprints1",
    // ID3D12Device9
    "CreateShaderCacheSession", "ShaderCacheControl", "CreateCommandQueue1",
    // ID3D12Device10
    "CreateCommittedResource3", "CreatePlacedResource2", "CreateReservedResource2"};
const std::vector<std::string> kDeviceChild = {"GetDevice"};
const std::vector<std::string> kQueue = {"UpdateTileMappings", "CopyTileMappings", "ExecuteCommandLists",
                                         "SetMarker", "BeginEvent", "EndEvent", "Signal", "Wait",
                                         "GetTimestampFrequency", "GetClockCalibration", "GetDesc"};
const std::vector<std::string> kAllocator = {"Reset"};
const std::vector<std::string> kList = {
    "GetType",   // ID3D12CommandList
    "Close", "Reset", "ClearState", "DrawInstanced", "DrawIndexedInstanced", "Dispatch", "CopyBufferRegion",
    "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource", "IASetPrimitiveTopology",
    "RSSetViewports", "RSSetScissorRects", "OMSetBlendFactor", "OMSetStencilRef", "SetPipelineState",
    "ResourceBarrier", "ExecuteBundle", "SetDescriptorHeaps", "SetComputeRootSignature", "SetGraphicsRootSignature",
    "SetComputeRootDescriptorTable", "SetGraphicsRootDescriptorTable", "SetComputeRoot32BitConstant",
    "SetGraphicsRoot32BitConstant", "SetComputeRoot32BitConstants", "SetGraphicsRoot32BitConstants",
    "SetComputeRootConstantBufferView", "SetGraphicsRootConstantBufferView", "SetComputeRootShaderResourceView",
    "SetGraphicsRootShaderResourceView", "SetComputeRootUnorderedAccessView", "SetGraphicsRootUnorderedAccessView",
    "IASetIndexBuffer", "IASetVertexBuffers", "SOSetTargets", "OMSetRenderTargets", "ClearDepthStencilView",
    "ClearRenderTargetView", "ClearUnorderedAccessViewUint", "ClearUnorderedAccessViewFloat", "DiscardResource",
    "BeginQuery", "EndQuery", "ResolveQueryData", "SetPredication", "SetMarker", "BeginEvent", "EndEvent",
    "ExecuteIndirect",
    // ID3D12GraphicsCommandList1
    "AtomicCopyBufferUINT", "AtomicCopyBufferUINT64", "OMSetDepthBounds", "SetSamplePositions",
    "ResolveSubresourceRegion", "SetViewInstanceMask",
    // ID3D12GraphicsCommandList2 / 3
    "WriteBufferImmediate", "SetProtectedResourceSession",
    // ID3D12GraphicsCommandList4
    "BeginRenderPass", "EndRenderPass", "InitializeMetaCommand", "ExecuteMetaCommand",
    "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo",
    "CopyRaytracingAccelerationStructure", "SetPipelineState1", "DispatchRays"};
const std::vector<std::string> kFence = {"GetCompletedValue", "SetEventOnCompletion", "Signal", "GetCreationFlags"};
const std::vector<std::string> kDescHeap = {"GetDesc", "GetCPUDescriptorHandleForHeapStart",
                                            "GetGPUDescriptorHandleForHeapStart"};
const std::vector<std::string> kPso = {"GetCachedBlob"};
const std::vector<std::string> kHeap = {"GetDesc", "GetProtectedResourceSession"};   // ID3D12Heap, ID3D12Heap1
const std::vector<std::string> kResource = {"Map", "Unmap", "GetDesc", "GetGPUVirtualAddress", "WriteToSubresource",
                                            "ReadFromSubresource", "GetHeapProperties"};
const std::vector<std::string> kBlob = {"GetBufferPointer", "GetBufferSize"};
} // namespace names

void Bridge::EnsureVtables() {
    if (vtbl_check_ && ex_.TrampolineFor(kDll, "IDXGIFactory6::QueryInterface") == vtbl_check_) return;
    if (vtbl_check_) {
        // The executor was Reset: guest memory and trampolines are gone, so are the objects.
        std::fprintf(stderr, "[x64 d3d12] executor reset: %zu bridged objects dropped\n", objs_.size());
        DropAll();
        fence_events_.clear();
        live_device_ = 0;
    }
    using namespace names;
    const auto d3d12 = Cat({&kUnknown, &kD3D12Object, &kDeviceChild});
    auto put = [this](Kind k, const std::vector<std::string>& n, const Impl& m) {
        vtbl_[static_cast<size_t>(k)] = BuildVtable(k, n, m);
    };
    put(Kind::Factory, Cat({&kUnknown, &kDxgiObject, &kFactory}), FactoryImpl());
    put(Kind::Adapter, Cat({&kUnknown, &kDxgiObject, &kAdapter}), AdapterImpl());
    put(Kind::SwapChain, Cat({&kUnknown, &kDxgiObject, &kSwapChain}), SwapChainImpl());
    put(Kind::Device, Cat({&kUnknown, &kD3D12Object, &kDevice}), DeviceImpl());
    put(Kind::Queue, Cat({&d3d12, &kQueue}), QueueImpl());
    put(Kind::Allocator, Cat({&d3d12, &kAllocator}), AllocatorImpl());
    put(Kind::List, Cat({&d3d12, &kList}), ListImpl());
    put(Kind::Fence, Cat({&d3d12, &kFence}), FenceImpl());
    put(Kind::DescHeap, Cat({&d3d12, &kDescHeap}), DescHeapImpl());
    Impl base;
    BaseUnknown(base);
    BaseD3D12Object(base);
    put(Kind::RootSig, d3d12, base);
    put(Kind::Pso, Cat({&d3d12, &kPso}), base);
    put(Kind::Resource, Cat({&d3d12, &kResource}), ResourceImpl());
    put(Kind::Blob, Cat({&kUnknown, &kBlob}), BlobImpl());
    put(Kind::Output, Cat({&kUnknown, &kDxgiObject, &kOutput}), OutputImpl());
    put(Kind::Heap, Cat({&d3d12, &kHeap}), HeapImpl());
    put(Kind::QueryHeap, d3d12, QueryHeapImpl());
    put(Kind::CommandSignature, d3d12, CommandSignatureImpl());
    vtbl_check_ = ex_.TrampolineFor(kDll, "IDXGIFactory6::QueryInterface");
}

// ---- IUnknown / ID3D12Object / IDXGIObject --------------------------------------------------
void Bridge::BaseUnknown(Impl& m) {
    m["QueryInterface"] = [this](X64HybridExecutor& e) { return QueryInterface(e.Arg(0), e.Arg(1), e.Arg(2)); };
    m["AddRef"] = [this](X64HybridExecutor& e) { return static_cast<uint64_t>(AddRef(e.Arg(0))); };
    m["Release"] = [this](X64HybridExecutor& e) { return static_cast<uint64_t>(Release(e.Arg(0))); };
}

uint64_t Bridge::GetPrivate(uint64_t self, uint64_t guid, uint64_t size_va, uint64_t data) {
    Obj* o = Find(self);
    Iid iid;
    if (!o || !size_va || !ReadIid(guid, iid)) return kInvalidArg;
    auto it = o->priv.find(iid);
    if (it == o->priv.end()) { W32(size_va, 0); return kDxgiNotFound; }
    const auto need = static_cast<uint32_t>(it->second.bytes.size());
    if (!data) { W32(size_va, need); return kOk; }
    if (R32(size_va) < need) { W32(size_va, need); return kDxgiMoreData; }
    ex_.WriteMem(data, it->second.bytes.data(), need);
    W32(size_va, need);
    // Interface data comes back with a reference, as from QueryInterface.
    if (it->second.iface && !GuestAddRefRelease(it->second.iface, 1)) return ~0ull;
    return kOk;
}

uint64_t Bridge::SetPrivate(uint64_t self, uint64_t guid, uint64_t size, uint64_t data, uint64_t iface) {
    Obj* o = Find(self);
    Iid iid;
    if (!o || !ReadIid(guid, iid)) return kInvalidArg;
    auto old = o->priv.find(iid);
    if (old != o->priv.end()) {
        const uint64_t prev = old->second.iface;
        o->priv.erase(old);
        if (prev && !GuestAddRefRelease(prev, 2)) return ~0ull;
    }
    if (iface) {
        if (!GuestAddRefRelease(iface, 1)) return ~0ull;
        PrivateData& p = o->priv[iid];
        p.iface = iface;
        p.bytes.resize(8);
        std::memcpy(p.bytes.data(), &iface, 8);
    } else if (size && data) {
        PrivateData& p = o->priv[iid];
        p.bytes.resize(size & 0xFFFFFFFFu);
        ex_.ReadMem(data, p.bytes.data(), p.bytes.size());
    }
    return kOk;
}

void Bridge::BaseD3D12Object(Impl& m) {
    // WKPDID_D3DDebugObjectNameW: SetName stores the UTF-16 name as private data, as D3D12 does.
    static const Iid kNameW = MakeIid(0x4cca5fd8, 0x921f, 0x42c8, 0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41);
    m["GetPrivateData"] = [this](X64HybridExecutor& e) { return GetPrivate(e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3)); };
    m["SetPrivateData"] = [this](X64HybridExecutor& e) { return SetPrivate(e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3), 0); };
    m["SetPrivateDataInterface"] = [this](X64HybridExecutor& e) {
        return SetPrivate(e.Arg(0), e.Arg(1), 0, 0, e.Arg(2));
    };
    m["SetName"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* o = Find(e.Arg(0));
        if (!o) return kInvalidArg;
        std::vector<uint8_t> w;
        for (uint64_t p = e.Arg(1); p && w.size() < 4096; p += 2) {
            uint16_t c = 0;
            if (!e.ReadMem(p, &c, 2)) break;
            w.push_back(static_cast<uint8_t>(c));
            w.push_back(static_cast<uint8_t>(c >> 8));
            if (!c) break;
        }
        if (Obj* d = o->res ? Get(o->device, Kind::Device) : nullptr) {   // named in Metal captures too
            std::string label;
            for (size_t i = 0; i + 1 < w.size() && (w[i] || w[i + 1]); i += 2)
                label.push_back(w[i + 1] == 0 && w[i] >= 0x20 && w[i] < 0x7F ? static_cast<char>(w[i]) : '?');
            if (gpu::GpuTexture* t = o->res->Texture()) d->dev->Gpu().SetLabel(t, label.c_str());
            else if (gpu::GpuBuffer* b = o->res->Buffer()) d->dev->Gpu().SetLabel(b, label.c_str());
        }
        o->priv[kNameW].bytes = std::move(w);
        return kOk;
    };
    // ID3D12DeviceChild::GetDevice(riid, ppvDevice)
    m["GetDevice"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* o = Find(e.Arg(0));
        if (!o || !o->device) return kInvalidArg;
        return QueryInterface(o->device, e.Arg(1), e.Arg(2));
    };
}

void Bridge::BaseDxgiObject(Impl& m) {
    m["SetPrivateData"] = [this](X64HybridExecutor& e) { return SetPrivate(e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3), 0); };
    m["SetPrivateDataInterface"] = [this](X64HybridExecutor& e) {
        return SetPrivate(e.Arg(0), e.Arg(1), 0, 0, e.Arg(2));
    };
    m["GetPrivateData"] = [this](X64HybridExecutor& e) { return GetPrivate(e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3)); };
    // GetParent: adapter -> factory, swap chain -> factory, output -> adapter; a factory has none.
    m["GetParent"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* o = Find(e.Arg(0));
        const uint64_t ppv = e.Arg(2);
        if (!ppv) return kInvalidArg;
        const uint64_t parent = !o ? 0 : o->kind == Kind::SwapChain ? o->swap_factory
                                      : o->kind == Kind::Adapter || o->kind == Kind::Output
                                          ? (o->held.empty() ? 0 : o->held[0]) : 0;
        if (!parent) { W64(ppv, 0); return kNoInterface; }
        return QueryInterface(parent, e.Arg(1), ppv);
    };
}

// ================================================================================================
// DXGI
// ================================================================================================

// DXGI_ADAPTER_DESC1 / DXGI_ADAPTER_DESC have the Windows x64 layout already (UTF-16 name).
static_assert(sizeof(dxgi::DXGI_ADAPTER_DESC1) == 312, "DXGI_ADAPTER_DESC1 must match Windows x64");
static_assert(offsetof(dxgi::DXGI_ADAPTER_DESC1, DedicatedVideoMemory) == 272, "DXGI_ADAPTER_DESC1 layout");
static_assert(offsetof(dxgi::DXGI_ADAPTER_DESC1, Flags) == 304, "DXGI_ADAPTER_DESC1 layout");
static_assert(sizeof(dxgi::DXGI_SWAP_CHAIN_DESC1) == 48, "DXGI_SWAP_CHAIN_DESC1 must match Windows x64");

Impl Bridge::FactoryImpl() {
    Impl m;
    BaseUnknown(m);
    BaseDxgiObject(m);
    auto enum_adapter = [this](uint64_t self, uint32_t index, const Iid* iid, uint64_t riid, uint64_t ppv) -> uint64_t {
        Obj* f = Get(self, Kind::Factory);
        if (!f || !ppv) return kInvalidArg;
        W64(ppv, 0);
        std::unique_ptr<DxgiAdapter> a;
        const HRESULT hr = f->factory->EnumAdapters(index, &a);
        if (hr != dxgi::S_OK || !a) return static_cast<uint32_t>(hr);
        Obj* o = New(Kind::Adapter);
        if (!o) return kOutOfMemory;
        o->adapter = std::move(a);
        Hold(o, self);   // held[0]: the factory (GetParent)
        if (iid) {
            W64(ppv, o->va);
            return kOk;
        }
        return Out(o, riid, ppv);
    };
    m["EnumAdapters"] = [enum_adapter](X64HybridExecutor& e) {
        return enum_adapter(e.Arg(0), static_cast<uint32_t>(e.Arg(1)), &kIidAdapter, 0, e.Arg(2));
    };
    m["EnumAdapters1"] = [enum_adapter](X64HybridExecutor& e) {
        return enum_adapter(e.Arg(0), static_cast<uint32_t>(e.Arg(1)), &kIidAdapter1, 0, e.Arg(2));
    };
    // EnumAdapterByGpuPreference(Adapter, GpuPreference, riid, ppv): one GPU on Apple Silicon, so
    // every preference enumerates the same single adapter.
    m["EnumAdapterByGpuPreference"] = [enum_adapter](X64HybridExecutor& e) {
        return enum_adapter(e.Arg(0), static_cast<uint32_t>(e.Arg(1)), nullptr, e.Arg(3), e.Arg(4));
    };
    // EnumAdapterByLuid(LUID by value in RDX, riid, ppv): the adapter's LUID (the native slice's).
    m["EnumAdapterByLuid"] = [this, enum_adapter](X64HybridExecutor& e) -> uint64_t {
        Obj* f = Get(e.Arg(0), Kind::Factory);
        if (!f || !e.Arg(3)) return kInvalidArg;
        std::unique_ptr<DxgiAdapter> a;
        if (f->factory->EnumAdapters(0, &a) != dxgi::S_OK || !a) return kDxgiNotFound;
        dxgi::DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        const uint64_t luid = static_cast<uint64_t>(d.AdapterLuid.LowPart) |
                              (static_cast<uint64_t>(static_cast<uint32_t>(d.AdapterLuid.HighPart)) << 32);
        if (e.Arg(1) != luid) { W64(e.Arg(3), 0); return kDxgiNotFound; }
        return enum_adapter(e.Arg(0), 0, nullptr, e.Arg(2), e.Arg(3));
    };
    m["IsCurrent"] = [](X64HybridExecutor&) -> uint64_t { return 1; };   // adapters never change on a Mac
    m["IsWindowedStereoEnabled"] = [](X64HybridExecutor&) -> uint64_t { return 0; };
    m["GetCreationFlags"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* f = Get(e.Arg(0), Kind::Factory);
        return f ? f->factory_flags : 0u;
    };
    // CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING = 0, BOOL*, 4): TRUE. Present with
    // SyncInterval 0 turns the layer's displaySyncEnabled off (DxgiSwapChain::Present ->
    // GpuPresenter::SetInterval), and DXGI_PRESENT_ALLOW_TEARING is accepted on a swap chain
    // created with DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING.
    m["CheckFeatureSupport"] = [this](X64HybridExecutor& e) -> uint64_t {
        if (e.Arg(1) != 0 || e.Arg(3) != 4 || !e.Arg(2)) return kInvalidArg;
        W32(e.Arg(2), 1);
        return kOk;
    };
    // MakeWindowAssociation(WindowHandle, Flags), as Windows answers it (Wine dxgi/factory.c:171-191
    // and its tests test_window_association, dxgi/tests/dxgi.c:7200, which pass on Windows):
    // flags above DXGI_MWA_VALID (7) -> DXGI_ERROR_INVALID_CALL; a NULL window drops every
    // association of this factory; otherwise the window's flags are replaced. The association is
    // per factory: only the swap chain's own factory decides for its window (OnGuestMessage).
    //  - DXGI_MWA_NO_WINDOW_CHANGES (1) / DXGI_MWA_NO_ALT_ENTER (2): Alt+Enter on the window is left
    //    to the game.
    //  - DXGI_MWA_NO_PRINT_SCREEN (4): kept, nothing to do on a Mac. Windows' DXGI only stops
    //    its own PrintScreen capture of an exclusive-mode output; macOS has no PrintScreen key
    //    (Cmd+Shift+3/4/5 are the system's and never reach the game) and there is no exclusive mode.
    m["MakeWindowAssociation"] = [this](X64HybridExecutor& e) -> uint64_t {
        const uint32_t flags = static_cast<uint32_t>(e.Arg(2));
        if (flags > 7u) return kDxgiInvalidCall;
        Obj* f = Get(e.Arg(0), Kind::Factory);
        if (!f) return kInvalidArg;
        if (!e.Arg(1)) f->mwa.clear();
        else f->mwa[e.Arg(1)] = flags;
        EnsureMessageHook();
        return kOk;
    };
    // GetWindowAssociation(pWindowHandle): NULL pointer -> DXGI_ERROR_INVALID_CALL; otherwise S_OK
    // and a NULL window, even right after MakeWindowAssociation: what Windows returns (the Wine
    // tests above check it there, dxgi/tests/dxgi.c:7283-7289; dxgi/factory.c:193-203).
    m["GetWindowAssociation"] = [this](X64HybridExecutor& e) -> uint64_t {
        if (!Get(e.Arg(0), Kind::Factory)) return kInvalidArg;
        if (!e.Arg(1)) return kDxgiInvalidCall;
        W64(e.Arg(1), 0);
        return kOk;
    };
    // CreateSwapChainForHwnd(pDevice = the D3D12 command queue, hWnd, pDesc, pFullscreenDesc,
    // pRestrictToOutput, ppSwapChain)
    m["CreateSwapChainForHwnd"] = [this](X64HybridExecutor& e) -> uint64_t {
        if (!e.Arg(3) || !e.Arg(6)) return kInvalidArg;
        dxgi::DXGI_SWAP_CHAIN_DESC1 d{};
        e.ReadMem(e.Arg(3), &d, sizeof(d));
        if (e.Arg(4) && R32(e.Arg(4) + 12) == 0)   // DXGI_SWAP_CHAIN_FULLSCREEN_DESC.Windowed == FALSE
            Pending("IDXGIFactory2::CreateSwapChainForHwnd fullscreen (created windowed)", kOk);
        return CreateSwapChain(e.Arg(0), e.Arg(1), e.Arg(2), d, e.Arg(6));
    };
    // CreateSwapChain(pDevice, DXGI_SWAP_CHAIN_DESC*, ppSwapChain): the DXGI 1.0 description.
    m["CreateSwapChain"] = [this](X64HybridExecutor& e) -> uint64_t {
        const uint64_t p = e.Arg(2);
        if (!p || !e.Arg(3)) return kInvalidArg;
        dxgi::DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = R32(p);
        d.Height = R32(p + 4);
        d.Format = static_cast<dxgi::DXGI_FORMAT>(R32(p + 16));
        d.SampleDesc.Count = R32(p + 28);
        d.SampleDesc.Quality = R32(p + 32);
        d.BufferUsage = R32(p + 36);
        d.BufferCount = R32(p + 40);
        d.Scaling = dxgi::DXGI_SCALING_STRETCH;
        d.SwapEffect = static_cast<dxgi::DXGI_SWAP_EFFECT>(R32(p + 60));
        d.Flags = R32(p + 64);
        if (R32(p + 56) == 0) Pending("IDXGIFactory::CreateSwapChain fullscreen (created windowed)", kOk);
        return CreateSwapChain(e.Arg(0), e.Arg(1), R64(p + 48), d, e.Arg(3));
    };
    return m;
}

uint64_t Bridge::CreateSwapChain(uint64_t factory, uint64_t queue, uint64_t hwnd, const dxgi::DXGI_SWAP_CHAIN_DESC1& d,
                                 uint64_t pp) {
    W64(pp, 0);
    Obj* f = Get(factory, Kind::Factory);
    Obj* q = Get(queue, Kind::Queue);
    if (!f) return kInvalidArg;
    if (!q) return Pending("IDXGIFactory::CreateSwapChain with a device that is not a D3D12 command queue", kInvalidArg);
    Obj* dev = Get(q->device, Kind::Device);
    if (!dev) return kInvalidArg;
    void* layer = cfg_.layer_for_hwnd ? cfg_.layer_for_hwnd(hwnd) : nullptr;
    if (!layer) Pending("IDXGISwapChain without a CAMetalLayer for the HWND: headless swap chain", kOk);
    std::unique_ptr<DxgiSwapChain> sc;
    const HRESULT hr = f->factory->CreateSwapChainForLayer(dev->dev->Gpu(), layer, d, &sc);
    if (hr != dxgi::S_OK || !sc) return static_cast<uint32_t>(hr);
    Obj* o = New(Kind::SwapChain);
    if (!o) return kOutOfMemory;
    o->swap = std::move(sc);
    o->hwnd = hwnd;
    o->swap_queue = queue;
    o->swap_device = q->device;
    o->swap_factory = factory;
    Hold(o, queue);
    Hold(o, factory);
    EnsureMessageHook();   // DXGI watches every swap chain's window for Alt+Enter by default
    // DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT: the latency semaphore, count = latency 1
    // (Wine dxgi/swapchain.c:3431-3435), through the kernel32 shim so the game can wait on it.
    if (d.Flags & dxgi::DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
        uint64_t h = 0;
        const bool ok = CallGuestFn(ex_.AddImportTrampoline("kernel32.dll", "CreateSemaphoreW"),
                                    {0, 1, 0x7FFFFFFFull, 0}, &h);
        if (!ok) return ~0ull;
        o->latency_sem = h;
        o->max_latency = 1;
        if (!h) Pending("IDXGISwapChain2 frame latency semaphore (CreateSemaphoreW failed)", kOk);
    }
    W64(pp, o->va);
    return kOk;
}

void Bridge::SetFullscreen(Obj* s, bool on) {
    if (s->fullscreen == on) return;
    s->fullscreen = on;
    std::shared_ptr<X64Windowing> w = X64WindowingOf(ex_);
    const win32wnd::HostWindowHooks hooks = w ? w->windows.Hooks() : win32wnd::HostWindowHooks{};
    if (hooks.set_fullscreen) {
        const uint64_t top = w->windows.TopLevelOf(s->hwnd);
        hooks.set_fullscreen(top ? top : s->hwnd, on);
    } else {
        Pending("IDXGISwapChain fullscreen transition: no host window hook (state kept, window unchanged)", kOk);
    }
    // Windows' DXGI also restyles and resizes the window to the output (WM_WINDOWPOSCHANGED,
    // WM_SIZE, WM_MOVE reach the game, which then calls ResizeBuffers). The guest window model
    // has no host -> guest resize path yet, so the game keeps its size and the presenter fits
    // the back buffer to the window.
    Pending("IDXGISwapChain fullscreen transition: WM_SIZE / WM_WINDOWPOSCHANGED to the game window not modelled", kOk);
}

void Bridge::EnsureMessageHook() {
    std::shared_ptr<X64Windowing> w = X64WindowingOf(ex_);
    if (!w || hooked_windowing_.lock() == w) return;
    std::weak_ptr<Bridge> weak = self_;
    w->AddGetMessageHook([weak](X64HybridExecutor&, uint32_t, const win32wnd::Message& m) {
        if (auto b = weak.lock()) b->OnGuestMessage(m);
    });
    hooked_windowing_ = w;
}

// Alt+Enter, as DXGI's message hook handles it (Wine wined3d_main.c:691-737, the reimplementation
// whose results the Windows-run tests in dxgi/tests/dxgi.c:7294-7350 check): a WM_SYSKEYDOWN of
// VK_RETURN with the Alt context bit (KF_ALTDOWN << 16) for a swap chain's own window toggles
// that swap chain's full screen state, unless the swap chain's factory associated the window with
// DXGI_MWA_NO_WINDOW_CHANGES or DXGI_MWA_NO_ALT_ENTER. Associations of other factories or other
// windows do not count. The game still gets the message (a WH_GETMESSAGE hook cannot eat it).
void Bridge::OnGuestMessage(const win32wnd::Message& m) {
    constexpr uint32_t kVkReturn = 0x0D, kContextAlt = 1u << 29, kNoWindowChanges = 1, kNoAltEnter = 2;
    if (m.message != win32wnd::WM_SYSKEYDOWN || static_cast<uint32_t>(m.wparam) != kVkReturn || !(m.lparam & kContextAlt))
        return;
    Obj* target = nullptr;   // the oldest swap chain of the window (lowest address: a stable order)
    for (const auto& kv : objs_) {
        Obj* s = kv.second.get();
        if (s->kind != Kind::SwapChain || s->hwnd != m.hwnd || s->refs == 0) continue;
        if (Obj* f = Get(s->swap_factory, Kind::Factory)) {
            auto it = f->mwa.find(m.hwnd);
            if (it != f->mwa.end() && (it->second & (kNoWindowChanges | kNoAltEnter))) continue;
        }
        if (!target || s->va < target->va) target = s;
    }
    if (target) SetFullscreen(target, !target->fullscreen);
}

Impl Bridge::AdapterImpl() {
    Impl m;
    BaseUnknown(m);
    BaseDxgiObject(m);
    m["GetDesc1"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* a = Get(e.Arg(0), Kind::Adapter);
        if (!a || !e.Arg(1)) return kInvalidArg;
        dxgi::DXGI_ADAPTER_DESC1 d{};
        AdapterDesc(*a, d);
        e.WriteMem(e.Arg(1), &d, sizeof(d));
        return kOk;
    };
    m["GetDesc"] = [this](X64HybridExecutor& e) -> uint64_t {   // DXGI_ADAPTER_DESC: DESC1 without Flags (304)
        Obj* a = Get(e.Arg(0), Kind::Adapter);
        if (!a || !e.Arg(1)) return kInvalidArg;
        dxgi::DXGI_ADAPTER_DESC1 d{};
        AdapterDesc(*a, d);
        e.WriteMem(e.Arg(1), &d, offsetof(dxgi::DXGI_ADAPTER_DESC1, Flags));
        return kOk;
    };
    // GetDesc2 / GetDesc3: DXGI_ADAPTER_DESC2 / DESC3 (320 bytes) are DESC1 up to Flags (DESC3:
    // DXGI_ADAPTER_FLAG3, same NONE / SOFTWARE bits) plus GraphicsPreemptionGranularity (308) and
    // ComputePreemptionGranularity (312), both DMA_BUFFER_BOUNDARY = 0 as in Wine dxgi/adapter.c:190-191.
    Body desc2 = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* a = Get(e.Arg(0), Kind::Adapter);
        if (!a || !e.Arg(1)) return kInvalidArg;
        dxgi::DXGI_ADAPTER_DESC1 d{};
        AdapterDesc(*a, d);
        uint8_t out[320] = {};
        std::memcpy(out, &d, offsetof(dxgi::DXGI_ADAPTER_DESC1, Flags) + 4);
        e.WriteMem(e.Arg(1), out, sizeof(out));
        return kOk;
    };
    m["GetDesc2"] = desc2;
    m["GetDesc3"] = desc2;
    // CheckInterfaceSupport only answers Direct3D 10 device interfaces; none exist here.
    m["CheckInterfaceSupport"] = [](X64HybridExecutor&) -> uint64_t { return kDxgiUnsupported; };
    // QueryVideoMemoryInfo(NodeIndex, MemorySegmentGroup, DXGI_QUERY_VIDEO_MEMORY_INFO*): PROVISIONAL
    // (aomretold-mac/docs/vram-analisis.md §6). LOCAL = the whole UMA pool (currentAllocatedSize as
    // usage, a Budget that follows free memory and never drops below the usage), NON_LOCAL = 0.
    // The first call of each group is logged with its caller (§7.1).
    m["QueryVideoMemoryInfo"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* a = Get(e.Arg(0), Kind::Adapter);
        if (!a) return kInvalidArg;
        dxgi::DXGI_QUERY_VIDEO_MEMORY_INFO info;
        const auto group = static_cast<uint32_t>(e.Arg(2));
        const auto hr = a->adapter->QueryVideoMemoryInfo(static_cast<uint32_t>(e.Arg(1)), group, e.Arg(3) ? &info : nullptr);
        if (hr == dxgi::S_OK) {
            e.WriteMem(e.Arg(3), &info, sizeof(info));
            if (group < 2 && !(vram_logged_ & (1u << group))) {
                vram_logged_ |= 1u << group;
                std::fprintf(stderr,
                             "[x64 d3d12] QueryVideoMemoryInfo(%s): Budget %llu MiB, CurrentUsage %llu MiB, "
                             "phys_footprint %llu MiB (provisional, vram-analisis.md), caller 0x%llx\n",
                             group ? "NON_LOCAL" : "LOCAL", static_cast<unsigned long long>(info.Budget >> 20),
                             static_cast<unsigned long long>(info.CurrentUsage >> 20),
                             static_cast<unsigned long long>(dxgi::ProcessPhysFootprint() >> 20),
                             static_cast<unsigned long long>(R64(e.Cpu().gpr[X64CpuState::RSP])));
            }
        }
        return static_cast<uint32_t>(hr);
    };
    // SetVideoMemoryReservation(NodeIndex, MemorySegmentGroup, Reservation)
    m["SetVideoMemoryReservation"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* a = Get(e.Arg(0), Kind::Adapter);
        if (!a) return kInvalidArg;
        return static_cast<uint32_t>(a->adapter->SetVideoMemoryReservation(
            static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)), e.Arg(3)));
    };
    // RegisterVideoMemoryBudgetChangeNotificationEvent(hEvent, pdwCookie): the event is set at
    // once, as Windows does (DXVK dxgi_adapter.cpp:356-372). The LOCAL Budget now follows free
    // memory but is never signalled again: it never drops below the usage, so nothing needs trimming
    // (vram-analisis.md §5; whether AoM listens is measured in §7.2).
    m["RegisterVideoMemoryBudgetChangeNotificationEvent"] = [this](X64HybridExecutor& e) -> uint64_t {
        if (!e.Arg(1) || !e.Arg(2)) return kDxgiInvalidCall;
        W32(e.Arg(2), ++budget_cookie_);
        if (!CallGuestFn(ex_.AddImportTrampoline("kernel32.dll", "SetEvent"), {e.Arg(1)})) return ~0ull;
        return kOk;
    };
    m["UnregisterVideoMemoryBudgetChangeNotification"] = [](X64HybridExecutor&) -> uint64_t { return 0; };
    // EnumOutputs(Output, ppOutput): the Mac's displays, main display first (dxgi::EnumerateOutputs).
    m["EnumOutputs"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* a = Get(e.Arg(0), Kind::Adapter);
        const uint64_t pp = e.Arg(2);
        if (!a || !pp) return kInvalidArg;
        W64(pp, 0);
        const auto index = static_cast<uint32_t>(e.Arg(1));
        const bool first = outputs_.empty();
        if (index == 0 || first) outputs_ = dxgi::EnumerateOutputs();
        if (first) {
            for (size_t i = 0; i < outputs_.size(); ++i) {
                const dxgi::DxgiOutputInfo& o = outputs_[i];
                std::fprintf(stderr, "[x64 d3d12] IDXGIOutput %zu: %s %ux%u nativo @ %.2f Hz, %u dpi, %zu modos (%ux%u..%ux%u)%s\n", i,
                             o.device_name.c_str(), o.width, o.height,
                             o.refresh.Denominator ? double(o.refresh.Numerator) / o.refresh.Denominator : 0.0,
                             o.dpi, o.modes.size(), o.modes.empty() ? 0 : o.modes.front().Width,
                             o.modes.empty() ? 0 : o.modes.front().Height, o.modes.empty() ? 0 : o.modes.back().Width,
                             o.modes.empty() ? 0 : o.modes.back().Height, o.synthetic ? " (no display: synthetic output)" : "");
            }
        }
        if (index >= outputs_.size()) return kDxgiNotFound;
        Obj* o = NewOutput(a->va, index);
        if (!o) return kOutOfMemory;
        W64(pp, o->va);
        return kOk;
    };
    return m;
}

Obj* Bridge::NewOutput(uint64_t adapter, uint32_t index) {
    if (outputs_.empty()) outputs_ = dxgi::EnumerateOutputs();
    Obj* o = New(Kind::Output);
    if (!o) return nullptr;
    o->output_index = index;
    if (adapter) Hold(o, adapter);   // held[0]: the adapter (GetParent)
    return o;
}

uint64_t Bridge::GuestWide(const std::string& s) {
    const uint64_t va = ex_.HeapAlloc(2 * (s.size() + 1), true);
    for (size_t i = 0; va && i < s.size(); ++i) {
        const uint16_t c = static_cast<unsigned char>(s[i]);
        ex_.WriteMem(va + 2 * i, &c, 2);
    }
    return va;
}

Impl Bridge::SwapChainImpl() {
    Impl m;
    BaseUnknown(m);
    BaseDxgiObject(m);
    // Present / Present1, then one more frame on the latency semaphore once the frame is queued
    // (Wine dxgi/swapchain.c:2351, ReleaseSemaphore after queueing the present).
    auto present = [this](Obj* s, uint32_t interval, uint32_t flags) -> uint64_t {
        OnPresent();
        const auto hr = static_cast<uint32_t>(s->swap->Present(interval, flags));
        static const bool trace = std::getenv("MACKY_AT_TRACE") != nullptr;
        static uint64_t present_n = 0;
        if (!(flags & dxgi::DXGI_PRESENT_TEST)) NoteFrameTime();
        if (hr == kOk && cfg_.on_first_present && !(flags & dxgi::DXGI_PRESENT_TEST)) std::exchange(cfg_.on_first_present, nullptr)();
        if (trace && !(flags & dxgi::DXGI_PRESENT_TEST)) {
            ++present_n;
            if (present_n <= 10 || (present_n % 60) == 0) {
                std::fprintf(stderr, "[x64 d3d12] Present #%llu (steps=%llu, t=%llums) -> 0x%08x\n",
                             (unsigned long long)present_n, (unsigned long long)ex_.StepsExecuted(),
                             (unsigned long long)(ex_.VirtualNow() / 1000), hr);
                std::fflush(stderr);
            }
        }
        if (hr == kOk && s->latency_sem && !(flags & dxgi::DXGI_PRESENT_TEST) &&
            !CallGuestFn(ex_.AddImportTrampoline("kernel32.dll", "ReleaseSemaphore"), {s->latency_sem, 1, 0}))
            return ~0ull;
        return hr;
    };
    m["Present"] = [this, present](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s) return kInvalidArg;
        return present(s, static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)));
    };
    m["Present1"] = [this, present](X64HybridExecutor& e) -> uint64_t {   // (SyncInterval, Flags, pPresentParameters)
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s) return kInvalidArg;
        if (e.Arg(3) && R32(e.Arg(3)) != 0) Pending("IDXGISwapChain1::Present1 dirty rects (full present)", kOk);
        return present(s, static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)));
    };
    // GetBuffer(Buffer, riid, ppSurface): the same ID3D12Resource object while the game holds it.
    m["GetBuffer"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        const auto index = static_cast<uint32_t>(e.Arg(1));
        const uint64_t ppv = e.Arg(3);
        if (!s || !ppv) return kInvalidArg;
        if (index >= s->swap->BufferCount() || index >= 3) { W64(ppv, 0); return kDxgiInvalidCall; }
        if (s->buffers[index]) return QueryInterface(s->buffers[index], e.Arg(2), ppv);
        Obj* dev = Get(s->swap_device, Kind::Device);
        if (!dev) return kFail;
        std::unique_ptr<D3D12Resource> r = dev->dev->WrapSwapChainBackBuffer(*s->swap, index);
        if (!r) { W64(ppv, 0); return kFail; }
        Obj* o = New(Kind::Resource, s->swap_device);
        if (!o) return kOutOfMemory;
        o->res = std::move(r);
        o->back_buffer_of = s->va;
        o->back_buffer_index = index;
        Hold(o, s->va);   // the wrapper references the swap chain's texture
        const uint64_t hr = Out(o, e.Arg(2), ppv);
        if (hr == kOk) s->buffers[index] = o->va;
        return hr;
    };
    m["GetCurrentBackBufferIndex"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        return s ? s->swap->GetCurrentBackBufferIndex() : 0u;
    };
    // ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags) and ResizeBuffers1 (same
    // plus pCreationNodeMask, ppPresentQueue: one node, one queue). Windows refuses while the game
    // still holds a back buffer (DXGI_ERROR_INVALID_CALL); once it released them, the bridge's
    // cache of wrappers (buffers[], weak) is dropped so GetBuffer wraps the new textures.
    auto resize = [this](X64HybridExecutor& e, const char* method) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s) return kInvalidArg;
        const auto hr = static_cast<uint32_t>(s->swap->ResizeBuffers(
            static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)), static_cast<uint32_t>(e.Arg(3)),
            static_cast<dxgi::DXGI_FORMAT>(e.Arg(4)), static_cast<uint32_t>(e.Arg(5))));
        if (hr == kOk) {
            for (uint64_t& b : s->buffers) b = 0;
        } else if (s->swap->BufferRefs()) {
            std::fprintf(stderr, "[x64 d3d12] %s: %u back buffer(s) still referenced by the game -> 0x%08x\n", method,
                         s->swap->BufferRefs(), hr);
        }
        return hr;
    };
    m["ResizeBuffers"] = [resize](X64HybridExecutor& e) { return resize(e, "IDXGISwapChain::ResizeBuffers"); };
    m["ResizeBuffers1"] = [resize](X64HybridExecutor& e) { return resize(e, "IDXGISwapChain3::ResizeBuffers1"); };
    m["GetDesc1"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s || !e.Arg(1)) return kInvalidArg;
        dxgi::DXGI_SWAP_CHAIN_DESC1 d{};
        s->swap->GetDesc1(&d);
        e.WriteMem(e.Arg(1), &d, sizeof(d));
        return kOk;
    };
    m["GetDesc"] = [this](X64HybridExecutor& e) -> uint64_t {   // DXGI_SWAP_CHAIN_DESC (72 bytes)
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        const uint64_t p = e.Arg(1);
        if (!s || !p) return kInvalidArg;
        dxgi::DXGI_SWAP_CHAIN_DESC1 d{};
        s->swap->GetDesc1(&d);
        uint8_t z[72] = {};
        e.WriteMem(p, z, sizeof(z));
        W32(p, d.Width);
        W32(p + 4, d.Height);
        W32(p + 16, d.Format);
        W32(p + 28, d.SampleDesc.Count);
        W32(p + 32, d.SampleDesc.Quality);
        W32(p + 36, d.BufferUsage);
        W32(p + 40, d.BufferCount);
        W64(p + 48, s->hwnd);
        W32(p + 56, s->fullscreen ? 0 : 1);   // Windowed, as SetFullscreenState left it
        W32(p + 60, d.SwapEffect);
        W32(p + 64, d.Flags);
        return kOk;
    };
    m["GetHwnd"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s || !e.Arg(1)) return kInvalidArg;
        W64(e.Arg(1), s->hwnd);
        return kOk;
    };
    // SetFullscreenState(Fullscreen, pTarget): remembered and reported back, and handed to the
    // host window (SetFullscreen). The Mac's display mode never changes (no exclusive mode).
    m["SetFullscreenState"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s) return kInvalidArg;
        if (e.Arg(2) && !Get(e.Arg(2), Kind::Output)) return kInvalidArg;
        SetFullscreen(s, static_cast<uint32_t>(e.Arg(1)) != 0);
        return kOk;
    };
    // GetFullscreenState(pFullscreen, ppTarget): ppTarget gets the main output while "fullscreen".
    m["GetFullscreenState"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s) return kInvalidArg;
        if (e.Arg(1)) W32(e.Arg(1), s->fullscreen ? 1u : 0u);
        if (e.Arg(2)) {
            Obj* o = s->fullscreen ? NewOutput(0, 0) : nullptr;
            W64(e.Arg(2), o ? o->va : 0);
        }
        return kOk;
    };
    // GetContainingOutput(ppOutput): the main display (the game window lives there).
    m["GetContainingOutput"] = [this](X64HybridExecutor& e) -> uint64_t {
        if (!Get(e.Arg(0), Kind::SwapChain) || !e.Arg(1)) return kInvalidArg;
        Obj* o = NewOutput(0, 0);
        if (!o) { W64(e.Arg(1), 0); return kOutOfMemory; }
        W64(e.Arg(1), o->va);
        return kOk;
    };
    // GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC*): RefreshRate {0, 0}, scanline and
    // scaling UNSPECIFIED, Windowed.
    m["GetFullscreenDesc"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s || !e.Arg(1)) return kInvalidArg;
        const uint32_t d[5] = {0, 0, 0, 0, s->fullscreen ? 0u : 1u};
        e.WriteMem(e.Arg(1), d, sizeof(d));
        return kOk;
    };
    // Frame latency (DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT), Wine's d3d12 swap chain:
    // a semaphore created with the latency (1) as its count (dxgi/swapchain.c:3431-3435), one
    // more per Present, more when the latency grows (:2950-2959); without the flag both calls are
    // DXGI_ERROR_INVALID_CALL (:2944, :2969) and the waitable object is NULL.
    m["SetMaximumFrameLatency"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        const auto latency = static_cast<uint32_t>(e.Arg(1));
        if (!s) return kInvalidArg;
        if (!s->latency_sem || latency == 0 || latency > 16) return kDxgiInvalidCall;
        if (latency > s->max_latency &&
            !CallGuestFn(ex_.AddImportTrampoline("kernel32.dll", "ReleaseSemaphore"),
                         {s->latency_sem, latency - s->max_latency, 0}))
            return ~0ull;
        s->max_latency = latency;
        return kOk;
    };
    m["GetMaximumFrameLatency"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s || !e.Arg(1)) return kInvalidArg;
        if (!s->latency_sem) return kDxgiInvalidCall;
        W32(e.Arg(1), s->max_latency);
        return kOk;
    };
    // GetFrameLatencyWaitableObject(): a new handle the game may wait on and close, as Windows'
    // duplicated handle (Wine :2993): DuplicateHandle(current process, semaphore, current process,
    // &h, 0, FALSE, DUPLICATE_SAME_ACCESS), so closing it leaves the swap chain's own handle open.
    m["GetFrameLatencyWaitableObject"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* s = Get(e.Arg(0), Kind::SwapChain);
        if (!s || !s->latency_sem) return 0;
        const uint64_t out = ex_.HeapAlloc(8, true);
        if (!out) return ~0ull;
        uint64_t ok = 0;
        const bool called = CallGuestFn(ex_.AddImportTrampoline("kernel32.dll", "DuplicateHandle"),
                                        {~0ull, s->latency_sem, ~0ull, out, 0, 0, 2}, &ok);
        const uint64_t h = (called && (ok & 0xFFFFFFFFull)) ? R64(out) : 0;
        ex_.HeapFree(out);
        return called ? h : ~0ull;
    };
    // CheckColorSpaceSupport(ColorSpace, UINT* flags): the layer presents sRGB only
    // (DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 = 0 -> DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT).
    m["CheckColorSpaceSupport"] = [this](X64HybridExecutor& e) -> uint64_t {
        if (!e.Arg(2)) return kInvalidArg;
        W32(e.Arg(2), e.Arg(1) == 0 ? 1u : 0u);
        return kOk;
    };
    m["SetColorSpace1"] = [this](X64HybridExecutor& e) -> uint64_t {
        if (e.Arg(1) == 0) return kOk;
        return Pending("IDXGISwapChain3::SetColorSpace1 " + std::to_string(e.Arg(1)), kInvalidArg);
    };
    // SetHDRMetaData(Type, Size, pMetaData): NONE (0) and HDR10 (1) are accepted and ignored: the
    // layer presents SDR (CheckColorSpaceSupport only offers G22 P709).
    m["SetHDRMetaData"] = [](X64HybridExecutor& e) -> uint64_t {
        const auto type = static_cast<uint32_t>(e.Arg(1));
        if (type > 1 || (type == 1 && (!e.Arg(3) || static_cast<uint32_t>(e.Arg(2)) < 28))) return kInvalidArg;
        return kOk;
    };
    return m;
}

// ================================================================================================
// D3D12 device
// ================================================================================================

// Guest D3D12_RESOURCE_DESC (56 bytes) has the native layout.
static_assert(sizeof(D3D12_RESOURCE_DESC) == 56, "D3D12_RESOURCE_DESC must match Windows x64");
static_assert(offsetof(D3D12_RESOURCE_DESC, Format) == 32 && offsetof(D3D12_RESOURCE_DESC, Flags) == 48,
              "D3D12_RESOURCE_DESC layout");
static_assert(sizeof(D3D12_HEAP_PROPERTIES) == 20, "D3D12_HEAP_PROPERTIES layout");
static_assert(sizeof(D3D12_COMMAND_QUEUE_DESC) == 16 && sizeof(D3D12_DESCRIPTOR_HEAP_DESC) == 16, "desc layout");
static_assert(sizeof(D3D12_VIEWPORT) == 24 && sizeof(D3D12_RECT) == 16, "viewport / rect layout");
static_assert(sizeof(D3D12_VERTEX_BUFFER_VIEW) == 16 && sizeof(D3D12_INDEX_BUFFER_VIEW) == 16, "view layout");
static_assert(sizeof(D3D12_DEPTH_STENCIL_VIEW_DESC) == 24, "DSV desc: Format, ViewDimension, Flags, MipSlice, FirstArraySlice, ArraySize");

// D3D12_FEATURE values used below (d3d12.h; Wine d3d12.idl, enum D3D12_FEATURE).
constexpr uint32_t kFeatureOptions = 0, kFeatureArchitecture = 1, kFeatureFeatureLevels = 2, kFeatureFormatSupport = 3,
                   kFeatureMultisampleQualityLevels = 4, kFeatureFormatInfo = 5, kFeatureGpuVaSupport = 6,
                   kFeatureShaderModel = 7, kFeatureOptions1 = 8, kFeatureRootSignature = 12,
                   kFeatureArchitecture1 = 16, kFeatureOptions2 = 18, kFeatureOptions3 = 21, kFeatureOptions4 = 23,
                   kFeatureOptions5 = 27, kFeatureOptions7 = 32;

// D3D12_FORMAT_SUPPORT1 / 2 bits (d3d12.h).
constexpr uint32_t kFs1Buffer = 0x1, kFs1IaVertexBuffer = 0x2, kFs1IaIndexBuffer = 0x4, kFs1Texture2D = 0x20,
                   kFs1Texture3D = 0x40, kFs1TextureCube = 0x80, kFs1ShaderLoad = 0x100, kFs1ShaderSample = 0x200,
                   kFs1ShaderSampleComparison = 0x400, kFs1Mip = 0x1000, kFs1RenderTarget = 0x4000,
                   kFs1Blendable = 0x8000, kFs1DepthStencil = 0x10000, kFs1Display = 0x80000,
                   kFs1ShaderGather = 0x800000, kFs1TypedUav = 0x2000000, kFs1ShaderGatherComparison = 0x4000000;
constexpr uint32_t kFs2UavAtomics = 0x3F, kFs2UavTypedLoad = 0x40, kFs2UavTypedStore = 0x80;

// Highest DXGI_FORMAT value a D3D12 runtime knows (DXGI_FORMAT_A4B4G4R4_UNORM = 191).
constexpr uint32_t kDxgiFormatMax = 191;

// D3D12_FEATURE_DATA_FORMAT_SUPPORT for what this device creates today: the formats of
// ToGpuFormat (dxgi_types.hpp) as 2D/3D/cube textures (no 1D, no MSAA: CreateCommittedResource),
// ToGpuVertexFormat as vertex buffers and R16/R32_UINT as index buffers. UAV bits follow Metal's
// read_write textures on Apple GPUs: typed stores for non-sRGB colour formats, typed loads only for
// R32 (TypedUAVLoadAdditionalFormats = FALSE) and atomics on R32_UINT. Returns false when the
// format is unknown to the device (vkd3d-proton answers E_FAIL there, libs/vkd3d/device.c:4329).
bool FormatSupport(uint32_t format, uint32_t& s1, uint32_t& s2) {
    using dxgi::DXGI_FORMAT;
    s1 = s2 = 0;
    if (format == 0) { s1 = kFs1Buffer; return true; }   // DXGI_FORMAT_UNKNOWN: raw / structured buffers
    const auto f = static_cast<DXGI_FORMAT>(format);
    if (dxgi::ToGpuVertexFormat(f) != gpu::GpuVertexFormat::Invalid) s1 |= kFs1Buffer | kFs1IaVertexBuffer;
    if (f == dxgi::DXGI_FORMAT_R16_UINT || f == dxgi::DXGI_FORMAT_R32_UINT) s1 |= kFs1Buffer | kFs1IaIndexBuffer;
    const gpu::GpuFormat g = dxgi::ToGpuFormat(f);
    if (g == gpu::GpuFormat::Invalid) return s1 != 0;
    s1 |= kFs1Texture2D | kFs1TextureCube | kFs1Mip;
    if (g == gpu::GpuFormat::D32Float || g == gpu::GpuFormat::D32Float_S8) {
        s1 |= kFs1DepthStencil;   // sampled through an R32 / R32_X8X24 view, as on Windows
        return true;
    }
    s1 |= kFs1Texture3D | kFs1ShaderLoad;
    if (gpu::IsBlockCompressed(g)) {
        s1 |= kFs1ShaderSample | kFs1ShaderGather;
        return true;
    }
    const bool integer = g == gpu::GpuFormat::R8Uint || g == gpu::GpuFormat::R16Uint || g == gpu::GpuFormat::R32Uint;
    const bool srgb = g == gpu::GpuFormat::RGBA8_sRGB || g == gpu::GpuFormat::BGRA8_sRGB;
    s1 |= kFs1Buffer;
    if (!integer) s1 |= kFs1ShaderSample | kFs1ShaderGather;
    if (g == gpu::GpuFormat::R32Float) s1 |= kFs1ShaderSampleComparison | kFs1ShaderGatherComparison;
    if (g != gpu::GpuFormat::RGB9E5Float) {
        s1 |= kFs1RenderTarget;
        if (!integer) s1 |= kFs1Blendable;
    }
    if (g == gpu::GpuFormat::BGRA8 || g == gpu::GpuFormat::BGRA8_sRGB || g == gpu::GpuFormat::RGBA8 ||
        g == gpu::GpuFormat::RGBA8_sRGB || g == gpu::GpuFormat::RGBA16Float || g == gpu::GpuFormat::RGB10A2Unorm)
        s1 |= kFs1Display;
    if (!srgb && g != gpu::GpuFormat::RGB9E5Float) {
        s1 |= kFs1TypedUav;
        s2 |= kFs2UavTypedStore;
        if (g == gpu::GpuFormat::R32Float || g == gpu::GpuFormat::R32Uint) s2 |= kFs2UavTypedLoad;
        if (g == gpu::GpuFormat::R32Uint) s2 |= kFs2UavAtomics;
    }
    return true;
}

// Planes of a DXGI format (D3D12_FEATURE_DATA_FORMAT_INFO): depth + stencil and the 4:2:0 / 4:1:1
// video layouts have two, every other known format one. 0 = not a DXGI format.
uint8_t FormatPlaneCount(uint32_t format) {
    if (format > kDxgiFormatMax) return 0;
    switch (format) {
        case 19: case 20: case 21: case 22:    // R32G8X24_TYPELESS, D32_FLOAT_S8X24_UINT, R32_FLOAT_X8X24, X32_G8X24
        case 44: case 45: case 46: case 47:    // R24G8_TYPELESS, D24_UNORM_S8_UINT, R24_UNORM_X8, X24_G8_UINT
        case 103: case 104: case 105: case 106: case 110:   // NV12, P010, P016, 420_OPAQUE, NV11
            return 2;
        default:
            return 1;
    }
}

Impl Bridge::DeviceImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    m["GetNodeCount"] = [](X64HybridExecutor&) -> uint64_t { return 1; };
    m["GetDeviceRemovedReason"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        return d && d->dev && d->dev->Gpu().Lost() ? static_cast<uint32_t>(dxgi::DXGI_ERROR_DEVICE_HUNG) : kOk;
    };
    // Committed resources of this slice are always resident (unified memory, residency managed by
    // the gpu core): MakeResident / SetResidencyPriority / EnqueueMakeResident are satisfied and Evict is a hint.
    m["MakeResident"] = [](X64HybridExecutor&) -> uint64_t { return kOk; };
    m["Evict"] = [](X64HybridExecutor&) -> uint64_t { return kOk; };
    m["SetResidencyPriority"] = [](X64HybridExecutor& e) -> uint64_t {
        const uint32_t n = static_cast<uint32_t>(e.Arg(1));
        if (n > 0 && (!e.Arg(2) || !e.Arg(3))) return kInvalidArg;
        return kOk;
    };
    m["EnqueueMakeResident"] = [this](X64HybridExecutor& e) -> uint64_t {
        if (Obj* f = Get(e.Arg(4), Kind::Fence)) f->fence->SignalFromCpu(e.Arg(5));
        return kOk;
    };
    m["SetStablePowerState"] = [](X64HybridExecutor&) -> uint64_t { return kOk; };

    m["CreateCommandQueue"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d || !e.Arg(1)) return kInvalidArg;
        D3D12_COMMAND_QUEUE_DESC desc{};
        e.ReadMem(e.Arg(1), &desc, sizeof(desc));
        auto q = d->dev->CreateCommandQueue(desc);
        if (!q) return kInvalidArg;
        Obj* o = New(Kind::Queue, d->va);
        if (!o) return kOutOfMemory;
        o->queue = std::move(q);
        return Out(o, e.Arg(2), e.Arg(3));
    };
    // CreateCommandQueue1(pDesc, CreatorID, riid, ppCommandQueue) (ID3D12Device9): the creator ID only
    // tags the queue for the driver's scheduling; the queue is the one CreateCommandQueue makes.
    m["CreateCommandQueue1"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d || !e.Arg(1)) {
            if (e.Arg(4)) W64(e.Arg(4), 0);
            return kInvalidArg;
        }
        D3D12_COMMAND_QUEUE_DESC desc{};
        e.ReadMem(e.Arg(1), &desc, sizeof(desc));
        auto q = d->dev->CreateCommandQueue(desc);
        if (!q) return kInvalidArg;
        Obj* o = New(Kind::Queue, d->va);
        if (!o) return kOutOfMemory;
        o->queue = std::move(q);
        return Out(o, e.Arg(3), e.Arg(4));
    };
    m["CreateCommandAllocator"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d) return kInvalidArg;
        auto a = d->dev->CreateCommandAllocator(static_cast<D3D12_COMMAND_LIST_TYPE>(e.Arg(1)));
        if (!a) return Pending("ID3D12Device::CreateCommandAllocator type " + std::to_string(e.Arg(1)), kInvalidArg);
        Obj* o = New(Kind::Allocator, d->va);
        if (!o) return kOutOfMemory;
        o->alloc = std::move(a);
        return Out(o, e.Arg(2), e.Arg(3));
    };
    // CreateCommandList(nodeMask, type, pCommandAllocator, pInitialState, riid, ppCommandList)
    m["CreateCommandList"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        Obj* a = Get(e.Arg(3), Kind::Allocator);
        if (!d || !a) return kInvalidArg;
        Obj* pso = e.Arg(4) ? Get(e.Arg(4), Kind::Pso) : nullptr;
        auto l = d->dev->CreateCommandList(static_cast<uint32_t>(e.Arg(1)), static_cast<D3D12_COMMAND_LIST_TYPE>(e.Arg(2)),
                                           a->alloc.get(), pso ? pso->pso.get() : nullptr);
        if (!l) return kInvalidArg;
        Obj* o = New(Kind::List, d->va);
        if (!o) return kOutOfMemory;
        o->list = std::move(l);
        return Out(o, e.Arg(5), e.Arg(6));
    };
    m["CreateDescriptorHeap"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d || !e.Arg(1)) return kInvalidArg;
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        e.ReadMem(e.Arg(1), &desc, sizeof(desc));
        auto h = d->dev->CreateDescriptorHeap(desc);
        if (!h) return kInvalidArg;
        Obj* o = New(Kind::DescHeap, d->va);
        if (!o) return kOutOfMemory;
        o->heap = std::move(h);
        desc_heaps_[o->heap->GetCPUDescriptorHandleForHeapStart().ptr] = o->heap.get();
        PublishHeaps();
        return Out(o, e.Arg(2), e.Arg(3));
    };
    Free(m, "GetDescriptorHandleIncrementSize", [this](auto& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        return d ? d->dev->GetDescriptorHandleIncrementSize(static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(e.Arg(1))) : 0u;
    });
    m["CreateFence"] = [this](X64HybridExecutor& e) -> uint64_t {   // (InitialValue, Flags, riid, ppFence)
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d) return kInvalidArg;
        if (e.Arg(2) & ~1ull) Pending("ID3D12Device::CreateFence shared flags", kOk);
        auto f = d->dev->CreateFence(e.Arg(1), static_cast<uint32_t>(e.Arg(2)));
        if (!f) return kOutOfMemory;
        Obj* o = New(Kind::Fence, d->va);
        if (!o) return kOutOfMemory;
        o->fence = std::move(f);
        o->fence_flags = static_cast<uint32_t>(e.Arg(2));
        return Out(o, e.Arg(3), e.Arg(4));
    };
    // Every serialized root signature the game creates is kept in <shader cache>/rts0/<hash>.rts0
    // (FNV-1a 64 of the blob, written once, atomically). AoM Retold builds one global bindless
    // root signature in code (createRootSignature -> D3D12SerializeRootSignature) and its 2 542
    // bindless shaders carry no RTS0, so the prepare step (PrepareDxil) needs this blob from a
    // first run. It describes bindings only (no game data) and stays on the user's Mac.
    // MACKY_D3D12_RTS0_DIR writes them to another folder instead; MACKY_D3D12_RTS0_DIR=0 turns it off.
    auto SaveRootSignatureBlob = [this](const std::vector<uint8_t>& b) {
        static const char* env = std::getenv("MACKY_D3D12_RTS0_DIR");
        if (env && std::strcmp(env, "0") == 0) return;
        const std::string dir = env && *env ? std::string(env) : (cfg_.shader_cache_dir.empty() ? std::string() : cfg_.shader_cache_dir + "/rts0");
        if (dir.empty() || b.empty()) return;
        uint64_t h = 1469598103934665603ull;
        for (uint8_t c : b) { h ^= c; h *= 1099511628211ull; }
        char name[40];
        std::snprintf(name, sizeof(name), "%016llx.rts0", static_cast<unsigned long long>(h));
        const std::string path = dir + "/" + name;
        struct stat st{};
        if (::stat(path.c_str(), &st) == 0) return;
        ::mkdir(dir.c_str(), 0755);
        const std::string tmp = path + ".tmp";
        if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
            const bool ok = std::fwrite(b.data(), 1, b.size(), f) == b.size();
            if (std::fclose(f) == 0 && ok && ::rename(tmp.c_str(), path.c_str()) == 0) {
                std::fprintf(stderr, "[x64 d3d12] CreateRootSignature: saved %s (%zu bytes)\n", path.c_str(), b.size());
                return;
            }
            ::unlink(tmp.c_str());
        }
    };
    // CreateRootSignature(nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature)
    m["CreateRootSignature"] = [this, SaveRootSignatureBlob](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        const uint64_t len = e.Arg(3);
        if (!d || !e.Arg(2) || len == 0 || len > (64u << 20)) return kInvalidArg;
        std::vector<uint8_t> blob(len);
        if (!e.ReadMem(e.Arg(2), blob.data(), blob.size())) return kInvalidArg;
        RootSignatureDesc rs;
        std::string err;
        if (!ParseRootSignature(blob.data(), blob.size(), rs, err)) {
            std::fprintf(stderr, "[x64 d3d12] CreateRootSignature: %s\n", err.c_str());
            return kInvalidArg;
        }
        std::unique_ptr<D3D12RootSignature> obj = d->dev->CreateRootSignature(rs);
        if (!obj) return kInvalidArg;
        Obj* o = New(Kind::RootSig, d->va);
        if (!o) return kOutOfMemory;
        o->root_sig_obj = std::move(obj);
        o->root_sig = std::move(rs);
        SaveRootSignatureBlob(blob);
        o->root_sig_blob = std::move(blob);
        return Out(o, e.Arg(4), e.Arg(5));
    };
    // D3D12_CLEAR_VALUE {DXGI_FORMAT; union {FLOAT Color[4]; {FLOAT Depth; UINT8 Stencil}}} from the guest.
    auto read_clear = [this](X64HybridExecutor& e, uint64_t c, D3D12_CLEAR_VALUE& cv) -> const D3D12_CLEAR_VALUE* {
        if (!c) return nullptr;
        cv.Format = static_cast<dxgi::DXGI_FORMAT>(R32(c));
        for (int i = 0; i < 4; ++i) cv.Color[i] = RF(c + 4 + 4 * i);
        cv.Depth = RF(c + 4);
        uint8_t st = 0;
        e.ReadMem(c + 8, &st, 1);
        cv.Stencil = st;
        return &cv;
    };
    // UPLOAD / READBACK buffers (committed) and buffer heaps live in the guest heap itself when the
    // host pointer of a page-aligned guest address is page-aligned too (the heap's chunks are): the
    // MTLBuffer is created over that memory (newBufferWithBytesNoCopy) and Map hands out the guest
    // address, so nothing is copied before submissions or after waits (VIvid wraps title pools the
    // same way, metal.rs L825-848). Returns the host pointer (block / aligned set) or nullptr.
    auto guest_backing = [this](uint64_t width, uint64_t& block, uint64_t& aligned, uint64_t& bytes) -> uint8_t* {
        block = aligned = bytes = 0;
        if (width == 0 || width >= (1ull << 32)) return nullptr;
        const uint64_t page = gpu::GpuDevice::HostPageSize();
        bytes = (width + page - 1) / page * page;
        block = ex_.HeapAlloc(bytes + page, true);
        aligned = block ? (block + page - 1) / page * page : 0;
        uint8_t* host = aligned ? ex_.Memory().Translate(aligned, bytes) : nullptr;
        return host && reinterpret_cast<uintptr_t>(host) % page == 0 ? host : nullptr;
    };
    // CreateCommittedResource(pHeapProperties, HeapFlags, pDesc, InitialState, pOptimizedClearValue,
    // riid, ppv); CreateCommittedResource1 has pProtectedSession before riid. Textures: TYPELESS, 1D
    // (as 2D), MSAA and the optimized clear value are the frontend's (D3D12Device::TextureDescFor).
    auto committed = [this, read_clear, guest_backing](X64HybridExecutor& e, uint64_t riid, uint64_t ppv) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d || !e.Arg(1) || !e.Arg(3)) return kInvalidArg;
        D3D12_HEAP_PROPERTIES hp{};
        D3D12_RESOURCE_DESC rd{};
        e.ReadMem(e.Arg(1), &hp, sizeof(hp));
        e.ReadMem(e.Arg(3), &rd, sizeof(rd));
        D3D12_CLEAR_VALUE cv{};
        const D3D12_CLEAR_VALUE* pcv = read_clear(e, e.Arg(5), cv);
        uint64_t block = 0, aligned = 0, bytes = 0;
        std::unique_ptr<D3D12Resource> r;
        const bool cpu_buffer = rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                                (hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_READBACK);
        if (cpu_buffer) {
            if (uint8_t* host = guest_backing(rd.Width, block, aligned, bytes))
                r = d->dev->CreateCommittedBufferOnHostMemory(hp, rd, static_cast<uint32_t>(e.Arg(4)), host, bytes);
            if (!r && block) {
                ex_.HeapFree(block);
                block = aligned = 0;
                Pending("ID3D12Device::CreateCommittedResource without zero-copy (mirror in the guest heap)", 0);
            }
        }
        if (!r) r = d->dev->CreateCommittedResource(hp, static_cast<uint32_t>(e.Arg(2)), rd, static_cast<uint32_t>(e.Arg(4)), pcv);
        if (!r) return kInvalidArg;
        Obj* o = New(Kind::Resource, d->va);
        if (!o) {
            if (block) ex_.HeapFree(block);
            return kOutOfMemory;
        }
        o->res = std::move(r);
        o->guest_block = block;
        o->shadow = aligned;
        return Out(o, riid, ppv);
    };
    m["CreateCommittedResource"] = [committed](X64HybridExecutor& e) { return committed(e, e.Arg(6), e.Arg(7)); };
    m["CreateCommittedResource1"] = [this, committed](X64HybridExecutor& e) -> uint64_t {
        if (e.Arg(6)) {   // protected sessions do not exist here (CreateProtectedResourceSession)
            if (e.Arg(8)) W64(e.Arg(8), 0);
            return Pending("ID3D12Device4::CreateCommittedResource1 protected session", kInvalidArg);
        }
        return committed(e, e.Arg(7), e.Arg(8));
    };
    // ID3D12Device8 takes a D3D12_RESOURCE_DESC1 (64 bytes): D3D12_RESOURCE_DESC's 52 bytes of fields,
    // then SamplerFeedbackMipRegion {Width, Height, Depth} at +52 (where DESC has 4 bytes of padding).
    // A mip region is only valid for the sampler-feedback formats, and OPTIONS7 reports
    // SamplerFeedbackTier 0, so a non-zero one is the caller's error (E_INVALIDARG).
    auto desc1_ok = [this](X64HybridExecutor& e, uint64_t desc1, const char* what) {
        uint32_t mip[3] = {};
        if (desc1) e.ReadMem(desc1 + 52, mip, sizeof(mip));
        if (!mip[0] && !mip[1] && !mip[2]) return true;
        Pending(std::string("ID3D12Device8::") + what + " SamplerFeedbackMipRegion (no sampler feedback)", kInvalidArg);
        return false;
    };
    // CreateCommittedResource2(pHeapProperties, HeapFlags, pDesc1, InitialState, pOptimizedClearValue,
    // pProtectedSession, riid, ppv): CreateCommittedResource1 with a DESC1.
    m["CreateCommittedResource2"] = [this, committed, desc1_ok](X64HybridExecutor& e) -> uint64_t {
        if (e.Arg(6)) {
            if (e.Arg(8)) W64(e.Arg(8), 0);
            return Pending("ID3D12Device8::CreateCommittedResource2 protected session", kInvalidArg);
        }
        if (!desc1_ok(e, e.Arg(3), "CreateCommittedResource2")) {
            if (e.Arg(8)) W64(e.Arg(8), 0);
            return kInvalidArg;
        }
        return committed(e, e.Arg(7), e.Arg(8));
    };
    // CreateHeap(pDesc, riid, ppvHeap) / CreateHeap1(pDesc, pProtectedSession, riid, ppvHeap).
    // D3D12_HEAP_DESC (48 bytes). Buffer heaps of UPLOAD / READBACK memory are zero-copy over the
    // guest heap like committed buffers; their placed buffers Map to guest_block + offset.
    static_assert(sizeof(D3D12_HEAP_DESC) == 48, "D3D12_HEAP_DESC is 48 bytes on x64");
    auto create_heap = [this, guest_backing](X64HybridExecutor& e, uint64_t riid, uint64_t ppv) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d || !e.Arg(1)) {
            if (ppv) W64(ppv, 0);
            return kInvalidArg;
        }
        D3D12_HEAP_DESC hd{};
        e.ReadMem(e.Arg(1), &hd, sizeof(hd));
        if (hd.Alignment == 0) hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;   // what GetDesc reports
        uint64_t block = 0, aligned = 0, bytes = 0;
        std::unique_ptr<D3D12Heap> h;
        const bool cpu = (hd.Properties.Type == D3D12_HEAP_TYPE_UPLOAD || hd.Properties.Type == D3D12_HEAP_TYPE_READBACK) &&
                         !(hd.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS);
        if (cpu) {
            if (uint8_t* host = guest_backing(hd.SizeInBytes, block, aligned, bytes))
                h = d->dev->CreateHeapOnHostMemory(hd, host, bytes);
            if (!h && block) {
                ex_.HeapFree(block);
                block = aligned = 0;
                Pending("ID3D12Device::CreateHeap without zero-copy (its buffers use a mirror)", 0);
            }
        }
        if (!h) h = d->dev->CreateHeap(hd);
        if (!h) {
            if (ppv) W64(ppv, 0);
            return kInvalidArg;
        }
        Obj* o = New(Kind::Heap, d->va);
        if (!o) {
            if (block) ex_.HeapFree(block);
            return kOutOfMemory;
        }
        o->mem_heap = std::move(h);
        o->guest_block = block;
        o->shadow = aligned;
        o->desc_bytes.resize(sizeof(hd));
        std::memcpy(o->desc_bytes.data(), &hd, sizeof(hd));
        return Out(o, riid, ppv);
    };
    m["CreateHeap"] = [create_heap](X64HybridExecutor& e) { return create_heap(e, e.Arg(2), e.Arg(3)); };
    m["CreateHeap1"] = [this, create_heap](X64HybridExecutor& e) -> uint64_t {
        if (e.Arg(2)) {
            if (e.Arg(4)) W64(e.Arg(4), 0);
            return Pending("ID3D12Device4::CreateHeap1 protected session", kInvalidArg);
        }
        return create_heap(e, e.Arg(3), e.Arg(4));
    };
    // CreatePlacedResource(pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue, riid, ppv).
    // The resource keeps a reference on the heap object (D3D12 does the same). Aliasing: resources
    // over the same bytes share the memory (gpu_device.hpp, GpuHeap); ALIASING barriers go through
    // ResourceBarrier. CreateReservedResource stays pending: tiled resources are not announced
    // (OPTIONS.TiledResourcesTier 0), so a first frame does not need them.
    auto placed = [this, read_clear](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        Obj* h = Get(e.Arg(1), Kind::Heap);
        if (!d || !h || !h->mem_heap || !e.Arg(3)) {
            if (e.Arg(7)) W64(e.Arg(7), 0);
            return kInvalidArg;
        }
        D3D12_RESOURCE_DESC rd{};
        e.ReadMem(e.Arg(3), &rd, sizeof(rd));
        D3D12_CLEAR_VALUE cv{};
        const D3D12_CLEAR_VALUE* pcv = read_clear(e, e.Arg(5), cv);
        auto r = d->dev->CreatePlacedResource(h->mem_heap.get(), e.Arg(2), rd, static_cast<uint32_t>(e.Arg(4)), pcv);
        if (!r) {
            if (e.Arg(7)) W64(e.Arg(7), 0);
            return kInvalidArg;
        }
        Obj* o = New(Kind::Resource, d->va);
        if (!o) return kOutOfMemory;
        o->res = std::move(r);
        Hold(o, h->va);
        if (h->guest_block && rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            o->shadow = h->shadow + e.Arg(2);
            o->shadow_borrowed = true;
        }
        return Out(o, e.Arg(6), e.Arg(7));
    };
    m["CreatePlacedResource"] = placed;
    // CreatePlacedResource1(pHeap, HeapOffset, pDesc1, InitialState, pOptimizedClearValue, riid, ppv):
    // the same arguments with a DESC1 (ID3D12Device8).
    m["CreatePlacedResource1"] = [placed, desc1_ok](X64HybridExecutor& e) -> uint64_t {
        if (!desc1_ok(e, e.Arg(3), "CreatePlacedResource1")) {
            if (e.Arg(7)) e.WriteU64(e.Arg(7), 0);
            return kInvalidArg;
        }
        return placed(e);
    };
    // CreateCommandList1(nodeMask, type, flags, riid, ppCommandList): a closed list, no allocator.
    m["CreateCommandList1"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d || e.Arg(3) != 0) return kInvalidArg;   // D3D12_COMMAND_LIST_FLAG_NONE is the only flag
        auto l = d->dev->CreateClosedCommandList(static_cast<D3D12_COMMAND_LIST_TYPE>(e.Arg(2)));
        if (!l) return kInvalidArg;
        Obj* o = New(Kind::List, d->va);
        if (!o) return kOutOfMemory;
        o->list = std::move(l);
        return Out(o, e.Arg(4), e.Arg(5));
    };
    // CreateQueryHeap(pDesc {Type, Count, NodeMask}, riid, ppvHeap): the object keeps its
    // description; Begin/EndQuery and ResolveQueryData are batch 5.
    m["CreateQueryHeap"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (e.Arg(3)) W64(e.Arg(3), 0);
        if (!d || !e.Arg(1)) return kInvalidArg;
        uint32_t qd[3] = {};
        e.ReadMem(e.Arg(1), qd, sizeof(qd));
        // OCCLUSION, TIMESTAMP, PIPELINE_STATISTICS, SO_STATISTICS. COPY_QUEUE_TIMESTAMP (5) needs
        // OPTIONS3.CopyQueueTimestampQueriesSupported (FALSE); video and PIPELINE_STATISTICS1 do not exist here.
        if (qd[1] == 0 || qd[0] > 3) return kInvalidArg;
        Obj* o = New(Kind::QueryHeap, d->va);
        if (!o) return kOutOfMemory;
        o->desc_bytes.assign(reinterpret_cast<const uint8_t*>(qd), reinterpret_cast<const uint8_t*>(qd) + sizeof(qd));
        o->qheap = d->dev->CreateQueryHeap(qd[0], qd[1]);
        if (!o->qheap) return kInvalidArg;
        return Out(o, e.Arg(2), e.Arg(3));
    };
    // CreateCommandSignature(pDesc {ByteStride, NumArgumentDescs, pArgumentDescs, NodeMask},
    // pRootSignature, riid, ppv). Validated as the D3D12 runtime does: one draw / dispatch, last;
    // a stride of at least the arguments' size, 4-aligned; a root signature when an argument
    // changes root state. The object keeps the description; ExecuteIndirect is batch 4.
    m["CreateCommandSignature"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        const uint64_t ppv = e.Arg(4);
        if (ppv) W64(ppv, 0);
        if (!d || !e.Arg(1)) return kInvalidArg;
        const uint32_t stride = R32(e.Arg(1)), count = R32(e.Arg(1) + 4);
        const uint64_t args = R64(e.Arg(1) + 8);
        if (!count || count > 64 || !args) return kInvalidArg;
        std::vector<uint8_t> raw(16ull * count);   // D3D12_INDIRECT_ARGUMENT_DESC: Type + 12-byte union
        e.ReadMem(args, raw.data(), raw.size());
        uint32_t bytes = 0, draws = 0;
        bool needs_root_sig = false;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t t = 0, num32 = 0;
            std::memcpy(&t, &raw[16 * i], 4);
            std::memcpy(&num32, &raw[16 * i + 12], 4);   // CONSTANT: {RootParameterIndex, DestOffset, Num32BitValues}
            uint32_t sz = 0;
            switch (t) {
                case 0: sz = 16; ++draws; break;          // DRAW: D3D12_DRAW_ARGUMENTS
                case 1: sz = 20; ++draws; break;          // DRAW_INDEXED
                case 2: sz = 12; ++draws; break;          // DISPATCH
                case 3: case 4: sz = 16; break;           // VERTEX_BUFFER_VIEW, INDEX_BUFFER_VIEW
                case 5: sz = 4 * num32; needs_root_sig = true; break;   // CONSTANT
                case 6: case 7: case 8: sz = 8; needs_root_sig = true; break;   // CBV / SRV / UAV address
                default:   // DISPATCH_RAYS / DISPATCH_MESH: neither ray tracing nor mesh shaders are reported
                    return Pending("ID3D12Device::CreateCommandSignature argument type " + std::to_string(t),
                                   kInvalidArg);
            }
            if (t <= 2 && i != count - 1) return kInvalidArg;   // the draw / dispatch goes last
            bytes += sz;
        }
        if (draws != 1 || stride < bytes || stride % 4) return kInvalidArg;
        Obj* rs = e.Arg(2) ? Get(e.Arg(2), Kind::RootSig) : nullptr;
        if (needs_root_sig && !rs) return kInvalidArg;
        Obj* o = New(Kind::CommandSignature, d->va);
        if (!o) return kOutOfMemory;
        o->desc_bytes.resize(8);
        std::memcpy(o->desc_bytes.data(), &stride, 4);
        std::memcpy(o->desc_bytes.data() + 4, &count, 4);
        o->arg_descs = std::move(raw);
        if (rs) { o->root_sig_of = rs->va; Hold(o, rs->va); }
        return Out(o, e.Arg(3), ppv);
    };
    // CreateRenderTargetView(pResource, pDesc, DestDescriptor)
    m["CreateRenderTargetView"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d) return 0;
        D3D12_RENDER_TARGET_VIEW_DESC desc{};
        const D3D12_RENDER_TARGET_VIEW_DESC* pd = nullptr;
        if (const uint64_t p = e.Arg(2)) {   // Format, ViewDimension, union at +8
            desc.Format = static_cast<dxgi::DXGI_FORMAT>(R32(p));
            desc.ViewDimension = static_cast<D3D12_RTV_DIMENSION>(R32(p + 4));
            desc.MipSlice = R32(p + 8);
            if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
                desc.FirstArraySlice = R32(p + 12);
                if (R32(p + 16) != 1) Pending("ID3D12Device::CreateRenderTargetView array size > 1", 0);
            } else if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) {
                desc.FirstArraySlice = 0;
                if (R32(p + 12) != 0) Pending("ID3D12Device::CreateRenderTargetView PlaneSlice != 0", 0);
            } else {
                Pending("ID3D12Device::CreateRenderTargetView dimension " + std::to_string(desc.ViewDimension), 0);
            }
            pd = &desc;
        }
        d->dev->CreateRenderTargetView(HostResource(e.Arg(1)), pd, {static_cast<size_t>(e.Arg(3))});
        return 0;
    };
    m["CreateDepthStencilView"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d) return 0;
        D3D12_DEPTH_STENCIL_VIEW_DESC desc{};
        if (e.Arg(2)) {
            e.ReadMem(e.Arg(2), &desc, sizeof(desc));
            if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY) {
                if (desc.ArraySize != 1) Pending("ID3D12Device::CreateDepthStencilView array size > 1", 0);
            } else if (desc.ViewDimension != D3D12_DSV_DIMENSION_TEXTURE2D)
                Pending("ID3D12Device::CreateDepthStencilView dimension " + std::to_string(desc.ViewDimension), 0);
        }
        d->dev->CreateDepthStencilView(HostResource(e.Arg(1)), e.Arg(2) ? &desc : nullptr,
                                       {static_cast<size_t>(e.Arg(3))});
        return 0;
    };
    // CopyDescriptorsSimple(NumDescriptors, DestStart, SrcStart, HeapType): slots of live heaps.
    Free(m, "CopyDescriptorsSimple", [this](auto& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d) return 0;
        const auto n = static_cast<uint32_t>(e.Arg(1));
        const auto type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(e.Arg(4));
        D3D12DescriptorHeap* dst = HeapOf(e.Arg(2), n);
        D3D12DescriptorHeap* src = HeapOf(e.Arg(3), n);
        if (!n) return 0;
        if (!dst || !src || dst->GetDesc().Type != type || src->GetDesc().Type != type) {
            Defer(e), Pending("ID3D12Device::CopyDescriptorsSimple handle outside a live heap", 0);
            return 0;
        }
        d->dev->CopyDescriptorsSimple(n, {static_cast<size_t>(e.Arg(2))}, {static_cast<size_t>(e.Arg(3))}, type);
        return 0;
    });
    // CopyDescriptors(NumDestDescriptorRanges, pDestDescriptorRangeStarts, pDestDescriptorRangeSizes,
    //                 NumSrcDescriptorRanges, pSrcDescriptorRangeStarts, pSrcDescriptorRangeSizes, HeapType):
    // the two range lists are walked in step, one descriptor at a time (sizes null = 1 each).
    Free(m, "CopyDescriptors", [this](auto& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d) return 0;
        const auto type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(e.Arg(7));
        const uint32_t inc = d->dev->GetDescriptorHandleIncrementSize(type);
        const auto nd = static_cast<uint32_t>(e.Arg(1)), ns = static_cast<uint32_t>(e.Arg(4));
        uint32_t di = 0, si = 0, doff = 0, soff = 0;
        while (di < nd && si < ns) {
            const uint32_t dsize = e.Arg(3) ? Rd32(e, e.Arg(3) + 4 * di) : 1u;
            const uint32_t ssize = e.Arg(6) ? Rd32(e, e.Arg(6) + 4 * si) : 1u;
            if (doff >= dsize) { ++di; doff = 0; continue; }
            if (soff >= ssize) { ++si; soff = 0; continue; }
            const uint32_t run = std::min(dsize - doff, ssize - soff);
            const uint64_t dh = Rd64(e, e.Arg(2) + 8 * di) + uint64_t(doff) * inc;
            const uint64_t sh = Rd64(e, e.Arg(5) + 8 * si) + uint64_t(soff) * inc;
            D3D12DescriptorHeap* dst = HeapOf(dh, run);
            D3D12DescriptorHeap* src = HeapOf(sh, run);
            if (!dst || !src || dst->GetDesc().Type != type || src->GetDesc().Type != type) {
                Defer(e), Pending("ID3D12Device::CopyDescriptors handle outside a live heap", 0);
                return 0;
            }
            d->dev->CopyDescriptorsSimple(run, {static_cast<size_t>(dh)}, {static_cast<size_t>(sh)}, type);
            doff += run;
            soff += run;
        }
        return 0;
    });
    // CreateConstantBufferView(pDesc, DestDescriptor)
    Free(m, "CreateConstantBufferView", [this](auto& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        const size_t dest = d ? ViewHandle(e, e.Arg(2), false, "CreateConstantBufferView") : 0;
        if (!dest) return 0;
        D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
        if (e.Arg(1)) e.ReadMem(e.Arg(1), &desc, sizeof(desc));
        d->dev->CreateConstantBufferView(e.Arg(1) ? &desc : nullptr, {dest});
        return 0;
    });
    // CreateShaderResourceView(pResource, pDesc, DestDescriptor)
    Free(m, "CreateShaderResourceView", [this](auto& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        const size_t dest = d ? ViewHandle(e, e.Arg(3), false, "CreateShaderResourceView") : 0;
        if (!dest) return 0;
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        if (e.Arg(2)) e.ReadMem(e.Arg(2), &desc, sizeof(desc));
        if (e.Arg(2) && desc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
            Defer(e), Pending("ID3D12Device::CreateShaderResourceView RAYTRACING_ACCELERATION_STRUCTURE", 0);
        d->dev->CreateShaderResourceView(HostResource(e.Arg(1)), e.Arg(2) ? &desc : nullptr, {dest});
        return 0;
    });
    // CreateUnorderedAccessView(pResource, pCounterResource, pDesc, DestDescriptor)
    Free(m, "CreateUnorderedAccessView", [this](auto& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        const size_t dest = d ? ViewHandle(e, e.Arg(4), false, "CreateUnorderedAccessView") : 0;
        if (!dest) return 0;
        if (e.Arg(2)) Defer(e), Pending("ID3D12Device::CreateUnorderedAccessView with a counter (append/consume)", 0);
        D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
        if (e.Arg(3)) e.ReadMem(e.Arg(3), &desc, sizeof(desc));
        d->dev->CreateUnorderedAccessView(HostResource(e.Arg(1)), e.Arg(3) ? &desc : nullptr, {dest});
        return 0;
    });
    // CreateSampler(pDesc, DestDescriptor)
    m["CreateSampler"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* d = Get(e.Arg(0), Kind::Device);
        const size_t dest = d && e.Arg(1) ? ViewHandle(e, e.Arg(2), true, "CreateSampler") : 0;
        if (!dest) return 0;
        D3D12_SAMPLER_DESC desc{};
        e.ReadMem(e.Arg(1), &desc, sizeof(desc));
        d->dev->CreateSampler(desc, {dest});
        return 0;
    };
    // CheckFeatureSupport(Feature, pFeatureSupportData, FeatureSupportDataSize). Every structure
    // is checked against its exact size (E_INVALIDARG otherwise, as the D3D12 runtime and
    // vkd3d-proton do). The values describe Metal 4 on Apple Silicon *and* what this bridge plus
    // Metal Shader Converter really do today, field by field below, compared with vkd3d-proton
    // (referentes/vkd3d-proton/libs/vkd3d/device.c).
    m["CheckFeatureSupport"] = [this](X64HybridExecutor& e) -> uint64_t {
        const auto feature = static_cast<uint32_t>(e.Arg(1));
        const uint64_t p = e.Arg(2), size = e.Arg(3) & 0xFFFFFFFFu;
        if (!p) return kInvalidArg;
        auto put = [&](std::initializer_list<uint32_t> v) {   // whole structure, 4-byte fields
            uint64_t a = p;
            for (uint32_t x : v) { W32(a, x); a += 4; }
            return kOk;
        };
        // DXIL features exist only with a DXIL translator (SM 6.0+): Metal Shader Converter lowers
        // wave intrinsics to simdgroup functions (32 lanes) and keeps 64-bit integers. vkd3d-proton
        // ties WaveOps to SM 6.0 the same way (device.c:9341).
        const bool dxil = translator_->HighestShaderModel() >= 0x60;
        switch (feature) {
            case kFeatureOptions: {   // D3D12_FEATURE_DATA_D3D12_OPTIONS (15 x 4 bytes)
                if (size != 60) return kInvalidArg;
                return put({0,       // DoublePrecisionFloatShaderOps: Metal has no FP64 in shaders
                            0,       // OutputMergerLogicOp: no logic ops in Metal blending
                            2,       // MinPrecisionSupport = 16_BIT: Apple GPUs run half natively
                            0,       // TiledResourcesTier: no reserved resources / tile mappings yet
                            3,       // ResourceBindingTier 3: bindless, unbounded tables (argument buffers)
                            0,       // PSSpecifiedStencilRefSupported: not wired through MSC yet
                            0,       // TypedUAVLoadAdditionalFormats: Metal RW tier 2 lacks RG16/RG32/R11G11B10
                            0,       // ROVsSupported: raster order groups not wired
                            0,       // ConservativeRasterizationTier: Metal has none
                            40,      // MaxGPUVirtualAddressBitsPerResource (vkd3d-proton: 40)
                            0, 0, 0, // StandardSwizzle64KB, CrossNodeSharingTier, CrossAdapterRowMajorTexture
                            0,       // VPAndRTArrayIndexFromAnyShader...: not wired
                            1});     // ResourceHeapTier 1: no heaps yet (CreateHeap is batch 3)
            }
            case kFeatureOptions1: {   // {WaveOps, WaveLaneCountMin, Max, TotalLaneCount, ExpandedCRS, Int64}
                if (size != 24) return kInvalidArg;
                // TotalLaneCount: Metal does not expose the core count; 32 x 32, vkd3d-proton's fallback.
                return put({dxil ? 1u : 0u, 32, 32, 32 * 32, 1, dxil ? 1u : 0u});
            }
            case kFeatureOptions2: {   // {DepthBoundsTestSupported, ProgrammableSamplePositionsTier}
                if (size != 8) return kInvalidArg;
                return put({0, 0});   // no depth bounds in Metal; sample positions not wired
            }
            case kFeatureOptions3: {   // {CopyQueueTimestamps, CastingFullyTypedFormat, WriteBufferImmediate
                                       //  flags, ViewInstancingTier, BarycentricsSupported}
                if (size != 20) return kInvalidArg;
                return put({0, 0, 0, 0, 0});   // queries, format views, WriteBufferImmediate: not yet
            }
            case kFeatureOptions4: {   // {MSAA64KBAlignedTexture, SharedResourceCompatibilityTier, Native16Bit}
                if (size != 12) return kInvalidArg;
                return put({0, 0, dxil ? 1u : 0u});   // MSC keeps 16-bit types; Apple GPUs have half / short
            }
            case kFeatureOptions5: {   // {SRVOnlyTiledResourceTier3, RenderPassesTier, RaytracingTier}
                if (size != 12) return kInvalidArg;
                return put({0, 0, 0});   // no render passes (List4), RaytracingTier NOT_SUPPORTED
            }
            case kFeatureOptions7: {   // {MeshShaderTier, SamplerFeedbackTier}
                if (size != 8) return kInvalidArg;
                return put({0, 0});   // no mesh pipelines (CreatePipelineState streams), no sampler feedback
            }
            case kFeatureArchitecture1: {   // {NodeIndex, TileBasedRenderer, UMA, CacheCoherentUMA, IsolatedMMU}
                if (size != 20 || R32(p) != 0) return kInvalidArg;
                W32(p + 4, 1);    // as ARCHITECTURE: Apple GPUs are TBDR on unified, coherent memory
                W32(p + 8, 1);
                W32(p + 12, 1);
                W32(p + 16, 1);   // IsolatedMMU (vkd3d-proton: TRUE, device.c:4899)
                return kOk;
            }
            case kFeatureGpuVaSupport: {   // {MaxGPUVirtualAddressBitsPerResource, PerProcess}
                if (size != 8) return kInvalidArg;
                return put({40, 40});   // vkd3d-proton reports 40 / 40 (device.c:4788)
            }
            case kFeatureFormatSupport: {   // {Format, Support1, Support2}
                if (size != 12) return kInvalidArg;
                const uint32_t f = R32(p);
                if (f > kDxgiFormatMax) return kInvalidArg;
                uint32_t s1 = 0, s2 = 0;
                const bool known = FormatSupport(f, s1, s2);
                W32(p + 4, s1);
                W32(p + 8, s2);
                return known ? kOk : kFail;
            }
            case kFeatureFormatInfo: {   // {Format, PlaneCount (UINT8), pad}
                if (size != 8) return kInvalidArg;
                const uint8_t planes = FormatPlaneCount(R32(p));
                if (!planes) return kInvalidArg;
                e.WriteMem(p + 4, &planes, 1);
                return kOk;
            }
            case kFeatureMultisampleQualityLevels: {   // {Format, SampleCount, Flags, NumQualityLevels}
                if (size != 16) return kInvalidArg;
                uint32_t s1 = 0, s2 = 0;
                const bool texture = FormatSupport(R32(p), s1, s2) && (s1 & kFs1Texture2D);
                // Single-sampled only: CreateCommittedResource has no MSAA yet.
                W32(p + 12, texture && R32(p + 4) == 1 ? 1u : 0u);
                return kOk;
            }
            case kFeatureArchitecture: {   // {NodeIndex, TileBasedRenderer, UMA, CacheCoherentUMA}
                if (size != 16 || R32(p) != 0) return kInvalidArg;
                // Apple GPUs are tile-based deferred renderers on unified, cache-coherent memory.
                W32(p + 4, 1);
                W32(p + 8, 1);
                W32(p + 12, 1);
                return kOk;
            }
            case kFeatureFeatureLevels: {   // {NumFeatureLevels, pad, pFeatureLevelsRequested, MaxSupported}
                if (size != 24) return kInvalidArg;
                const uint32_t n = R32(p);
                const uint64_t levels = R64(p + 8);
                if (!n || !levels) return kInvalidArg;
                uint32_t best = 0;
                for (uint32_t i = 0; i < n; ++i) {
                    const uint32_t l = R32(levels + 4u * i);
                    if (l <= cfg_.max_feature_level && l > best) best = l;
                }
                if (!best) return Pending("CheckFeatureSupport(FEATURE_LEVELS) with no supported level", kDxgiUnsupported);
                W32(p + 16, best);
                return kOk;
            }
            case kFeatureShaderModel: {   // {HighestShaderModel} in/out
                if (size != 4) return kInvalidArg;
                W32(p, std::min(R32(p), translator_->HighestShaderModel()));
                return kOk;
            }
            case kFeatureRootSignature: {   // {HighestVersion} in/out: the serializer handles 1.0 and 1.1
                if (size != 4) return kInvalidArg;
                const uint32_t v = R32(p);
                if (v < kRootSignatureVersion1_0) return kInvalidArg;
                W32(p, std::min(v, kRootSignatureVersion1_1));
                return kOk;
            }
            default:   // the D3D12 runtime answers E_INVALIDARG for a feature it does not know
                return Pending("ID3D12Device::CheckFeatureSupport feature " + std::to_string(feature), kInvalidArg);
        }
    };
    // UDT returns (C++ member functions): RCX = this, RDX = hidden result pointer, args shift by one.
    m["GetAdapterLuid"] = [this](X64HybridExecutor& e) -> uint64_t {
        const uint64_t ret = e.Arg(1);
        Obj* d = Get(e.Arg(0), Kind::Device);
        if (!d || !ret) return ret;
        DxgiAdapter a(d->dev->Gpu());
        dxgi::DXGI_ADAPTER_DESC1 desc{};
        a.GetDesc1(&desc);
        W32(ret, desc.AdapterLuid.LowPart);
        W32(ret + 4, static_cast<uint32_t>(desc.AdapterLuid.HighPart));
        return ret;
    };
    // GetCustomHeapProperties(nodeMask, heapType) for a cache-coherent UMA adapter (D3D12 docs,
    // "GetCustomHeapProperties"): every pool is L0; UPLOAD/READBACK pages are write-back.
    m["GetCustomHeapProperties"] = [this](X64HybridExecutor& e) -> uint64_t {
        const uint64_t ret = e.Arg(1);
        if (!ret) return ret;
        const auto type = static_cast<uint32_t>(e.Arg(3));
        constexpr uint32_t kCpuNotAvailable = 1, kCpuWriteBack = 3, kPoolL0 = 1;
        uint32_t v[5] = {D3D12_HEAP_TYPE_CUSTOM, 0, kPoolL0, 1, 1};
        if (type == D3D12_HEAP_TYPE_DEFAULT) v[1] = kCpuNotAvailable;
        else if (type == D3D12_HEAP_TYPE_UPLOAD || type == D3D12_HEAP_TYPE_READBACK) v[1] = kCpuWriteBack;
        else { v[0] = 0; v[2] = 0; Pending("ID3D12Device::GetCustomHeapProperties heap type " + std::to_string(type), 0); }
        e.WriteMem(ret, v, sizeof(v));
        return ret;
    };
    // GetResourceAllocationInfo(visibleMask, numResourceDescs, pResourceDescs) -> {Size, Alignment}
    // through the hidden return pointer; GetResourceAllocationInfo1 adds pResourceAllocationInfo1
    // (one {Offset, Alignment, SizeInBytes} per desc). D3D12Device::GetResourceAllocationInfo has
    // the rules (64 KiB, 4 MiB MSAA, 4 KiB small textures, never below Metal's heap size/alignment).
    static_assert(sizeof(D3D12_RESOURCE_DESC) == 56, "D3D12_RESOURCE_DESC is 56 bytes on x64");
    // GetResourceAllocationInfo2 (ID3D12Device8) walks an array of 64-byte D3D12_RESOURCE_DESC1.
    auto alloc_info = [this](X64HybridExecutor& e, uint64_t infos1, uint64_t stride = sizeof(D3D12_RESOURCE_DESC)) -> uint64_t {
        const uint64_t ret = e.Arg(1);
        if (!ret) return ret;
        Obj* d = Get(e.Arg(0), Kind::Device);
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(e.Arg(3) & 0xFFFFFFFFu, 65536));
        std::vector<D3D12_RESOURCE_DESC> descs(n);
        if (n && e.Arg(4)) {
            if (stride == sizeof(D3D12_RESOURCE_DESC)) e.ReadMem(e.Arg(4), descs.data(), sizeof(D3D12_RESOURCE_DESC) * n);
            else for (uint32_t i = 0; i < n; ++i) e.ReadMem(e.Arg(4) + stride * i, &descs[i], sizeof(D3D12_RESOURCE_DESC));
        }
        std::vector<D3D12_RESOURCE_ALLOCATION_INFO1> out(n);
        D3D12_RESOURCE_ALLOCATION_INFO info{~0ull, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT};
        if (d && (e.Arg(4) || !n)) info = d->dev->GetResourceAllocationInfo(n, descs.data(), out.data());
        W64(ret, info.SizeInBytes);
        W64(ret + 8, info.Alignment);
        if (infos1 && n) e.WriteMem(infos1, out.data(), sizeof(D3D12_RESOURCE_ALLOCATION_INFO1) * n);
        return ret;
    };
    m["GetResourceAllocationInfo"] = [alloc_info](X64HybridExecutor& e) { return alloc_info(e, 0); };
    m["GetResourceAllocationInfo1"] = [alloc_info](X64HybridExecutor& e) { return alloc_info(e, e.Arg(5)); };
    m["GetResourceAllocationInfo2"] = [alloc_info](X64HybridExecutor& e) { return alloc_info(e, e.Arg(5), 64); };
    // GetCopyableFootprints(pResourceDesc, FirstSubresource, NumSubresources, BaseOffset, pLayouts,
    // pNumRows, pRowSizeInBytes, pTotalBytes): D3D12GetCopyableFootprints (buffers, 1D/2D/3D, arrays,
    // mips, BC blocks, depth-stencil planes). GetCopyableFootprints1 (ID3D12Device8) takes a
    // D3D12_RESOURCE_DESC1, whose first 52 bytes are the same (+52 is padding in DESC and the
    // SamplerFeedbackMipRegion in DESC1, which a copy layout does not read).
    static_assert(sizeof(D3D12_PLACED_SUBRESOURCE_FOOTPRINT) == 32, "D3D12_PLACED_SUBRESOURCE_FOOTPRINT is 32 bytes");
    auto footprints = [this](X64HybridExecutor& e) -> uint64_t {
        const uint64_t layouts = e.Arg(5), rows = e.Arg(6), row_size = e.Arg(7), total = e.Arg(8);
        D3D12_RESOURCE_DESC rd{};
        if (e.Arg(1)) e.ReadMem(e.Arg(1), &rd, sizeof(rd));
        const uint32_t first = static_cast<uint32_t>(e.Arg(2));
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(e.Arg(3) & 0xFFFFFFFFu, 1u << 20));
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> l(layouts ? n : 0);
        std::vector<uint32_t> r(rows ? n : 0);
        std::vector<uint64_t> s(row_size ? n : 0);
        uint64_t t = ~0ull;
        const bool ok = e.Arg(1) && D3D12GetCopyableFootprints(rd, first, n, e.Arg(4), layouts ? l.data() : nullptr,
                                                               rows ? r.data() : nullptr, row_size ? s.data() : nullptr, &t);
        // A subresource range past the end is the caller's error (UINT64_MAX, as on Windows); a
        // texture format without a copy layout is ours.
        if (!ok && e.Arg(1) && rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && !dxgi::DxgiPlane(rd.Format, 0).bytes)
            Pending("ID3D12Device::GetCopyableFootprints format " + std::to_string(rd.Format) + " without a copy table", 0);
        if (layouts && n) e.WriteMem(layouts, l.data(), sizeof(l[0]) * n);
        if (rows && n) e.WriteMem(rows, r.data(), sizeof(r[0]) * n);
        if (row_size && n) e.WriteMem(row_size, s.data(), sizeof(s[0]) * n);
        if (total) W64(total, t);
        return 0;
    };
    m["GetCopyableFootprints"] = footprints;
    m["GetCopyableFootprints1"] = footprints;
    m["CreateGraphicsPipelineState"] = [this](X64HybridExecutor& e) {
        return CreatePipelineState(e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3), false);
    };
    m["CreateComputePipelineState"] = [this](X64HybridExecutor& e) {
        return CreatePipelineState(e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3), true);
    };
    return m;
}

// Reads one D3D12_SHADER_BYTECODE {pShaderBytecode, BytecodeLength} from guest memory.
static bool ReadBytecode(X64HybridExecutor& e, uint64_t va, std::vector<uint8_t>& out) {
    uint64_t p = 0, n = 0;
    e.ReadU64(va, p);
    e.ReadU64(va + 8, n);
    out.clear();
    if (!p || !n) return false;
    if (n > (64u << 20)) return false;
    out.resize(n);
    return e.ReadMem(p, out.data(), n);
}

// D3D12_GRAPHICS_PIPELINE_STATE_DESC (x64, 656 bytes) -> normalized D3D12PsoState.
// StreamOutput @88, BlendState @120 (AlphaToCoverage, IndependentBlend, 8 x 40-byte RT descs),
// SampleMask @448, RasterizerState @452 (11 dwords), DepthStencilState @496 (52 bytes),
// InputLayout @552 (pointer, count), IBStripCutValue @568, PrimitiveTopologyType @572,
// NumRenderTargets @576, RTVFormats @580, DSVFormat @612, SampleDesc @616.
D3D12PsoState Bridge::ReadGraphicsState(uint64_t desc) {
    D3D12PsoState st;
    st.alpha_to_coverage = R32(desc + 120);
    st.independent_blend = R32(desc + 124);
    for (uint32_t i = 0; i < 8; ++i) {
        const uint64_t b = desc + 128 + 40ull * i;
        D3D12PsoBlend& x = st.blend[i];
        x.enable = R32(b);
        x.logic_enable = R32(b + 4);
        x.src = R32(b + 8);
        x.dst = R32(b + 12);
        x.op = R32(b + 16);
        x.src_alpha = R32(b + 20);
        x.dst_alpha = R32(b + 24);
        x.op_alpha = R32(b + 28);
        x.logic_op = R32(b + 32);
        x.write_mask = R32(b + 36) & 0xFFu;
    }
    st.sample_mask = R32(desc + 448);
    const uint64_t r = desc + 452;
    st.fill_mode = R32(r);
    st.cull_mode = R32(r + 4);
    st.front_ccw = R32(r + 8);
    st.depth_bias = R32(r + 12);
    st.depth_bias_clamp = R32(r + 16);
    st.slope_scaled_depth_bias = R32(r + 20);
    st.depth_clip = R32(r + 24);
    st.multisample = R32(r + 28);
    st.antialiased_line = R32(r + 32);
    st.forced_sample_count = R32(r + 36);
    st.conservative = R32(r + 40);
    const uint64_t ds = desc + 496;
    st.depth_enable = R32(ds);
    st.depth_write_mask = R32(ds + 4);
    st.depth_func = R32(ds + 8);
    st.stencil_enable = R32(ds + 12);
    const uint32_t masks = R32(ds + 16);
    st.stencil_read_mask = masks & 0xFFu;
    st.stencil_write_mask = (masks >> 8) & 0xFFu;
    for (int k = 0; k < 4; ++k) {
        st.front_face[k] = R32(ds + 20 + 4 * k);
        st.back_face[k] = R32(ds + 36 + 4 * k);
    }
    const uint64_t elems = R64(desc + 552);
    const uint32_t count = R32(desc + 560);
    st.num_elements = std::min<uint32_t>(count, kPsoMaxInputElements);
    if (count > kPsoMaxInputElements) Pending("CreateGraphicsPipelineState with more than 16 input elements", 0);
    uint32_t slot_offset[32] = {};
    for (uint32_t i = 0; elems && i < st.num_elements; ++i) {
        const uint64_t e = elems + 32ull * i;   // D3D12_INPUT_ELEMENT_DESC (x64): 32 bytes
        char name[64] = {};
        const uint64_t name_va = R64(e);
        for (size_t c = 0; name_va && c + 1 < sizeof(name); ++c) {
            uint8_t ch = 0;
            if (!ex_.ReadMem(name_va + c, &ch, 1) || ch == 0) break;
            name[c] = static_cast<char>(ch);
        }
        D3D12PsoElement& x = st.elements[i];
        x.semantic_hash = SemanticHash(name);
        x.semantic_index = R32(e + 8);
        x.format = R32(e + 12);
        x.slot = R32(e + 16) & 31u;
        const uint32_t off = R32(e + 20);
        x.offset = off == D3D12_APPEND_ALIGNED_ELEMENT ? slot_offset[x.slot] : off;
        slot_offset[x.slot] = x.offset + dxgi::VertexFormatSize(static_cast<DXGI_FORMAT>(x.format));
        x.per_instance = R32(e + 24);
        x.step_rate = R32(e + 28);
    }
    st.ib_strip_cut = R32(desc + 568);
    st.topology_type = R32(desc + 572);
    st.num_render_targets = R32(desc + 576);
    for (uint32_t i = 0; i < 8; ++i) st.rtv_formats[i] = R32(desc + 580 + 4ull * i);
    st.dsv_format = R32(desc + 612);
    st.sample_count = R32(desc + 616);
    st.sample_quality = R32(desc + 620);
    NormalizePsoState(&st);
    return st;
}

// A shader the converter rejects does not fail the PSO (VIvid, glue.rs L3683-3689: most D3D12
// engines treat a failed PSO as fatal, while a missing draw is visible and counted). The PSO is
// created unusable with the reason; its draws and dispatches are dropped and counted per reason
// by the D3D12 frontend. MACKY_D3D12_STRICT_PSO=1 keeps the old E_NOTIMPL for debugging.
uint64_t Bridge::CreatePipelineState(uint64_t self, uint64_t desc, uint64_t riid, uint64_t ppv, bool compute) {
    if (ppv) W64(ppv, 0);
    Obj* d = Get(self, Kind::Device);
    if (!d || !desc) return kInvalidArg;
    // D3D12_GRAPHICS_PIPELINE_STATE_DESC: pRootSignature @0, VS @8, PS @24, DS @40, HS @56, GS @72.
    // D3D12_COMPUTE_PIPELINE_STATE_DESC: pRootSignature @0, CS @8.
    Obj* rs = Get(R64(desc), Kind::RootSig);
    struct StageAt {
        ShaderStage stage;
        uint64_t off;
    };
    std::vector<StageAt> stages;
    if (compute) stages = {{ShaderStage::Compute, 8}};
    else stages = {{ShaderStage::Vertex, 8}, {ShaderStage::Pixel, 24}, {ShaderStage::Domain, 40},
                   {ShaderStage::Hull, 56}, {ShaderStage::Geometry, 72}};
    const char* method = compute ? "ID3D12Device::CreateComputePipelineState" : "ID3D12Device::CreateGraphicsPipelineState";

    D3D12PsoKey key;
    if (compute) key.state.compute = 1;
    else key.state = ReadGraphicsState(desc);
    if (rs && !rs->root_sig_blob.empty()) {
        key.root_signature = DxilContentHash(rs->root_sig_blob.data(), rs->root_sig_blob.size());
        sources_.PutRootSignature(key.root_signature, rs->root_sig_blob);
    }
    std::vector<uint8_t> code[5];
    bool present[5] = {};
    for (size_t i = 0; i < stages.size(); ++i) present[i] = ReadBytecode(ex_, desc + stages[i].off, code[i]);
    // HS / DS / GS: every stage converted for Metal Shader Converter's geometry/tessellation
    // emulation (mesh pipeline), the VS with this PSO's input layout for its stage-in function.
    const bool emulate = !compute && (present[2] || present[3] || present[4]);
    const DxilEmulation emu = emulate ? PsoEmulation(key.state) : DxilEmulation{};
    // D3D12_STREAM_OUTPUT_DESC.NumEntries (@96): stream output is not implemented (ignored).
    if (!compute && R32(desc + 96) != 0) Pending("CreateGraphicsPipelineState with stream output (ignored)", 0);
    DxilTranslation t[5];
    size_t translated = 0;
    std::string reason;
    for (size_t i = 0; i < stages.size(); ++i) {
        if (!present[i]) continue;
        key.shaders[i] = DxilContentHash(code[i].data(), code[i].size());
        sources_.PutShader(key.shaders[i], code[i].data(), code[i].size());
        const RootSignatureDesc* root = rs ? &rs->root_sig : nullptr;
        t[i] = emulate ? translator_->TranslateEmulated(code[i].data(), code[i].size(), stages[i].stage, root, emu)
                       : translator_->Translate(code[i].data(), code[i].size(), stages[i].stage, root);
        if (!t[i].ok && reason.empty())
            reason = std::string(ShaderStageName(stages[i].stage)) + " shader rejected: " +
                     (t[i].reason.empty() ? t[i].error : t[i].reason);
        ++translated;
        // MACKY_D3D12_DXIL_DIR=<dir>: each shader as <translation key>.dxil, the key the pipeline
        // labels carry ("vs:<key> fs:<key>" / "cs:<key>"), to read a Metal capture.
        static const char* const dxil_dir = std::getenv("MACKY_D3D12_DXIL_DIR");
        if (dxil_dir && *dxil_dir) {
            char name[32];
            std::snprintf(name, sizeof(name), "/%016llx.dxil", static_cast<unsigned long long>(t[i].hash));
            struct stat st{};
            const std::string path = std::string(dxil_dir) + name;
            if (::stat(path.c_str(), &st) != 0)
                if (FILE* f = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(code[i].data(), 1, code[i].size(), f);
                    std::fclose(f);
                }
        }
    }
    if (!translated) return kInvalidArg;
    pso_list_.Add(key);   // recorded even when rejected: a later converter may accept it

    const auto type = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(key.state.topology_type);
    std::unique_ptr<D3D12PipelineState> pso;
    if (!reason.empty()) {
        pso = d->dev->CreateUnusablePipelineState(compute, type, reason);
    } else if (compute) {
        // MSC compute kernel + [numthreads] from its reflection (D3D12Device::CreatePipelineStateFromMetallib).
        D3D12MetallibPipelineDesc md;
        md.cs = &t[0];
        md.state = key.state;
        md.root_signature = rs ? &rs->root_sig : nullptr;
        pso = d->dev->CreatePipelineStateFromMetallib(md);
    } else {
        D3D12MetallibPipelineDesc md;
        md.vs = t[0].ok ? &t[0] : nullptr;
        md.ps = t[1].ok ? &t[1] : nullptr;
        md.other_stages = emulate;
        md.ds = present[2] ? &t[2] : nullptr;
        md.hs = present[3] ? &t[3] : nullptr;
        md.gs = present[4] ? &t[4] : nullptr;
        md.state = key.state;
        md.root_signature = rs ? &rs->root_sig : nullptr;
        pso = d->dev->CreatePipelineStateFromMetallib(md);
    }
    if (!pso->Usable()) {
        if (strict_pso_) return Pending(std::string(method) + " (" + pso->UnusableReason() + ")", kNotImpl);
        Pending(std::string(method) + " created but cannot draw: " + pso->UnusableReason(), kOk);
    }
    Obj* o = New(Kind::Pso, d->va);
    if (!o) return kOutOfMemory;
    o->pso = std::move(pso);
    return Out(o, riid, ppv);
}

// ================================================================================================
// Queue / allocator / fence / heap / resource
// ================================================================================================

void Bridge::FreeRetiredGuestBlocks() {
    if (deferred_guest_free_.empty()) return;
    Obj* d = Find(live_device_);
    const gpu::GpuTimeline done = d && d->dev ? d->dev->Gpu().CompletedValue() : ~gpu::GpuTimeline(0);
    auto keep = std::remove_if(deferred_guest_free_.begin(), deferred_guest_free_.end(), [&](const GuestFree& g) {
        if (g.t > done) return false;
        ex_.HeapFree(g.va);
        return true;
    });
    deferred_guest_free_.erase(keep, deferred_guest_free_.end());
}

// Mirror path only (zero-copy buffers have guest_block set and need no copies). A mirror cannot
// know which bytes a persistently mapped buffer changed, so it still copies the whole buffer.
void Bridge::FlushUploads() {
    for (auto& kv : objs_) {
        Obj* o = kv.second.get();
        if (o->kind != Kind::Resource || o->guest_block || o->shadow_borrowed || !o->shadow || !o->res ||
            o->res->HeapType() != D3D12_HEAP_TYPE_UPLOAD)
            continue;
        gpu::GpuBuffer* b = o->res->Buffer();
        if (b && b->cpu) ex_.ReadMem(o->shadow, b->cpu, b->size);
    }
}

void Bridge::RefreshReadbacks() {
    // Only when the GPU completed something new: the guest polls GetCompletedValue in a loop, and
    // a sweep of every bridged object per poll is the cost BareMetalVI took off fence reads
    // (knowledge/baremetalvi/descriptors-and-host-lock.md: completion read from a snapshot). The
    // timeline is monotonic, so with nothing new completed the copies would be the same bytes.
    Obj* d = Find(live_device_);
    const gpu::GpuTimeline done = d && d->dev ? d->dev->Gpu().CompletedValue() : 0;
    if (done <= readback_swept_) return;
    readback_swept_ = done;
    for (auto& kv : objs_) {
        Obj* o = kv.second.get();
        if (o->kind != Kind::Resource || o->guest_block || o->shadow_borrowed || !o->shadow || !o->res ||
            o->res->HeapType() != D3D12_HEAP_TYPE_READBACK)
            continue;
        gpu::GpuBuffer* b = o->res->Buffer();
        if (b && b->cpu) ex_.WriteMem(o->shadow, b->cpu, b->size);
    }
}

// Serial mode: the guest runs a single thread, so an event whose value a queued signal can reach is set now,
// after waiting for that GPU work, instead of from a completion callback the guest could never
// observe concurrently anyway. Values nothing has signaled yet stay registered.
bool Bridge::WatchFence(Obj* f, uint64_t value) {
    if (ex_.ThreadMode() != X64ThreadMode::Concurrent) return false;
    if (fence_poller_ < 0)
        fence_poller_ = X64AddWaitPoller(ex_, [weak = self_](X64HybridExecutor&) {
            if (const auto b = weak.lock()) b->PollFences();
        });
    const Obj* d = Find(live_device_);
    if (!fence_poller_ || !d || !d->dev) return false;
    const gpu::GpuTimeline t = f->fence->TimelineOf(value);
    if (!t) return false;
    if (!fence_watch_) fence_watch_ = std::make_unique<FenceWatch>(ex_, d->dev->Gpu());
    fence_watch_->Arm(t);
    return true;
}

// Called by the guest's waits, with the lock: sets the events of the values the GPU has reached.
void Bridge::PollFences() {
    if (!fence_watch_ || !fence_watch_->Take()) return;
    RefreshReadbacks(); // before anybody can see an event
    size_t left = 0;
    for (size_t i = 0; i < fence_events_.size();) {
        const FenceEvent fe = fence_events_[i];
        Obj* f = Get(fe.fence, Kind::Fence);
        if (!f || f->fence->GetCompletedValue() < fe.value) {
            left += fe.watched;
            ++i;
            continue;
        }
        fence_events_.erase(fence_events_.begin() + static_cast<long>(i));
        if (!X64SetEventHandleState(ex_, fe.event, true)) Pending("ID3D12Fence::SetEventOnCompletion with a handle that is no event", 0);
    }
    ex_.SetHostEventsPending(this, left);
}

bool Bridge::FireFenceEvents() {
    for (size_t i = 0; i < fence_events_.size();) {
        Obj* f = Get(fence_events_[i].fence, Kind::Fence);
        bool reached = f && f->fence->GetCompletedValue() >= fence_events_[i].value;
        if (f && !reached && !fence_events_[i].watched && WatchFence(f, fence_events_[i].value)) {
            fence_events_[i].watched = true;
            ex_.SetHostEventsPending(this, 1);
        }
        if (f && !reached && !fence_events_[i].watched && f->fence->WaitForValue(fence_events_[i].value) == dxgi::S_OK) {
            RefreshReadbacks();
            reached = true;
        }
        if (reached) {
            const uint64_t ev = fence_events_[i].event;
            fence_events_.erase(fence_events_.begin() + static_cast<long>(i));
            const uint64_t set_event = ex_.AddImportTrampoline("kernel32.dll", "SetEvent");
            if (!CallGuestFn(set_event, {ev})) return false;
            continue;
        }
        ++i;
    }
    return true;
}

Impl Bridge::QueueImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    m["ExecuteCommandLists"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* q = Get(e.Arg(0), Kind::Queue);
        const uint64_t n = e.Arg(1) & 0xFFFFFFFFu, arr = e.Arg(2);
        if (!q || !arr) return 0;
        std::vector<D3D12GraphicsCommandList*> lists;
        for (uint64_t i = 0; i < n; ++i) {
            Obj* l = Get(R64(arr + 8 * i), Kind::List);
            if (!l) { Pending("ID3D12CommandQueue::ExecuteCommandLists unbridged list", 0); continue; }
            lists.push_back(l->list.get());
        }
        FlushUploads();
        q->queue->ExecuteCommandLists(static_cast<uint32_t>(lists.size()), lists.data());
        FreeRetiredGuestBlocks();
        return 0;
    };
    m["Signal"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* q = Get(e.Arg(0), Kind::Queue);
        Obj* f = Get(e.Arg(1), Kind::Fence);
        if (!q || !f) return kInvalidArg;
        const auto hr = static_cast<uint32_t>(q->queue->Signal(f->fence.get(), e.Arg(2)));
        if (!FireFenceEvents()) return ~0ull;
        return hr;
    };
    // Wait(pFence, Value): deferred like D3D12 and vkd3d-proton's submission thread. A value already
    // signaled or queued is ordered by the single Metal queue; a value another queue or the CPU
    // signals later holds this queue's next work inside the core until that Signal arrives. The
    // guest thread never blocks (see D3D12QueueHub).
    m["Wait"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* q = Get(e.Arg(0), Kind::Queue);
        Obj* f = Get(e.Arg(1), Kind::Fence);
        if (!q || !f) return kInvalidArg;
        const auto hr = static_cast<uint32_t>(q->queue->Wait(f->fence.get(), e.Arg(2)));
        if (!FireFenceEvents()) return ~0ull;
        return hr;
    };
    m["GetTimestampFrequency"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* q = Get(e.Arg(0), Kind::Queue);
        uint64_t hz = 0;
        if (!q || !e.Arg(1)) return kInvalidArg;
        const auto hr = static_cast<uint32_t>(q->queue->GetTimestampFrequency(&hz));
        W64(e.Arg(1), hz);
        return hr;
    };
    m["GetClockCalibration"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* q = Get(e.Arg(0), Kind::Queue);
        uint64_t gpu = 0, cpu = 0;
        if (!q || !e.Arg(1) || !e.Arg(2)) return kInvalidArg;
        const auto hr = static_cast<uint32_t>(q->queue->GetClockCalibration(&gpu, &cpu));
        W64(e.Arg(1), gpu);
        W64(e.Arg(2), cpu);
        return hr;
    };
    m["GetDesc"] = [this](X64HybridExecutor& e) -> uint64_t {   // UDT return
        const uint64_t ret = e.Arg(1);
        Obj* q = Get(e.Arg(0), Kind::Queue);
        if (q && ret) e.WriteMem(ret, &q->queue->GetDesc(), sizeof(D3D12_COMMAND_QUEUE_DESC));
        return ret;
    };
    // PIX markers: annotations with no effect on rendering.
    for (const char* n : {"SetMarker", "BeginEvent", "EndEvent"}) m[n] = [](X64HybridExecutor&) -> uint64_t { return 0; };
    return m;
}

Impl Bridge::AllocatorImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    m["Reset"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* a = Get(e.Arg(0), Kind::Allocator);
        return a ? static_cast<uint32_t>(a->alloc->Reset()) : kInvalidArg;
    };
    return m;
}

Impl Bridge::FenceImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    m["GetCompletedValue"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* f = Get(e.Arg(0), Kind::Fence);
        if (!f) return 0;
        const uint64_t v = f->fence->GetCompletedValue();
        RefreshReadbacks();
        return v;
    };
    m["Signal"] = [this](X64HybridExecutor& e) -> uint64_t {   // CPU-side signal
        Obj* f = Get(e.Arg(0), Kind::Fence);
        if (!f) return kInvalidArg;
        const auto hr = static_cast<uint32_t>(f->fence->SignalFromCpu(e.Arg(1)));
        if (!FireFenceEvents()) return ~0ull;
        return hr;
    };
    // SetEventOnCompletion(Value, hEvent). hEvent == NULL blocks until the value is reached. With an event: concurrent mode
    // returns at once and FenceWatch has it set when the GPU gets there. Serial mode runs one guest thread, so when a queued
    // signal can reach the value the bridge waits for the GPU now and sets the event (kernel32!SetEvent through the guest
    // import). Either way a value nothing has signaled yet waits for the later Signal that reaches it.
    m["SetEventOnCompletion"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* f = Get(e.Arg(0), Kind::Fence);
        if (!f) return kInvalidArg;
        const uint64_t va = f->va, value = e.Arg(1), ev = e.Arg(2);
        if (ev && ex_.ThreadMode() == X64ThreadMode::Concurrent) {
            fence_events_.push_back({va, value, ev});
            return FireFenceEvents() ? kOk : ~0ull;
        }
        // The GPU may need tens of ms: the other threads (the audio mixer) run meanwhile.
        if (f->fence->GetCompletedValue() < value && f->fence->Reaches(value)) {
            const auto ready = [this, va, value] {
                Obj* o = Get(va, Kind::Fence);
                return !o || o->fence->GetCompletedValue() >= value || !o->fence->Reaches(value);
            };
            WatchFence(f, value);
            if (!e.WaitOnHost(ready, "ID3D12Fence::SetEventOnCompletion")) return kFail; // the run is stopping
            f = Get(va, Kind::Fence);
            if (!f) return kInvalidArg;
        }
        const HRESULT hr = f->fence->WaitForValue(value);
        if (hr == dxgi::S_OK) RefreshReadbacks();
        if (!ev) {
            if (hr != dxgi::S_OK) return Pending("ID3D12Fence::SetEventOnCompletion(NULL) with no signal that reaches it", kFail);
            return kOk;
        }
        fence_events_.push_back({f->va, value, ev});
        if (!FireFenceEvents()) return ~0ull;
        return kOk;
    };
    m["GetCreationFlags"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* f = Get(e.Arg(0), Kind::Fence);
        return f ? f->fence_flags : 0u;
    };
    return m;
}

Impl Bridge::DescHeapImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    Free(m, "GetDesc", [this](auto& e) -> uint64_t {
        const uint64_t ret = e.Arg(1);
        Obj* h = Get(e.Arg(0), Kind::DescHeap);
        if (h && ret) e.WriteMem(ret, &h->heap->GetDesc(), sizeof(D3D12_DESCRIPTOR_HEAP_DESC));
        return ret;
    });
    Free(m, "GetCPUDescriptorHandleForHeapStart", [this](auto& e) -> uint64_t {
        const uint64_t ret = e.Arg(1);
        Obj* h = Get(e.Arg(0), Kind::DescHeap);
        if (ret) e.WriteU64(ret, h ? h->heap->GetCPUDescriptorHandleForHeapStart().ptr : 0);
        return ret;
    });
    Free(m, "GetGPUDescriptorHandleForHeapStart", [this](auto& e) -> uint64_t {
        const uint64_t ret = e.Arg(1);
        Obj* h = Get(e.Arg(0), Kind::DescHeap);
        if (ret) e.WriteU64(ret, h ? h->heap->GetGPUDescriptorHandleForHeapStart().ptr : 0);
        return ret;
    });
    return m;
}

Impl Bridge::ResourceImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    // Map(Subresource, pReadRange, ppData). Zero-copy buffers (CreateCommittedResource) return
    // the guest address that backs the MTLBuffer: no copies at all. Otherwise the guest gets a
    // mirror block in its own heap: UPLOAD mirrors are copied to the buffer before every
    // ExecuteCommandLists, READBACK mirrors refreshed after fence waits and on Map.
    m["Map"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* o = Get(e.Arg(0), Kind::Resource);
        if (!o) return kInvalidArg;
        void* host = nullptr;
        const HRESULT hr = o->res->Map(static_cast<uint32_t>(e.Arg(1)), nullptr, &host);
        if (hr != dxgi::S_OK) {
            if (e.Arg(3)) W64(e.Arg(3), 0);
            return static_cast<uint32_t>(hr);
        }
        if (o->guest_block || o->shadow_borrowed) {
            if (e.Arg(3)) W64(e.Arg(3), o->shadow);
            return kOk;
        }
        gpu::GpuBuffer* b = o->res->Buffer();
        if (!o->shadow) {
            o->shadow = ex_.HeapAlloc(b->size, true);
            if (!o->shadow) { o->res->Unmap(0, nullptr); return kOutOfMemory; }
            ex_.WriteMem(o->shadow, b->cpu, b->size);
        } else if (o->res->HeapType() == D3D12_HEAP_TYPE_READBACK) {
            ex_.WriteMem(o->shadow, b->cpu, b->size);
        }
        if (e.Arg(3)) W64(e.Arg(3), o->shadow);
        return kOk;
    };
    m["Unmap"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* o = Get(e.Arg(0), Kind::Resource);
        if (!o) return 0;
        if (!o->guest_block && !o->shadow_borrowed && o->shadow && o->res->HeapType() == D3D12_HEAP_TYPE_UPLOAD) {
            gpu::GpuBuffer* b = o->res->Buffer();
            if (b && b->cpu) ex_.ReadMem(o->shadow, b->cpu, b->size);
        }
        o->res->Unmap(static_cast<uint32_t>(e.Arg(1)), nullptr);
        return 0;
    };
    m["GetDesc"] = [this](X64HybridExecutor& e) -> uint64_t {
        const uint64_t ret = e.Arg(1);
        Obj* o = Get(e.Arg(0), Kind::Resource);
        if (o && ret) e.WriteMem(ret, &o->res->GetDesc(), sizeof(D3D12_RESOURCE_DESC));
        return ret;
    };
    Free(m, "GetGPUVirtualAddress", [this](auto& e) -> uint64_t {
        Obj* o = Get(e.Arg(0), Kind::Resource);
        return o ? o->res->GetGPUVirtualAddress() : 0;
    });
    m["GetHeapProperties"] = [this](X64HybridExecutor& e) -> uint64_t {   // (pHeapProperties, pHeapFlags)
        Obj* o = Get(e.Arg(0), Kind::Resource);
        if (!o) return kInvalidArg;
        if (o->back_buffer_of) return kInvalidArg;   // swap chain buffers are not heap-backed
        if (e.Arg(1)) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = o->res->HeapType();
            e.WriteMem(e.Arg(1), &hp, sizeof(hp));
        }
        if (e.Arg(2)) W32(e.Arg(2), 0);
        return kOk;
    };
    return m;
}

Impl Bridge::BlobImpl() {
    Impl m;
    BaseUnknown(m);
    m["GetBufferPointer"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* o = Get(e.Arg(0), Kind::Blob);
        return o ? o->data : 0;
    };
    m["GetBufferSize"] = [this](X64HybridExecutor& e) -> uint64_t {
        Obj* o = Get(e.Arg(0), Kind::Blob);
        return o ? o->size : 0;
    };
    return m;
}

// ---- IDXGIOutput6 -----------------------------------------------------------------------------
// The Mac's displays (dxgi::EnumerateOutputs): names, desktop rectangle and modes in pixels.
// Nothing here changes the display mode.
Impl Bridge::OutputImpl() {
    Impl m;
    BaseUnknown(m);
    BaseDxgiObject(m);
    auto info = [this](uint64_t self) -> const dxgi::DxgiOutputInfo* {
        Obj* o = Get(self, Kind::Output);
        return o && o->output_index < outputs_.size() ? &outputs_[o->output_index] : nullptr;
    };
    // DXGI_OUTPUT_DESC (96 bytes): DeviceName[32] WCHAR, DesktopCoordinates (64), AttachedToDesktop
    // (80), Rotation (84), Monitor (88). DXGI_OUTPUT_DESC1 adds BitsPerColor (96), ColorSpace
    // (100), Red/Green/Blue/WhitePoint (104..135), Min/Max/MaxFullFrameLuminance (136..147).
    auto write_desc = [this](const dxgi::DxgiOutputInfo& o, uint64_t p, bool desc1) {
        uint8_t d[152] = {};
        for (size_t i = 0; i < o.device_name.size() && i < 31; ++i) {
            const uint16_t c = static_cast<unsigned char>(o.device_name[i]);
            std::memcpy(d + 2 * i, &c, 2);
        }
        const int32_t rect[4] = {o.left, o.top, o.right, o.bottom};
        std::memcpy(d + 64, rect, 16);
        const uint32_t attached = 1;
        std::memcpy(d + 80, &attached, 4);
        std::memcpy(d + 84, &o.rotation, 4);
        std::memcpy(d + 88, &o.monitor, 8);
        if (desc1) {
            // SDR desktop: DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 (0) with BT.709 / sRGB primaries,
            // D65 white; luminance of a typical SDR panel (what Windows reports without HDR).
            std::memcpy(d + 96, &o.bits_per_color, 4);
            const float prim[11] = {0.640f, 0.330f, 0.300f, 0.600f, 0.150f, 0.060f, 0.3127f, 0.3290f,
                                    0.5f, 270.0f, 270.0f};
            std::memcpy(d + 104, prim, sizeof(prim));
        }
        ex_.WriteMem(p, d, desc1 ? 148 : 96);
    };
    m["GetDesc"] = [info, write_desc](X64HybridExecutor& e) -> uint64_t {
        const dxgi::DxgiOutputInfo* o = info(e.Arg(0));
        if (!o || !e.Arg(1)) return kInvalidArg;
        write_desc(*o, e.Arg(1), false);
        return kOk;
    };
    m["GetDesc1"] = [info, write_desc](X64HybridExecutor& e) -> uint64_t {
        const dxgi::DxgiOutputInfo* o = info(e.Arg(0));
        if (!o || !e.Arg(1)) return kInvalidArg;
        write_desc(*o, e.Arg(1), true);
        return kOk;
    };
    // GetDisplayModeList(1)(EnumFormat, Flags, pNumModes, pDesc): count with pDesc == NULL;
    // otherwise as many as fit and DXGI_ERROR_MORE_DATA when some did not.
    auto mode_list = [this, info](X64HybridExecutor& e, size_t stride) -> uint64_t {
        const dxgi::DxgiOutputInfo* o = info(e.Arg(0));
        const uint64_t num = e.Arg(3), out = e.Arg(4);
        if (!o) return kInvalidArg;
        if (!num) return kDxgiInvalidCall;
        const auto modes = dxgi::OutputModes(*o, static_cast<dxgi::DXGI_FORMAT>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)));
        if (!out) { W32(num, static_cast<uint32_t>(modes.size())); return kOk; }
        const size_t n = std::min<size_t>(R32(num), modes.size());
        for (size_t i = 0; i < n; ++i) ex_.WriteMem(out + stride * i, &modes[i], stride);
        W32(num, static_cast<uint32_t>(n));
        return n < modes.size() ? kDxgiMoreData : kOk;
    };
    m["GetDisplayModeList"] = [mode_list](X64HybridExecutor& e) { return mode_list(e, 28); };
    m["GetDisplayModeList1"] = [mode_list](X64HybridExecutor& e) { return mode_list(e, 32); };
    // FindClosestMatchingMode(1)(pModeToMatch, pClosestMatch, pConcernedDevice)
    auto closest = [this, info](X64HybridExecutor& e, size_t size) -> uint64_t {
        const dxgi::DxgiOutputInfo* o = info(e.Arg(0));
        if (!o) return kInvalidArg;
        if (!e.Arg(1) || !e.Arg(2)) return kDxgiInvalidCall;
        dxgi::DXGI_MODE_DESC1 want{}, got{};
        ex_.ReadMem(e.Arg(1), &want, size);
        const auto hr = dxgi::FindClosestMatchingMode(*o, want, e.Arg(3) != 0, &got);
        if (hr == dxgi::S_OK) ex_.WriteMem(e.Arg(2), &got, size);
        return static_cast<uint32_t>(hr);
    };
    m["FindClosestMatchingMode"] = [closest](X64HybridExecutor& e) { return closest(e, 28); };
    m["FindClosestMatchingMode1"] = [closest](X64HybridExecutor& e) { return closest(e, 32); };
    // WaitForVBlank: up to the next refresh boundary of the current mode, never longer.
    m["WaitForVBlank"] = [info](X64HybridExecutor& e) -> uint64_t {
        const dxgi::DxgiOutputInfo* o = info(e.Arg(0));
        if (!o) return kInvalidArg;
        dxgi::WaitForVBlank(*o);
        return kOk;
    };
    m["SupportsOverlays"] = [](X64HybridExecutor&) -> uint64_t { return 0; };   // BOOL: no MPO planes
    // CheckHardwareCompositionSupport(UINT* flags): no hardware composition flags.
    m["CheckHardwareCompositionSupport"] = [this](X64HybridExecutor& e) -> uint64_t {
        if (!e.Arg(1)) return kInvalidArg;
        W32(e.Arg(1), 0);
        return kOk;
    };
    return m;
}

// ---- ID3D12Heap / ID3D12QueryHeap / ID3D12CommandSignature ------------------------------------
// Skeleton (docs/d3d12-aom-primera-imagen.md, "Batches"): the base interfaces answer; every other
// slot logs "pending:" and returns E_NOTIMPL until its batch fills it in.

Impl Bridge::HeapImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    // GetDesc returns D3D12_HEAP_DESC through the hidden pointer (as created, Alignment filled in).
    m["GetDesc"] = [this](X64HybridExecutor& e) -> uint64_t {
        const uint64_t ret = e.Arg(1);
        Obj* o = Get(e.Arg(0), Kind::Heap);
        if (o && ret && !o->desc_bytes.empty()) e.WriteMem(ret, o->desc_bytes.data(), o->desc_bytes.size());
        return ret;
    };
    return m;
}

Impl Bridge::QueryHeapImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    return m;
}

Impl Bridge::CommandSignatureImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    return m;
}

uint64_t Bridge::NewBlob(const void* data, size_t size) {
    Obj* o = New(Kind::Blob);
    if (!o) return 0;
    o->data = ex_.HeapAlloc(size ? size : 1, true);
    o->size = size;
    if (size) ex_.WriteMem(o->data, data, size);
    return o->va;
}

// ================================================================================================
// Command list
// ================================================================================================

Impl Bridge::ListImpl() {
    Impl m;
    BaseUnknown(m);
    BaseD3D12Object(m);
    auto L = [this](auto& e) -> D3D12GraphicsCommandList* {
        Obj* o = Get(e.Arg(0), Kind::List);
        return o ? o->list.get() : nullptr;
    };
    m["GetType"] = [L](X64HybridExecutor& e) -> uint64_t {
        D3D12GraphicsCommandList* l = L(e);
        return l ? l->GetType() : 0u;
    };
    m["Close"] = [L](X64HybridExecutor& e) -> uint64_t {
        D3D12GraphicsCommandList* l = L(e);
        return l ? static_cast<uint32_t>(l->Close()) : kInvalidArg;
    };
    m["Reset"] = [this, L](X64HybridExecutor& e) -> uint64_t {
        D3D12GraphicsCommandList* l = L(e);
        Obj* a = Get(e.Arg(1), Kind::Allocator);
        Obj* p = e.Arg(2) ? Get(e.Arg(2), Kind::Pso) : nullptr;
        if (!l || !a) return kInvalidArg;
        if (Obj* o = Get(e.Arg(0), Kind::List)) o->graphics_root_sig = 0;
        return static_cast<uint32_t>(l->Reset(a->alloc.get(), p ? p->pso.get() : nullptr));
    };
    Free(m, "DrawInstanced", [L](auto& e) -> uint64_t {
        if (auto* l = L(e))
            l->DrawInstanced(static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)),
                             static_cast<uint32_t>(e.Arg(3)), static_cast<uint32_t>(e.Arg(4)));
        return 0;
    });
    Free(m, "DrawIndexedInstanced", [L](auto& e) -> uint64_t {
        if (auto* l = L(e))
            l->DrawIndexedInstanced(static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)),
                                    static_cast<uint32_t>(e.Arg(3)), static_cast<int32_t>(e.Arg(4)),
                                    static_cast<uint32_t>(e.Arg(5)));
        return 0;
    });
    Free(m, "Dispatch", [L](auto& e) -> uint64_t {
        if (auto* l = L(e))
            l->Dispatch(static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)), static_cast<uint32_t>(e.Arg(3)));
        return 0;
    });
    // ExecuteIndirect(pCommandSignature, MaxCommandCount, pArgumentBuffer, ArgumentBufferOffset,
    // pCountBuffer, CountBufferOffset). The signature's argument descs were validated at creation
    // (one draw / dispatch, last); anything before it (constants, views, VB/IB) is reported to the
    // list, which drops such calls (D3D12IndirectSignature::other_arguments).
    Free(m, "ExecuteIndirect", [this, L](auto& e) -> uint64_t {
        auto* l = L(e);
        Obj* cs = Get(e.Arg(1), Kind::CommandSignature);
        if (!l || !cs || cs->desc_bytes.size() < 8 || cs->arg_descs.empty()) return 0;
        D3D12IndirectSignature sig;
        uint32_t n = 0;
        std::memcpy(&sig.stride, cs->desc_bytes.data(), 4);
        std::memcpy(&n, cs->desc_bytes.data() + 4, 4);
        if (!n || cs->arg_descs.size() < 16ull * n) return 0;
        uint32_t offset = 0;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t t = 0, num32 = 0;
            std::memcpy(&t, &cs->arg_descs[16 * i], 4);
            std::memcpy(&num32, &cs->arg_descs[16 * i + 12], 4);
            switch (t) {
                case 0: sig.kind = D3D12IndirectSignature::kDraw; break;
                case 1: sig.kind = D3D12IndirectSignature::kDrawIndexed; break;
                case 2: sig.kind = D3D12IndirectSignature::kDispatch; break;
                case 3: case 4: offset += 16; sig.other_arguments = true; break;   // VBV {address, size, stride} / IBV
                case 5: offset += 4 * num32; sig.other_arguments = true; break;    // root constants
                default: offset += 8; sig.other_arguments = true; break;           // root CBV / SRV / UAV address
            }
        }
        sig.arg_offset = offset;
        l->ExecuteIndirect(sig, static_cast<uint32_t>(e.Arg(2)), HostResource(e.Arg(3)), e.Arg(4),
                           e.Arg(5) ? HostResource(e.Arg(5)) : nullptr, e.Arg(6));
        return 0;
    });
    // CopyBufferRegion(pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, NumBytes)
    m["CopyBufferRegion"] = [this, L](X64HybridExecutor& e) -> uint64_t {
        auto* l = L(e);
        D3D12Resource* dst = HostResource(e.Arg(1));
        D3D12Resource* src = HostResource(e.Arg(3));
        if (l && dst && src) l->CopyBufferRegion(dst, e.Arg(2), src, e.Arg(4), e.Arg(5));
        return 0;
    };
    // BeginQuery / EndQuery(pQueryHeap, Type, Index); ResolveQueryData(pQueryHeap, Type, StartIndex,
    // NumQueries, pDestinationBuffer, AlignedDestinationBufferOffset). SetPredication has no effect
    // (the predicated work always runs, which is what an occlusion result of "visible" asks for).
    m["BeginQuery"] = [this, L](X64HybridExecutor& e) -> uint64_t {
        Obj* h = Get(e.Arg(1), Kind::QueryHeap);
        if (auto* l = L(e)) if (h && h->qheap) l->BeginQuery(h->qheap.get(), static_cast<uint32_t>(e.Arg(2)), static_cast<uint32_t>(e.Arg(3)));
        return 0;
    };
    m["EndQuery"] = [this, L](X64HybridExecutor& e) -> uint64_t {
        Obj* h = Get(e.Arg(1), Kind::QueryHeap);
        if (auto* l = L(e)) if (h && h->qheap) l->EndQuery(h->qheap.get(), static_cast<uint32_t>(e.Arg(2)), static_cast<uint32_t>(e.Arg(3)));
        return 0;
    };
    m["ResolveQueryData"] = [this, L](X64HybridExecutor& e) -> uint64_t {
        Obj* h = Get(e.Arg(1), Kind::QueryHeap);
        D3D12Resource* dst = HostResource(e.Arg(5));
        if (auto* l = L(e))
            if (h && h->qheap && dst)
                l->ResolveQueryData(h->qheap.get(), static_cast<uint32_t>(e.Arg(2)), static_cast<uint32_t>(e.Arg(3)),
                                    static_cast<uint32_t>(e.Arg(4)), dst, e.Arg(6));
        return 0;
    };
    m["SetPredication"] = [](X64HybridExecutor&) -> uint64_t { return 0; };
    // CopyTextureRegion(pDst, DstX, DstY, DstZ, pSrc, pSrcBox). D3D12_TEXTURE_COPY_LOCATION (x64):
    // pResource @0, Type @8, union @16 {PlacedFootprint {Offset; Format, Width, Height, Depth,
    // RowPitch} | SubresourceIndex}. D3D12_BOX: six UINTs.
    auto location = [this](uint64_t va, D3D12_TEXTURE_COPY_LOCATION& out) -> bool {
        if (!va) return false;
        out.pResource = HostResource(R64(va));
        out.Type = static_cast<D3D12_TEXTURE_COPY_TYPE>(R32(va + 8));
        if (out.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
            out.PlacedFootprint.Offset = R64(va + 16);
            out.PlacedFootprint.Footprint = {static_cast<dxgi::DXGI_FORMAT>(R32(va + 24)), R32(va + 28), R32(va + 32),
                                             R32(va + 36), R32(va + 40)};
        } else {
            out.SubresourceIndex = R32(va + 16);
        }
        return out.pResource != nullptr;
    };
    m["CopyTextureRegion"] = [this, L, location](X64HybridExecutor& e) -> uint64_t {
        auto* l = L(e);
        D3D12_TEXTURE_COPY_LOCATION dst, src;
        if (!l) return 0;
        if (!location(e.Arg(1), dst) || !location(e.Arg(5), src)) {
            Pending("ID3D12GraphicsCommandList::CopyTextureRegion with an unbridged resource", 0);
            return 0;
        }
        D3D12_BOX box;
        const bool has_box = e.Arg(6) != 0;
        if (has_box) e.ReadMem(e.Arg(6), &box, sizeof(box));
        l->CopyTextureRegion(dst, static_cast<uint32_t>(e.Arg(2)), static_cast<uint32_t>(e.Arg(3)),
                             static_cast<uint32_t>(e.Arg(4)), src, has_box ? &box : nullptr);
        return 0;
    };
    // CopyResource(pDstResource, pSrcResource)
    m["CopyResource"] = [this, L](X64HybridExecutor& e) -> uint64_t {
        auto* l = L(e);
        D3D12Resource* dst = HostResource(e.Arg(1));
        D3D12Resource* src = HostResource(e.Arg(2));
        if (l && dst && src) l->CopyResource(dst, src);
        else if (l) Pending("ID3D12GraphicsCommandList::CopyResource with an unbridged resource", 0);
        return 0;
    };
    Free(m, "IASetPrimitiveTopology", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->IASetPrimitiveTopology(static_cast<D3D_PRIMITIVE_TOPOLOGY>(e.Arg(1)));
        return 0;
    });
    Free(m, "RSSetViewports", [L](auto& e) -> uint64_t {
        auto* l = L(e);
        const uint64_t n = e.Arg(1) & 0xFFFFFFFFu;
        if (!l || !n || n > 16 || !e.Arg(2)) return 0;
        D3D12_VIEWPORT v[16];
        e.ReadMem(e.Arg(2), v, sizeof(D3D12_VIEWPORT) * n);
        l->RSSetViewports(static_cast<uint32_t>(n), v);
        return 0;
    });
    Free(m, "RSSetScissorRects", [L](auto& e) -> uint64_t {
        auto* l = L(e);
        const uint64_t n = e.Arg(1) & 0xFFFFFFFFu;
        if (!l || !n || n > 16 || !e.Arg(2)) return 0;
        D3D12_RECT r[16];
        e.ReadMem(e.Arg(2), r, sizeof(D3D12_RECT) * n);
        l->RSSetScissorRects(static_cast<uint32_t>(n), r);
        return 0;
    });
    Free(m, "OMSetBlendFactor", [L](auto& e) -> uint64_t {
        auto* l = L(e);
        float f[4] = {1, 1, 1, 1};   // NULL = {1, 1, 1, 1}
        if (e.Arg(1)) e.ReadMem(e.Arg(1), f, sizeof(f));
        if (l) l->OMSetBlendFactor(f);
        return 0;
    });
    Free(m, "OMSetStencilRef", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->OMSetStencilRef(static_cast<uint32_t>(e.Arg(1)));
        return 0;
    });
    Free(m, "SetPipelineState", [this, L](auto& e) -> uint64_t {
        Obj* p = Get(e.Arg(1), Kind::Pso);
        if (auto* l = L(e)) l->SetPipelineState(p ? p->pso.get() : nullptr);
        return 0;
    });
    // ResourceBarrier(NumBarriers, pBarriers): D3D12_RESOURCE_BARRIER is 32 bytes on x64
    // (Type, Flags, then the union at +8 whose resource pointers are guest objects).
    Free(m, "ResourceBarrier", [this, L](auto& e) -> uint64_t {
        auto* l = L(e);
        const uint64_t n = e.Arg(1) & 0xFFFFFFFFu, p = e.Arg(2);
        if (!l || !p) return 0;
        std::vector<D3D12_RESOURCE_BARRIER> bs;
        for (uint64_t i = 0; i < n; ++i) {
            const uint64_t b = p + 32 * i;
            D3D12_RESOURCE_BARRIER x{};
            x.Type = static_cast<D3D12_RESOURCE_BARRIER_TYPE>(Rd32(e, b));
            x.Flags = static_cast<D3D12_RESOURCE_BARRIER_FLAGS>(Rd32(e, b + 4));
            if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                x.Transition = {HostResource(Rd64(e, b + 8)), Rd32(e, b + 16), Rd32(e, b + 20), Rd32(e, b + 24)};
                if (!x.Transition.pResource) { Defer(e), Pending("ResourceBarrier on an unbridged resource", 0); continue; }
            } else if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
                x.Aliasing = {HostResource(Rd64(e, b + 8)), HostResource(Rd64(e, b + 16))};
            } else {
                x.UAV = {HostResource(Rd64(e, b + 8))};
            }
            bs.push_back(x);
        }
        if (!bs.empty()) l->ResourceBarrier(static_cast<uint32_t>(bs.size()), bs.data());
        return 0;
    });
    // Root signatures, heaps and root arguments: the frontend keeps the top-level argument buffer
    // (D3D12GraphicsCommandList, "Root arguments"). A null or foreign root signature unbinds.
    auto root_sig = [this](uint64_t va) -> const D3D12RootSignature* {
        Obj* r = va ? Get(va, Kind::RootSig) : nullptr;
        return r ? r->root_sig_obj.get() : nullptr;
    };
    Free(m, "SetGraphicsRootSignature", [this, L, root_sig](auto& e) -> uint64_t {
        if (Obj* o = Get(e.Arg(0), Kind::List)) o->graphics_root_sig = e.Arg(1);
        if (auto* l = L(e)) l->SetGraphicsRootSignature(root_sig(e.Arg(1)));
        return 0;
    });
    Free(m, "SetComputeRootSignature", [L, root_sig](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->SetComputeRootSignature(root_sig(e.Arg(1)));
        return 0;
    });
    // SetDescriptorHeaps(NumDescriptorHeaps, ppDescriptorHeaps)
    Free(m, "SetDescriptorHeaps", [this, L](auto& e) -> uint64_t {
        auto* l = L(e);
        const uint64_t n = std::min<uint64_t>(e.Arg(1) & 0xFFFFFFFFu, 2);
        if (!l) return 0;
        D3D12DescriptorHeap* hs[2] = {};
        for (uint64_t i = 0; i < n && e.Arg(2); ++i) {
            Obj* h = Get(Rd64(e, e.Arg(2) + 8 * i), Kind::DescHeap);
            hs[i] = h ? h->heap.get() : nullptr;
        }
        l->SetDescriptorHeaps(static_cast<uint32_t>(n), hs);
        return 0;
    });
    // Set*RootDescriptorTable(RootParameterIndex, BaseDescriptor): the handle travels by value.
    Free(m, "SetGraphicsRootDescriptorTable", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->SetGraphicsRootDescriptorTable(static_cast<uint32_t>(e.Arg(1)), {e.Arg(2)});
        return 0;
    });
    Free(m, "SetComputeRootDescriptorTable", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->SetComputeRootDescriptorTable(static_cast<uint32_t>(e.Arg(1)), {e.Arg(2)});
        return 0;
    });
    Free(m, "SetComputeRoot32BitConstant", [L](auto& e) -> uint64_t {
        if (auto* l = L(e))
            l->SetComputeRoot32BitConstant(static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)),
                                           static_cast<uint32_t>(e.Arg(3)));
        return 0;
    });
    Free(m, "SetComputeRoot32BitConstants", [L](auto& e) -> uint64_t {
        auto* l = L(e);
        const uint64_t n = e.Arg(2) & 0xFFFFFFFFu;
        if (!l || !e.Arg(3) || n > kMaxRoot32BitConstants) return 0;
        uint32_t v[kMaxRoot32BitConstants];
        e.ReadMem(e.Arg(3), v, 4 * n);
        l->SetComputeRoot32BitConstants(static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(n), v,
                                        static_cast<uint32_t>(e.Arg(4)));
        return 0;
    });
    Free(m, "SetComputeRootConstantBufferView", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->SetComputeRootConstantBufferView(static_cast<uint32_t>(e.Arg(1)), e.Arg(2));
        return 0;
    });
    Free(m, "SetGraphicsRootShaderResourceView", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->SetGraphicsRootShaderResourceView(static_cast<uint32_t>(e.Arg(1)), e.Arg(2));
        return 0;
    });
    Free(m, "SetComputeRootShaderResourceView", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->SetComputeRootShaderResourceView(static_cast<uint32_t>(e.Arg(1)), e.Arg(2));
        return 0;
    });
    Free(m, "SetGraphicsRootUnorderedAccessView", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->SetGraphicsRootUnorderedAccessView(static_cast<uint32_t>(e.Arg(1)), e.Arg(2));
        return 0;
    });
    Free(m, "SetComputeRootUnorderedAccessView", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->SetComputeRootUnorderedAccessView(static_cast<uint32_t>(e.Arg(1)), e.Arg(2));
        return 0;
    });
    Free(m, "SetGraphicsRoot32BitConstant", [L](auto& e) -> uint64_t {
        if (auto* l = L(e))
            l->SetGraphicsRoot32BitConstant(static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(e.Arg(2)),
                                            static_cast<uint32_t>(e.Arg(3)));
        return 0;
    });
    // SetGraphicsRoot32BitConstants(RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues)
    Free(m, "SetGraphicsRoot32BitConstants", [L](auto& e) -> uint64_t {
        auto* l = L(e);
        const uint64_t n = e.Arg(2) & 0xFFFFFFFFu;
        if (!l || !e.Arg(3) || n > kMaxRoot32BitConstants) return 0;
        uint32_t v[kMaxRoot32BitConstants];
        e.ReadMem(e.Arg(3), v, 4 * n);
        l->SetGraphicsRoot32BitConstants(static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(n), v,
                                         static_cast<uint32_t>(e.Arg(4)));
        return 0;
    });
    Free(m, "SetGraphicsRootConstantBufferView", [L](auto& e) -> uint64_t {
        if (auto* l = L(e)) l->SetGraphicsRootConstantBufferView(static_cast<uint32_t>(e.Arg(1)), e.Arg(2));
        return 0;
    });
    Free(m, "IASetIndexBuffer", [L](auto& e) -> uint64_t {
        auto* l = L(e);
        if (!l) return 0;
        D3D12_INDEX_BUFFER_VIEW v{};
        if (e.Arg(1)) e.ReadMem(e.Arg(1), &v, sizeof(v));
        l->IASetIndexBuffer(e.Arg(1) ? &v : nullptr);
        return 0;
    });
    Free(m, "IASetVertexBuffers", [L](auto& e) -> uint64_t {
        auto* l = L(e);
        const uint64_t n = e.Arg(2) & 0xFFFFFFFFu;
        if (!l || n > gpu::kMaxVertexStreams) return 0;
        D3D12_VERTEX_BUFFER_VIEW v[gpu::kMaxVertexStreams]{};
        if (e.Arg(3)) e.ReadMem(e.Arg(3), v, sizeof(D3D12_VERTEX_BUFFER_VIEW) * n);
        l->IASetVertexBuffers(static_cast<uint32_t>(e.Arg(1)), static_cast<uint32_t>(n), e.Arg(3) ? v : nullptr);
        return 0;
    });
    // OMSetRenderTargets(NumRenderTargetDescriptors, pRenderTargetDescriptors,
    //                    RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor)
    Free(m, "OMSetRenderTargets", [L](auto& e) -> uint64_t {
        auto* l = L(e);
        const uint64_t n = e.Arg(1) & 0xFFFFFFFFu;
        if (!l || n > 8) return 0;
        const bool single = (e.Arg(3) & 0xFFFFFFFFu) != 0;
        D3D12_CPU_DESCRIPTOR_HANDLE rt[8]{};
        if (e.Arg(2)) e.ReadMem(e.Arg(2), rt, 8 * (single ? std::min<uint64_t>(n, 1) : n));
        D3D12_CPU_DESCRIPTOR_HANDLE ds{};
        if (e.Arg(4)) e.ReadMem(e.Arg(4), &ds, 8);
        l->OMSetRenderTargets(static_cast<uint32_t>(n), e.Arg(2) ? rt : nullptr, single, e.Arg(4) ? &ds : nullptr);
        return 0;
    });
    // ClearRenderTargetView(RenderTargetView, ColorRGBA[4], NumRects, pRects)
    m["ClearRenderTargetView"] = [L](X64HybridExecutor& e) -> uint64_t {
        auto* l = L(e);
        if (!l || !e.Arg(2)) return 0;
        float c[4];
        e.ReadMem(e.Arg(2), c, sizeof(c));
        const uint64_t n = e.Arg(3) & 0xFFFFFFFFu;
        std::vector<D3D12_RECT> rects(std::min<uint64_t>(n, 64));
        if (n && e.Arg(4)) e.ReadMem(e.Arg(4), rects.data(), sizeof(D3D12_RECT) * rects.size());
        l->ClearRenderTargetView({static_cast<size_t>(e.Arg(1))}, c, static_cast<uint32_t>(rects.size()),
                                 rects.empty() ? nullptr : rects.data());
        return 0;
    };
    // ClearDepthStencilView(DepthStencilView, ClearFlags, Depth, Stencil, NumRects, pRects): with
    // `this` first, Depth is positional argument 3 (XMM3) and Stencil the first stack argument.
    m["ClearDepthStencilView"] = [L](X64HybridExecutor& e) -> uint64_t {
        auto* l = L(e);
        if (!l) return 0;
        const uint64_t n = e.Arg(5) & 0xFFFFFFFFu;
        std::vector<D3D12_RECT> rects(std::min<uint64_t>(n, 64));
        if (n && e.Arg(6)) e.ReadMem(e.Arg(6), rects.data(), sizeof(D3D12_RECT) * rects.size());
        l->ClearDepthStencilView({static_cast<size_t>(e.Arg(1))}, static_cast<uint32_t>(e.Arg(2)), Xmm(e.Cpu(), 3),
                                 static_cast<uint8_t>(e.Arg(4)), static_cast<uint32_t>(rects.size()),
                                 rects.empty() ? nullptr : rects.data());
        return 0;
    };
    // ClearUnorderedAccessViewUint / Float(ViewGPUHandleInCurrentHeap, ViewCPUHandle, pResource,
    // Values[4], NumRects, pRects): both handles are 8-byte structs passed by value. The CPU handle
    // must be a slot of a live CBV_SRV_UAV heap (it is what the clear reads).
    for (const bool is_float : {false, true}) {
        const char* name = is_float ? "ClearUnorderedAccessViewFloat" : "ClearUnorderedAccessViewUint";
        m[name] = [this, L, is_float, name](X64HybridExecutor& e) -> uint64_t {
            auto* l = L(e);
            if (!l || !e.Arg(4)) return 0;
            D3D12DescriptorHeap* h = HeapOf(e.Arg(2));
            if (!h || h->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                Pending(std::string("ID3D12GraphicsCommandList::") + name + " with a CPU handle outside a live heap", 0);
                return 0;
            }
            uint32_t v[4];
            e.ReadMem(e.Arg(4), v, sizeof(v));
            const uint64_t n = e.Arg(5) & 0xFFFFFFFFu;
            std::vector<D3D12_RECT> rects(e.Arg(6) ? std::min<uint64_t>(n, 64) : 0);   // no pRects: whole view
            if (!rects.empty()) e.ReadMem(e.Arg(6), rects.data(), sizeof(D3D12_RECT) * rects.size());
            if (e.Arg(6) && n > rects.size()) Pending(std::string("ID3D12GraphicsCommandList::") + name + " with more than 64 rects", 0);
            const D3D12_GPU_DESCRIPTOR_HANDLE gpu{e.Arg(1)};
            const D3D12_CPU_DESCRIPTOR_HANDLE cpu{static_cast<size_t>(e.Arg(2))};
            const uint32_t nr = static_cast<uint32_t>(rects.size());
            const D3D12_RECT* pr = rects.empty() ? nullptr : rects.data();
            if (is_float) {
                float f[4];
                std::memcpy(f, v, sizeof(f));
                l->ClearUnorderedAccessViewFloat(gpu, cpu, HostResource(e.Arg(3)), f, nr, pr);
            } else {
                l->ClearUnorderedAccessViewUint(gpu, cpu, HostResource(e.Arg(3)), v, nr, pr);
            }
            return 0;
        };
    }
    // Markers and discard hints have no effect the slice has to reproduce.
    for (const char* n : {"SetMarker", "BeginEvent", "EndEvent", "DiscardResource"})
        Free(m, n, [](auto&) -> uint64_t { return 0; });
    return m;
}

// ================================================================================================
// Exports
// ================================================================================================

uint64_t Bridge::CreateFactory(uint32_t flags, uint64_t riid, uint64_t ppv) {
    if (!ppv) return kInvalidArg;
    W64(ppv, 0);
    // DXGI_CREATE_FACTORY_DEBUG needs the DXGI debug layer (Graphics Tools), which does not exist
    // here: Windows answers DXGI_ERROR_SDK_COMPONENT_MISSING in that case.
    if (flags & 1u) return kDxgiSdkMissing;
    Obj* o = New(Kind::Factory);
    if (!o) return kOutOfMemory;
    o->factory = std::make_unique<DxgiFactory>();
    o->factory_flags = flags;
    return Out(o, riid, ppv);
}

uint64_t Bridge::CreateDevice(uint64_t adapter, uint32_t level, uint64_t riid, uint64_t ppv) {
    if (ppv) W64(ppv, 0);
    if (adapter && !Get(adapter, Kind::Adapter)) return kInvalidArg;
    // vkd3d (d3d12_device_create): a level the device does not reach -> E_INVALIDARG. Levels
    // under 11_0 are below what D3D12 accepts at all.
    if (level < 0xb000u || level > cfg_.max_feature_level) return kInvalidArg;
    // D3D12 keeps one device per adapter: a second call returns the live one (one more reference).
    if (live_device_) {
        if (!ppv) return kFalse;
        return QueryInterface(live_device_, riid, ppv);
    }
    std::unique_ptr<D3D12Device> dev = D3D12Device::Create();
    if (!dev) return kDxgiUnsupported;   // no Metal 4 GPU
    if (!ppv) return kFalse;
    Obj* o = New(Kind::Device);
    if (!o) return kOutOfMemory;
    o->dev = std::move(dev);
    // Timestamps and GetClockCalibration read the guest's QueryPerformanceCounter timeline (10 MHz).
    o->dev->Clock().now = [this] { return ex_.VirtualMicros() * 10; };
    const uint64_t hr = Out(o, riid, ppv);
    if (hr == kOk) live_device_ = o->va;
    // "Preparing the game": every pipeline the game ever built is rebuilt before its first frame,
    // in parallel, from the list + the local DXIL sources, into the indexed archive store.
    if (hr == kOk && !cfg_.shader_cache_dir.empty()) {
        gpu::GpuCompiler& comp = o->dev->Gpu().Compiler();
        // Crash memory first (macky::prep): markers a crashed earlier run left become verdicts for
        // this macOS build, so neither the prepare step nor the game compiles those keys again
        // (their PSOs are created unusable with the remembered reason).
        if (!guard_) {
            size_t recovered = 0;
            guard_ = OpenD3D12CompileGuard(cfg_.shader_cache_dir, translator_->Identity(), &recovered);
            if (recovered)
                std::fprintf(stderr, "[x64 d3d12] compile guard: %zu compile(s) of an earlier run crashed; skipped on this macOS build\n",
                             recovered);
            translator_->SetCompileGuard(guard_);
        }
        comp.SetCompileGuard(guard_);
        comp.OpenArchiveStore(cfg_.shader_cache_dir + "/pso_archive_d3d12", "d3d12 1 | " + translator_->Identity());
        if (translator_->Available() && pso_list_.Size()) {
            const D3D12PrepareStats st = PrepareD3D12Pipelines(*o->dev, *translator_, pso_list_, sources_, 0, cfg_.on_prepare);
            if (cfg_.on_prepared) cfg_.on_prepared(st.Failed());
        }
    }
    return hr;
}

// D3D12_ROOT_SIGNATURE_DESC / DESC1 (40 bytes): NumParameters @0, pParameters @8,
// NumStaticSamplers @16, pStaticSamplers @24, Flags @32. D3D12_ROOT_PARAMETER(1) (32 bytes):
// ParameterType @0, union @8, ShaderVisibility @24. Ranges: 20 bytes (1.0) / 24 bytes (1.1).
bool Bridge::ReadRootSigDesc(uint64_t va, uint32_t version, RootSignatureDesc& out, std::string& err) {
    out = {};
    out.version = version;
    const uint32_t np = R32(va), ns = R32(va + 16);
    const uint64_t pp = R64(va + 8), ps = R64(va + 24);
    out.flags = R32(va + 32);
    if ((np && !pp) || (ns && !ps)) { err = "NULL parameter or sampler array with a non-zero count"; return false; }
    if (np > 64 || ns > 2048) { err = "too many root parameters or static samplers"; return false; }
    const bool v11 = version == kRootSignatureVersion1_1;
    for (uint32_t i = 0; i < np; ++i) {
        const uint64_t p = pp + 32ull * i;
        RootParameter rp;
        rp.type = R32(p);
        rp.visibility = R32(p + 24);
        if (rp.type == kRootParamDescriptorTable) {
            const uint32_t nr = R32(p + 8);
            const uint64_t pr = R64(p + 16);
            if (nr && !pr) { err = "descriptor table with NULL ranges"; return false; }
            if (nr > 4096) { err = "descriptor table too large"; return false; }
            const uint64_t stride = v11 ? 24 : 20;
            for (uint32_t k = 0; k < nr; ++k) {
                const uint64_t r = pr + stride * k;
                RootDescriptorRange dr;
                dr.type = R32(r);
                dr.num_descriptors = R32(r + 4);
                dr.base_register = R32(r + 8);
                dr.space = R32(r + 12);
                if (v11) { dr.flags = R32(r + 16); dr.offset = R32(r + 20); }
                else dr.offset = R32(r + 16);
                rp.ranges.push_back(dr);
            }
        } else if (rp.type == kRootParam32BitConstants) {
            rp.shader_register = R32(p + 8);
            rp.space = R32(p + 12);
            rp.num_32bit_values = R32(p + 16);
        } else {
            rp.shader_register = R32(p + 8);
            rp.space = R32(p + 12);
            if (v11) rp.flags = R32(p + 16);
        }
        out.params.push_back(std::move(rp));
    }
    for (uint32_t i = 0; i < ns; ++i) {
        const uint64_t s = ps + 52ull * i;
        StaticSampler ss;
        ss.filter = R32(s);
        ss.address_u = R32(s + 4);
        ss.address_v = R32(s + 8);
        ss.address_w = R32(s + 12);
        ss.mip_lod_bias = RF(s + 16);
        ss.max_anisotropy = R32(s + 20);
        ss.comparison_func = R32(s + 24);
        ss.border_color = R32(s + 28);
        ss.min_lod = RF(s + 32);
        ss.max_lod = RF(s + 36);
        ss.shader_register = R32(s + 40);
        ss.space = R32(s + 44);
        ss.visibility = R32(s + 48);
        out.samplers.push_back(ss);
    }
    return true;
}


// ================================================================================================
// d3dcompiler_47.dll!D3DCompile / D3DCompile2
// ================================================================================================
// HLSL compiled while the game runs (AoM Retold: the Dear ImGui DX12 backend, vs_5_0 + ps_5_0
// from 0x14177741f). FXC would return DXBC; here DXC (hlsl_compiler.hpp) returns DXIL for SM 6.0
// (targets below 6.0 are raised, a documented deviation): the bridge's pipeline states take DXIL
// only. Blobs are real guest ID3DBlob objects. Compile errors answer E_FAIL with the messages
// blob, as d3dcompiler_47 does. pInclude: NULL compiles without includes (as on Windows an
// #include then fails); D3D_COMPILE_STANDARD_FILE_INCLUDE or a guest ID3DInclude is pending
// (no guest callback into ID3DInclude::Open yet), the source is compiled without it.

uint64_t Bridge::D3DCompile(X64HybridExecutor& e, bool v2) {
    const uint64_t src = e.Arg(0), src_size = e.Arg(1), name_va = e.Arg(2), defs_va = e.Arg(3), include = e.Arg(4);
    const uint64_t entry_va = e.Arg(5), target_va = e.Arg(6);
    const uint32_t flags1 = static_cast<uint32_t>(e.Arg(7)), flags2 = static_cast<uint32_t>(e.Arg(8));
    const uint64_t code_pp = e.Arg(v2 ? 12 : 9), err_pp = e.Arg(v2 ? 13 : 10);
    if (code_pp) W64(code_pp, 0);
    if (err_pp) W64(err_pp, 0);
    if (!src || !target_va || src_size > (64u << 20)) return kInvalidArg;
    if (v2 && e.Arg(10)) Pending("D3DCompile2 secondary data", kOk);
    HlslCompileRequest req;
    req.source.resize(src_size);
    if (src_size && !e.ReadMem(src, req.source.data(), src_size)) return kInvalidArg;
    if (name_va) req.source_name = e.ReadCString(name_va, 1024);
    if (entry_va) req.entry = e.ReadCString(entry_va, 256);
    req.target = e.ReadCString(target_va, 64);
    req.flags1 = flags1;
    req.flags2 = flags2;
    for (uint64_t d = defs_va, i = 0; d && i < 4096; ++i, d += 16) {   // D3D_SHADER_MACRO {Name, Definition}
        const uint64_t n = R64(d), v = R64(d + 8);
        if (!n) break;
        req.defines.push_back({e.ReadCString(n, 1024), v ? e.ReadCString(v, 64 * 1024) : std::string()});
    }
    if (include == 1) Pending("D3DCompile pInclude D3D_COMPILE_STANDARD_FILE_INCLUDE", kOk);
    else if (include) Pending("D3DCompile pInclude guest ID3DInclude", kOk);
    const HlslCompileResult r = hlsl_->Compile(req);
    if (!r.messages.empty() && err_pp) W64(err_pp, NewBlob(r.messages.c_str(), r.messages.size() + 1));
    if (!r.ok) {
        const std::string first = r.messages.substr(0, r.messages.find('\n'));
        std::fprintf(stderr, "[x64 d3d12] D3DCompile %s %s (%zu bytes): failed: %s\n", req.target.c_str(),
                     req.entry.c_str(), req.source.size(), first.c_str());
        return kFail;
    }
    std::fprintf(stderr, "[x64 d3d12] D3DCompile %s -> %s %s (%zu bytes HLSL): %zu bytes DXIL (%s)\n", req.target.c_str(),
                 r.dxc_target.c_str(), req.entry.c_str(), req.source.size(), r.code.size(), r.from_cache ? "cache" : "dxc");
    if (code_pp) {
        const uint64_t b = NewBlob(r.code.data(), r.code.size());
        if (!b) return kOutOfMemory;
        W64(code_pp, b);
    }
    return kOk;
}

uint64_t Bridge::SerializeRootSig(uint64_t desc_va, uint32_t version, bool versioned, uint64_t blob_pp, uint64_t err_pp) {
    if (blob_pp) W64(blob_pp, 0);
    if (err_pp) W64(err_pp, 0);
    if (!desc_va || !blob_pp) return kInvalidArg;
    EnsureVtables();
    uint64_t body = desc_va;
    if (versioned) {   // D3D12_VERSIONED_ROOT_SIGNATURE_DESC: Version @0, union @8
        version = R32(desc_va);
        body = desc_va + 8;
    } else if (version != kRootSignatureVersion1_0) {
        // D3D12SerializeRootSignature takes 1.0 descriptions only (1.1 needs the versioned entry).
        version = 0;
    }
    std::string err;
    RootSignatureDesc rs;
    std::vector<uint8_t> blob;
    bool ok = version == kRootSignatureVersion1_0 || version == kRootSignatureVersion1_1;
    if (!ok) err = "unsupported root signature version";
    ok = ok && ReadRootSigDesc(body, version, rs, err) && SerializeRootSignature(rs, blob, err);
    if (!ok) {
        std::fprintf(stderr, "[x64 d3d12] D3D12SerializeRootSignature: %s\n", err.c_str());
        if (err_pp) W64(err_pp, NewBlob(err.c_str(), err.size() + 1));
        return kInvalidArg;
    }
    const uint64_t b = NewBlob(blob.data(), blob.size());
    if (!b) return kOutOfMemory;
    W64(blob_pp, b);
    return kOk;
}

// ================================================================================================
// D3DKMT (gdi32.dll, alias in win32u.dll)
// ================================================================================================
// AoMRT_s.exe loads gdi32.dll by name and resolves D3DKMTEnumAdapters3, D3DKMTEnumAdapters2 and
// D3DKMTQueryAdapterInfo with GetProcAddress (aomretold-mac AGENTS.md, the GPU and driver decision). They
// describe the same single adapter as DXGI (kAdapterLuid, name, Apple vendor): a WDDM 2.7 driver,
// the level of Windows 10 22H2 (the build the executor reports, x64_hybrid.cpp NtBuildNumber
// 19045). Each KMTQAITYPE asked is logged once; types outside the usual four answer
// STATUS_NOT_SUPPORTED. Layouts: Wine include/ddk/d3dkmthk.h (D3DKMT_ADAPTERINFO :811,
// D3DKMT_ENUMADAPTERS2 :826, D3DKMT_QUERYADAPTERINFO :283, KMTQUERYADAPTERINFOTYPE :198,
// D3DKMT_DRIVERVERSION :180); D3DKMT_ENUMADAPTERS3 = {UINT64 Filter; ULONG NumAdapters;
// D3DKMT_ADAPTERINFO* pAdapters} (Windows SDK d3dkmthk.h).

constexpr uint32_t kStatusSuccess = 0, kStatusInvalidParameter = 0xC000000Du, kStatusBufferTooSmall = 0xC0000023u,
                   kStatusNotSupported = 0xC00000BBu;
constexpr uint32_t kKmtAdapterHandle = 0x40000040u;   // D3DKMT_HANDLE of the one adapter

const char* KmtTypeName(uint32_t t) {
    switch (t) {
        case 0: return "UMDRIVERPRIVATE";
        case 1: return "UMDRIVERNAME";
        case 3: return "GETSEGMENTSIZE";
        case 4: return "ADAPTERGUID";
        case 6: return "ADAPTERADDRESS";
        case 8: return "ADAPTERREGISTRYINFO";
        case 13: return "DRIVERVERSION";
        case 15: return "ADAPTERTYPE";
        case 16: return "OUTPUTDUPLCONTEXTSCOUNT";
        case 17: return "WDDM_1_2_CAPS";
        case 18: return "UMD_DRIVER_VERSION";
        case 22: return "WDDM_1_3_CAPS";
        case 24: return "WDDM_2_0_CAPS";
        case 25: return "NODEMETADATA";
        default: return "?";
    }
}

DxgiAdapter* Bridge::KmtAdapter() {
    if (!kmt_adapter_) {
        // A snapshot (name, memory, LUID): the live device's GPU, or the factory's probe device.
        if (Obj* d = Find(live_device_)) {
            if (d->dev) kmt_adapter_ = std::make_unique<DxgiAdapter>(d->dev->Gpu());
        }
        if (!kmt_adapter_) {
            DxgiFactory f;
            f.EnumAdapters(0, &kmt_adapter_);
        }
    }
    return kmt_adapter_.get();
}

// D3DKMTEnumAdapters2/3: NumAdapters at count_va, D3DKMT_ADAPTERINFO[] (20 bytes each) at the
// pointer stored in array_ptr_va. pAdapters == NULL asks for the count.
uint64_t Bridge::KmtEnumAdapters(uint64_t count_va, uint64_t array_ptr_va) {
    DxgiAdapter* a = KmtAdapter();
    const uint32_t n = a ? 1u : 0u;
    const uint64_t arr = R64(array_ptr_va);
    if (!arr) { W32(count_va, n); return kStatusSuccess; }
    if (R32(count_va) < n) { W32(count_va, n); return kStatusBufferTooSmall; }
    if (n) {
        if (outputs_.empty()) outputs_ = dxgi::EnumerateOutputs();
        W32(arr, kKmtAdapterHandle);
        W32(arr + 4, dxgi::kAdapterLuid.LowPart);
        W32(arr + 8, static_cast<uint32_t>(dxgi::kAdapterLuid.HighPart));
        W32(arr + 12, static_cast<uint32_t>(outputs_.size()));   // NumOfSources: one per display
        W32(arr + 16, 0);                                         // bPrecisePresentRegionsPreferred
    }
    W32(count_va, n);
    return kStatusSuccess;
}

uint64_t Bridge::KmtQueryAdapterInfo(uint64_t desc) {
    if (!desc) return kStatusInvalidParameter;
    const uint32_t handle = R32(desc), type = R32(desc + 4), size = R32(desc + 16);
    const uint64_t data = R64(desc + 8);
    DxgiAdapter* a = KmtAdapter();
    auto put_wide = [this](uint64_t va, const std::string& s, size_t cap) {
        for (size_t i = 0; i < cap; ++i) {
            const uint16_t c = i < s.size() && i + 1 < cap ? static_cast<unsigned char>(s[i]) : 0;
            ex_.WriteMem(va + 2 * i, &c, 2);
        }
    };
    uint32_t st = kStatusSuccess;
    if (!a || handle != kKmtAdapterHandle || !data) {
        st = kStatusInvalidParameter;
    } else {
        switch (type) {
            case 1:   // UMDRIVERNAME: D3DKMT_UMDFILENAMEINFO {KMTUMDVERSION Version; WCHAR UmdFileName[260]}
                if (size < 4 + 520 || R32(data) > 3) { st = kStatusInvalidParameter; break; }
                put_wide(data + 4, kUmdPath64, 260);
                break;
            case 8:   // ADAPTERREGISTRYINFO: AdapterString, BiosString, DacType, ChipType (WCHAR[260] each)
                if (size < 4 * 520) { st = kStatusInvalidParameter; break; }
                put_wide(data, a->Name(), 260);
                put_wide(data + 520, kAdapterBiosString, 260);
                put_wide(data + 1040, kAdapterDacType, 260);
                put_wide(data + 1560, a->Name(), 260);
                break;
            case 13:   // DRIVERVERSION: D3DKMT_DRIVERVERSION
                if (size < 4) { st = kStatusInvalidParameter; break; }
                W32(data, kWddmDriverVersion);   // KMT_DRIVERVERSION_WDDM_2_7
                break;
            case 15:   // ADAPTERTYPE: RenderSupported | DisplaySupported (an integrated GPU with displays)
                if (size < 4) { st = kStatusInvalidParameter; break; }
                W32(data, 0x3);
                break;
            default:
                st = kStatusNotSupported;
                break;
        }
    }
    const std::string key = "q" + std::to_string(type);
    if (kmt_logged_.insert(key).second)
        std::fprintf(stderr, "[x64 d3d12] D3DKMTQueryAdapterInfo KMTQAITYPE %u (%s), %u bytes -> 0x%08x\n", type,
                     KmtTypeName(type), size, st);
    return st;
}

void Bridge::RegisterKmtExports() {
    auto reg = [this](const std::string& name, Body body) {
        Body b = Wrap(name, std::move(body));
        ex_.RegisterImport(name, [self = self_.lock(), b](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t r = b(e);
            if (e.GuestCallFailed()) return false;
            cpu.gpr[X64CpuState::RAX] = r;
            return true;
        });
    };
    auto log_once = [this](const std::string& fn, uint32_t st) {
        if (kmt_logged_.insert(fn).second)
            std::fprintf(stderr, "[x64 d3d12] %s: %u adaptador(es), LUID %08x:%08x, WDDM %u.%u -> 0x%08x\n",
                         fn.c_str(), KmtAdapter() ? 1u : 0u, static_cast<uint32_t>(dxgi::kAdapterLuid.HighPart),
                         dxgi::kAdapterLuid.LowPart, kWddmDriverVersion / 1000, kWddmDriverVersion % 1000 / 100, st);
    };
    // D3DKMTEnumAdapters2(D3DKMT_ENUMADAPTERS2*): NumAdapters (0), pAdapters (8)
    Body enum2 = [this, log_once](X64HybridExecutor& e) -> uint64_t {
        if (!e.Arg(0)) return kStatusInvalidParameter;
        const auto st = static_cast<uint32_t>(KmtEnumAdapters(e.Arg(0), e.Arg(0) + 8));
        log_once("D3DKMTEnumAdapters2", st);
        return st;
    };
    // D3DKMTEnumAdapters3(D3DKMT_ENUMADAPTERS3*): Filter (0), NumAdapters (8), pAdapters (16)
    Body enum3 = [this, log_once](X64HybridExecutor& e) -> uint64_t {
        if (!e.Arg(0)) return kStatusInvalidParameter;
        const auto st = static_cast<uint32_t>(KmtEnumAdapters(e.Arg(0) + 8, e.Arg(0) + 16));
        log_once("D3DKMTEnumAdapters3", st);
        return st;
    };
    Body query = [this](X64HybridExecutor& e) { return KmtQueryAdapterInfo(e.Arg(0)); };
    // D3DKMTOpenAdapterFromLuid(D3DKMT_OPENADAPTERFROMLUID*: LUID (0), hAdapter (8))
    Body open_luid = [this](X64HybridExecutor& e) -> uint64_t {
        const uint64_t p = e.Arg(0);
        if (!p || !KmtAdapter() || R32(p) != dxgi::kAdapterLuid.LowPart ||
            R32(p + 4) != static_cast<uint32_t>(dxgi::kAdapterLuid.HighPart))
            return kStatusInvalidParameter;
        W32(p + 8, kKmtAdapterHandle);
        return kStatusSuccess;
    };
    // D3DKMTCloseAdapter(D3DKMT_CLOSEADAPTER*: hAdapter): the one adapter handle never goes away.
    Body close = [this](X64HybridExecutor& e) -> uint64_t {
        return e.Arg(0) && R32(e.Arg(0)) == kKmtAdapterHandle ? kStatusSuccess : kStatusInvalidParameter;
    };
    const std::pair<const char*, Body*> fns[] = {{"EnumAdapters2", &enum2}, {"EnumAdapters3", &enum3},
                                                 {"QueryAdapterInfo", &query}, {"OpenAdapterFromLuid", &open_luid},
                                                 {"CloseAdapter", &close}};
    for (const auto& f : fns) {
        const std::string kmt = std::string("D3DKMT") + f.first;
        reg("gdi32.dll!" + kmt, *f.second);
        reg("win32u.dll!" + kmt, *f.second);
        reg("win32u.dll!NtGdiDdDDI" + std::string(f.first), *f.second);
    }
}

void Bridge::RegisterExports(const std::shared_ptr<Bridge>& self) {
    self_ = self;
    auto reg = [this, self](const std::string& name, Body body) {
        Body b = Wrap(name, std::move(body));
        ex_.RegisterImport(name, [self, b](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t r = b(e);
            if (e.GuestCallFailed()) return false;
            cpu.gpr[X64CpuState::RAX] = r;
            return true;
        });
    };
    // D3D12CreateDevice(pAdapter, MinimumFeatureLevel, riid, ppDevice)
    Body create_device = [this](X64HybridExecutor& e) {
        EnsureVtables();
        return CreateDevice(e.Arg(0), static_cast<uint32_t>(e.Arg(1)), e.Arg(2), e.Arg(3));
    };
    // D3D12GetDebugInterface(riid, ppvDebug): no debug layer exists (Graphics Tools missing).
    Body get_debug = [this](X64HybridExecutor& e) -> uint64_t {
        if (e.Arg(1)) W64(e.Arg(1), 0);
        return kDxgiSdkMissing;
    };
    for (const char* n : {"d3d12.dll!D3D12CreateDevice", "d3d12.dll!#101"}) reg(n, create_device);
    for (const char* n : {"d3d12.dll!D3D12GetDebugInterface", "d3d12.dll!#102"}) reg(n, get_debug);
    // DXGIGetDebugInterface(riid, ppDebug) (dxgidebug.dll, imported by AoMRT from dxgi.dll) and
    // DXGIGetDebugInterface1(Flags, riid, ppDebug): no DXGI debug layer either.
    for (const char* n : {"dxgi.dll!DXGIGetDebugInterface", "dxgidebug.dll!DXGIGetDebugInterface"}) reg(n, get_debug);
    reg("dxgi.dll!DXGIGetDebugInterface1", [this](X64HybridExecutor& e) -> uint64_t {
        if (e.Arg(2)) W64(e.Arg(2), 0);
        return kDxgiSdkMissing;
    });
    // D3D12SerializeRootSignature(pRootSignature, Version, ppBlob, ppErrorBlob)
    reg("d3d12.dll!D3D12SerializeRootSignature", [this](X64HybridExecutor& e) {
        return SerializeRootSig(e.Arg(0), static_cast<uint32_t>(e.Arg(1)), false, e.Arg(2), e.Arg(3));
    });
    // D3D12SerializeVersionedRootSignature(pRootSignature, ppBlob, ppErrorBlob)
    reg("d3d12.dll!D3D12SerializeVersionedRootSignature", [this](X64HybridExecutor& e) {
        return SerializeRootSig(e.Arg(0), 0, true, e.Arg(1), e.Arg(2));
    });
    // amd_ags_x64.dll (AoMRT imports agsInitialize and agsCheckDriverVersion right after CreateDXGIFactory): the GPU is
    // Apple's, there is no Radeon driver. agsInitialize(version, config, ppContext, pGpuInfo) leaves the context null and
    // reports AGS_NO_AMD_DRIVER_INSTALLED, the truthful answer on a machine without the AMD driver; pGpuInfo is untouched.
    reg("amd_ags_x64.dll!agsInitialize", [this](X64HybridExecutor& e) -> uint64_t {
        if (e.Arg(2)) W64(e.Arg(2), 0);
        return kAgsNoAmdDriver;
    });
    // agsCheckDriverVersion(radeonSoftwareVersionReported, radeonSoftwareVersionRequired): no Radeon version to compare.
    reg("amd_ags_x64.dll!agsCheckDriverVersion", [](X64HybridExecutor&) -> uint64_t { return kAgsVersionUndefined; });
    // GFSDK_Aftermath_Lib.x64.dll: NVIDIA GPU crash dump SDK; on Apple Silicon there is no NVIDIA driver, so every
    // call honestly reports GFSDK_Aftermath_Result_FAIL_Unsupported (0xBAD00004).
    constexpr uint32_t kAftermathFailUnsupported = 0xBAD00004u;
    for (const char* fn : {
             "GFSDK_Aftermath_Lib.x64.dll!GFSDK_Aftermath_DX12_Initialize",
             "GFSDK_Aftermath_Lib.x64.dll!GFSDK_Aftermath_EnableGpuCrashDumps",
             "GFSDK_Aftermath_Lib.x64.dll!GFSDK_Aftermath_DisableGpuCrashDumps",
             "GFSDK_Aftermath_Lib.x64.dll!GFSDK_Aftermath_GetShaderDebugInfoIdentifier",
             "GFSDK_Aftermath_Lib.x64.dll!GFSDK_Aftermath_GpuCrashDump_CreateDecoder",
             "GFSDK_Aftermath_Lib.x64.dll!GFSDK_Aftermath_GpuCrashDump_DestroyDecoder",
             "GFSDK_Aftermath_Lib.x64.dll!GFSDK_Aftermath_GpuCrashDump_GetBaseInfo",
             "GFSDK_Aftermath_Lib.x64.dll!GFSDK_Aftermath_GpuCrashDump_GetDescription",
             "GFSDK_Aftermath_Lib.x64.dll!GFSDK_Aftermath_GpuCrashDump_GetDescriptionSize",
         }) {
        reg(fn, [](X64HybridExecutor&) -> uint64_t { return kAftermathFailUnsupported; });
    }
    reg("dxgi.dll!CreateDXGIFactory", [this](X64HybridExecutor& e) { return CreateFactory(0, e.Arg(0), e.Arg(1)); });
    reg("dxgi.dll!CreateDXGIFactory1", [this](X64HybridExecutor& e) { return CreateFactory(0, e.Arg(0), e.Arg(1)); });
    reg("dxgi.dll!CreateDXGIFactory2", [this](X64HybridExecutor& e) {
        return CreateFactory(static_cast<uint32_t>(e.Arg(0)), e.Arg(1), e.Arg(2));
    });
    // d3dcompiler_47.dll!D3DCompile(pSrcData, SrcDataSize, pSourceName, pDefines, pInclude, pEntrypoint, pTarget,
    // Flags1, Flags2, ppCode, ppErrorMsgs) and D3DCompile2 (+ SecondaryDataFlags, pSecondaryData, SecondaryDataSize
    // before ppCode). Only with a DXC library: without one the import stays unsupported (the executor stops there).
    if (hlsl_->Available()) {
        reg("d3dcompiler_47.dll!D3DCompile", [this](X64HybridExecutor& e) { return D3DCompile(e, false); });
        reg("d3dcompiler_47.dll!D3DCompile2", [this](X64HybridExecutor& e) { return D3DCompile(e, true); });
    }
    RegisterKmtExports();
}

} // namespace

std::shared_ptr<X64D3d12Bridge> RegisterX64D3d12Bridge(X64HybridExecutor& ex, const X64D3d12BridgeConfig& config) {
    auto b = std::make_shared<Bridge>(ex, config);
    b->RegisterExports(b);
    return b;
}

} // namespace macky

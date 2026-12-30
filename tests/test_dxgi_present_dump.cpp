// Back buffer dump at Present (macky/dxgi/present_dump.hpp): format conversions, the env config,
// and a headless swap chain whose filled back buffer reaches the PNG writer asynchronously.
#include "macky/dxgi/dxgi_device.hpp"
#include "macky/dxgi/present_dump.hpp"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace macky;
using namespace macky::dxgi;

static void TestConvert() {
    std::vector<uint32_t> out;
    // BGRA8: bytes B G R A.
    const uint8_t bgra[4] = {0x10, 0x20, 0x30, 0x40};
    assert(ConvertToArgb(gpu::GpuFormat::BGRA8, bgra, 4, 1, 1, &out) && out[0] == 0x40302010u);
    // RGBA8_sRGB: stored bytes copied, channels swapped.
    const uint8_t rgba[4] = {0x30, 0x20, 0x10, 0x40};
    assert(ConvertToArgb(gpu::GpuFormat::RGBA8_sRGB, rgba, 4, 1, 1, &out) && out[0] == 0x40302010u);
    // RGB10A2: R = 1023 (low bits), G = 0, B = 512, A = 3.
    const uint32_t r10 = 1023u | (0u << 10) | (512u << 20) | (3u << 30);
    assert(ConvertToArgb(gpu::GpuFormat::RGB10A2Unorm, reinterpret_cast<const uint8_t*>(&r10), 4, 1, 1, &out));
    assert(out[0] == 0xFFFF0080u);
    assert(ConvertToArgb(gpu::GpuFormat::BGR10A2Unorm, reinterpret_cast<const uint8_t*>(&r10), 4, 1, 1, &out));
    assert(out[0] == 0xFF8000FFu);
    // RGBA16Float scRGB: 1.0, 0.5 (linear -> sRGB 188), 2.0 (clamped), alpha 1.0.
    const uint16_t h[4] = {0x3C00, 0x3800, 0x4000, 0x3C00};
    assert(ConvertToArgb(gpu::GpuFormat::RGBA16Float, reinterpret_cast<const uint8_t*>(h), 8, 1, 1, &out));
    assert(out[0] == 0xFFFFBCFFu);
    // Pitch wider than the row is honoured.
    const uint8_t two_rows[16] = {1, 2, 3, 4, 0, 0, 0, 0, 5, 6, 7, 8, 0, 0, 0, 0};
    assert(ConvertToArgb(gpu::GpuFormat::BGRA8, two_rows, 8, 1, 2, &out) && out[1] == 0x08070605u);
    // Without a conversion.
    assert(!ConvertToArgb(gpu::GpuFormat::BC1, bgra, 4, 1, 1, &out));
    assert(!ConvertToArgb(gpu::GpuFormat::D32Float, bgra, 4, 1, 1, &out));
}

static void TestConfig() {
    unsetenv("MACKY_DUMP_PRESENT_DIR");
    assert(!PresentDumpConfig::FromEnv().Enabled());
    setenv("MACKY_DUMP_PRESENT_DIR", "/tmp/x", 1);
    unsetenv("MACKY_DUMP_PRESENT_EVERY");
    unsetenv("MACKY_DUMP_PRESENT_LIST");
    PresentDumpConfig c = PresentDumpConfig::FromEnv();
    assert(c.Enabled() && c.every == 100 && c.Wants(200) && !c.Wants(150) && !c.Wants(0));
    setenv("MACKY_DUMP_PRESENT_LIST", "7, 3,2300", 1);
    c = PresentDumpConfig::FromEnv();
    assert(c.every == 0 && c.Wants(3) && c.Wants(7) && c.Wants(2300) && !c.Wants(100));
    setenv("MACKY_DUMP_PRESENT_EVERY", "50", 1);
    c = PresentDumpConfig::FromEnv();
    assert(c.every == 50 && c.Wants(3) && c.Wants(100) && !c.Wants(101));
    unsetenv("MACKY_DUMP_PRESENT_DIR");
    unsetenv("MACKY_DUMP_PRESENT_EVERY");
    unsetenv("MACKY_DUMP_PRESENT_LIST");
}

static void TestFlash() {
    FlashDetector d;
    std::string why;
    std::vector<uint32_t> scene, bright;
    for (uint32_t i = 0; i < 64; ++i) scene.push_back(0xFF000000u | (i * 3u) << 16 | (200u - i * 2u) << 8 | (i * 2u));
    for (uint32_t px : scene) bright.push_back(px + 0x050505u);
    const std::vector<uint32_t> fuchsia(64, 0xFFFF00FFu), black(64, 0xFF000000u);
    assert(!d.Check(scene, &why));   // nothing to compare with yet
    assert(!d.Check(bright, &why));  // ordinary play
    assert(d.Check(fuchsia, &why) && why.find("#ff00ff") != std::string::npos);
    assert(!d.Check(fuchsia, &why)); // reported once
    assert(d.Check(scene, &why));    // and the frame that comes back
    assert(!d.Check(scene, &why));
    FlashDetector loading;
    assert(!loading.Check(black, &why) && !loading.Check(black, &why));
}

static void TestSwapChain() {
    auto gpu = gpu::GpuDevice::Create();
    if (!gpu) {
        std::printf("present_dump: no Metal 4 GPU, GPU part skipped\n");
        return;
    }
    DxgiFactory factory(gpu.get());
    constexpr uint32_t kW = 64, kH = 32;
    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = kW;
    scd.Height = kH;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    std::unique_ptr<DxgiSwapChain> swap;
    assert(factory.CreateSwapChainForLayer(*gpu, nullptr, scd, &swap) == S_OK && swap);
    assert(!swap->Dumper());   // off without MACKY_DUMP_PRESENT_DIR

    char tmpl[] = "/tmp/macky_present_dump_XXXXXX";
    const std::string dir = std::string(mkdtemp(tmpl)) + "/out";
    std::mutex mu;
    std::map<uint64_t, std::vector<uint32_t>> got;
    PresentDumpConfig cfg;
    cfg.dir = dir;
    cfg.every = 2;
    cfg.sink = [&](uint64_t n, uint32_t w, uint32_t h, const uint32_t* px) {
        assert(w == kW && h == kH);
        std::lock_guard<std::mutex> lk(mu);
        got[n].assign(px, px + static_cast<size_t>(w) * h);
    };
    swap->EnableDump(cfg);
    assert(swap->Dumper());

    // Each frame fills the current back buffer with a colour that encodes the Present number.
    gpu::GpuBuffer* src = gpu->CreateBuffer(kW * 4 * kH, true);
    for (uint32_t frame = 1; frame <= 4; ++frame) {
        auto* p = static_cast<uint32_t*>(src->cpu);
        for (uint32_t i = 0; i < kW * kH; ++i) p[i] = 0xFF000000u | (frame << 16) | ((i % kW) << 8) | (i / kW);
        gpu::GpuCommandList* l = gpu->BeginCommandList();
        gpu::GpuTextureRegion r;
        r.w = kW;
        r.h = kH;
        l->CopyBufferToTexture(src->gpu_address, kW * 4, 0, swap->GetBuffer(swap->GetCurrentBackBufferIndex()), r);
        gpu->Wait(gpu->Submit(l));   // the source buffer is rewritten next frame
        assert(swap->Present(0, 0) == S_OK);
    }
    swap->Dumper()->Flush();
    assert(swap->Dumper()->Written() == 2);
    {
        std::lock_guard<std::mutex> lk(mu);
        assert(got.size() == 2 && got.count(2) && got.count(4));
        for (uint64_t n : {2ull, 4ull})
            for (uint32_t i = 0; i < kW * kH; ++i)
                assert(got[n][i] == (0xFF000000u | (static_cast<uint32_t>(n) << 16) | ((i % kW) << 8) | (i / kW)));
    }
    struct stat st{};
    assert(stat((dir + "/present_000002.png").c_str(), &st) == 0 && st.st_size > kW * kH * 3);
    assert(stat((dir + "/present_000004.png").c_str(), &st) == 0);
    assert(stat((dir + "/present_000003.png").c_str(), &st) != 0);
    swap->EnableDump({});
    assert(!swap->Dumper());
    unlink((dir + "/present_000002.png").c_str());
    unlink((dir + "/present_000004.png").c_str());
    rmdir(dir.c_str());
    rmdir(dir.substr(0, dir.size() - 4).c_str());
    gpu->Destroy(src);
    swap.reset();
}

int main() {
    TestConvert();
    TestConfig();
    TestFlash();
    TestSwapChain();
    std::printf("present_dump: OK\n");
    return 0;
}

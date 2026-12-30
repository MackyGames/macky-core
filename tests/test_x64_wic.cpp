// x64 shims: Windows Imaging Component through CoCreateInstance, driven like AoMRT_s.exe's image loader (0x1410d06b0):
// stream over guest memory -> decoder -> frame -> CopyPixels, format converter, scaler and pixel format info.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_com.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

using macky::X64HybridExecutor;
namespace com = macky::com;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kG1 = kData + 0x100, kG2 = kData + 0x200, kOut = kData + 0x300, kFile = kData + 0x1000,
                   kPx = kData + 0x4000;

// 2x2 RGBA with straight alpha (one pixel has alpha 0) and a gAMA chunk of 1.0: no colour management may touch it.
const std::vector<uint8_t> kRgba = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x02,
    0x00, 0x00, 0x00, 0x02, 0x08, 0x06, 0x00, 0x00, 0x00, 0x72, 0xB6, 0x0D, 0x24, 0x00, 0x00, 0x00, 0x04, 0x67, 0x41, 0x4D,
    0x41, 0x00, 0x01, 0x86, 0xA0, 0x31, 0xE8, 0x96, 0x5F, 0x00, 0x00, 0x00, 0x1A, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63,
    0xF8, 0xCF, 0xC0, 0xC0, 0xC5, 0xC8, 0xC4, 0xFC, 0x9F, 0x81, 0x4B, 0x44, 0x8E, 0xE1, 0x44, 0x8A, 0x51, 0x03, 0x00, 0x22,
    0x89, 0x04, 0x29, 0x18, 0xC3, 0x6F, 0x1A, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};
// 2x1 RGB
const std::vector<uint8_t> kRgb = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x02,
    0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00, 0x7B, 0x40, 0xE8, 0xDD, 0x00, 0x00, 0x00, 0x0F, 0x49, 0x44, 0x41,
    0x54, 0x78, 0x9C, 0x63, 0xE0, 0xE4, 0x60, 0xB7, 0x31, 0xD2, 0x00, 0x00, 0x01, 0xC1, 0x00, 0xAF, 0xB2, 0x2E, 0xC9, 0xBD,
    0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};
// 4x2 grey
const std::vector<uint8_t> kGray = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x04,
    0x00, 0x00, 0x00, 0x02, 0x08, 0x00, 0x00, 0x00, 0x00, 0x5A, 0xC3, 0x22, 0xBF, 0x00, 0x00, 0x00, 0x12, 0x49, 0x44, 0x41,
    0x54, 0x78, 0x9C, 0x63, 0x60, 0xE0, 0x12, 0x91, 0x63, 0xD0, 0x30, 0xB2, 0x71, 0x03, 0x00, 0x03, 0x8E, 0x01, 0x19, 0x31,
    0x4D, 0xDE, 0xAE, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};

struct Guest {
    X64HybridExecutor ex;
    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == macky::X64StopReason::Returned);
    }
    uint32_t C(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("api-ms-win-core-com-l1-1-0.dll", fn), a);
        assert(!ex.GuestCallFailed());
        return static_cast<uint32_t>(r);
    }
    uint32_t M(uint64_t obj, int slot, std::vector<uint64_t> a = {}) { // obj->vtable[slot](obj, a...)
        a.resize(6);
        const uint64_t r = ex.CallGuest(R64(R64(obj) + 8 * static_cast<uint64_t>(slot)), {obj, a[0], a[1], a[2], a[3], a[4], a[5]});
        assert(!ex.GuestCallFailed());
        return static_cast<uint32_t>(r);
    }
    uint64_t R64(uint64_t va) { uint64_t v = ~0ull; ex.ReadU64(va, v); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    void Put(uint64_t va, const char16_t* s) {
        com::Guid g{};
        assert(com::ParseGuid(s, g));
        ex.WriteMem(va, g.data(), 16);
    }
    bool Is(uint64_t va, const char16_t* s) {
        com::Guid g{}, h{};
        assert(com::ParseGuid(s, g));
        ex.ReadMem(va, h.data(), 16);
        return g == h;
    }
    std::vector<uint8_t> Px(size_t n) {
        std::vector<uint8_t> v(n);
        ex.ReadMem(kPx, v.data(), n);
        return v;
    }
};

using V = std::vector<uint8_t>;
constexpr const char16_t *kBGRA = u"{6FDDC324-4E03-4BFE-B185-3D77768DC90F}", *kBGR24 = u"{6FDDC324-4E03-4BFE-B185-3D77768DC90C}",
                         *kGray8 = u"{6FDDC324-4E03-4BFE-B185-3D77768DC908}", *kRGBA = u"{F5C7AD2D-6A8D-43DD-A7A8-A29935261AE9}";
enum { Release = 2, FromStream = 4, ComponentInfo = 6, NewConverter = 10, NewScaler = 11, NewStream = 14, FromMemory = 16, GetFrame = 13,
       GetSize = 3, GetPixelFormat = 4, CopyPixels = 7, Initialize = 8 };

} // namespace

int main() {
    Guest g;
    assert(g.C("CoInitializeEx", {0, 0}) == 0);
    g.Put(kG1, u"{317D06E8-5F24-433D-BDF7-79CE68D8ABC2}"); // CLSID_WICImagingFactory2
    g.Put(kG2, u"{EC5EC8A9-C395-4314-9C77-54D7A935FF70}"); // IID_IWICImagingFactory
    assert(g.C("CoCreateInstance", {kG1, 0, 1, kG2, kOut}) == 0);
    const uint64_t fac = g.R64(kOut);
    assert(fac);

    auto decode = [&](const V& file, uint32_t* hr = nullptr) -> uint64_t { // the frame, or 0 and the HRESULT
        g.ex.WriteMem(kFile, file.data(), file.size());
        assert(g.M(fac, NewStream, {kOut}) == 0);
        const uint64_t s = g.R64(kOut);
        assert(g.M(fac, FromStream, {s, 0, 0, kOut}) == 0x88982F0C); // WINCODEC_ERR_NOTINITIALIZED
        assert(g.M(s, FromMemory, {kFile, file.size()}) == 0);
        uint32_t r = g.M(fac, FromStream, {s, 0, 0, kOut});
        uint64_t frame = 0;
        if (!r) {
            const uint64_t d = g.R64(kOut);
            assert(g.M(d, 12, {kOut}) == 0 && g.R32(kOut) == 1); // GetFrameCount
            assert(g.M(d, GetFrame, {1, kOut}) == 0x88982F62); // WINCODEC_ERR_FRAMEMISSING
            r = g.M(d, GetFrame, {0, kOut});
            frame = r ? 0 : g.R64(kOut);
            assert(g.M(d, Release) == 0);
        } else assert(g.R64(kOut) == 0);
        assert(g.M(s, Release) == 0);
        if (hr) *hr = r;
        return frame;
    };

    // RGBA PNG: 32bppBGRA, straight alpha, byte exact
    uint64_t f = decode(kRgba);
    assert(f && g.M(f, GetSize, {kOut, kOut + 4}) == 0 && g.R32(kOut) == 2 && g.R32(kOut + 4) == 2);
    assert(g.M(f, GetPixelFormat, {kOut}) == 0 && g.Is(kOut, kBGRA));
    assert(g.M(f, CopyPixels, {0, 8, 16, kPx}) == 0);
    assert(g.Px(16) == (V{0, 0, 255, 10, 3, 2, 1, 255, 30, 20, 10, 0, 50, 100, 200, 128}));
    assert(g.M(f, CopyPixels, {0, 7, 16, kPx}) == 0x80070057);
    assert(g.M(f, CopyPixels, {0, 8, 15, kPx}) == 0x88982F8C); // WINCODEC_ERR_INSUFFICIENTBUFFER
    const int32_t rect[4] = {1, 1, 1, 1}, outside[4] = {1, 1, 2, 1};
    g.ex.WriteMem(kG1, rect, 16);
    assert(g.M(f, CopyPixels, {kG1, 4, 4, kPx}) == 0 && g.Px(4) == (V{50, 100, 200, 128}));
    g.ex.WriteMem(kG1, outside, 16);
    assert(g.M(f, CopyPixels, {kG1, 8, 8, kPx}) == 0x80070057);

    // converter: not usable before Initialize, then RGBA order; a pair that is not modelled is refused
    assert(g.M(fac, NewConverter, {kOut}) == 0);
    uint64_t c = g.R64(kOut);
    assert(g.M(c, CopyPixels, {0, 8, 16, kPx}) == 0x88982F0C);
    g.Put(kG1, u"{6FDDC324-4E03-4BFE-B185-3D77768DC919}"); // 128bppRGBAFloat
    assert(g.M(c, Initialize, {f, kG1, 8, 0, 0, 0}) == 0x88982F80);
    g.Put(kG1, kRGBA);
    assert(g.M(c, Initialize, {f, kG1, 8, 0, 0, 0}) == 0);
    assert(g.M(f, Release) == 0); // the converter keeps its pixels
    assert(g.M(c, GetPixelFormat, {kOut}) == 0 && g.Is(kOut, kRGBA));
    assert(g.M(c, CopyPixels, {0, 8, 16, kPx}) == 0);
    assert(g.Px(16) == (V{255, 0, 0, 10, 1, 2, 3, 255, 10, 20, 30, 0, 200, 100, 50, 128}));
    assert(g.M(c, Release) == 0);

    // RGB PNG: 24bppBGR; converting adds opaque alpha
    f = decode(kRgb);
    assert(f && g.M(f, GetPixelFormat, {kOut}) == 0 && g.Is(kOut, kBGR24));
    assert(g.M(fac, NewConverter, {kOut}) == 0);
    c = g.R64(kOut);
    assert(g.M(c, Initialize, {f, kG1, 0, 0, 0, 0}) == 0 && g.M(c, CopyPixels, {0, 8, 8, kPx}) == 0);
    assert(g.Px(8) == (V{9, 8, 7, 255, 60, 50, 40, 255}));

    // grey PNG halved with Fant: each pixel is the mean of its 2x2 block
    f = decode(kGray);
    assert(f && g.M(f, GetPixelFormat, {kOut}) == 0 && g.Is(kOut, kGray8));
    assert(g.M(fac, NewScaler, {kOut}) == 0);
    const uint64_t s = g.R64(kOut);
    assert(g.M(s, Initialize, {f, 2, 1, 2}) == 0x80004001); // cubic: not modelled
    assert(g.M(s, Initialize, {f, 2, 1, 3}) == 0);
    assert(g.M(s, GetSize, {kOut, kOut + 4}) == 0 && g.R32(kOut) == 2 && g.R32(kOut + 4) == 1);
    assert(g.M(s, CopyPixels, {0, 2, 2, kPx}) == 0 && g.Px(2) == (V{25, 45}));

    // pixel format info
    assert(g.M(fac, ComponentInfo, {kG1, kOut}) == 0);
    const uint64_t info = g.R64(kOut);
    assert(g.M(info, 3, {kOut}) == 0 && g.R32(kOut) == 0x20); // WICPixelFormat
    g.Put(kG2, u"{E8EDA601-3D48-431A-AB44-69059BE88BBE}");
    assert(g.M(info, 0, {kG2, kOut}) == 0 && g.R64(kOut) == info);
    assert(g.M(info, 13, {kOut}) == 0 && g.R32(kOut) == 32);
    assert(g.M(info, Release) == 1 && g.M(info, Release) == 0);

    // DDS, the codec Windows 8.1 added. AoM's loader (0x1410c5e10) compares what follows the header with 0x94, so a DX10 file with
    // less than 148 bytes of blocks loses its format and reaches WIC: its transparent default portrait is a 4x4 BC3.
    auto dds = [](uint32_t w, uint32_t h, uint32_t mips, const char* cc, uint32_t dxgi, uint32_t alpha_mode, const V& blocks) {
        V d(dxgi ? 148 : 128);
        auto put = [&](size_t at, uint32_t v) { for (int k = 0; k < 4; ++k) d[at + size_t(k)] = uint8_t(v >> 8 * k); };
        put(0, 0x20534444); put(4, 124); put(8, 0x1007); put(12, h); put(16, w); put(28, mips); put(76, 32); put(80, 4); put(108, 0x1000);
        for (int k = 0; k < 4; ++k) d[84 + size_t(k)] = uint8_t(cc[k]);
        if (dxgi) { put(128, dxgi); put(132, 3); put(140, 1); put(144, alpha_mode); }
        d.insert(d.end(), blocks.begin(), blocks.end());
        return d;
    };
    f = decode(dds(4, 4, 1, "DX10", 77, 0, {0x00, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
    assert(f && g.M(f, GetSize, {kOut, kOut + 4}) == 0 && g.R32(kOut) == 4 && g.R32(kOut + 4) == 4);
    assert(g.M(f, GetPixelFormat, {kOut}) == 0 && g.Is(kOut, kBGRA));
    assert(g.M(f, CopyPixels, {0, 16, 64, kPx}) == 0 && g.Px(64) == V(64, 0));
    // BC3: alpha 255..0 in 8 steps, texels 0..3 use alpha codes 0..3 and colours 0..3 (red, blue, 2/3 red, 1/3 red)
    f = decode(dds(4, 4, 1, "DXT5", 0, 0, {0xFF, 0x00, 0x88, 0x06, 0, 0, 0, 0, 0x00, 0xF8, 0x1F, 0x00, 0xE4, 0, 0, 0}));
    assert(f && g.M(f, GetPixelFormat, {kOut}) == 0 && g.Is(kOut, kBGRA) && g.M(f, CopyPixels, {0, 16, 64, kPx}) == 0);
    assert(g.Px(20) == (V{0, 0, 255, 255, 255, 0, 0, 0, 85, 0, 170, 218, 170, 0, 85, 182, 0, 0, 255, 255}));
    // BC2: 4-bit alpha; DXT2 is premultiplied and the converter undoes it
    f = decode(dds(4, 4, 1, "DXT2", 0, 0, {0xF8, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x78, 0x00, 0x78, 0, 0, 0, 0}));
    assert(f && g.M(f, GetPixelFormat, {kOut}) == 0 && g.Is(kOut, u"{6FDDC324-4E03-4BFE-B185-3D77768DC910}"));
    assert(g.M(f, CopyPixels, {0, 16, 64, kPx}) == 0 && g.Px(12) == (V{0, 0, 123, 136, 0, 0, 123, 255, 0, 0, 123, 0}));
    assert(g.M(fac, NewConverter, {kOut}) == 0);
    c = g.R64(kOut);
    assert(g.M(c, Initialize, {f, kG1, 8, 0, 0, 0}) == 0 && g.M(c, CopyPixels, {0, 16, 64, kPx}) == 0);
    assert(g.Px(12) == (V{231, 0, 0, 136, 123, 0, 0, 255, 0, 0, 0, 0}));
    // BC1 with c0 <= c1: the middle colour and transparent black
    f = decode(dds(4, 4, 1, "DX10", 71, 1, {0x00, 0x00, 0xFF, 0xFF, 0xE4, 0, 0, 0}));
    assert(f && g.M(f, CopyPixels, {0, 16, 64, kPx}) == 0);
    assert(g.Px(16) == (V{0, 0, 0, 255, 255, 255, 255, 255, 127, 127, 127, 255, 0, 0, 0, 0}));
    uint32_t bad = 0;
    assert(!decode(dds(4, 4, 1, "DX10", 77, 0, V(15, 0)), &bad) && bad == 0x88982F60); // cut short: WINCODEC_ERR_BADIMAGE
    assert(!decode(dds(4, 4, 1, "DX10", 98, 0, V(16, 0)), &bad) && bad == 0x88982F80); // BC7: not a format of the codec

    // not an image
    uint32_t hr = 0;
    assert(!decode(V(64, 0x41), &hr) && hr == 0x88982F50); // WINCODEC_ERR_COMPONENTNOTFOUND
    std::puts("x64_wic ok");
    return 0;
}

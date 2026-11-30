// DirectDraw GPU presenter on a real Metal device (headless): P8 + palette animation without
// re-upload, 16-bit 565/555 and 32-bit mask decoding, colour key, zero-copy vs copy upload,
// and the three scaling modes. Pixels are compared exactly unless stated otherwise.
#undef NDEBUG
#include "macky/ddraw_presenter.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

using macky::ddraw::DDrawPresenter;
using macky::ddraw::ScalingMode;

constexpr uint32_t Rgb(uint32_t r, uint32_t g, uint32_t b) { return r | (g << 8) | (b << 16) | 0xFF000000u; }
constexpr uint32_t kBlack = Rgb(0, 0, 0);

// PALETTEENTRY: peRed byte 0, peGreen byte 1, peBlue byte 2, peFlags byte 3.
constexpr uint32_t Pal(uint32_t r, uint32_t g, uint32_t b) { return r | (g << 8) | (b << 16); }

uint32_t At(const std::vector<uint32_t>& img, uint32_t w, uint32_t x, uint32_t y) { return img[y * w + x]; }

void ExpectPixel(const std::vector<uint32_t>& img, uint32_t w, uint32_t x, uint32_t y, uint32_t want) {
    const uint32_t got = At(img, w, x, y);
    if (got != want) {
        std::cerr << "pixel (" << x << "," << y << "): got 0x" << std::hex << got << " want 0x" << want << std::dec << "\n";
    }
    assert(got == want);
}

uint8_t Channel(uint32_t px, int i) { return static_cast<uint8_t>(px >> (8 * i)); }

// Exact expansion c / (2^bits - 1) rounded to 8 bits, as the shader + unorm store do.
uint32_t Expand(uint32_t c, uint32_t maxv) { return static_cast<uint32_t>(std::lround(c * 255.0 / maxv)); }

void TestP8AndPaletteAnimation(DDrawPresenter& p) {
    // 4x4 with index = x; pitch padded to catch stride bugs.
    const uint32_t w = 4, h = 4, pitch = 8;
    std::vector<uint8_t> surf(pitch * h, 0xEE);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) surf[y * pitch + x] = static_cast<uint8_t>(x);

    uint32_t pal[256] = {};
    pal[0] = Pal(255, 0, 0);
    pal[1] = Pal(0, 255, 0);
    pal[2] = Pal(0, 0, 255);
    pal[3] = Pal(17, 34, 51) | 0x04000000u; // peFlags (PC_NOCOLLAPSE) must be ignored
    p.SetColorKey(false, 0, 0);
    p.SetPalette(pal);
    assert(p.UploadOrBindSurface(surf.data(), w, h, pitch, 8, 0, 0, 0));

    std::vector<uint32_t> out;
    assert(p.PresentToTexture(w, h, ScalingMode::Nearest, out));
    const uint32_t want1[4] = {Rgb(255, 0, 0), Rgb(0, 255, 0), Rgb(0, 0, 255), Rgb(17, 34, 51)};
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) ExpectPixel(out, w, x, y, want1[x]);

    // SetEntries: only the palette changes, the surface is not uploaded again.
    const uint64_t uploads = p.Stats().copy_uploads + p.Stats().zero_copy_binds;
    pal[0] = Pal(1, 2, 3);
    pal[1] = Pal(200, 100, 50);
    pal[2] = Pal(255, 255, 255);
    pal[3] = Pal(0, 0, 0);
    p.SetPalette(pal);
    assert(p.PresentToTexture(w, h, ScalingMode::Nearest, out));
    assert(p.Stats().copy_uploads + p.Stats().zero_copy_binds == uploads);
    const uint32_t want2[4] = {Rgb(1, 2, 3), Rgb(200, 100, 50), Rgb(255, 255, 255), Rgb(0, 0, 0)};
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) ExpectPixel(out, w, x, y, want2[x]);

    // Source colour key on index 2: those pixels keep the black clear colour.
    p.SetColorKey(true, 2, 2);
    assert(p.PresentToTexture(w, h, ScalingMode::Nearest, out));
    for (uint32_t y = 0; y < h; ++y) {
        ExpectPixel(out, w, 1, y, Rgb(200, 100, 50));
        ExpectPixel(out, w, 2, y, kBlack);
    }
    p.SetColorKey(false, 0, 0);
    std::cout << "  P8 + palette animation + colour key OK\n";
}

void Test16Bit(DDrawPresenter& p) {
    // RGB565
    {
        const uint16_t px[5] = {0xF800, 0x07E0, 0x001F, 0xFFFF, static_cast<uint16_t>((10u << 11) | (40u << 5) | 20u)};
        assert(p.UploadOrBindSurface(px, 5, 1, sizeof(px), 16, 0xF800, 0x07E0, 0x001F));
        std::vector<uint32_t> out;
        assert(p.PresentToTexture(5, 1, ScalingMode::Nearest, out));
        ExpectPixel(out, 5, 0, 0, Rgb(255, 0, 0));
        ExpectPixel(out, 5, 1, 0, Rgb(0, 255, 0));
        ExpectPixel(out, 5, 2, 0, Rgb(0, 0, 255));
        ExpectPixel(out, 5, 3, 0, Rgb(255, 255, 255));
        ExpectPixel(out, 5, 4, 0, Rgb(Expand(10, 31), Expand(40, 63), Expand(20, 31)));
    }
    // RGB555 (bit 15 unused: must not leak into red)
    {
        const uint16_t px[5] = {0x7C00, 0x03E0, 0x001F, 0xFC00, static_cast<uint16_t>((7u << 10) | (19u << 5) | 28u)};
        assert(p.UploadOrBindSurface(px, 5, 1, sizeof(px), 16, 0x7C00, 0x03E0, 0x001F));
        std::vector<uint32_t> out;
        assert(p.PresentToTexture(5, 1, ScalingMode::Nearest, out));
        ExpectPixel(out, 5, 0, 0, Rgb(255, 0, 0));
        ExpectPixel(out, 5, 1, 0, Rgb(0, 255, 0));
        ExpectPixel(out, 5, 2, 0, Rgb(0, 0, 255));
        ExpectPixel(out, 5, 3, 0, Rgb(255, 0, 0));
        ExpectPixel(out, 5, 4, 0, Rgb(Expand(7, 31), Expand(19, 31), Expand(28, 31)));
    }
    // Arbitrary masks (4-4-4 in the low 12 bits)
    {
        const uint16_t px[1] = {0x0F84};
        assert(p.UploadOrBindSurface(px, 1, 1, 2, 16, 0x0F00, 0x00F0, 0x000F));
        std::vector<uint32_t> out;
        assert(p.PresentToTexture(1, 1, ScalingMode::Nearest, out));
        ExpectPixel(out, 1, 0, 0, Rgb(255, Expand(8, 15), Expand(4, 15)));
    }
    // Surface without masks is refused instead of guessed.
    const uint16_t one = 0;
    assert(!p.UploadOrBindSurface(&one, 1, 1, 2, 16, 0, 0, 0));
    std::cout << "  16-bit 565 / 555 / arbitrary masks OK\n";
}

void Test32Bit(DDrawPresenter& p) {
    // X8R8G8B8: B, G, R, X in memory (BGRA). The X byte holds garbage on purpose.
    const uint8_t bgra[3 * 4] = {30, 20, 10, 0x99, 0, 0, 255, 0x00, 200, 128, 7, 0xFF};
    assert(p.UploadOrBindSurface(bgra, 3, 1, sizeof(bgra), 32, 0x00FF0000, 0x0000FF00, 0x000000FF));
    std::vector<uint32_t> out;
    assert(p.PresentToTexture(3, 1, ScalingMode::Nearest, out));
    ExpectPixel(out, 3, 0, 0, Rgb(10, 20, 30));
    ExpectPixel(out, 3, 1, 0, Rgb(255, 0, 0));
    ExpectPixel(out, 3, 2, 0, Rgb(7, 128, 200));

    // X8B8G8R8: R, G, B, X in memory (RGBA).
    const uint8_t rgba[4] = {10, 20, 30, 0};
    assert(p.UploadOrBindSurface(rgba, 1, 1, 4, 32, 0x000000FF, 0x0000FF00, 0x00FF0000));
    assert(p.PresentToTexture(1, 1, ScalingMode::Nearest, out));
    ExpectPixel(out, 1, 0, 0, Rgb(10, 20, 30));

    // R8G8B8 24-bit (B, G, R in memory).
    const uint8_t bgr[6] = {3, 2, 1, 250, 251, 252};
    assert(p.UploadOrBindSurface(bgr, 2, 1, 6, 24, 0xFF0000, 0x00FF00, 0x0000FF));
    assert(p.PresentToTexture(2, 1, ScalingMode::Nearest, out));
    ExpectPixel(out, 2, 0, 0, Rgb(1, 2, 3));
    ExpectPixel(out, 2, 1, 0, Rgb(252, 251, 250));
    std::cout << "  32-bit BGRA / RGBA and 24-bit OK\n";
}

void TestUploadPaths(DDrawPresenter& p) {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    // Page-aligned pointer and size: wrapped, not copied. 128 x (page/128) P8.
    const uint32_t w = 128, h = static_cast<uint32_t>(page / 128);
    void* mem = nullptr;
    assert(posix_memalign(&mem, page, page) == 0);
    auto* bytes = static_cast<uint8_t*>(mem);
    std::memset(bytes, 1, page);
    uint32_t pal[256] = {};
    pal[1] = Pal(10, 20, 30);
    pal[2] = Pal(40, 50, 60);
    p.SetPalette(pal);

    const uint64_t copies = p.Stats().copy_uploads;
    assert(p.UploadOrBindSurface(bytes, w, h, w, 8, 0, 0, 0));
    assert(p.LastUploadWasZeroCopy());
    assert(p.Stats().copy_uploads == copies);
    std::vector<uint32_t> out;
    assert(p.PresentToTexture(w, h, ScalingMode::Nearest, out));
    ExpectPixel(out, w, 5, 5, Rgb(10, 20, 30));
    // The GPU reads guest memory itself: a write without a new upload is visible.
    bytes[5 * w + 5] = 2;
    assert(p.PresentToTexture(w, h, ScalingMode::Nearest, out));
    ExpectPixel(out, w, 5, 5, Rgb(40, 50, 60));
    ExpectPixel(out, w, 6, 5, Rgb(10, 20, 30));

    // Misaligned pointer: one copy into the staging buffer, reused while the size holds.
    std::vector<uint8_t> unaligned(page + 1, 2);
    assert(p.UploadOrBindSurface(unaligned.data() + 1, w, h, w, 8, 0, 0, 0));
    assert(!p.LastUploadWasZeroCopy());
    const uint64_t allocs = p.Stats().staging_allocations;
    unaligned[1 + 3 * w + 7] = 1;
    assert(p.UploadOrBindSurface(unaligned.data() + 1, w, h, w, 8, 0, 0, 0));
    assert(p.Stats().staging_allocations == allocs);
    assert(p.PresentToTexture(w, h, ScalingMode::Nearest, out));
    ExpectPixel(out, w, 7, 3, Rgb(10, 20, 30));
    ExpectPixel(out, w, 8, 3, Rgb(40, 50, 60));

    // The wrapper stays cached after a copied upload: detach before freeing the memory.
    const uint8_t tiny = 0;
    assert(p.UploadOrBindSurface(&tiny, 1, 1, 1, 8, 0, 0, 0));
    p.DetachSurface();
    std::free(mem);
    std::cout << "  zero-copy bind + copy path without reallocation OK\n";
}

// Flip() double buffer: front and back alternate between two 16 KB aligned blocks. After the
// first bind of each, every Flip reuses its cached bytesNoCopy MTLBuffer (0 misses).
void TestFlipDoubleBufferCache(DDrawPresenter& p) {
    constexpr size_t kAlign = 16384;
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    assert(kAlign % page == 0); // 16 KB pages on Apple Silicon, 4 KB on Intel: both zero copy
    const uint32_t w = 128, h = static_cast<uint32_t>(kAlign / w);
    void* mem[2] = {nullptr, nullptr};
    for (int i = 0; i < 2; ++i) {
        assert(posix_memalign(&mem[i], kAlign, kAlign) == 0);
        std::memset(mem[i], i + 1, kAlign); // buffer 0 = index 1, buffer 1 = index 2
    }
    uint32_t pal[256] = {};
    pal[1] = Pal(11, 22, 33);
    pal[2] = Pal(44, 55, 66);
    pal[3] = Pal(77, 88, 99);
    p.SetPalette(pal);
    p.DetachSurface(); // start from an empty cache
    assert(!p.HasBoundSurface());

    const uint64_t misses0 = p.ZeroCopyCacheMissCount();
    std::vector<uint32_t> out;
    for (int flip = 0; flip < 2; ++flip) {
        assert(p.UploadOrBindSurface(mem[flip], w, h, w, 8, 0, 0, 0));
        assert(p.LastUploadWasZeroCopy());
    }
    assert(p.ZeroCopyCacheMissCount() == misses0 + 2);
    const uint64_t misses_warm = p.ZeroCopyCacheMissCount();
    for (int flip = 0; flip < 10; ++flip) {
        const int i = flip & 1;
        // The game draws into the back buffer before flipping it to the front.
        static_cast<uint8_t*>(mem[i])[3 * w + 4] = static_cast<uint8_t>(flip % 3 + 1);
        assert(p.UploadOrBindSurface(mem[i], w, h, w, 8, 0, 0, 0));
        assert(p.LastUploadWasZeroCopy());
        assert(p.PresentToTexture(w, h, ScalingMode::Nearest, out));
        ExpectPixel(out, w, 0, 0, i == 0 ? Rgb(11, 22, 33) : Rgb(44, 55, 66));
        const uint32_t want[4] = {0, Rgb(11, 22, 33), Rgb(44, 55, 66), Rgb(77, 88, 99)};
        ExpectPixel(out, w, 4, 3, want[flip % 3 + 1]);
    }
    if (p.ZeroCopyCacheMissCount() != misses_warm) {
        std::cerr << "flip cache misses: " << p.ZeroCopyCacheMissCount() - misses_warm << " (want 0)\n";
    }
    assert(p.ZeroCopyCacheMissCount() == misses_warm);
    assert(p.Stats().zero_copy_cache_misses == misses_warm);

    // LRU: 3 more distinct blocks evict the oldest; going back to it is a miss again.
    void* extra[3] = {nullptr, nullptr, nullptr};
    for (void*& m : extra) {
        assert(posix_memalign(&m, kAlign, kAlign) == 0);
        std::memset(m, 3, kAlign);
        assert(p.UploadOrBindSurface(m, w, h, w, 8, 0, 0, 0));
    }
    assert(p.ZeroCopyCacheMissCount() == misses_warm + 3);
    assert(p.UploadOrBindSurface(mem[1], w, h, w, 8, 0, 0, 0)); // last used by the loop: still cached
    assert(p.ZeroCopyCacheMissCount() == misses_warm + 3);
    assert(p.UploadOrBindSurface(mem[0], w, h, w, 8, 0, 0, 0)); // evicted
    assert(p.ZeroCopyCacheMissCount() == misses_warm + 4);

    // DetachSurface: no surface, presents refuse, the cache is empty (rebinding misses again).
    const uint64_t detaches = p.Stats().detaches;
    p.DetachSurface();
    assert(p.Stats().detaches == detaches + 1);
    assert(!p.HasBoundSurface() && !p.LastUploadWasZeroCopy());
    assert(!p.PresentToTexture(w, h, ScalingMode::Nearest, out));
    for (void* m : extra) std::free(m);
    assert(p.UploadOrBindSurface(mem[1], w, h, w, 8, 0, 0, 0));
    assert(p.ZeroCopyCacheMissCount() == misses_warm + 5);
    assert(p.PresentToTexture(w, h, ScalingMode::Nearest, out));
    ExpectPixel(out, w, 0, 0, Rgb(44, 55, 66));
    p.DetachSurface();
    std::free(mem[0]);
    std::free(mem[1]);
    std::cout << "  Flip double buffer: 2 wrappers, 0 cache misses over 10 flips; LRU + DetachSurface OK\n";
}

void TestScaling(DDrawPresenter& p) {
    // 2x2 P8: A B / C D
    const uint8_t surf[4] = {0, 1, 2, 3};
    uint32_t pal[256] = {};
    pal[0] = Pal(255, 0, 0);
    pal[1] = Pal(0, 255, 0);
    pal[2] = Pal(0, 0, 255);
    pal[3] = Pal(255, 255, 0);
    const uint32_t A = Rgb(255, 0, 0), B = Rgb(0, 255, 0), C = Rgb(0, 0, 255), D = Rgb(255, 255, 0);
    p.SetPalette(pal);
    assert(p.UploadOrBindSurface(surf, 2, 2, 2, 8, 0, 0, 0));
    std::vector<uint32_t> out;

    // Nearest stretches 2x2 onto 8x4: 4x2 blocks, no letterbox.
    assert(p.PresentToTexture(8, 4, ScalingMode::Nearest, out));
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 8; ++x) ExpectPixel(out, 8, x, y, (y < 2) ? (x < 4 ? A : B) : (x < 4 ? C : D));

    // Integer: factor min(8/2, 4/2) = 2 -> 4x4 image centred, columns 0-1 and 6-7 black.
    assert(p.PresentToTexture(8, 4, ScalingMode::Integer, out));
    for (uint32_t y = 0; y < 4; ++y) {
        for (uint32_t x = 0; x < 8; ++x) {
            uint32_t want = kBlack;
            if (x >= 2 && x < 6) want = (y < 2) ? (x < 4 ? A : B) : (x < 4 ? C : D);
            ExpectPixel(out, 8, x, y, want);
        }
    }
    // Integer with odd leftovers: 9x5 -> factor 2, origin (2, 0) (floor of 5/2 and 1/2).
    assert(p.PresentToTexture(9, 5, ScalingMode::Integer, out));
    ExpectPixel(out, 9, 1, 0, kBlack);
    ExpectPixel(out, 9, 2, 0, A);
    ExpectPixel(out, 9, 5, 3, D);
    ExpectPixel(out, 9, 6, 0, kBlack);
    ExpectPixel(out, 9, 3, 4, kBlack);

    // Bilinear on a black/white ramp 2x1 -> 4x1: u = -0.25, 0.25, 0.75, 1.25 (clamped).
    uint32_t gray[256] = {};
    gray[0] = Pal(0, 0, 0);
    gray[1] = Pal(255, 255, 255);
    p.SetPalette(gray);
    const uint8_t ramp[2] = {0, 1};
    assert(p.UploadOrBindSurface(ramp, 2, 1, 2, 8, 0, 0, 0));
    assert(p.PresentToTexture(4, 1, ScalingMode::Bilinear, out));
    const int want_bl[4] = {0, 64, 191, 255};
    for (uint32_t x = 0; x < 4; ++x) {
        for (int c = 0; c < 3; ++c) {
            const int got = Channel(out[x], c);
            if (std::abs(got - want_bl[x]) > 1) std::cerr << "bilinear x=" << x << " got " << got << "\n";
            assert(std::abs(got - want_bl[x]) <= 1);
        }
        assert(Channel(out[x], 3) == 255);
    }
    // The same frame with Nearest has hard edges, so Bilinear really filtered.
    assert(p.PresentToTexture(4, 1, ScalingMode::Nearest, out));
    ExpectPixel(out, 4, 0, 0, kBlack);
    ExpectPixel(out, 4, 1, 0, kBlack);
    ExpectPixel(out, 4, 2, 0, Rgb(255, 255, 255));
    ExpectPixel(out, 4, 3, 0, Rgb(255, 255, 255));

    // Bilinear decodes before filtering: 565 red/blue halfway mixes to purple, not mask garbage.
    const uint16_t rb[2] = {0xF800, 0x001F};
    assert(p.UploadOrBindSurface(rb, 2, 1, 4, 16, 0xF800, 0x07E0, 0x001F));
    assert(p.PresentToTexture(4, 1, ScalingMode::Bilinear, out));
    assert(std::abs(Channel(out[1], 0) - 191) <= 1 && Channel(out[1], 1) == 0 && std::abs(Channel(out[1], 2) - 64) <= 1);
    std::cout << "  Nearest / Integer letterbox / Bilinear OK\n";
}

void TestEmbeddedSourceMatchesFile() {
    std::string here = __FILE__;
    const std::string path = here.substr(0, here.find_last_of('/')) + "/../src/render_core/shaders/ddraw_present.metal";
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::cout << "  (skip) shader source not found at " << path << "\n";
        return;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    assert(ss.str() == DDrawPresenter::EmbeddedShaderSource());
    std::cout << "  embedded shader source matches ddraw_present.metal\n";
}

} // namespace

int main() {
    std::cout << "test_ddraw_presenter\n";
    TestEmbeddedSourceMatchesFile();
    DDrawPresenter p;
    if (!p.InitializeHeadless()) {
        std::cerr << "No Metal device: cannot run GPU presenter tests\n";
        return 1;
    }
    assert(p.IsReady());
    TestP8AndPaletteAnimation(p);
    Test16Bit(p);
    Test32Bit(p);
    TestUploadPaths(p);
    TestFlipDoubleBufferCache(p);
    TestScaling(p);
    std::cout << "all ddraw presenter tests passed (" << p.Stats().frames << " frames)\n";
    return 0;
}

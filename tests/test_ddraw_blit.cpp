// DirectDraw blitter: guest struct layouts, color fill, copy, overlap, color keys, stretch,
// mirroring and clipping on small surfaces with known pixel values.
#include "macky/ddraw_blit.hpp"
#include "macky/ddraw_types.hpp"

#include <cassert>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

using macky::ddraw::BlitParams;
using macky::ddraw::BlitSurface;
using macky::ddraw::BlitSurfaceView;
using macky::ddraw::Rect;

// Owns the pixel memory; pitch is padded to catch row-stride bugs.
struct Surface {
    std::vector<uint8_t> mem;
    BlitSurfaceView view;
    Surface(uint32_t w, uint32_t h, uint32_t bpp) {
        const uint32_t pitch = w * (bpp / 8) + 4;
        mem.assign(static_cast<size_t>(pitch) * h, 0);
        view = {mem.data(), w, h, pitch, bpp};
    }
    uint32_t Get(int32_t x, int32_t y) const {
        const uint8_t* p = view.data + static_cast<size_t>(y) * view.pitch + static_cast<size_t>(x) * (view.bpp / 8);
        if (view.bpp == 8) return *p;
        if (view.bpp == 16) { uint16_t v; std::memcpy(&v, p, 2); return v; }
        uint32_t v; std::memcpy(&v, p, 4); return v;
    }
    void Set(int32_t x, int32_t y, uint32_t v) {
        uint8_t* p = view.data + static_cast<size_t>(y) * view.pitch + static_cast<size_t>(x) * (view.bpp / 8);
        if (view.bpp == 8) { *p = static_cast<uint8_t>(v); return; }
        if (view.bpp == 16) { const uint16_t s = static_cast<uint16_t>(v); std::memcpy(p, &s, 2); return; }
        std::memcpy(p, &v, 4);
    }
    // Pixel (x, y) = y * 16 + x + 1, so every pixel is distinct and nonzero.
    void FillPattern() {
        for (uint32_t y = 0; y < view.height; ++y)
            for (uint32_t x = 0; x < view.width; ++x) Set(static_cast<int32_t>(x), static_cast<int32_t>(y), y * 16 + x + 1);
    }
    Rect Full() const { return {0, 0, static_cast<int32_t>(view.width), static_cast<int32_t>(view.height)}; }
};

uint32_t Pat(int32_t x, int32_t y) { return static_cast<uint32_t>(y * 16 + x + 1); }

void TestStructSizes() {
    using namespace macky;
    static_assert(sizeof(DDCOLORKEY) == 8, "");
    static_assert(sizeof(DDPIXELFORMAT) == 32, "");
    static_assert(sizeof(DDSCAPS) == 4, "");
    static_assert(sizeof(DDSCAPS2) == 16, "");
    static_assert(sizeof(DDSURFACEDESC) == 108, "");
    static_assert(sizeof(DDSURFACEDESC2) == 124, "");
    static_assert(sizeof(DDBLTFX) == 100, "");
    static_assert(sizeof(PALETTEENTRY) == 4, "");
    static_assert(sizeof(RGNDATAHEADER) == 32, "");
    // Offsets the blit path reads straight from guest memory.
    static_assert(offsetof(DDSURFACEDESC, lpSurface) == 36, "");
    static_assert(offsetof(DDSURFACEDESC, ddpfPixelFormat) == 72, "");
    static_assert(offsetof(DDSURFACEDESC2, ddsCaps) == 104, "");
    static_assert(offsetof(DDBLTFX, dwFillColor) == 80, "");
    static_assert(offsetof(DDBLTFX, ddckSrcColorkey) == 92, "");
    assert(DDERR_SURFACELOST == static_cast<HRESULT>(0x887601C2u));
    assert(DDERR_WASSTILLDRAWING == static_cast<HRESULT>(0x8876021Cu));
    std::cout << "[test_ddraw_blit] struct sizes OK.\n";
}

void TestColorFill() {
    const uint32_t bpps[3] = {8, 16, 32};
    const uint32_t colors[3] = {0xABu, 0xF81Fu, 0x12345678u};
    for (int i = 0; i < 3; ++i) {
        Surface d(6, 4, bpps[i]);
        BlitParams p;
        p.dst_rect = {1, 1, 4, 3};
        p.color_fill = true;
        p.fill_color = colors[i] | (bpps[i] < 32 ? 0xFF000000u : 0u); // high bits must be masked off
        assert(BlitSurface(d.view, nullptr, p));
        for (int32_t y = 0; y < 4; ++y)
            for (int32_t x = 0; x < 6; ++x) {
                const bool in = x >= 1 && x < 4 && y >= 1 && y < 3;
                assert(d.Get(x, y) == (in ? colors[i] : 0u));
            }
        // Padding bytes past the row must stay untouched.
        assert(d.mem[d.view.pitch + d.view.width * (bpps[i] / 8)] == 0);
    }
    std::cout << "[test_ddraw_blit] color fill 8/16/32 OK.\n";
}

void TestCopy1to1() {
    Surface s(8, 6, 16), d(8, 6, 16);
    s.FillPattern();
    BlitParams p;
    p.has_src = true;
    p.src_rect = {1, 1, 4, 3};
    p.dst_rect = {4, 2, 7, 4};
    assert(BlitSurface(d.view, &s.view, p));
    for (int32_t y = 0; y < 2; ++y)
        for (int32_t x = 0; x < 3; ++x) assert(d.Get(4 + x, 2 + y) == Pat(1 + x, 1 + y));
    assert(d.Get(3, 2) == 0 && d.Get(7, 2) == 0 && d.Get(4, 1) == 0 && d.Get(4, 4) == 0);

    // Source rect partly outside the source: only the readable part lands.
    Surface d2(8, 6, 16);
    p.src_rect = {6, 0, 10, 2};
    p.dst_rect = {0, 0, 4, 2};
    assert(BlitSurface(d2.view, &s.view, p));
    assert(d2.Get(0, 0) == Pat(6, 0) && d2.Get(1, 1) == Pat(7, 1));
    assert(d2.Get(2, 0) == 0 && d2.Get(3, 1) == 0);
    std::cout << "[test_ddraw_blit] 1:1 copy OK.\n";
}

void TestOverlap() {
    // Down/right: (0,0)-(5,5) -> (2,1).
    {
        Surface s(8, 8, 32);
        s.FillPattern();
        BlitParams p;
        p.has_src = true;
        p.src_rect = {0, 0, 5, 5};
        p.dst_rect = {2, 1, 7, 6};
        assert(BlitSurface(s.view, &s.view, p));
        for (int32_t y = 0; y < 5; ++y)
            for (int32_t x = 0; x < 5; ++x) assert(s.Get(2 + x, 1 + y) == Pat(x, y));
        assert(s.Get(0, 0) == Pat(0, 0) && s.Get(7, 7) == Pat(7, 7));
    }
    // Up/left: (2,2)-(7,7) -> (1,0), 8 bpp, with a source key so the per-pixel path runs too.
    {
        Surface s(8, 8, 8);
        s.FillPattern();
        BlitParams p;
        p.has_src = true;
        p.src_rect = {2, 2, 7, 7};
        p.dst_rect = {1, 0, 6, 5};
        p.use_src_ckey = true;
        p.src_ckey_low = p.src_ckey_high = 0xFF; // matches nothing in the pattern
        assert(BlitSurface(s.view, &s.view, p));
        for (int32_t y = 0; y < 5; ++y)
            for (int32_t x = 0; x < 5; ++x) assert(s.Get(1 + x, y) == (Pat(2 + x, 2 + y) & 0xFFu));
    }
    // Overlap with two clip regions: the second region's source is the first region's output.
    {
        Surface s(4, 8, 16);
        s.FillPattern();
        const Rect clips[2] = {{0, 1, 4, 3}, {0, 3, 4, 8}};
        BlitParams p;
        p.has_src = true;
        p.src_rect = {0, 0, 4, 7};
        p.dst_rect = {0, 1, 4, 8};
        p.clip_rects = clips;
        p.clip_count = 2;
        assert(BlitSurface(s.view, &s.view, p));
        for (int32_t y = 1; y < 8; ++y) assert(s.Get(2, y) == Pat(2, y - 1));
    }
    std::cout << "[test_ddraw_blit] overlap src == dst OK.\n";
}

void TestColorKeys() {
    // Source key range [0x10, 0x12]: both borders and the middle are transparent.
    Surface s(6, 1, 16), d(6, 1, 16);
    const uint32_t row[6] = {0x0F, 0x10, 0x11, 0x12, 0x13, 0x55};
    for (int32_t x = 0; x < 6; ++x) { s.Set(x, 0, row[x]); d.Set(x, 0, 0xAAAA); }
    BlitParams p;
    p.dst_rect = d.Full();
    p.use_src_ckey = true;
    p.src_ckey_low = 0x10;
    p.src_ckey_high = 0x12;
    assert(BlitSurface(d.view, &s.view, p));
    const uint32_t want_src[6] = {0x0F, 0xAAAA, 0xAAAA, 0xAAAA, 0x13, 0x55};
    for (int32_t x = 0; x < 6; ++x) assert(d.Get(x, 0) == want_src[x]);

    // Destination key range [0x20, 0x22] on 32 bpp: only those destination pixels are replaced.
    Surface s2(6, 1, 32), d2(6, 1, 32);
    const uint32_t drow[6] = {0x1F, 0x20, 0x21, 0x22, 0x23, 0x20};
    for (int32_t x = 0; x < 6; ++x) { s2.Set(x, 0, 0xCAFE0000u + static_cast<uint32_t>(x)); d2.Set(x, 0, drow[x]); }
    BlitParams q;
    q.dst_rect = d2.Full();
    q.use_dst_ckey = true;
    q.dst_ckey_low = 0x20;
    q.dst_ckey_high = 0x22;
    assert(BlitSurface(d2.view, &s2.view, q));
    const uint32_t want_dst[6] = {0x1F, 0xCAFE0001u, 0xCAFE0002u, 0xCAFE0003u, 0x23, 0xCAFE0005u};
    for (int32_t x = 0; x < 6; ++x) assert(d2.Get(x, 0) == want_dst[x]);

    // 8 bpp single-value key (low == high), as SetColorKey without DDCKEY_COLORSPACE gives.
    Surface s3(3, 1, 8), d3(3, 1, 8);
    s3.Set(0, 0, 5); s3.Set(1, 0, 0); s3.Set(2, 0, 7);
    BlitParams k;
    k.dst_rect = d3.Full();
    k.use_src_ckey = true;
    for (int32_t x = 0; x < 3; ++x) d3.Set(x, 0, 9);
    assert(BlitSurface(d3.view, &s3.view, k));
    assert(d3.Get(0, 0) == 5 && d3.Get(1, 0) == 9 && d3.Get(2, 0) == 7);
    std::cout << "[test_ddraw_blit] src/dst color keys OK.\n";
}

void TestStretch() {
    // 2x: 3x2 -> 6x4, each source pixel becomes a 2x2 block.
    Surface s(3, 2, 32), d(6, 4, 32);
    s.FillPattern();
    BlitParams p;
    p.dst_rect = d.Full();
    assert(BlitSurface(d.view, &s.view, p));
    for (int32_t y = 0; y < 4; ++y)
        for (int32_t x = 0; x < 6; ++x) assert(d.Get(x, y) == Pat(x / 2, y / 2));

    // 0.5x: 8x4 -> 4x2 keeps the even columns and rows (floor mapping).
    Surface s2(8, 4, 16), d2(4, 2, 16);
    s2.FillPattern();
    BlitParams q;
    q.dst_rect = d2.Full();
    assert(BlitSurface(d2.view, &s2.view, q));
    for (int32_t y = 0; y < 2; ++y)
        for (int32_t x = 0; x < 4; ++x) assert(d2.Get(x, y) == Pat(x * 2, y * 2));
    std::cout << "[test_ddraw_blit] nearest stretch 2x/0.5x OK.\n";
}

void TestMirror() {
    Surface s(4, 3, 16);
    s.FillPattern();
    {
        Surface d(4, 3, 16);
        BlitParams p;
        p.dst_rect = d.Full();
        p.mirror_lr = true;
        assert(BlitSurface(d.view, &s.view, p));
        for (int32_t y = 0; y < 3; ++y)
            for (int32_t x = 0; x < 4; ++x) assert(d.Get(x, y) == Pat(3 - x, y));
    }
    {
        Surface d(4, 3, 16);
        BlitParams p;
        p.dst_rect = d.Full();
        p.mirror_ud = true;
        assert(BlitSurface(d.view, &s.view, p));
        for (int32_t y = 0; y < 3; ++y)
            for (int32_t x = 0; x < 4; ++x) assert(d.Get(x, y) == Pat(x, 2 - y));
    }
    {
        // Both mirrors plus a 2x stretch.
        Surface d(8, 6, 16);
        BlitParams p;
        p.dst_rect = d.Full();
        p.mirror_lr = p.mirror_ud = true;
        assert(BlitSurface(d.view, &s.view, p));
        for (int32_t y = 0; y < 6; ++y)
            for (int32_t x = 0; x < 8; ++x) assert(d.Get(x, y) == Pat(3 - x / 2, 2 - y / 2));
    }
    std::cout << "[test_ddraw_blit] mirror LR/UD OK.\n";
}

void TestClipRects() {
    Surface s(8, 8, 32), d(8, 8, 32);
    s.FillPattern();
    const Rect clips[3] = {{0, 0, 2, 2}, {5, 5, 20, 20}, {3, 0, 4, 8}};
    BlitParams p;
    p.dst_rect = {-1, -1, 7, 7}; // also clipped by the destination edges
    p.has_src = true;
    p.src_rect = {0, 0, 8, 8};
    p.clip_rects = clips;
    p.clip_count = 3;
    assert(BlitSurface(d.view, &s.view, p));
    for (int32_t y = 0; y < 8; ++y)
        for (int32_t x = 0; x < 8; ++x) {
            const bool in_dst = x < 7 && y < 7;
            const bool in_clip = (x < 2 && y < 2) || (x >= 5 && y >= 5) || x == 3;
            assert(d.Get(x, y) == (in_dst && in_clip ? Pat(x + 1, y + 1) : 0u));
        }

    // Color fill honours the clip list too.
    Surface f(4, 4, 8);
    const Rect fill_clips[2] = {{0, 0, 1, 4}, {3, 0, 4, 4}};
    BlitParams q;
    q.dst_rect = f.Full();
    q.color_fill = true;
    q.fill_color = 7;
    q.clip_rects = fill_clips;
    q.clip_count = 2;
    assert(BlitSurface(f.view, nullptr, q));
    for (int32_t y = 0; y < 4; ++y)
        for (int32_t x = 0; x < 4; ++x) assert(f.Get(x, y) == ((x == 0 || x == 3) ? 7u : 0u));
    std::cout << "[test_ddraw_blit] clip rects OK.\n";
}

void TestInvalid() {
    Surface s(4, 4, 16), d(4, 4, 32);
    BlitParams p;
    p.dst_rect = d.Full();
    assert(!BlitSurface(d.view, &s.view, p)); // bpp mismatch
    assert(!BlitSurface(d.view, nullptr, p)); // copy without source
    p.dst_rect = {3, 0, 1, 4};
    p.color_fill = true;
    assert(!BlitSurface(d.view, nullptr, p)); // inverted rect
    std::cout << "[test_ddraw_blit] invalid input OK.\n";
}

} // namespace

int main() {
    TestStructSizes();
    TestColorFill();
    TestCopy1to1();
    TestOverlap();
    TestColorKeys();
    TestStretch();
    TestMirror();
    TestClipRects();
    TestInvalid();
    return 0;
}

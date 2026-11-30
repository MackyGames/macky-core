// CPU blitter for DirectDraw surfaces. See macky/ddraw_blit.hpp for the contract.
//
// Stretch sampling is nearest-neighbor with floor mapping: dst column i (0-based inside
// dst_rect) reads src column src.left + i * src_w / dst_w. PENDING: not yet checked against
// the ddraw.dll HEL stretch of a real game; if a capture shows a half-pixel offset
// (center sampling), change MapAxis() and the 0.5x test together.

#include "macky/ddraw_blit.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace macky::ddraw {

namespace {

uint32_t BytesPerPixel(uint32_t bpp) { return bpp / 8; }

bool ValidView(const BlitSurfaceView& v) {
    if (!v.data || v.width == 0 || v.height == 0) return false;
    if (v.bpp != 8 && v.bpp != 16 && v.bpp != 32) return false;
    return v.pitch >= v.width * BytesPerPixel(v.bpp);
}

bool ValidRect(const Rect& r) { return r.right > r.left && r.bottom > r.top; }

uint32_t PixelMask(uint32_t bpp) { return bpp == 32 ? 0xFFFFFFFFu : ((1u << bpp) - 1u); }

uint32_t Load(const uint8_t* p, uint32_t bpp) {
    switch (bpp) {
    case 8: return *p;
    case 16: { uint16_t v; std::memcpy(&v, p, 2); return v; }
    default: { uint32_t v; std::memcpy(&v, p, 4); return v; }
    }
}

void Store(uint8_t* p, uint32_t bpp, uint32_t v) {
    switch (bpp) {
    case 8: *p = static_cast<uint8_t>(v); break;
    case 16: { const uint16_t s = static_cast<uint16_t>(v); std::memcpy(p, &s, 2); break; }
    default: std::memcpy(p, &v, 4); break;
    }
}

Rect Intersect(const Rect& a, const Rect& b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}

// Source coordinate for destination index i in [0, dst_len), or -1 if it falls outside [0, src_size).
int32_t MapAxis(int32_t i, int32_t dst_len, int32_t src_start, int32_t src_len, bool mirror, uint32_t src_size) {
    if (mirror) i = dst_len - 1 - i;
    const int64_t s = src_start + (static_cast<int64_t>(i) * src_len) / dst_len;
    return (s >= 0 && s < static_cast<int64_t>(src_size)) ? static_cast<int32_t>(s) : -1;
}

bool MemoryOverlaps(const BlitSurfaceView& a, const BlitSurfaceView& b) {
    const auto a0 = reinterpret_cast<uintptr_t>(a.data);
    const auto b0 = reinterpret_cast<uintptr_t>(b.data);
    const uintptr_t a1 = a0 + static_cast<uintptr_t>(a.pitch) * a.height;
    const uintptr_t b1 = b0 + static_cast<uintptr_t>(b.pitch) * b.height;
    return a0 < b1 && b0 < a1;
}

// Destination regions to draw: dst_rect ∩ surface bounds, split by the clip list.
std::vector<Rect> DestRegions(const BlitSurfaceView& dst, const BlitParams& p) {
    const Rect bounds{0, 0, static_cast<int32_t>(dst.width), static_cast<int32_t>(dst.height)};
    const Rect base = Intersect(p.dst_rect, bounds);
    std::vector<Rect> out;
    if (!ValidRect(base)) return out;
    if (!p.clip_rects || p.clip_count == 0) {
        out.push_back(base);
        return out;
    }
    for (size_t i = 0; i < p.clip_count; ++i) {
        const Rect r = Intersect(base, p.clip_rects[i]);
        if (ValidRect(r)) out.push_back(r);
    }
    return out;
}

bool InKey(uint32_t v, uint32_t low, uint32_t high) { return v >= low && v <= high; }

void ColorFill(const BlitSurfaceView& dst, const BlitParams& p, const std::vector<Rect>& regions) {
    const uint32_t bpp = dst.bpp, bypp = BytesPerPixel(bpp), mask = PixelMask(bpp);
    const uint32_t color = p.fill_color & mask;
    const uint32_t klo = p.dst_ckey_low & mask, khi = p.dst_ckey_high & mask;
    for (const Rect& r : regions) {
        for (int32_t y = r.top; y < r.bottom; ++y) {
            uint8_t* row = dst.data + static_cast<size_t>(y) * dst.pitch + static_cast<size_t>(r.left) * bypp;
            const int32_t n = r.right - r.left;
            if (!p.use_dst_ckey && bpp == 8) {
                std::memset(row, static_cast<int>(color), static_cast<size_t>(n));
                continue;
            }
            for (int32_t x = 0; x < n; ++x, row += bypp) {
                if (p.use_dst_ckey && !InKey(Load(row, bpp), klo, khi)) continue;
                Store(row, bpp, color);
            }
        }
    }
}

} // namespace

bool BlitSurface(const BlitSurfaceView& dst, const BlitSurfaceView* src, const BlitParams& params) {
    if (!ValidView(dst) || !ValidRect(params.dst_rect)) return false;
    const std::vector<Rect> regions = DestRegions(dst, params);

    if (params.color_fill) {
        ColorFill(dst, params, regions);
        return true;
    }

    if (!src || !ValidView(*src) || src->bpp != dst.bpp) return false;
    const Rect src_rect = params.has_src
        ? params.src_rect
        : Rect{0, 0, static_cast<int32_t>(src->width), static_cast<int32_t>(src->height)};
    if (!ValidRect(src_rect)) return false;
    if (regions.empty()) return true;

    // Shared memory (scrolling a surface onto itself, or two views of one buffer): snapshot the
    // readable part of the source rectangle first, so every write sees the original pixels.
    // This also covers multiple clip regions, where one region's output can be another's input.
    BlitSurfaceView s = *src;
    Rect sr = src_rect;
    std::vector<uint8_t> snapshot;
    const uint32_t bpp = dst.bpp, bypp = BytesPerPixel(bpp);
    if (MemoryOverlaps(dst, *src)) {
        const Rect readable = Intersect(src_rect, {0, 0, static_cast<int32_t>(src->width), static_cast<int32_t>(src->height)});
        if (!ValidRect(readable)) return true; // nothing readable: nothing to draw
        const uint32_t w = static_cast<uint32_t>(readable.right - readable.left);
        const uint32_t h = static_cast<uint32_t>(readable.bottom - readable.top);
        const uint32_t pitch = w * bypp;
        snapshot.resize(static_cast<size_t>(pitch) * h);
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(snapshot.data() + static_cast<size_t>(y) * pitch,
                        src->data + static_cast<size_t>(readable.top + static_cast<int32_t>(y)) * src->pitch +
                            static_cast<size_t>(readable.left) * bypp,
                        pitch);
        }
        s = {snapshot.data(), w, h, pitch, bpp};
        sr = {src_rect.left - readable.left, src_rect.top - readable.top,
              src_rect.right - readable.left, src_rect.bottom - readable.top};
    }

    const int32_t dw = params.dst_rect.right - params.dst_rect.left;
    const int32_t dh = params.dst_rect.bottom - params.dst_rect.top;
    const int32_t sw = sr.right - sr.left;
    const int32_t sh = sr.bottom - sr.top;
    const uint32_t mask = PixelMask(bpp);
    const uint32_t sklo = params.src_ckey_low & mask, skhi = params.src_ckey_high & mask;
    const uint32_t dklo = params.dst_ckey_low & mask, dkhi = params.dst_ckey_high & mask;
    const bool keyed = params.use_src_ckey || params.use_dst_ckey;
    const bool straight_x = sw == dw && !params.mirror_lr;

    std::vector<int32_t> xmap;
    for (const Rect& r : regions) {
        // Straight rows without keys: one memcpy per row over the span whose source is readable.
        if (straight_x && !keyed) {
            const int32_t off = sr.left - params.dst_rect.left; // sx = x + off
            const int32_t x0 = std::max(r.left, -off);
            const int32_t x1 = std::min(r.right, static_cast<int32_t>(s.width) - off);
            if (x1 <= x0) continue;
            for (int32_t y = r.top; y < r.bottom; ++y) {
                const int32_t sy = MapAxis(y - params.dst_rect.top, dh, sr.top, sh, params.mirror_ud, s.height);
                if (sy < 0) continue;
                std::memcpy(dst.data + static_cast<size_t>(y) * dst.pitch + static_cast<size_t>(x0) * bypp,
                            s.data + static_cast<size_t>(sy) * s.pitch + static_cast<size_t>(x0 + off) * bypp,
                            static_cast<size_t>(x1 - x0) * bypp);
            }
            continue;
        }

        xmap.resize(static_cast<size_t>(r.right - r.left));
        for (int32_t x = r.left; x < r.right; ++x) {
            xmap[static_cast<size_t>(x - r.left)] = MapAxis(x - params.dst_rect.left, dw, sr.left, sw, params.mirror_lr, s.width);
        }
        for (int32_t y = r.top; y < r.bottom; ++y) {
            const int32_t sy = MapAxis(y - params.dst_rect.top, dh, sr.top, sh, params.mirror_ud, s.height);
            if (sy < 0) continue;
            const uint8_t* srow = s.data + static_cast<size_t>(sy) * s.pitch;
            uint8_t* drow = dst.data + static_cast<size_t>(y) * dst.pitch;
            for (int32_t x = r.left; x < r.right; ++x) {
                const int32_t sx = xmap[static_cast<size_t>(x - r.left)];
                if (sx < 0) continue;
                const uint32_t v = Load(srow + static_cast<size_t>(sx) * bypp, bpp);
                if (params.use_src_ckey && InKey(v, sklo, skhi)) continue;
                uint8_t* dp = drow + static_cast<size_t>(x) * bypp;
                if (params.use_dst_ckey && !InKey(Load(dp, bpp), dklo, dkhi)) continue;
                Store(dp, bpp, v);
            }
        }
    }
    return true;
}

} // namespace macky::ddraw

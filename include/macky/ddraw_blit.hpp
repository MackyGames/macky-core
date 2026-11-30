#pragma once

// Pure CPU blitter behind IDirectDrawSurface::Blt/BltFast: color fill, copy, nearest-neighbor
// stretch, mirroring, source/destination color keys and clipping against a rectangle list.
// No dependency on the surface objects or Metal: callers pass raw views of locked memory.

#include <cstddef>
#include <cstdint>

namespace macky::ddraw {

// A locked surface: `pitch` bytes per row, `bpp` in {8, 16, 32}.
struct BlitSurfaceView {
    uint8_t* data = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0;
    uint32_t bpp = 0;
};

// Win32 RECT semantics: right and bottom are exclusive.
struct Rect {
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
};

struct BlitParams {
    Rect dst_rect;              // already resolved by the caller (whole surface if lpDestRect == NULL)
    Rect src_rect;              // only read when has_src
    bool has_src = false;       // false: the whole source surface
    bool color_fill = false;    // DDBLT_COLORFILL: src is ignored
    uint32_t fill_color = 0;    // raw pixel value
    bool use_src_ckey = false;  // skip source pixels whose raw value is in [low, high]
    uint32_t src_ckey_low = 0, src_ckey_high = 0;
    bool use_dst_ckey = false;  // write only where the destination raw value is in [low, high]
    uint32_t dst_ckey_low = 0, dst_ckey_high = 0;
    bool mirror_lr = false;     // DDBLTFX_MIRRORLEFTRIGHT
    bool mirror_ud = false;     // DDBLTFX_MIRRORUPDOWN
    const Rect* clip_rects = nullptr; // destination clip list (clipper); empty = whole surface
    size_t clip_count = 0;
};

// Returns false on invalid input (null data, unsupported or mismatched bpp, inverted or empty
// rectangle, too-small pitch). The caller maps that to DDERR_INVALIDPARAMS/DDERR_INVALIDRECT.
// Source and destination may share memory (scrolling): the result is as if the source region
// had been read in full before any write.
bool BlitSurface(const BlitSurfaceView& dst, const BlitSurfaceView* src, const BlitParams& params);

} // namespace macky::ddraw

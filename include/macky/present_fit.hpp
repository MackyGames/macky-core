#pragma once

// Where the game's image goes on a surface of another shape: the largest rectangle with the image's
// proportions, centered, with black bars on the two sides that are left over (letterbox above and
// below, pillarbox left and right). Pure and header-only: the Metal backend uses the pixel version
// on the drawable, the hosts the point version on the window for the mouse, and both land on the
// same rectangle (to under a point).
//
// Used by the direct presentation while the window is in native macOS full screen (its own Space,
// where macOS turns Game Mode on). In a window the image is still stretched over the whole drawable,
// exactly as before.
//
// Shapes that differ only by rounding count as the same shape (SameShape): the image fills the whole
// surface. A game whose back buffer was made at the full-screen area's shape (window_size.hpp) is off
// by a pixel or less, and a 1 px black column there would cost more than a stretch nobody can see.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace macky::present {

struct PixelRect {
    int64_t x = 0, y = 0, w = 0, h = 0;
};

struct PointRect {
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};

// Largest relative difference between the two shapes (src_w * dst_h against src_h * dst_w) that still
// counts as the same shape: 0.25 %, four times the rounding of an 800 px wide back buffer and well
// under a real mode change (16:10 against the 1.59 of a MacBook Pro's full-screen area is 0.5 %).
inline constexpr double kSameShapeTolerance = 0.0025;

inline bool SameShape(double src_w, double src_h, double dst_w, double dst_h) {
    const double a = src_w * dst_h, b = src_h * dst_w;
    return std::fabs(a - b) <= kSameShapeTolerance * std::max(a, b);
}

// Image of src_w x src_h pixels on a dst_w x dst_h surface. Same shape (SameShape), or any size <= 0:
// the whole surface, so the caller's old path is taken unchanged. The
// scaled side is rounded to the nearest pixel and the bars split it evenly (an odd pixel goes to the
// right or bottom bar).
inline PixelRect AspectFitRect(int64_t src_w, int64_t src_h, int64_t dst_w, int64_t dst_h) {
    PixelRect r{0, 0, dst_w, dst_h};
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return r;
    if (SameShape(double(src_w), double(src_h), double(dst_w), double(dst_h))) return r;
    const int64_t a = src_w * dst_h, b = src_h * dst_w;
    if (a > b) { // image wider than the surface: full width, bars above and below
        r.h = std::clamp<int64_t>((2 * dst_w * src_h + src_w) / (2 * src_w), 1, dst_h);
        r.y = (dst_h - r.h) / 2;
    } else if (a < b) { // image taller: full height, bars left and right
        r.w = std::clamp<int64_t>((2 * dst_h * src_w + src_h) / (2 * src_h), 1, dst_w);
        r.x = (dst_w - r.w) / 2;
    }
    return r;
}

// Same rectangle in window points (fractional: the drawable has 2 pixels per point on Retina).
// `keep_aspect` false gives the whole window: the image stretched, as the direct presentation does
// in a window.
inline PointRect ShownRect(float win_w, float win_h, uint32_t frame_w, uint32_t frame_h, bool keep_aspect) {
    PointRect r{0.0f, 0.0f, win_w, win_h};
    if (!keep_aspect || win_w <= 0.0f || win_h <= 0.0f || frame_w == 0 || frame_h == 0) return r;
    if (SameShape(double(frame_w), double(frame_h), double(win_w), double(win_h))) return r;
    const float scale = std::min(win_w / static_cast<float>(frame_w), win_h / static_cast<float>(frame_h));
    r.w = static_cast<float>(frame_w) * scale;
    r.h = static_cast<float>(frame_h) * scale;
    r.x = (win_w - r.w) * 0.5f;
    r.y = (win_h - r.h) * 0.5f;
    return r;
}

} // namespace macky::present

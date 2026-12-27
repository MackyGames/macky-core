// Generic "Preparing the game" boot screen (CPU-drawn into a BGRA buffer). Generalized from
// sims2-mac's ui_overlay.mm: the game now supplies title, palette and an optional logo drawer.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>

#include "macky/boot_screen.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace macky::boot_screen {

namespace {

void AddRoundedRect(CGContextRef ctx, CGRect rect, CGFloat radius) {
    CGPathRef path = CGPathCreateWithRoundedRect(rect, radius, radius, nullptr);
    CGContextAddPath(ctx, path);
    CGPathRelease(path);
}

void SetFill(CGContextRef ctx, const Color& c, CGFloat alpha_scale = 1.0) {
    CGContextSetRGBFillColor(ctx, c.r, c.g, c.b, c.a * alpha_scale);
}

void SetStroke(CGContextRef ctx, const Color& c) {
    CGContextSetRGBStrokeColor(ctx, c.r, c.g, c.b, c.a);
}

// One line of text in the screen's font, ready to measure and draw (caller releases it).
CTLineRef MakeTextLine(const std::string& text, CGFloat font_size, bool bold, const Color& c) {
    NSString* str = text.empty() ? nil : [NSString stringWithUTF8String:text.c_str()];
    if (!str) return nullptr;
    CTFontRef font = CTFontCreateWithName(bold ? CFSTR("HelveticaNeue-Bold") : CFSTR("HelveticaNeue"), font_size, nullptr);
    CGColorRef color = CGColorCreateGenericRGB(c.r, c.g, c.b, c.a);
    NSDictionary* attrs = @{
        (__bridge NSString*)kCTFontAttributeName: (__bridge id)font,
        (__bridge NSString*)kCTForegroundColorAttributeName: (__bridge id)color,
    };
    NSAttributedString* attr_str = [[NSAttributedString alloc] initWithString:str attributes:attrs];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)attr_str);
    CGColorRelease(color);
    CFRelease(font);
    return line;
}

CGFloat LineWidth(CTLineRef line) {
    return line ? CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr) : 0.0;
}

// Draws `line` anchored at x (align 0 = left edge, 0.5 = centered, 1 = right edge). When it is
// wider than max_width it is shortened with an ellipsis (the Core Text side of
// NSLineBreakByTruncating*), so it never runs past its slot.
void DrawLineFitted(CGContextRef ctx, CTLineRef line, CGFloat x, CGFloat baseline_y, CGFloat align,
                    CGFloat max_width, CTLineTruncationType truncation) {
    if (!line || max_width <= 0.0) return;
    CTLineRef fitted = line;
    if (LineWidth(line) > max_width) {
        CFArrayRef runs = CTLineGetGlyphRuns(line);
        CFDictionaryRef attrs = CFArrayGetCount(runs) > 0
                                    ? CTRunGetAttributes(static_cast<CTRunRef>(CFArrayGetValueAtIndex(runs, 0)))
                                    : nullptr;
        CFAttributedStringRef token_str = CFAttributedStringCreate(nullptr, (__bridge CFStringRef)@"…", attrs);
        CTLineRef token = CTLineCreateWithAttributedString(token_str);
        CFRelease(token_str);
        fitted = CTLineCreateTruncatedLine(line, max_width, truncation, token);
        CFRelease(token);
        if (!fitted) return; // not even the ellipsis fits
    }
    CGContextSetTextPosition(ctx, x - LineWidth(fitted) * align, baseline_y);
    CTLineDraw(fitted, ctx);
    if (fitted != line) CFRelease(fitted);
}

void DrawCenteredText(CGContextRef ctx, const std::string& text, CGFloat cx, CGFloat baseline_y,
                      CGFloat max_width, CTLineTruncationType truncation, CGFloat font_size, bool bold,
                      const Color& color) {
    CTLineRef line = MakeTextLine(text, font_size, bold, color);
    DrawLineFitted(ctx, line, cx, baseline_y, 0.5, max_width, truncation);
    if (line) CFRelease(line);
}

// Vertical gradient (bottom -> top) with a soft radial lift behind the grid.
void DrawBackground(CGContextRef ctx, CGColorSpaceRef cs, const Palette& p, CGFloat W, CGFloat H) {
    const CGFloat locs[3] = {0.0, 0.55, 1.0};
    const CGFloat cols[12] = {
        p.bg_bottom.r, p.bg_bottom.g, p.bg_bottom.b, p.bg_bottom.a,
        p.bg_middle.r, p.bg_middle.g, p.bg_middle.b, p.bg_middle.a,
        p.bg_top.r,    p.bg_top.g,    p.bg_top.b,    p.bg_top.a,
    };
    CGGradientRef grad = CGGradientCreateWithColorComponents(cs, cols, locs, 3);
    CGContextDrawLinearGradient(ctx, grad, CGPointMake(0, 0), CGPointMake(0, H), 0);
    CGGradientRelease(grad);

    const CGFloat rlocs[2] = {0.0, 1.0};
    const CGFloat rcols[8] = {
        p.glow.r, p.glow.g, p.glow.b, p.glow.a,
        p.glow.r, p.glow.g, p.glow.b, 0.0,
    };
    CGGradientRef glow = CGGradientCreateWithColorComponents(cs, rcols, rlocs, 2);
    CGContextDrawRadialGradient(ctx, glow, CGPointMake(W * 0.5, H * 0.5), 0, CGPointMake(W * 0.5, H * 0.5),
                                std::max(W, H) * 0.55, 0);
    CGGradientRelease(glow);
}

// Thin glass pill; the fill runs from bar_fill_start to bar_fill_end.
void DrawProgressBar(CGContextRef ctx, CGColorSpaceRef cs, const Palette& pal, CGRect track, float progress,
                     float pulse, CGFloat s) {
    const CGFloat r = track.size.height * 0.5;
    AddRoundedRect(ctx, track, r);
    SetFill(ctx, pal.bar_track);
    CGContextFillPath(ctx);

    const CGFloat fill_w = track.size.width * std::clamp(progress, 0.0f, 1.0f);
    if (fill_w >= track.size.height) {
        const CGRect fill = CGRectMake(track.origin.x, track.origin.y, fill_w, track.size.height);
        CGContextSaveGState(ctx);
        AddRoundedRect(ctx, fill, r);
        CGContextClip(ctx);
        // The pulse warms the fill a little: +red and +blue on the start, +red on the end.
        const CGFloat glow = 0.06 * pulse;
        const CGFloat locs[2] = {0.0, 1.0};
        const CGFloat cols[8] = {
            pal.bar_fill_start.r + glow, pal.bar_fill_start.g, pal.bar_fill_start.b + glow, pal.bar_fill_start.a,
            pal.bar_fill_end.r + glow,   pal.bar_fill_end.g,   pal.bar_fill_end.b,          pal.bar_fill_end.a,
        };
        CGGradientRef grad = CGGradientCreateWithColorComponents(cs, cols, locs, 2);
        CGContextDrawLinearGradient(ctx, grad, fill.origin, CGPointMake(CGRectGetMaxX(track), fill.origin.y), 0);
        CGGradientRelease(grad);
        // Glossy top half.
        CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 0.22);
        CGContextFillRect(ctx, CGRectMake(fill.origin.x, CGRectGetMidY(fill), fill_w, track.size.height * 0.5));
        CGContextRestoreGState(ctx);
    }

    AddRoundedRect(ctx, CGRectInset(track, 0.5 * s, 0.5 * s), r);
    SetStroke(ctx, pal.bar_stroke);
    CGContextSetLineWidth(ctx, 1.0 * s);
    CGContextStrokePath(ctx);
}

// The same bar split into stages, each its own pill. A running stage without a count breathes with the pulse.
void DrawStages(CGContextRef ctx, CGColorSpaceRef cs, const Palette& pal, CGRect track, const State& state, CGFloat s) {
    const CGFloat gap = 3.0 * s;
    for (size_t i = 0; i < state.stages.size(); ++i) {
        const auto& v = state.stages[i];
        const CGFloat x0 = track.origin.x + track.size.width * v.start, x1 = track.origin.x + track.size.width * v.end;
        const CGRect r = CGRectMake(x0, track.origin.y, std::max<CGFloat>(x1 - x0 - (i + 1 < state.stages.size() ? gap : 0), track.size.height), track.size.height);
        DrawProgressBar(ctx, cs, pal, r, v.fill, state.pulse, s);
        if (v.state != progress::StageState::Active || v.counted) continue;
        AddRoundedRect(ctx, r, track.size.height * 0.5);
        SetFill(ctx, pal.bar_fill_start, state.reduce_motion ? CalmFade(state.time_s) : 0.15 + 0.3 * std::clamp(state.pulse, 0.0f, 1.0f));
        CGContextFillPath(ctx);
    }
}

} // namespace

void Render(const Style& style, const State& state, uint32_t width, uint32_t height,
            void* out_bgra_pixels, uint32_t pitch_bytes, float scale) {
    if (!out_bgra_pixels || width == 0 || height == 0) {
        return;
    }
    const CGFloat s = (std::isfinite(scale) && scale > 0.0f) ? scale : 1.0;
    if (style.render) {
        RenderTarget target;
        target.pixels = out_bgra_pixels;
        target.width = width;
        target.height = height;
        target.pitch_bytes = pitch_bytes;
        target.scale = static_cast<float>(s);
        style.render(target, state);
        return;
    }
    const int kCols = std::clamp(style.cols, 1, 64);
    const int kRows = std::clamp(style.rows, 1, 64);
    const int kTiles = kCols * kRows;
    const Palette& pal = style.palette;

    @autoreleasepool {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(out_bgra_pixels, width, height, 8, pitch_bytes, cs,
                                                 kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
        if (!ctx) {
            CGColorSpaceRelease(cs);
            return;
        }
        const CGFloat W = width, H = height; // pixels; Core Graphics origin is bottom-left
        DrawBackground(ctx, cs, pal, W, H);

        // Layout, top to bottom: bar, grid, status, detail. Point sizes times `s`.
        const CGFloat gap = 5.0 * s, radius = 7.0 * s;
        const CGFloat bar_h = 8.0 * s, bar_gap = 14.0 * s;
        const CGFloat status_size = 17.0 * s, detail_size = 13.0 * s;
        const CGFloat text_block = 22.0 * s + status_size + 8.0 * s + detail_size;
        const CGFloat chrome = bar_h + bar_gap + text_block;
        const CGFloat grid_h_max = std::max<CGFloat>(H * 0.62, 1.0);
        const CGFloat tile_by_h = (std::min(grid_h_max, H - chrome - 32.0 * s) - gap * (kRows - 1)) / kRows;
        const CGFloat tile_by_w = (W * 0.84 - gap * (kCols - 1)) / kCols;
        const CGFloat tile = std::max<CGFloat>(4.0, std::min(tile_by_h, tile_by_w));
        const CGFloat grid_w = tile * kCols + gap * (kCols - 1);
        const CGFloat grid_h = tile * kRows + gap * (kRows - 1);
        const CGFloat block_h = chrome + grid_h;
        const CGFloat block_top = H - (H - block_h) * 0.5; // y of the bar's top edge
        const CGFloat gx = (W - grid_w) * 0.5;
        const CGFloat grid_top = block_top - bar_h - bar_gap;
        const CGFloat gy = grid_top - grid_h; // grid bottom
        const CGFloat cx = W * 0.5, gcy = gy + grid_h * 0.5;

        // Hero behind the tiles: logo, title, subtitle.
        if (style.draw_logo) {
            LogoArea area;
            area.cg_context = ctx;
            area.cx = cx;
            area.cy = gcy + grid_h * 0.19;
            area.width = grid_h * 0.15;
            area.height = grid_h * 0.27;
            area.scale = s;
            CGContextSaveGState(ctx);
            style.draw_logo(area);
            CGContextRestoreGState(ctx);
        }
        DrawCenteredText(ctx, style.title, cx, gcy - grid_h * 0.10, grid_w * 0.9, kCTLineTruncationEnd,
                         grid_h * 0.11, true, pal.title);
        DrawCenteredText(ctx, style.subtitle, cx, gcy - grid_h * 0.19, grid_w * 0.9, kCTLineTruncationEnd,
                         grid_h * 0.045, false, pal.subtitle);

        // Tiles: each owns an equal slice of progress, row-major from the top-left. Inside its
        // slice the veil fades out; the tile being filled glows.
        const float p = std::clamp(state.progress, 0.0f, 1.0f);
        const float pulse = std::clamp(state.pulse, 0.0f, 1.0f);
        CGContextSetLineWidth(ctx, 1.0 * s);
        for (int i = 0; i < kTiles; ++i) {
            const int c = i % kCols, r = i / kCols;
            const CGRect rect = CGRectMake(gx + c * (tile + gap), grid_top - (r + 1) * tile - r * gap, tile, tile);
            const float clear = std::clamp(p * kTiles - i, 0.0f, 1.0f);
            if (clear < 1.0f) {
                AddRoundedRect(ctx, rect, radius);
                SetFill(ctx, pal.tile_veil, 1.0f - clear);
                CGContextFillPath(ctx);
                const bool active = p * kTiles >= i && p < 1.0f;
                if (active) {
                    AddRoundedRect(ctx, rect, radius);
                    SetFill(ctx, pal.tile_active, 0.8 + 0.2 * pulse);
                    CGContextFillPath(ctx);
                }
            }
            AddRoundedRect(ctx, CGRectInset(rect, 0.5 * s, 0.5 * s), radius);
            SetStroke(ctx, pal.tile_stroke);
            CGContextStrokePath(ctx);
        }

        const CGRect track = CGRectMake(gx, block_top - bar_h, grid_w, bar_h);
        if (state.stages.empty()) DrawProgressBar(ctx, cs, pal, track, p, pulse, s);
        else DrawStages(ctx, cs, pal, track, state, s);

        // Status and detail stack under the grid, each ellipsized to the grid width so they
        // never overlap. Details are mostly paths: keep both ends ("/Users/…/Game").
        const CGFloat status_y = gy - 22.0 * s - status_size * 0.8;
        const CGFloat detail_y = status_y - 8.0 * s - detail_size;
        DrawCenteredText(ctx, StatusLine(state), cx, status_y, grid_w, kCTLineTruncationEnd,
                         status_size, true, pal.status);
        DrawCenteredText(ctx, state.detail, cx, detail_y, grid_w, kCTLineTruncationMiddle,
                         detail_size, false, pal.detail);
        DrawCenteredText(ctx, state.hint, cx, detail_y - 6.0 * s - detail_size, grid_w, kCTLineTruncationEnd,
                         detail_size, false, pal.detail);

        CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
    }
}

void ApplySnapshot(const progress::Snapshot& snapshot, State& state) {
    state.progress = snapshot.overall;
    state.stages = snapshot.stages;
}

std::string StatusLine(const State& state) {
    if (state.count.empty()) return state.status;
    std::string s = state.status;
    const std::string dots = "\u2026";
    while (s.size() >= dots.size() && s.compare(s.size() - dots.size(), dots.size(), dots) == 0) s.resize(s.size() - dots.size());
    return s + " \u00B7 " + state.count;
}

float CalmFade(double time_s) { return 0.40f - 0.15f * static_cast<float>(std::cos(time_s * 1.5708)); }

bool ReduceMotionEnabled() {
    if (const char* v = std::getenv("MACKY_REDUCE_MOTION"); v && *v) return *v != '0';
    return NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
}

void ApplyBundleDockIcon() {
    @autoreleasepool {
        NSString* path = [[NSBundle mainBundle] pathForResource:@"AppIcon" ofType:@"icns"];
        if (!path) return;
        NSImage* icon = [[NSImage alloc] initWithContentsOfFile:path];
        if (icon && NSApp) {
            [NSApp setApplicationIconImage:icon];
        }
    }
}

} // namespace macky::boot_screen

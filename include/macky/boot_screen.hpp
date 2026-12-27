#pragma once

#include "macky/progress_plan.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky::boot_screen {

struct Color {
    float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f; // 0..1, not premultiplied
};

/// Colors of the screen. The defaults are the navy / periwinkle look MackyGames shipped first.
struct Palette {
    // Background: vertical gradient (bottom -> top of the window) plus a soft radial lift in the middle.
    Color bg_bottom{0.03f, 0.08f, 0.20f, 1.0f};
    Color bg_middle{0.08f, 0.22f, 0.48f, 1.0f};
    Color bg_top{0.04f, 0.11f, 0.27f, 1.0f};
    Color glow{0.30f, 0.42f, 0.85f, 0.22f}; // alpha at the center; fades to 0 at the edge
    // Tile grid.
    Color tile_veil{115.0f / 255, 118.0f / 255, 198.0f / 255, 0.32f}; // tint that clears as progress advances
    Color tile_active{245.0f / 255, 248.0f / 255, 220.0f / 255, 0.35f}; // tile being filled right now
    Color tile_stroke{210.0f / 255, 215.0f / 255, 1.0f, 0.22f};
    // Progress bar.
    Color bar_track{1.0f, 1.0f, 1.0f, 0.10f};
    Color bar_fill_start{0.80f, 0.95f, 0.68f, 0.95f};
    Color bar_fill_end{0.62f, 0.93f, 0.92f, 0.95f};
    Color bar_stroke{210.0f / 255, 215.0f / 255, 1.0f, 0.30f};
    // Text.
    Color title{1.0f, 1.0f, 1.0f, 1.0f};
    Color subtitle{0.62f, 0.82f, 1.0f, 0.90f};
    Color status{1.0f, 1.0f, 1.0f, 0.96f};
    Color detail{0.72f, 0.78f, 0.95f, 0.85f};
};

/// Where the game draws its logo. `cg_context` is a CGContextRef (cast it in Objective-C++);
/// coordinates are in pixels of the BGRA buffer with the Core Graphics origin at the bottom-left.
/// (cx, cy) is the center of the logo box, width x height its size; `scale` is pixels per point.
/// The box sits above the title, over the tile grid.
struct LogoArea {
    void* cg_context = nullptr;
    double cx = 0.0, cy = 0.0;
    double width = 0.0, height = 0.0;
    double scale = 1.0;
};
using LogoDrawer = std::function<void(const LogoArea&)>;

struct State;

/// The BGRA8888 premultiplied little-endian buffer a full-screen renderer draws into.
/// `scale` is pixels per window point (2.0 on Retina). Rows are `pitch_bytes` apart.
struct RenderTarget {
    void* pixels = nullptr;
    uint32_t width = 0, height = 0; // pixels
    uint32_t pitch_bytes = 0;
    float scale = 1.0f;
};
/// Full-screen renderer: draws everything (background, layout, fonts, bar, texts) from `state`.
using ScreenRenderer = std::function<void(const RenderTarget&, const State&)>;

/// What the game supplies once: look and fixed texts. Title and subtitle are not translated
/// (names), so they are plain strings; translated texts go in State.
struct Style {
    std::string title;    // big name under the logo ("The Sims 2")
    std::string subtitle; // small line under the title ("MackyGames · Apple Silicon Metal"); empty = none
    Palette palette;
    LogoDrawer draw_logo; // optional; empty = no logo
    int cols = 7;         // tile grid
    int rows = 5;
    // Full customization: when set, Render hands the whole screen to this callback and ignores
    // everything above (palette, logo, title, grid). Empty = the generic drawing below.
    ScreenRenderer render;
};

/// What changes while it runs. The caller translates the texts (macky::L).
struct State {
    std::string status;   // main line under the grid
    std::string detail;   // secondary line (often a path; shortened in the middle when too long)
    float progress = 0.0f; // 0..1: drives the bar and how many grid tiles are clear
    float pulse = 0.0f;    // 0..1: soft glow on the active tile while a long step runs
    // The single bar split into stages (macky::progress::Plan::Take). Empty: `progress` fills a plain bar.
    std::vector<progress::StageView> stages;
    double time_s = 0.0;        // the screen's own clock, for motion
    bool reduce_motion = false; // macOS Reduce Motion: no travelling light, no falling pieces, fades instead
    std::string hint;           // what the player can do meanwhile ("Press Space to play now"); usually empty
    std::string count;          // "49 of 174 parts": follows the status on its line; apart, so VoiceOver reads the stage and not every part
    bool detail_is_notice = false; // the detail is something to know, not a count: VoiceOver reads it with the status
};

/// The status line as it is drawn: the status and its count ("Preparing the game · 49 of 174 parts").
std::string StatusLine(const State& state);

/// The bar of a snapshot, ready for a renderer (progress and stages; texts stay as they were).
void ApplySnapshot(const progress::Snapshot& snapshot, State& state);

/// How bright a running stage without a count is when nothing may travel: a slow fade, 0.25..0.55 every 4 s.
float CalmFade(double time_s);

/// macOS Settings > Accessibility > Reduce Motion (or MACKY_REDUCE_MOTION=0|1, for tests).
bool ReduceMotionEnabled();

/**
 * Renders the loading screen into a BGRA8888 (premultiplied, little-endian) buffer: gradient
 * background, the game's logo, title and subtitle, a grid of rounded tiles whose tint clears one
 * by one (left to right, top to bottom) as progress advances, a thin progress bar above the grid
 * and status / detail text below it. Nothing is loaded from the game's files.
 * `width` x `height` are pixels; `scale` is pixels per window point (2.0 on Retina), so text,
 * bar and margins keep the same size in points. Does nothing on a null buffer or an empty size.
 * If `style.render` is set, only that callback draws (the game owns every pixel); the argument
 * checks above still apply. Needs CoreGraphics / CoreText (macOS); safe to call from any thread.
 */
void Render(const Style& style, const State& state, uint32_t width, uint32_t height,
            void* out_bgra_pixels, uint32_t pitch_bytes, float scale = 1.0f);

/// Loads AppIcon.icns from the app bundle onto NSApp.applicationIconImage so the Dock always
/// shows the game's icon even when LaunchServices caches stale dev bundles. Main thread.
void ApplyBundleDockIcon();

} // namespace macky::boot_screen

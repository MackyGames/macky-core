#pragma once

// Development window to look at a loading screen without starting its game: the screen's own native renderer plus
// controls for the progress, a stage without a count, Reduce Motion and the ending. Each repo makes its small tool
// with it (macky_aom_loading_preview here, sims2_loading_preview in sims2-mac).

#include "macky/boot_screen.hpp"

#include <functional>
#include <string>
#include <vector>

namespace macky::boot_screen {

struct PreviewStage {
    progress::StageDef def;
    std::string status;     // text shown while it runs
    std::string unit;       // "{0} of {1} shaders"; "" = this stage has no count
    uint64_t total = 0;
};

struct Preview {
    std::string title;
    std::vector<PreviewStage> stages;
    std::vector<std::string> variants; // a menu, e.g. the hero images; empty = none
    std::function<void(int variant)> pick;
    std::function<void(void* ca_metal_layer, const State&, uint32_t w, uint32_t h, float scale)> draw;
    std::function<void()> open;  // empty = the screen has no ending of its own
    std::function<void()> reset;
};

/// The state of `preview` when the whole bar is at `progress` (0..1). `blind`: the active stage reports no count.
State PreviewState(const Preview& preview, float progress, bool blind, double time_s, bool reduce_motion);
/// Runs the window until it is closed.
int RunPreview(Preview preview);
/// BGRA8 premultiplied pixels to a PNG.
bool WritePng(const std::string& path, const std::vector<uint32_t>& pixels, uint32_t w, uint32_t h);
/// Puts BGRA8 pixels on a CAMetalLayer, for renderers that draw on the CPU.
void PresentPixels(void* ca_metal_layer, const std::vector<uint32_t>& pixels, uint32_t w, uint32_t h);

} // namespace macky::boot_screen

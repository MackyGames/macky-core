// Age of Mythology: Retold loading screen, native, without the game (macky/boot_screen_preview.hpp).
//   macky_aom_loading_preview <game folder>             window with controls
//   macky_aom_loading_preview <game folder> --png <dir> captures at several points of the bar and of the ending
// The hero images are read from the player's copy (game/movies/splash) and never copied into the repo.
#include "macky/boot_screen_preview.hpp"
#include "macky/stone_screen.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>

using namespace macky::boot_screen;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: macky_aom_loading_preview <game folder> [--png <dir>]\n");
        return 2;
    }
    const std::string splash = std::string(argv[1]) + "/game/movies/splash/static_startup_splash4k_";
    const std::vector<std::string> images = {"basegame", "immortalpillars", "heavenlyspear", "triptych", "obsidianmirror"};
    auto path = [&](size_t i) { return splash + images[i] + ".png"; };
    if (!std::filesystem::exists(path(0))) std::fprintf(stderr, "no hero image at %s\n", path(0).c_str());

    std::string error;
    auto screen = StoneScreen::Create({path(0), false, 7}, &error);
    if (!screen) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    Preview p;
    p.title = "Age of Mythology: Retold — loading screen";
    // Sample stages and times; the real ones are measured by the host.
    p.stages = {{{"check", 3}, "Checking your copy of the game…", "", 0},
                {{"start", 38}, "Starting the game…", "", 7112},
                {{"graphics", 9}, "Preparing the graphics…", "{0} of {1} visual effects", 1835},
                {{"first_picture", 14}, "Opening the first screen…", "", 0}};
    p.variants = images;
    p.pick = [&](int i) { screen->SetHeroImage(path(static_cast<size_t>(i))); };
    p.draw = [&](void* layer, const State& s, uint32_t w, uint32_t h, float scale) { screen->Draw(layer, s, w, h, scale); };
    p.open = [&] { screen->Open(); };
    p.reset = [&] { screen->Reset(); };

    if (argc < 4 || std::string(argv[2]) != "--png") return RunPreview(std::move(p));
    const std::string dir = argv[3];
    std::filesystem::create_directories(dir);
    const uint32_t w = 2560, h = 1600;
    std::vector<uint32_t> px;
    auto shot = [&](const State& s, bool settled, const std::string& name) {
        if (!screen->DrawToPixels(s, w, h, 2, settled, &px) || !WritePng(dir + "/" + name + ".png", px, w, h)) std::fprintf(stderr, "failed: %s\n", name.c_str());
    };
    for (int pct : {0, 15, 40, 65, 85, 98}) shot(PreviewState(p, static_cast<float>(pct) / 100, false, 10, false), true, "load_" + std::to_string(pct));
    screen->Open();
    for (int i = 0; i <= 22; ++i) {
        const State s = PreviewState(p, 1, false, 20 + i * 0.1, false);
        if (i % 3 == 1) shot(s, false, "open_" + std::to_string(i * 100) + "ms");
        else screen->DrawToPixels(s, w, h, 2, false, &px);
    }
    // Reduce Motion: nothing travels or falls; the wall fades.
    screen->Reset();
    for (int pct : {0, 40, 85}) {
        State s = PreviewState(p, static_cast<float>(pct) / 100, false, 40, false);
        s.reduce_motion = true;
        shot(s, true, "calm_" + std::to_string(pct));
    }
    screen->Open();
    for (int i = 0; i <= 3; ++i) {
        State s = PreviewState(p, 1, false, 50 + i * 0.3, false);
        s.reduce_motion = true;
        shot(s, false, "calm_open_" + std::to_string(i * 300) + "ms");
    }
    screen->Reset();
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 60; ++i) screen->DrawToPixels(PreviewState(p, .8f, false, 60 + i / 60.0, false), w, h, 2, false, &px);
    std::printf("one frame at %ux%u: %.1f ms (draw, wait and read back)\n", w, h, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 60);
    return 0;
}

#pragma once

// A loading screen made of stone (Metal): the whole window is a carved wall with the stage bar at the bottom. The wall
// cracks from the middle as the real progress advances, light comes out of the cracks, loose pieces fall, and Open()
// breaks it apart to show the hero image. Built for Age of Mythology: Retold; the game supplies the image, read from
// the player's own copy at run time.
//
// It draws into a CAMetalLayer. Over a game's own layer (Options::reveal_live) the hero image fades out while the wall
// opens, so what appears behind the pieces is the game itself.
//
// With State::reduce_motion the cracks still follow the progress, but nothing moves by itself and Open() is a fade.

#include "macky/boot_screen.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace macky::boot_screen {

class StoneScreen {
public:
    struct Options {
        std::string hero_image; // PNG / JPEG of the player's copy; missing = only light behind the wall
        bool reveal_live = false;
        uint32_t seed = 7;      // the fracture pattern
        bool wall_only = false; // no bar carved in it: a launcher's backdrop
    };
    // nullptr (and `error`) when Metal is not available.
    static std::unique_ptr<StoneScreen> Create(const Options& options, std::string* error = nullptr);
    ~StoneScreen();

    void SetHeroImage(const std::string& path);
    // Draws one frame. `ca_metal_layer` is a CAMetalLayer*; width x height are pixels, `scale` pixels per point.
    void Draw(void* ca_metal_layer, const State& state, uint32_t width, uint32_t height, float scale);
    // The same frame into BGRA8 premultiplied pixels (tests, captures). `settled` skips the easing and the falls.
    bool DrawToPixels(const State& state, uint32_t width, uint32_t height, float scale, bool settled,
                      std::vector<uint32_t>* out);

    void Open();          // everything is ready: break the wall (starts at the next Draw)
    bool Opened() const;  // the wall is gone: the layer can be removed
    void Reset();         // whole wall again (preview)

private:
    struct Impl;
    explicit StoneScreen(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace macky::boot_screen

#pragma once

// The stone loading screen (stone_screen.hpp) over a game's own window: a view above the game's Metal layer, fed by a
// progress::Plan. The game keeps creating its device and presenting underneath; Reveal() breaks the wall and what
// appears behind it is the game. Clicks and keys go through to the game's window.
//
// Main thread only; the plan is thread-safe, so the game's threads report to it directly.

#include "macky/progress_plan.hpp"
#include "macky/stone_screen.hpp"

#include <functional>
#include <memory>
#include <string>

struct SDL_Window;

namespace macky::boot_screen {

// Tells VoiceOver about a loading screen drawn as a picture: the content view of `window` becomes a progress
// indicator with the status and the percentage, and a new status is read out once (percentages are not).
void DescribeLoading(SDL_Window* window, const State& state);
void StopDescribingLoading(SDL_Window* window);

class LoadingOverlay {
public:
    // The words of the running stage, already translated. Called on every frame.
    using Texts = std::function<void(const progress::Snapshot&, State&)>;

    // nullptr (and `error`) without Metal or without a Cocoa window. `plan` must outlive the overlay.
    static std::unique_ptr<LoadingOverlay> Create(SDL_Window* window, const std::string& hero_image,
                                                  progress::Plan* plan, Texts texts, std::string* error = nullptr);
    ~LoadingOverlay();

    void Tick();   // draws at most once per display refresh; call it from the event loop
    void Reveal(); // the game has its first picture
    bool Gone() const; // the wall opened and the view was removed

private:
    struct Impl;
    explicit LoadingOverlay(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace macky::boot_screen

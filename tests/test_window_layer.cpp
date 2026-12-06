// FindWindowMetalLayer finds the layer of the view SDL_Metal_CreateView already put on a window
// (it never makes a second one), and nothing before or after that view exists. Needs a window
// server; with none (SSH, CI) it says so and passes.

#include "macky/window_layer.hpp"

#include <SDL2/SDL.h>

#include <cassert>
#include <iostream>

int main() {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::cout << "[test_window_layer] no video (" << SDL_GetError() << "): skipped\n";
        return 0;
    }
    SDL_Window* w = SDL_CreateWindow("test_window_layer", 0, 0, 64, 48, SDL_WINDOW_METAL | SDL_WINDOW_HIDDEN);
    if (!w) {
        std::cout << "[test_window_layer] no Metal window (" << SDL_GetError() << "): skipped\n";
        SDL_Quit();
        return 0;
    }
    assert(macky::FindWindowMetalLayer(nullptr) == nullptr);
    assert(macky::FindWindowMetalLayer(w) == nullptr); // no Metal view yet: nothing is created
    SDL_MetalView view = SDL_Metal_CreateView(w);
    assert(view);
    void* layer = SDL_Metal_GetLayer(view);
    assert(layer);
    assert(macky::FindWindowMetalLayer(w) == layer);
    assert(macky::FindWindowMetalLayer(w) == layer); // idempotent
    SDL_Metal_DestroyView(view);
    assert(macky::FindWindowMetalLayer(w) == nullptr);
    SDL_DestroyWindow(w);
    SDL_Quit();
    std::cout << "[test_window_layer] FindWindowMetalLayer: finds the existing view's layer, creates none OK.\n";
    return 0;
}

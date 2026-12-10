#include "macky/sdl_cursor.hpp"

#include "macky/host_cursor.hpp"

#include <SDL2/SDL.h>

#include <algorithm>
#include <iostream>

namespace macky {
namespace {

SDL_Cursor* MakeColorCursor(const HostCursorImage& img, const std::string& log_tag) {
    if (img.width == 0 || img.height == 0 || img.rgba.size() != static_cast<size_t>(img.width) * img.height * 4u)
        return nullptr;
    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
        const_cast<uint8_t*>(img.rgba.data()), static_cast<int>(img.width), static_cast<int>(img.height), 32,
        static_cast<int>(img.width * 4u), SDL_PIXELFORMAT_RGBA32);
    if (!surf) return nullptr;
    SDL_Cursor* c = SDL_CreateColorCursor(surf, static_cast<int>(img.hot_x), static_cast<int>(img.hot_y));
    SDL_FreeSurface(surf);
    if (!c) std::cerr << log_tag << " SDL_CreateColorCursor failed: " << SDL_GetError() << "\n";
    return c;
}

SDL_SystemCursor SdlSystemCursor(SystemCursorKind k) {
    using K = SystemCursorKind;
    switch (k) {
        case K::IBeam: return SDL_SYSTEM_CURSOR_IBEAM;
        case K::Wait: return SDL_SYSTEM_CURSOR_WAIT;
        case K::Crosshair: return SDL_SYSTEM_CURSOR_CROSSHAIR;
        case K::WaitArrow: return SDL_SYSTEM_CURSOR_WAITARROW;
        case K::SizeNWSE: return SDL_SYSTEM_CURSOR_SIZENWSE;
        case K::SizeNESW: return SDL_SYSTEM_CURSOR_SIZENESW;
        case K::SizeWE: return SDL_SYSTEM_CURSOR_SIZEWE;
        case K::SizeNS: return SDL_SYSTEM_CURSOR_SIZENS;
        case K::SizeAll: return SDL_SYSTEM_CURSOR_SIZEALL;
        case K::No: return SDL_SYSTEM_CURSOR_NO;
        case K::Hand: return SDL_SYSTEM_CURSOR_HAND;
        default: return SDL_SYSTEM_CURSOR_ARROW;
    }
}

} // namespace

void SdlCursorPresenter::Update() {
    const uint64_t seq = HostCursorSeq();
    if (seq != seen_seq_) {
        seen_seq_ = seq;
        Apply(GetHostCursor());
    } else if (frames_.size() > 1) {
        Animate();
    }
}

void SdlCursorPresenter::Reset() {
    if (!frames_.empty() || system_) SDL_SetCursor(SDL_GetDefaultCursor());
    Free();
    SDL_ShowCursor(SDL_ENABLE);
}

void SdlCursorPresenter::Free() {
    for (SDL_Cursor* c : frames_) SDL_FreeCursor(c);
    frames_.clear();
    ms_.clear();
    if (system_) SDL_FreeCursor(system_);
    system_ = nullptr;
}

void SdlCursorPresenter::Apply(const HostCursorState& st) {
    std::vector<SDL_Cursor*> frames;
    std::vector<uint32_t> ms;
    SDL_Cursor* system = nullptr;
    if (st.custom) {
        if (st.steps.size() > 1) { // animated .ani: one native cursor per step
            for (const auto& step : st.steps) {
                if (SDL_Cursor* c = MakeColorCursor(step.image, log_tag_)) {
                    frames.push_back(c);
                    ms.push_back(step.ms);
                }
            }
        } else if (SDL_Cursor* c = MakeColorCursor(st.image, log_tag_)) {
            frames.push_back(c);
            ms.push_back(0);
        }
    } else {
        system = SDL_CreateSystemCursor(SdlSystemCursor(SystemCursorKindFor(st.system_id)));
    }
    SDL_Cursor* shown = !frames.empty() ? frames[0] : (system ? system : SDL_GetDefaultCursor());
    SDL_SetCursor(shown);
    Free(); // after SDL_SetCursor: the old native cursor is no longer the active one
    frames_ = std::move(frames);
    ms_ = std::move(ms);
    system_ = system;
    idx_ = 0;
    next_tick_ = SDL_GetTicks64() + (ms_.empty() ? 0u : ms_[0]);
    SDL_ShowCursor(st.visible ? SDL_ENABLE : SDL_DISABLE);
}

void SdlCursorPresenter::Animate() {
    const uint64_t now = SDL_GetTicks64();
    if (now < next_tick_) return;
    idx_ = (idx_ + 1) % frames_.size();
    SDL_SetCursor(frames_[idx_]);
    next_tick_ = now + std::max<uint32_t>(1u, ms_[idx_]); // after a stall, schedule from now
}

} // namespace macky

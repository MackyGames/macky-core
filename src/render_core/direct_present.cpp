// DirectPresent: see macky/direct_present.hpp.

#include "macky/direct_present.hpp"

#include "macky/present_fit.hpp"

#include "macky/window_layer.hpp"
#include "macky/x86_hybrid.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace macky::present {

namespace {
bool CpuForced() {
    const char* e = std::getenv("MACKY_PRESENT_CPU");
    return e && *e && std::strcmp(e, "0") != 0;
}
} // namespace

DirectPresent::DirectPresent(SDL_Window* window) : layer_(CpuForced() ? nullptr : FindWindowMetalLayer(window)) {}

DirectPresent::DirectPresent(void* ca_metal_layer, bool allow_direct) : layer_(allow_direct ? ca_metal_layer : nullptr) {}

bool DirectPresent::Attach(X86HybridExecutor& exec) const {
    if (!layer_) return false;
    exec.SetPresentMetalLayer(layer_);
    exec.SetPresentHoldUntilDrawn(true);
    return true;
}

bool DirectPresent::Update(const X86HybridExecutor* exec) {
    if (!layer_ || !exec) return game_on_screen_;
    const auto pc = exec->PresentCountersNow();
    drawn_ = pc.drawn_presents;
    fw_ = pc.width;
    fh_ = pc.height;
    if (drawn_ > 0) game_on_screen_ = true;
    return game_on_screen_;
}

void MapWindowPointToGame(float x, float y, float win_w, float win_h, uint32_t frame_w, uint32_t frame_h,
                          uint32_t client_w, uint32_t client_h, uint32_t& gx, uint32_t& gy) {
    auto axis = [](float p, float win, uint32_t frame, uint32_t client) -> uint32_t {
        if (win <= 0.0f || frame == 0 || client == 0) return 0;
        const float v = p * static_cast<float>(frame) / win;
        const int hi = static_cast<int>(std::min(client, frame)) - 1;
        return static_cast<uint32_t>(std::clamp(static_cast<int>(v), 0, hi));
    };
    gx = axis(x, win_w, frame_w, client_w);
    gy = axis(y, win_h, frame_h, client_h);
}

bool MapWindowPointToGame(float x, float y, float win_w, float win_h, uint32_t frame_w, uint32_t frame_h,
                          uint32_t client_w, uint32_t client_h, bool keep_aspect, uint32_t& gx, uint32_t& gy) {
    if (!keep_aspect) {
        MapWindowPointToGame(x, y, win_w, win_h, frame_w, frame_h, client_w, client_h, gx, gy);
        return true;
    }
    const PointRect r = ShownRect(win_w, win_h, frame_w, frame_h, true);
    MapWindowPointToGame(x - r.x, y - r.y, r.w, r.h, frame_w, frame_h, client_w, client_h, gx, gy);
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

} // namespace macky::present

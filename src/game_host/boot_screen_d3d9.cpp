#include "macky/boot_screen_d3d9.hpp"

#include <cmath>

namespace macky {
namespace {

struct FullscreenVertex {
    float x, y, z;
    D3DCOLOR color;
    float u, v;
};

} // namespace

void PresentTexturedQuad(IDirect3DDevice9* device, IDirect3DTexture9* tex, float half_w, float half_h, float u_max,
                         float v_max) {
    const D3DCOLOR white = D3DCOLOR_XRGB(255, 255, 255);
    const FullscreenVertex quad[6] = {
        {-half_w, half_h, 0.0f, white, 0.0f, 0.0f},   {half_w, half_h, 0.0f, white, u_max, 0.0f},
        {half_w, -half_h, 0.0f, white, u_max, v_max}, {-half_w, half_h, 0.0f, white, 0.0f, 0.0f},
        {half_w, -half_h, 0.0f, white, u_max, v_max}, {-half_w, -half_h, 0.0f, white, 0.0f, v_max},
    };
    device->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0);
    device->BeginScene();
    device->SetTexture(0, tex);
    device->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    device->DrawPrimitiveUP(D3DPRIMITIVETYPE::TRIANGLELIST, 2, quad, sizeof(FullscreenVertex));
    device->EndScene();
    device->Present(nullptr, nullptr, nullptr, nullptr);
}

BootScreenD3D9::BootScreenD3D9(IDirect3DDevice9* device, uint32_t px_w, uint32_t px_h, float scale,
                               boot_screen::Style style)
    : device_(device), w_(px_w), h_(px_h), scale_(scale), style_(std::move(style)) {
    device_->CreateTexture(w_, h_, 1, 0, D3DFMT_A8R8G8B8, 0, &tex_, nullptr);
}

BootScreenD3D9::~BootScreenD3D9() {
    if (tex_) tex_->Release();
}

void BootScreenD3D9::Draw(const boot_screen::State& state) {
    const auto now = std::chrono::steady_clock::now();
    const bool text_changed = !drawn_ || state.status != last_.status || state.detail != last_.detail || state.hint != last_.hint || state.count != last_.count;
    // A screen with its own clock (time_s) moves on its own; the rest only change with the progress and the pulse.
    const bool moves = state.time_s != last_.time_s;
    const bool changed = state.progress != last_.progress || std::fabs(state.pulse - last_.pulse) > 0.02f || state.stages.size() != last_.stages.size();
    const bool motion_due = (moves || changed) && now - last_render_ >= std::chrono::milliseconds(state.reduce_motion ? 100 : moves ? 33 : 50);
    if (tex_ && (text_changed || motion_due)) {
        D3DLOCKED_RECT lr{};
        if (tex_->LockRect(0, &lr, nullptr, 0) == D3D_OK) {
            boot_screen::Render(style_, state, w_, h_, lr.pBits, static_cast<uint32_t>(lr.Pitch), scale_);
            tex_->UnlockRect(0);
            last_ = state;
            drawn_ = true;
            last_render_ = now;
        }
    }
    PresentTexturedQuad(device_, tex_, 1.0f, 1.0f);
}

} // namespace macky

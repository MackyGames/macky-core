#pragma once

#include "macky/ddraw_presenter.hpp"
#include "macky/x86_hybrid.hpp"

#include <cstdint>
#include <vector>

namespace macky {

/**
 * ddraw.dll for guest code: DirectDrawCreate, DirectDrawCreateEx, DirectDrawEnumerateA,
 * DirectDrawEnumerateExA and DirectDrawCreateClipper, backed by guest COM objects (x86_com):
 * IDirectDraw/2/4/7, IDirectDrawSurface/2/3/4/7, IDirectDrawPalette and IDirectDrawClipper.
 *
 * Surfaces keep their pixels in guest memory (Lock hands out a stable pointer until a Flip swaps
 * buffers), Blt/BltFast run through macky::ddraw::BlitSurface, and the display mode is virtual.
 * The visible primary is converted to BGRA and handed to the executor's present callback on Flip
 * and after writes to it. Call after LoadPe (LoadPe resets the trampoline space).
 */
void RegisterDDrawShims(X86HybridExecutor& exec);

// DDDEVICEIDENTIFIER (v2 = false, 1064 bytes) or DDDEVICEIDENTIFIER2 (v2 = true, 1068) as
// IDirectDraw4/7::GetDeviceIdentifier writes it: the Mac's GPU (HostGpuAdapterIdentity).
std::vector<uint8_t> DDrawDeviceIdentifierBytes(bool v2);

// Where a connected DDrawPresenter puts the frame.
enum class DDrawPresentTarget : uint32_t {
    Headless = 0, // bind only; the host reads the frame with DDrawPresenter::PresentToTexture
    Layer = 1,    // the presenter was built with InitializeForLayer: PresentToLayer on every update
};

/**
 * Sends the visible primary straight to a Metal DDrawPresenter instead of the CPU BGRA
 * conversion + present callback. While connected:
 *  - Flip, Blt, BltFast, Unlock and SetPalette on the visible primary bind its guest memory with
 *    UploadOrBindSurface (P8, or the DDPIXELFORMAT masks) and, with Layer, present it;
 *  - IDirectDrawPalette::SetEntries on the primary's palette only updates the presenter palette
 *    (and presents again with Layer): palette animation without touching the pixels.
 * presenter == nullptr disconnects and restores the CPU path. The presenter must outlive the
 * connection. Call after RegisterDDrawShims, while no guest thread is inside ddraw. Returns false
 * when RegisterDDrawShims was not called for `exec`.
 */
bool SetDDrawPresenter(X86HybridExecutor& exec, ddraw::DDrawPresenter* presenter,
                       ddraw::ScalingMode mode = ddraw::ScalingMode::Nearest,
                       DDrawPresentTarget target = DDrawPresentTarget::Headless);

} // namespace macky

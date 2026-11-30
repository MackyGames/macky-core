#pragma once

#include "macky/x86_hybrid.hpp"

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

} // namespace macky

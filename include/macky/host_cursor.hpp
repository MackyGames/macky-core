#pragma once

// Guest -> host mouse cursor handoff.
//
// The guest thread (USER32 shims: LoadCursorFromFileA, LoadImageA(IMAGE_CURSOR, LR_LOADFROMFILE),
// SetCursor, ShowCursor; and the D3D9 device cursor: SetCursorProperties, ShowCursor) decodes
// Windows cursor files / cursor surfaces and publishes the cursor the game selects.
// The host's main thread polls HostCursorSeq() and, when it changes, reads the slot with
// GetHostCursor() and builds its own native cursor (SDL_CreateColorCursor on macOS). Nothing here
// touches SDL or AppKit, so it is safe to call from any thread.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace macky {

// Top-down RGBA8888 (straight alpha), what SDL_CreateColorCursor expects.
struct HostCursorImage {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t hot_x = 0;
    uint32_t hot_y = 0;
    std::vector<uint8_t> rgba;
};

// A decoded .cur/.ico image plus the two Win32 bitmaps behind it, as GetIconInfo hands them out:
// and_mask: 1 byte per pixel (1 = AND bit set), top-down.
// xor_bgra: the color (XOR) bitmap as 0xAARRGGBB, top-down; alpha is only kept for 32-bit images.
struct DecodedWinCursor {
    HostCursorImage image;
    std::vector<uint8_t> and_mask;
    std::vector<uint32_t> xor_bgra;
    bool monochrome = false; // 1-bit image: GetIconInfo returns no hbmColor and a w x 2h mask
    bool is_icon = false;    // ICONDIR type 1 (hotspot = center, ICONINFO.fIcon = TRUE)
};

// Decodes a Windows .cur/.ico file (ICONDIR + DIB with 1/4/8/24/32 bpp + AND mask) or the first
// frame of an animated .ani (RIFF "ACON", first "icon" chunk). Picks the entry closest to 32x32
// with the most colors (what LoadImage(LR_DEFAULTSIZE) and LoadCursorFromFile select on a
// standard-DPI desktop). PNG-compressed entries are not supported (Vista+ format).
bool DecodeWindowsCursor(const uint8_t* data, size_t size, DecodedWinCursor& out);

struct HostCursorState {
    HostCursorImage image; // valid when custom == true
    bool custom = false;   // false: the host's default arrow
    bool visible = true;   // ShowCursor counter >= 0 and SetCursor(non-NULL)
    uint64_t seq = 0;      // bumps on every published change
};

// The published slot combines two guest layers:
//  - USER32 (SetCursor / ShowCursor): PublishHostCursor + PublishHostCursorVisibility.
//  - Direct3D 9 device cursor (IDirect3DDevice9::SetCursorProperties / ShowCursor):
//    PublishD3DCursorImage + PublishD3DCursorVisibility.
// While the D3D9 cursor is shown and has an image it wins and is visible even with the USER32
// display counter below 0: Sims2EP9 hides the USER32 cursor (ShowCursor loops at 0xeb961c) exactly
// when it switches to its D3D9 cursor, which it builds as A8R8G8B8 from the .cur bits (0xeb9c1b
// forces alpha 0xFF, 0xeb9cba zeroes the AND-masked pixels). Otherwise the USER32 layer is shown.
// Mac deviation: a hidden USER32 cursor only hides the macOS pointer once the game has published a
// custom cursor (USER32 or D3D9); before that the arrow stays, so a window without any game cursor
// never leaves the user without a pointer.

// Guest side, USER32 layer. image == nullptr selects the host's default arrow.
void PublishHostCursor(const HostCursorImage* image, bool visible);
// Guest side, USER32 layer: changes only the visibility, keeping the current image.
void PublishHostCursorVisibility(bool visible);

// Guest side, D3D9 layer. SetCursorProperties copies the bitmap (later changes to the surface do
// not affect the cursor); image == nullptr forgets it.
void PublishD3DCursorImage(const HostCursorImage* image);
// Guest side, D3D9 layer: IDirect3DDevice9::ShowCursor(bShow).
void PublishD3DCursorVisibility(bool shown);

// Converts a D3DFMT_A8R8G8B8 bitmap (bytes B, G, R, A per pixel, top-down, `pitch` bytes per row)
// to a HostCursorImage. The hotspot is clamped inside the bitmap. False on empty or short input.
bool HostCursorFromA8R8G8B8(const uint8_t* bgra, size_t size, uint32_t width, uint32_t height, uint32_t pitch,
                            uint32_t hot_x, uint32_t hot_y, HostCursorImage& out);

// Host side (main thread).
uint64_t HostCursorSeq();
HostCursorState GetHostCursor();

} // namespace macky

#pragma once

// Guest -> host mouse cursor handoff.
//
// The guest thread (USER32 shims: LoadCursorFromFileA, LoadImageA(IMAGE_CURSOR, LR_LOADFROMFILE),
// SetCursor, ShowCursor) decodes Windows cursor files and publishes the cursor the game selects.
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

// Guest side. image == nullptr selects the host's default arrow.
void PublishHostCursor(const HostCursorImage* image, bool visible);
// Guest side: changes only the visibility, keeping the current image.
void PublishHostCursorVisibility(bool visible);

// Host side (main thread).
uint64_t HostCursorSeq();
HostCursorState GetHostCursor();

} // namespace macky

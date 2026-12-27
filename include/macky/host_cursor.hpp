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
    // Animated .ani: every step of the animation in play order (image == steps[0].image). Empty for
    // a static cursor. Each step carries its own display time.
    struct Step {
        HostCursorImage image;
        uint32_t ms = 100; // jiffies (1/60 s) converted to milliseconds, at least 1
    };
    std::vector<Step> steps;
};

// Decodes a Windows .cur/.ico file (ICONDIR + DIB with 1/4/8/24/32 bpp + AND mask) or the first
// frame of an animated .ani (RIFF "ACON", first "icon" chunk). Picks the entry closest to 32x32
// with the most colors (what LoadImage(LR_DEFAULTSIZE) and LoadCursorFromFile select on a
// standard-DPI desktop). PNG-compressed entries are not supported (Vista+ format).
bool DecodeWindowsCursor(const uint8_t* data, size_t size, DecodedWinCursor& out);
// One icon / cursor image as a resource holds it (CreateIconFromResourceEx): a DIB
// (BITMAPINFOHEADER + XOR + AND) or a PNG (Vista+ resources; non-interlaced, up to 256 x 256),
// preceded for a cursor by WORD xHotspot, WORD yHotspot.
bool DecodeIconResource(const uint8_t* bits, size_t size, bool is_icon, DecodedWinCursor& out);

// Windows system cursors (IDC_* from LoadCursorA(NULL, id)) and the kind of macOS cursor that
// stands for each one.
enum class SystemCursorKind { Arrow, IBeam, Wait, Crosshair, WaitArrow, SizeNWSE, SizeNESW, SizeWE, SizeNS, SizeAll, No, Hand };
constexpr uint32_t kIdcArrow = 0x7F00u;
// IDC_ARROW 0x7F00, IBEAM 0x7F01, WAIT 0x7F02, CROSS 0x7F03, UPARROW 0x7F04, SIZENWSE 0x7F82,
// SIZENESW 0x7F83, SIZEWE 0x7F84, SIZENS 0x7F85, SIZEALL 0x7F86, NO 0x7F88, HAND 0x7F89,
// APPSTARTING 0x7F8A, HELP 0x7F8B. Unknown ids map to the arrow.
SystemCursorKind SystemCursorKindFor(uint32_t idc);
// True for an IDC_* value LoadCursorA(NULL, id) accepts.
bool IsSystemCursorId(uint32_t idc);

struct HostCursorState {
    HostCursorImage image; // valid when custom == true
    bool custom = false;   // false: a system cursor (system_id) instead of an image
    uint32_t system_id = kIdcArrow; // IDC_* of the system cursor, used when custom == false
    // Animated cursor (.ani) steps, empty unless the shown cursor is animated; image == steps[0].
    std::vector<DecodedWinCursor::Step> steps;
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
// Guest side, USER32 layer: an animated or static decoded cursor (animation steps included).
void PublishHostCursorDecoded(const DecodedWinCursor& cursor, bool visible);
// Guest side, USER32 layer: a system cursor (IDC_*), shown as the matching macOS system cursor.
void PublishHostSystemCursor(uint32_t idc, bool visible);

// The most recent writer owns the pointer: SetCursor after SetCursorProperties/ShowCursor(TRUE) hands
// it back to USER32, and the next device cursor takes it again. Bumps on every D3D9 layer write.
uint64_t HostCursorD3DGeneration();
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

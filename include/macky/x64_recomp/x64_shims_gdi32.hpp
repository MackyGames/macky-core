#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>

namespace macky {

/**
 * gdi32 for PE32+ guests: one registry of GDI objects (bitmaps, DIB sections, brushes, pens, fonts, palettes) and device
 * contexts (the window DCs that user32 GetDC / BeginPaint hand out, 0x0D000000 | hwnd, and the memory DCs of
 * CreateCompatibleDC), so that every handle agrees across SelectObject, GetObject(A/W), GetObjectType, GetCurrentObject and
 * DeleteObject. Registered by RegisterX64CrtAndKernelBaseShims after the user32 window shims.
 *
 * Covered imports (AoMRT_s.exe set + the rest of the bitmap / DC family): GetStockObject, GetObjectType, GetObjectW/A,
 * GetCurrentObject, SelectObject, DeleteObject, DeleteDC, CreateCompatibleDC, CreateBitmap, CreateCompatibleBitmap,
 * CreateDIBitmap, CreateDIBSection (the pixels are a real block of the guest heap and *ppvBits points at it), GetDIBits,
 * SetDIBits, SetDIBitsToDevice, StretchDIBits, BitBlt, StretchBlt, PatBlt (every ternary raster operation), GetPixel,
 * SetPixel, CreateSolidBrush, CreatePen, CreatePalette, Get/SetPaletteEntries, SelectPalette, RealizePalette, GetDeviceCaps,
 * SetBkMode, SetBkColor, SetTextColor, SetMapMode, SetWindowOrgEx, CreateFontW, CreateFontIndirectW/A, AddFontMemResourceEx,
 * GetTextMetricsW, GetTextExtentPointW, GetTextExtentPoint32W, ExtTextOutW, GetGlyphOutlineW/A.
 *
 * What is modelled: bitmaps of 1, 4, 8, 16 (555 / BI_BITFIELDS), 24 and 32 bits per pixel in memory DCs, with colour tables,
 * mono <-> colour conversion with the DCs' background / text colours, and the window origin of MM_TEXT. A window DC has no
 * pixels (the game presents through D3D): drawing on it succeeds and reading from it gives black.
 * What is not: fonts have no rasteriser here. Text metrics are an em-based approximation (not the measure of a real face),
 * ExtTextOutW only fills the ETO_OPAQUE rectangle, GetGlyphOutline returns GDI_ERROR, and AddFontMemResourceEx accepts the
 * font without registering it. Hatched brushes draw as solid ones; map modes other than MM_TEXT do not scale.
 */
void RegisterX64Gdi32Shims(X64HybridExecutor& ex);

} // namespace macky

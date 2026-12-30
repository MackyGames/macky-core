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
 * RemoveFontMemResourceEx, GetTextMetricsW/A, GetTextExtentPointW, GetTextExtentPoint32W, ExtTextOutW, GetGlyphOutlineW/A,
 * GetGlyphIndicesW/A, GetCharABCWidths*, GetCharWidth32W/A, GetOutlineTextMetricsW/A, GetTextFaceW/A.
 *
 * What is modelled: bitmaps of 1, 4, 8, 16 (555 / BI_BITFIELDS), 24 and 32 bits per pixel in memory DCs, with colour tables,
 * mono <-> colour conversion with the DCs' background / text colours, and the window origin of MM_TEXT. A window DC has no
 * pixels (the game presents through D3D): drawing on it succeeds and reading from it gives black.
 * Text goes through x64_gdi_text (CoreText): AddFontMemResourceEx keeps the faces private to the process, the DC's font is
 * mapped and realized like GDI's mapper does it, and TEXTMETRIC, GLYPHMETRICS, the GetGlyphOutline bitmaps (GGO_BITMAP,
 * GGO_GRAY2/4/8, GGO_METRICS) and ExtTextOutW's glyphs come from the real face. Pending: GGO_NATIVE / GGO_BEZIER outlines,
 * kerning pairs, GetFontData, the font's real Unicode ranges, underline / strikeout lines and SetTextAlign. Hatched brushes draw
 * as solid ones; map modes other than MM_TEXT do not scale.
 */
void RegisterX64Gdi32Shims(X64HybridExecutor& ex);

} // namespace macky

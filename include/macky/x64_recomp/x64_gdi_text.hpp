#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace macky::gditext {

/**
 * GDI text on CoreText for the x64 gdi32 shims: the process's font table (AddFontMemResourceEx fonts, private to the process
 * and never registered with macOS, plus the Mac's installed fonts), the GDI font mapper (LOGFONT -> one face) and a realized
 * font that answers GetTextMetrics, GetGlyphOutline and the glyph coverage ExtTextOut draws with. Pure host code: it reads no
 * guest memory, so it is tested without an executor.
 *
 * Conventions copied from GDI (and cross-checked with Wine's gdi32, which reproduces them):
 *  - Size: lfHeight < 0 is the em height in pixels (ppem); lfHeight > 0 is the cell height, ppem = MulDiv(unitsPerEm, lfHeight,
 *    usWinAscent + usWinDescent); lfHeight = 0 uses a 16-pixel cell (Guess: Wine's default, the GDI value is not documented).
 *  - TEXTMETRIC from the face's own tables: tmAscent / tmDescent = usWinAscent / usWinDescent scaled and rounded, tmHeight their
 *    sum, tmInternalLeading = tmHeight - ppem, tmExternalLeading = max(0, hhea.lineGap - ((winAscent + winDescent) -
 *    (hhea.ascender - hhea.descender))) scaled, tmAveCharWidth = OS/2 xAvgCharWidth, tmMaxCharWidth = hhea.advanceWidthMax,
 *    tmFirstChar / tmLastChar = OS/2 usFirstCharIndex / usLastCharIndex, tmDefaultChar = usDefaultChar or tmFirstChar - 1,
 *    tmBreakChar = usBreakChar or 0x20, tmPitchAndFamily = TMPF_TRUETYPE | TMPF_VECTOR | (TMPF_FIXED_PITCH when NOT fixed) |
 *    the family from PANOSE.
 *  - GLYPHMETRICS: black box = the outline's pixel bounding box (left / bottom floored, right / top ceiled), gmptGlyphOrigin =
 *    (left, top) relative to the pen on the baseline (y up), gmCellIncX = the rounded advance. An empty glyph (space) reports a
 *    1 x 1 black box and needs a 0-byte buffer.
 *  - Bitmaps: top-down rows padded to a DWORD; GGO_BITMAP 1 bit per pixel MSB first (aliased scan conversion); GGO_GRAY2/4/8 one
 *    byte per pixel with levels 0..4 / 0..16 / 0..64 = (coverage * levels + 128) / 256.
 *  - Simulations when the chosen face lacks them: bold (lfWeight > 550 on a face <= 550) overstrikes the outline 1 pixel to the
 *    right (black box and advance + 1, tmWeight 700); italic shears by 0.2125 (Wine's matrix; GDI's own factor is not documented).
 * Known difference: GDI runs the TrueType hinting bytecode and CoreText does not hint, so a glyph's coverage can differ from
 * Windows by about one pixel at an edge; the metrics come from the same tables.
 */

constexpr uint32_t kGdiError = 0xFFFFFFFFu;
// GetGlyphOutline formats (wingdi.h).
constexpr uint32_t kGgoMetrics = 0, kGgoBitmap = 1, kGgoNative = 2, kGgoBezier = 3, kGgoGray2 = 4, kGgoGray4 = 5, kGgoGray8 = 6,
                   kGgoGlyphIndex = 0x80, kGgoUnhinted = 0x100;

// LOGFONTW, field by field.
struct LogFont {
    int32_t height = 0, width = 0, escapement = 0, orientation = 0, weight = 0;
    uint8_t italic = 0, underline = 0, strike_out = 0, charset = 0, out_precision = 0, clip_precision = 0, quality = 0,
            pitch_and_family = 0;
    std::u16string face;
    // From the 92 bytes of a LOGFONTW (the face name stops at the first NUL or after 32 characters).
    static LogFont FromLogFontW(const uint8_t* p);
};

// TEXTMETRICW, field by field.
struct TextMetrics {
    int32_t height = 0, ascent = 0, descent = 0, internal_leading = 0, external_leading = 0, ave_char_width = 0,
            max_char_width = 0, weight = 0, overhang = 0, digitized_aspect_x = 96, digitized_aspect_y = 96;
    uint16_t first_char = 0, last_char = 0, default_char = 0, break_char = 0;
    uint8_t italic = 0, underlined = 0, struck_out = 0, pitch_and_family = 0, charset = 0;
    void ToTextMetricW(uint8_t out[60]) const;
    void ToTextMetricA(uint8_t out[56]) const;
};

struct GlyphMetrics {
    uint32_t black_box_x = 0, black_box_y = 0;
    int32_t origin_x = 0, origin_y = 0;
    int16_t cell_inc_x = 0, cell_inc_y = 0;
    void ToGlyphMetrics(uint8_t out[20]) const;
};

// MAT2 as doubles (each FIXED is value + fract / 65536).
struct Mat2 {
    double m11 = 1, m12 = 0, m21 = 0, m22 = 1;
    static Mat2 FromFixed(const uint8_t p[16]);
    bool Identity() const { return m11 == 1 && m12 == 0 && m21 == 0 && m22 == 1; }
};

// An 8-bit coverage mask (0..255), top-down, `w` bytes per row, placed like GLYPHMETRICS (origin_x, origin_y from the pen).
struct Coverage {
    GlyphMetrics gm;
    int w = 0, h = 0;
    std::vector<uint8_t> px;
};

struct Face; // one face of a font file (private to the .cpp)

// A font realized for one LOGFONT: the chosen face at an integer ppem, with its GDI metrics.
class Font {
public:
    ~Font();
    const TextMetrics& Metrics() const { return tm_; }
    const std::u16string& FaceName() const { return face_name_; } // the family name GetTextFace reports
    uint32_t UnitsPerEm() const;
    int32_t Ppem() const { return ppem_; }
    bool SimulatedBold() const { return sim_bold_; }
    bool SimulatedItalic() const { return sim_italic_; }
    // Glyph of a UTF-32 code point (glyph 0, .notdef, when the face has none).
    uint16_t GlyphOf(uint32_t code) const;
    // GetGlyphOutline core: `glyph` is a glyph id. Returns the buffer size (bitmap formats), 1 (GGO_METRICS) or kGdiError;
    // writes the bitmap when `buf` is non-null and `cap` holds it.
    uint32_t GlyphOutline(uint16_t glyph, uint32_t format, const Mat2& m, GlyphMetrics* gm, uint8_t* buf, uint32_t cap) const;
    // Metrics of one glyph with the identity matrix.
    GlyphMetrics MetricsOf(uint16_t glyph) const;
    // Anti-aliased (or aliased) coverage of one glyph, for ExtTextOut.
    Coverage Render(uint16_t glyph, bool antialias) const;
    // Rounded advance of one glyph in pixels, simulations included.
    int32_t Advance(uint16_t glyph) const;

private:
    friend class FontTable;
    Font() = default;
    std::shared_ptr<const Face> face_;
    const void* ct_ = nullptr; // CTFontRef at ppem (with the italic shear when simulated)
    int32_t ppem_ = 0;
    bool sim_bold_ = false, sim_italic_ = false;
    TextMetrics tm_;
    std::u16string face_name_;
    bool Outline(uint16_t glyph, const Mat2& m, bool antialias, GlyphMetrics* gm, std::vector<uint8_t>* cov, int* w,
                 int* h) const;
};

// The process's font table and GDI font mapper. Thread-safe.
class FontTable {
public:
    FontTable();
    ~FontTable();
    // AddFontMemResourceEx: the faces in `data` (a TTF, OTF or TTC), copied; 0 when it is not a font. `handle` names the set.
    uint32_t AddMemory(uint64_t handle, const void* data, size_t size);
    // RemoveFontMemResourceEx: false for an unknown handle. Fonts already realized keep working.
    bool RemoveMemory(uint64_t handle);
    // CreateFontIndirect + SelectObject: the face GDI's mapper would pick for `lf` (memory fonts first, then the Mac's
    // installed fonts by family or full name, then the fallback), realized and cached. Never null.
    std::shared_ptr<const Font> Realize(const LogFont& lf);
    // The family name of the face `lf` maps to (for logs and tests).
    std::u16string MappedFamily(const LogFont& lf);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// UTF-8 of a UTF-16 string (for logs).
std::string Utf8(const std::u16string& s);

} // namespace macky::gditext

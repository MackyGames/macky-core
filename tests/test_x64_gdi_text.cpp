// GDI text on CoreText (x64_gdi_text): a system TTF loaded in memory as AddFontMemResourceEx would, then the GDI mapper,
// TEXTMETRIC and GetGlyphOutline checked by invariants that GDI guarantees (no Windows numbers are assumed).

#include "macky/x64_recomp/x64_gdi_text.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace gt = macky::gditext;

namespace {

std::vector<uint8_t> ReadFile(const char* path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

gt::LogFont Lf(const std::u16string& face, int32_t height, int32_t weight = 400, bool italic = false) {
    gt::LogFont lf;
    lf.face = face;
    lf.height = height;
    lf.weight = weight;
    lf.italic = italic ? 1 : 0;
    lf.charset = 1;   // DEFAULT_CHARSET
    lf.quality = 4;   // ANTIALIASED_QUALITY (what AoMRT_s.exe asks for)
    return lf;
}

void TestMemoryFontAndMetrics() {
    gt::FontTable table;
    const uint8_t junk[16] = {};
    assert(table.AddMemory(1, junk, sizeof(junk)) == 0);
    assert(table.AddMemory(1, nullptr, 0) == 0);
    const std::vector<uint8_t> georgia = ReadFile("/System/Library/Fonts/Supplemental/Georgia.ttf");
    if (georgia.empty()) { std::puts("[test_x64_gdi_text] Georgia.ttf missing: skipped"); std::exit(0); }
    assert(table.AddMemory(0xFA0000, georgia.data(), georgia.size()) == 1);

    const auto f = table.Realize(Lf(u"georgia", -20)); // face names match case-insensitively
    assert(f->FaceName() == u"Georgia" && f->Ppem() == 20 && !f->SimulatedBold() && !f->SimulatedItalic());
    assert(table.Realize(Lf(u"georgia", -20)) == f); // cached
    const gt::TextMetrics& tm = f->Metrics();
    assert(tm.height == tm.ascent + tm.descent && tm.internal_leading == tm.height - 20);
    assert(tm.ascent > 10 && tm.ascent < 30 && tm.descent > 0 && tm.descent < 10 && tm.external_leading >= 0);
    assert(tm.ave_char_width > 0 && tm.max_char_width >= tm.ave_char_width && tm.weight == 400);
    assert(tm.first_char == 0x20 && tm.break_char == 0x20 && tm.default_char == 0x1F && tm.charset == 0);
    assert(tm.pitch_and_family == (0x10 | 1 | 2 | 4)); // FF_ROMAN, variable pitch, vector, TrueType
    assert(f->UnitsPerEm() == 2048);
    // A positive height is the cell height: ppem = MulDiv(unitsPerEm, lfHeight, usWinAscent + usWinDescent) (Georgia: 1878 +
    // 449), and the cell it gives is within a pixel of the request.
    const auto cellf = table.Realize(Lf(u"Georgia", tm.height));
    assert(cellf->Ppem() == (2048 * tm.height + 2327 / 2) / 2327 && std::abs(cellf->Metrics().height - tm.height) <= 1);

    uint8_t tw[60], ta[56];
    tm.ToTextMetricW(tw);
    tm.ToTextMetricA(ta);
    int32_t h = 0;
    std::memcpy(&h, tw, 4);
    assert(h == tm.height && tw[55] == tm.pitch_and_family && ta[44] == 0x20 && ta[51] == tm.pitch_and_family);

    // ---- GetGlyphOutline ----------------------------------------------------------------------------------------------
    const uint16_t gH = f->GlyphOf('H');
    assert(gH != 0 && f->GlyphOf(0xE000) == 0); // no glyph for a private-use code point: .notdef
    gt::GlyphMetrics gm;
    const gt::Mat2 id;
    const uint32_t gray_size = f->GlyphOutline(gH, gt::kGgoGray8, id, &gm, nullptr, 0);
    const uint32_t gpitch = (gm.black_box_x + 3) & ~3u;
    assert(gray_size != gt::kGdiError && gray_size == gpitch * gm.black_box_y);
    assert(gm.black_box_x > 8 && gm.black_box_y > 10 && gm.origin_x >= 0 && gm.origin_y <= tm.ascent);
    assert(static_cast<int>(gm.origin_y) - static_cast<int>(gm.black_box_y) >= -tm.descent);
    assert(gm.cell_inc_x == f->Advance(gH) && gm.cell_inc_y == 0 && gm.cell_inc_x >= static_cast<int>(gm.black_box_x));
    std::vector<uint8_t> gray(gray_size, 0xEE);
    assert(f->GlyphOutline(gH, gt::kGgoGray8, id, &gm, gray.data(), gray_size - 1) == gt::kGdiError); // buffer too small
    assert(f->GlyphOutline(gH, gt::kGgoGray8, id, &gm, gray.data(), gray_size) == gray_size);
    int full = 0, max_level = 0;
    for (uint32_t y = 0; y < gm.black_box_y; ++y)
        for (uint32_t x = 0; x < gpitch; ++x) {
            const uint8_t v = gray[y * gpitch + x];
            max_level = std::max<int>(max_level, v);
            if (v == 64) ++full;
            if (x >= gm.black_box_x) assert(v == 0); // the DWORD padding is zero
        }
    assert(max_level == 64 && full > 20); // the stems of an H are fully covered; levels never exceed 64
    // The black box is tight: the first and last rows and columns have ink.
    auto row_ink = [&](uint32_t y) { int s = 0; for (uint32_t x = 0; x < gm.black_box_x; ++x) s += gray[y * gpitch + x]; return s; };
    auto col_ink = [&](uint32_t x) { int s = 0; for (uint32_t y = 0; y < gm.black_box_y; ++y) s += gray[y * gpitch + x]; return s; };
    assert(row_ink(0) && row_ink(gm.black_box_y - 1) && col_ink(0) && col_ink(gm.black_box_x - 1));

    for (uint32_t fmt : {gt::kGgoGray2, gt::kGgoGray4}) {
        gt::GlyphMetrics g2;
        const uint32_t n = f->GlyphOutline(gH, fmt, id, &g2, nullptr, 0);
        std::vector<uint8_t> b(n);
        assert(n == gray_size && f->GlyphOutline(gH, fmt, id, &g2, b.data(), n) == n);
        const int top = fmt == gt::kGgoGray2 ? 4 : 16;
        int mx = 0;
        for (uint8_t v : b) mx = std::max<int>(mx, v);
        assert(mx == top && g2.black_box_x == gm.black_box_x && g2.origin_y == gm.origin_y);
    }

    gt::GlyphMetrics gb;
    const uint32_t mono_size = f->GlyphOutline(gH, gt::kGgoBitmap | gt::kGgoUnhinted, id, &gb, nullptr, 0);
    const uint32_t mpitch = (gb.black_box_x + 31) / 32 * 4;
    assert(mono_size == mpitch * gb.black_box_y && gb.black_box_x == gm.black_box_x && gb.black_box_y == gm.black_box_y);
    std::vector<uint8_t> mono(mono_size);
    assert(f->GlyphOutline(gH, gt::kGgoBitmap, id, &gb, mono.data(), mono_size) == mono_size);
    int bits = 0;
    for (uint32_t y = 0; y < gb.black_box_y; ++y)
        for (uint32_t x = 0; x < gb.black_box_x; ++x)
            if (mono[y * mpitch + (x >> 3)] & (0x80 >> (x & 7))) {
                ++bits;
                assert(gray[y * gpitch + x] > 0); // an aliased pixel is never outside the anti-aliased coverage
            }
    assert(bits > 20);

    // A space has no bitmap: 0 bytes and a 1 x 1 black box; GGO_METRICS succeeds; outlines are not produced here.
    gt::GlyphMetrics gs;
    assert(f->GlyphOutline(f->GlyphOf(' '), gt::kGgoGray8, id, &gs, nullptr, 0) == 0);
    assert(gs.black_box_x == 1 && gs.black_box_y == 1 && gs.cell_inc_x > 0);
    assert(f->GlyphOutline(gH, gt::kGgoMetrics, id, &gs, nullptr, 0) == 1 && gs.black_box_x == gm.black_box_x);
    assert(f->GlyphOutline(gH, gt::kGgoNative, id, &gs, nullptr, 0) == gt::kGdiError);

    // MAT2 scale x2: the black box and the advance double (to within the rounding of the box edges).
    gt::Mat2 two;
    two.m11 = two.m22 = 2;
    uint8_t fixed[16] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0};
    const gt::Mat2 parsed = gt::Mat2::FromFixed(fixed);
    assert(parsed.m11 == 2 && parsed.m22 == 2 && parsed.m12 == 0 && !parsed.Identity() && gt::Mat2{}.Identity());
    gt::GlyphMetrics g2x;
    assert(f->GlyphOutline(gH, gt::kGgoGray8, two, &g2x, nullptr, 0) != gt::kGdiError);
    assert(std::abs(static_cast<int>(g2x.black_box_x) - 2 * static_cast<int>(gm.black_box_x)) <= 2);
    assert(std::abs(static_cast<int>(g2x.black_box_y) - 2 * static_cast<int>(gm.black_box_y)) <= 2);
    assert(std::abs(g2x.cell_inc_x - 2 * gm.cell_inc_x) <= 1);

    uint8_t gmb[20];
    gm.ToGlyphMetrics(gmb);
    uint32_t bbx = 0;
    int16_t inc = 0;
    std::memcpy(&bbx, gmb, 4);
    std::memcpy(&inc, gmb + 16, 2);
    assert(bbx == gm.black_box_x && inc == gm.cell_inc_x);

    // Render (ExtTextOut's coverage) agrees with GetGlyphOutline's metrics.
    const gt::Coverage cov = f->Render(gH, true);
    assert(cov.w == static_cast<int>(gm.black_box_x) && cov.h == static_cast<int>(gm.black_box_y) && cov.gm.origin_x == gm.origin_x);

    assert(!table.RemoveMemory(0x1234) && table.RemoveMemory(0xFA0000) && !table.RemoveMemory(0xFA0000));
    std::puts("[test_x64_gdi_text] AddFontMemResourceEx font, mapper, TEXTMETRIC, GetGlyphOutline GRAY2/4/8, BITMAP, METRICS, MAT2 OK");
}

void TestMapperAndSimulations() {
    gt::FontTable table;
    // An unknown face falls back to Arial (variable pitch, FF_DONTCARE).
    assert(table.MappedFamily(Lf(u"NoSuchFace XYZ", -16)) == u"Arial");
    // A full name picks that face: Georgia Bold is a real bold face, not a simulation.
    const auto gb = table.Realize(Lf(u"Georgia Bold", -16, 400));
    assert(gb->FaceName() == u"Georgia" && gb->Metrics().weight == 700 && !gb->SimulatedBold());
    // A bold request on a family with a bold face picks it.
    const auto ab = table.Realize(Lf(u"Arial", -16, 700));
    assert(ab->Metrics().weight == 700 && !ab->SimulatedBold());
    // Microsoft Sans Serif has only a regular face on the Mac: bold and italic are simulated.
    const auto ms = table.Realize(Lf(u"Microsoft Sans Serif", -16));
    if (ms->FaceName() == u"Microsoft Sans Serif") {
        const auto msb = table.Realize(Lf(u"Microsoft Sans Serif", -16, 700));
        assert(msb->SimulatedBold() && msb->Metrics().weight == 700);
        const uint16_t g = ms->GlyphOf('A');
        assert(msb->Advance(g) == ms->Advance(g) + 1 && msb->MetricsOf(g).black_box_x == ms->MetricsOf(g).black_box_x + 1);
        const auto msi = table.Realize(Lf(u"Microsoft Sans Serif", -16, 400, true));
        assert(msi->SimulatedItalic() && msi->Metrics().italic == 1);
        // MS Shell Dlg is Microsoft Sans Serif through Windows' default FontSubstitutes.
        assert(table.MappedFamily(Lf(u"MS Shell Dlg", -11)) == u"Microsoft Sans Serif");
    } else {
        std::puts("[test_x64_gdi_text] Microsoft Sans Serif not installed: simulations not checked");
    }
    // Courier New is fixed pitch: FF_MODERN and no TMPF_FIXED_PITCH bit.
    const auto cn = table.Realize(Lf(u"Courier New", -16));
    if (cn->FaceName() == u"Courier New") assert(cn->Metrics().pitch_and_family == (0x30 | 2 | 4));
    std::puts("[test_x64_gdi_text] mapper (full names, fallback, substitutes), bold / italic simulation, pitch and family OK");
}

} // namespace

int main() {
    TestMemoryFontAndMetrics();
    TestMapperAndSimulations();
    return 0;
}

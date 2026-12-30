// gdi32 for PE32+ guests (see the header): GDI object registry, device contexts, bitmaps / DIBs, raster operations, device
// caps and the text-state calls. Structure layouts are the x64 ones from wingdi.h: BITMAP 32 (bmType 0, bmWidth 4, bmHeight 8,
// bmWidthBytes 12, bmPlanes 16, bmBitsPixel 18, bmBits 24); DIBSECTION 104 (dsBm 0, dsBmih 32, dsBitfields[3] 72, dshSection 88,
// dsOffset 96); BITMAPINFOHEADER 40 (biSize 0, biWidth 4, biHeight 8, biPlanes 12, biBitCount 14, biCompression 16,
// biSizeImage 20, biXPelsPerMeter 24, biYPelsPerMeter 28, biClrUsed 32, biClrImportant 36); LOGBRUSH 16 (lbStyle 0, lbColor 4,
// lbHatch 8); LOGPEN 16 (lopnStyle 0, lopnWidth.x 4, lopnColor 12); LOGFONTW 92 / LOGFONTA 60 (lfFaceName at 28); TEXTMETRICW 60.

#include "macky/x64_recomp/x64_shims_gdi32.hpp"

#include "macky/dxgi/dxgi_device.hpp"
#include "macky/x64_recomp/x64_gdi_text.hpp"
#include "macky/x64_recomp/x64_shims_locale.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace macky {

namespace {

using R = X64CpuState;

constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kErrorInvalidHandle = 6, kErrorNotEnoughMemory = 8, kErrorInvalidParameter = 87;
constexpr uint32_t kClrInvalid = 0xFFFFFFFFu, kGdiError = 0xFFFFFFFFu;

// OBJ_* (GetObjectType / GetCurrentObject).
constexpr uint32_t kObjPen = 1, kObjBrush = 2, kObjDc = 3, kObjPal = 5, kObjFont = 6, kObjBitmap = 7, kObjMemDc = 10;
constexpr uint64_t kWindowDcTag = 0x0D;       // user32 GetDC / BeginPaint: 0x0D000000 | hwnd
constexpr uint32_t kStockObjectCount = 20;

// GDI stock objects (GetStockObject 0..19): handles in the Windows 10 GDI-table style (type in bits 16..23: brush 0x90, pen 0x30,
// font 0x0A, palette 0x8A), constant for the process, never freed. Index 9 is not a stock object.
constexpr uint64_t StockObjectHandle(uint32_t i) {
    if (i >= kStockObjectCount || i == 9) return 0;
    if (i <= 5 || i == 18) return 0x01900010ull + i; // brushes + DC_BRUSH
    if (i <= 8 || i == 19) return 0x01300010ull + i; // pens + DC_PEN
    if (i == 15) return 0x018A0010ull + i;           // DEFAULT_PALETTE
    return 0x000A0010ull + i;                        // fonts (10..14, 16, 17)
}
// Stock index of a handle, or -1.
int StockIndex(uint64_t h) {
    if (!h) return -1;
    for (uint32_t i = 0; i < kStockObjectCount; ++i)
        if (StockObjectHandle(i) == h) return static_cast<int>(i);
    return -1;
}
uint32_t StockObjectType(uint64_t h) {
    const int i = StockIndex(h);
    if (i < 0) return 0;
    if (i <= 5 || i == 18) return kObjBrush;
    if (i <= 8 || i == 19) return kObjPen;
    return i == 15 ? kObjPal : kObjFont;
}
constexpr uint64_t kStockMonoBitmap = 0x01850010ull; // the 1x1 monochrome bitmap every new memory DC starts with
constexpr uint32_t kBlackPen = 7, kWhiteBrush = 0, kSystemFont = 13, kNullBrush = 5, kNullPen = 8, kDcBrush = 18;

// A device-independent picture decoded to COLORREFs (0x00BBGGRR), top-down.
struct Img {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
};

// One GDI object. Only the fields of its type are used.
struct Obj {
    uint32_t type = 0;
    bool stock = false;
    // bitmap / DIB section
    int32_t w = 0, h = 0;
    uint16_t bpp = 0;
    bool dib = false, topdown = true;
    uint32_t stride = 0;
    uint64_t bits_va = 0;          // DIB section pixels (guest heap)
    std::vector<uint8_t> host;     // DDB pixels
    std::vector<uint32_t> table;   // COLORREF colour table of <= 8 bpp
    bool bitfields = false;
    uint32_t masks[3] = {0, 0, 0};
    int32_t xppm = 0, yppm = 0;
    uint32_t clr_used = 0;
    // brush (LOGBRUSH), pen (LOGPEN)
    uint32_t style = 0, color = 0;
    uint64_t hatch = 0;
    int32_t pen_width = 0;
    // font (LOGFONTW bytes), palette (PALETTEENTRY words)
    std::vector<uint8_t> logfont;
    std::vector<uint32_t> entries;
};

struct Dc {
    bool mem = false;
    uint64_t bitmap = kStockMonoBitmap, brush = StockObjectHandle(kWhiteBrush), pen = StockObjectHandle(kBlackPen),
             font = StockObjectHandle(kSystemFont), palette = 0; // 0: DEFAULT_PALETTE
    uint32_t bk_color = 0x00FFFFFFu, text_color = 0, dc_brush = 0x00FFFFFFu, dc_pen = 0;
    int32_t bk_mode = 2, map_mode = 1, org_x = 0, org_y = 0; // OPAQUE, MM_TEXT
};

struct Gdi {
    std::mutex mu;
    std::map<uint64_t, Obj> objs;
    std::map<uint64_t, Dc> dcs;
    std::set<uint64_t> font_resources;
    gditext::FontTable fonts;
    std::set<std::string> logged;
    uint64_t next_bitmap = 0x01850100ull, next_brush = 0x01900100ull, next_pen = 0x01300100ull, next_font = 0x000A0100ull,
             next_pal = 0x018A0100ull, next_mem_dc = 0x0E010000ull, next_font_res = 0x00FA0000ull;

    Gdi() {
        Obj m;
        m.type = kObjBitmap;
        m.stock = true;
        m.w = m.h = 1;
        m.bpp = 1;
        m.stride = 4;
        m.host.assign(4, 0);
        objs[kStockMonoBitmap] = std::move(m);
    }
    void LogOnce(const std::string& what) {
        if (logged.insert(what).second) std::fprintf(stderr, "[x64 gdi32] %s\n", what.c_str());
    }
    // The DC behind a handle: a window DC appears the first time it is used; a memory DC only after CreateCompatibleDC.
    Dc* FindDc(uint64_t h) {
        if ((h >> 24) == kWindowDcTag) return &dcs[h];
        const auto it = dcs.find(h);
        return it == dcs.end() ? nullptr : &it->second;
    }
    Obj* FindObj(uint64_t h) {
        const auto it = objs.find(h);
        return it == objs.end() ? nullptr : &it->second;
    }
};

struct Ctx {
    X64HybridExecutor& e;
    X64CpuState& cpu;
    Gdi& g;
    uint64_t a[14] = {};
    int32_t I(int i) const { return static_cast<int32_t>(a[i]); }
    uint32_t U(int i) const { return static_cast<uint32_t>(a[i]); }
};

uint64_t Teb(const X64CpuState& cpu) { return cpu.gs_base ? cpu.gs_base : X64HybridExecutor::kTebVa; }
void SetLastError(Ctx& c, uint32_t code) { c.e.WriteU32(Teb(c.cpu) + kTebLastError, code); }
void Ret(Ctx& c, uint64_t v) { c.cpu.gpr[R::RAX] = v; }
void Ret32(Ctx& c, uint32_t v) { c.cpu.gpr[R::RAX] = v; }
void Fail(Ctx& c, uint32_t err, uint64_t ret = 0) {
    SetLastError(c, err);
    Ret(c, ret);
}

// ---- pixels ------------------------------------------------------------------------------------------------------------

uint32_t StrideOf(int64_t w, int bpp) { return static_cast<uint32_t>(((w * bpp + 31) / 32) * 4); }

bool ValidBpp(int bpp) { return bpp == 1 || bpp == 4 || bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32; }

bool Mono(const Obj& b) { return b.bpp == 1 && b.table.empty(); }

uint32_t Gray(uint32_t c) { return ((c & 0xFF) * 30 + ((c >> 8) & 0xFF) * 59 + ((c >> 16) & 0xFF) * 11) / 100; }

uint32_t Extract(uint32_t v, uint32_t mask) {
    if (!mask) return 0;
    const int shift = __builtin_ctz(mask);
    const uint32_t m = mask >> shift, val = (v & mask) >> shift;
    return m == 0xFF ? val : (val * 255 + m / 2) / m;
}
uint32_t Insert(uint32_t v8, uint32_t mask) {
    if (!mask) return 0;
    const int shift = __builtin_ctz(mask);
    const uint32_t m = mask >> shift;
    return ((v8 * m + 127) / 255) << shift & mask;
}

size_t RowOffset(const Obj& b, int y) { return static_cast<size_t>(b.topdown ? y : b.h - 1 - y) * b.stride; }

bool ReadRow(X64HybridExecutor& e, const Obj& b, int y, std::vector<uint8_t>& row) {
    row.resize(b.stride);
    if (b.bits_va) return e.ReadMem(b.bits_va + RowOffset(b, y), row.data(), b.stride);
    const size_t off = RowOffset(b, y);
    if (off + b.stride > b.host.size()) return false;
    std::memcpy(row.data(), b.host.data() + off, b.stride);
    return true;
}
bool WriteRow(X64HybridExecutor& e, Obj& b, int y, const std::vector<uint8_t>& row) {
    if (b.bits_va) return e.WriteMem(b.bits_va + RowOffset(b, y), row.data(), b.stride);
    const size_t off = RowOffset(b, y);
    if (off + b.stride > b.host.size()) return false;
    std::memcpy(b.host.data() + off, row.data(), b.stride);
    return true;
}

uint32_t Decode(const Obj& b, const uint8_t* row, int x) {
    switch (b.bpp) {
        case 1: {
            const uint32_t i = (row[x >> 3] >> (7 - (x & 7))) & 1;
            return i < b.table.size() ? b.table[i] : (i ? 0x00FFFFFFu : 0u);
        }
        case 4: {
            const uint32_t i = (x & 1) ? (row[x >> 1] & 15) : (row[x >> 1] >> 4);
            return i < b.table.size() ? b.table[i] : i * 17 * 0x010101u;
        }
        case 8: {
            const uint32_t i = row[x];
            return i < b.table.size() ? b.table[i] : i * 0x010101u;
        }
        case 16: {
            uint16_t v;
            std::memcpy(&v, row + 2 * x, 2);
            if (b.bitfields) return Extract(v, b.masks[0]) | Extract(v, b.masks[1]) << 8 | Extract(v, b.masks[2]) << 16;
            const uint32_t r = (v >> 10) & 31, g = (v >> 5) & 31, bl = v & 31;
            return ((r << 3) | (r >> 2)) | ((g << 3) | (g >> 2)) << 8 | ((bl << 3) | (bl >> 2)) << 16;
        }
        case 24: return row[3 * x + 2] | row[3 * x + 1] << 8 | row[3 * x] << 16;
        default: {
            if (b.bitfields) {
                uint32_t v;
                std::memcpy(&v, row + 4 * x, 4);
                return Extract(v, b.masks[0]) | Extract(v, b.masks[1]) << 8 | Extract(v, b.masks[2]) << 16;
            }
            return row[4 * x + 2] | row[4 * x + 1] << 8 | row[4 * x] << 16;
        }
    }
}

// Closest entry of a colour table (squared RGB distance); the last answer is remembered, blits repeat colours a lot.
struct Nearest {
    uint32_t last_c = 0xFFFFFFFFu, last_i = 0;
    uint32_t Find(const std::vector<uint32_t>& t, uint32_t c) {
        if (c == last_c) return last_i;
        uint32_t best = 0;
        int64_t bd = INT64_MAX;
        for (uint32_t i = 0; i < t.size(); ++i) {
            const int dr = int(c & 0xFF) - int(t[i] & 0xFF), dg = int((c >> 8) & 0xFF) - int((t[i] >> 8) & 0xFF),
                      db = int((c >> 16) & 0xFF) - int((t[i] >> 16) & 0xFF);
            const int64_t d = int64_t(dr) * dr + int64_t(dg) * dg + int64_t(db) * db;
            if (d < bd) { bd = d; best = i; if (!d) break; }
        }
        last_c = c;
        last_i = best;
        return best;
    }
};

void Encode(const Obj& b, uint8_t* row, int x, uint32_t c, Nearest& nn) {
    const uint32_t r = c & 0xFF, g = (c >> 8) & 0xFF, bl = (c >> 16) & 0xFF;
    switch (b.bpp) {
        case 1: case 4: case 8: {
            uint32_t i;
            if (!b.table.empty()) i = nn.Find(b.table, c);
            else if (b.bpp == 1) i = Gray(c) >= 128 ? 1 : 0;
            else i = b.bpp == 4 ? (Gray(c) + 8) / 17 : Gray(c);
            if (b.bpp == 1) {
                const uint8_t m = static_cast<uint8_t>(1u << (7 - (x & 7)));
                row[x >> 3] = static_cast<uint8_t>(i ? (row[x >> 3] | m) : (row[x >> 3] & ~m));
            } else if (b.bpp == 4) {
                row[x >> 1] = static_cast<uint8_t>((x & 1) ? ((row[x >> 1] & 0xF0) | (i & 15)) : ((row[x >> 1] & 0x0F) | (i << 4)));
            } else {
                row[x] = static_cast<uint8_t>(i);
            }
            break;
        }
        case 16: {
            uint16_t v;
            if (b.bitfields) v = static_cast<uint16_t>(Insert(r, b.masks[0]) | Insert(g, b.masks[1]) | Insert(bl, b.masks[2]));
            else v = static_cast<uint16_t>(((r >> 3) << 10) | ((g >> 3) << 5) | (bl >> 3));
            std::memcpy(row + 2 * x, &v, 2);
            break;
        }
        case 24: row[3 * x] = static_cast<uint8_t>(bl); row[3 * x + 1] = static_cast<uint8_t>(g); row[3 * x + 2] = static_cast<uint8_t>(r); break;
        default: {
            if (b.bitfields) {
                const uint32_t v = Insert(r, b.masks[0]) | Insert(g, b.masks[1]) | Insert(bl, b.masks[2]);
                std::memcpy(row + 4 * x, &v, 4);
            } else {
                row[4 * x] = static_cast<uint8_t>(bl); row[4 * x + 1] = static_cast<uint8_t>(g); row[4 * x + 2] = static_cast<uint8_t>(r);
            }
        }
    }
}

// Reads the rectangle (already inside the bitmap) as COLORREFs.
bool ReadRect(X64HybridExecutor& e, const Obj& b, int x0, int y0, int w, int h, Img& out) {
    out.w = w;
    out.h = h;
    out.px.assign(static_cast<size_t>(w) * h, 0);
    std::vector<uint8_t> row;
    for (int y = 0; y < h; ++y) {
        if (!ReadRow(e, b, y0 + y, row)) return false;
        for (int x = 0; x < w; ++x) out.px[static_cast<size_t>(y) * w + x] = Decode(b, row.data(), x0 + x);
    }
    return true;
}
bool WriteRect(X64HybridExecutor& e, Obj& b, int x0, int y0, const Img& in) {
    std::vector<uint8_t> row;
    Nearest nn;
    for (int y = 0; y < in.h; ++y) {
        if (!ReadRow(e, b, y0 + y, row)) return false;
        for (int x = 0; x < in.w; ++x) Encode(b, row.data(), x0 + x, in.px[static_cast<size_t>(y) * in.w + x], nn);
        if (!WriteRow(e, b, y0 + y, row)) return false;
    }
    return true;
}

// ---- BITMAPINFO --------------------------------------------------------------------------------------------------------

struct Dib {
    bool core = false;
    uint32_t hdr = 40;
    int32_t w = 0, h = 0; // h > 0
    bool topdown = false;
    uint16_t bpp = 0;
    uint32_t compression = 0, size_image = 0, clr_used = 0, clr_imp = 0;
    int32_t xppm = 0, yppm = 0;
    bool bitfields = false;
    uint32_t masks[3] = {0, 0, 0};
    std::vector<uint32_t> table;
};
constexpr uint32_t kBiRgb = 0, kBiBitfields = 3, kDibRgbColors = 0, kDibPalColors = 1;

// `pal` is the DC's palette for DIB_PAL_COLORS (null: a grey ramp). False for a header that cannot be read or a format that is
// not supported (RLE, JPEG, PNG, a bit count outside 1/4/8/16/24/32, absurd dimensions).
bool ParseBmi(X64HybridExecutor& e, uint64_t va, uint32_t usage, const std::vector<uint32_t>* pal, Dib& d) {
    uint8_t b[40] = {};
    uint32_t size = 0;
    if (!va || !e.ReadU32(va, size)) return false;
    d.hdr = size;
    int64_t h = 0;
    if (size == 12) {
        if (!e.ReadMem(va, b, 12)) return false;
        d.core = true;
        uint16_t w16, h16;
        std::memcpy(&w16, b + 4, 2);
        std::memcpy(&h16, b + 6, 2);
        std::memcpy(&d.bpp, b + 10, 2);
        d.w = w16;
        h = h16;
    } else if (size >= 40) {
        if (!e.ReadMem(va, b, 40)) return false;
        std::memcpy(&d.w, b + 4, 4);
        int32_t h32;
        std::memcpy(&h32, b + 8, 4);
        h = h32;
        std::memcpy(&d.bpp, b + 14, 2);
        std::memcpy(&d.compression, b + 16, 4);
        std::memcpy(&d.size_image, b + 20, 4);
        std::memcpy(&d.xppm, b + 24, 4);
        std::memcpy(&d.yppm, b + 28, 4);
        std::memcpy(&d.clr_used, b + 32, 4);
        std::memcpy(&d.clr_imp, b + 36, 4);
    } else {
        return false;
    }
    d.topdown = h < 0;
    d.h = static_cast<int32_t>(h < 0 ? -h : h);
    if (d.w <= 0 || d.h <= 0 || d.w > 65536 || d.h > 65536 || !ValidBpp(d.bpp)) return false;
    if (static_cast<uint64_t>(StrideOf(d.w, d.bpp)) * d.h > 0x40000000ull) return false;
    uint64_t table_va = va + size;
    if (!d.core) {
        if (d.compression != kBiRgb && d.compression != kBiBitfields) return false;
        if (d.compression == kBiBitfields) {
            if (d.bpp != 16 && d.bpp != 32) return false;
            const uint64_t mva = size >= 52 ? va + 40 : va + size;
            if (!e.ReadMem(mva, d.masks, 12)) return false;
            d.bitfields = true;
            if (size == 40) table_va += 12;
        }
    }
    if (d.bpp <= 8) {
        uint32_t n = d.core ? (1u << d.bpp) : (d.clr_used ? d.clr_used : (1u << d.bpp));
        if (n > (1u << d.bpp)) return false;
        d.table.resize(n);
        if (usage == kDibPalColors) {
            std::vector<uint16_t> idx(n);
            if (!e.ReadMem(table_va, idx.data(), n * 2ull)) return false;
            for (uint32_t i = 0; i < n; ++i)
                d.table[i] = pal && idx[i] < pal->size() ? ((*pal)[idx[i]] & 0x00FFFFFFu) : idx[i] * 0x010101u;
        } else {
            const uint32_t step = d.core ? 3 : 4;
            std::vector<uint8_t> raw(static_cast<size_t>(n) * step);
            if (!e.ReadMem(table_va, raw.data(), raw.size())) return false;
            for (uint32_t i = 0; i < n; ++i) d.table[i] = raw[i * step + 2] | raw[i * step + 1] << 8 | raw[i * step] << 16;
        }
    }
    return true;
}

// A transient bitmap that views a DIB's pixel block in guest memory (`lines` scan lines of it).
Obj DibView(const Dib& d, uint64_t bits_va, int32_t lines) {
    Obj o;
    o.type = kObjBitmap;
    o.dib = true;
    o.w = d.w;
    o.h = lines;
    o.bpp = d.bpp;
    o.topdown = d.topdown;
    o.stride = StrideOf(d.w, d.bpp);
    o.bits_va = bits_va;
    o.table = d.table;
    o.bitfields = d.bitfields;
    std::memcpy(o.masks, d.masks, sizeof(o.masks));
    return o;
}

// ---- raster operations -------------------------------------------------------------------------------------------------

// ROP3: the high byte of the ROP code is the truth table over (P, S, D) with the index P*4 + S*2 + D.
uint32_t Rop3(uint8_t t, uint32_t p, uint32_t s, uint32_t d) {
    uint32_t r = 0;
    for (int i = 0; i < 8; ++i)
        if ((t >> i) & 1) r |= ((i & 4) ? p : ~p) & ((i & 2) ? s : ~s) & ((i & 1) ? d : ~d);
    return r & 0x00FFFFFFu;
}
bool RopBit(uint8_t t, int p, int s, int d) { return (t >> (p * 4 + s * 2 + d)) & 1; }
bool RopUsesSource(uint8_t t) {
    for (int p = 0; p < 2; ++p) for (int d = 0; d < 2; ++d) if (RopBit(t, p, 0, d) != RopBit(t, p, 1, d)) return true;
    return false;
}
bool RopUsesPattern(uint8_t t) {
    for (int s = 0; s < 2; ++s) for (int d = 0; d < 2; ++d) if (RopBit(t, 0, s, d) != RopBit(t, 1, s, d)) return true;
    return false;
}

// The brush a DC paints with: false for a NULL brush (nothing is painted by a pattern ROP), else the solid colour (hatched
// and pattern brushes are painted as their colour).
bool PatternColor(Gdi& g, const Dc& dc, uint32_t* color) {
    const int si = StockIndex(dc.brush);
    if (si >= 0) {
        static const uint32_t kStock[6] = {0x00FFFFFFu, 0x00C0C0C0u, 0x00808080u, 0x00404040u, 0u, 0u};
        if (si == static_cast<int>(kNullBrush)) return false;
        *color = si == static_cast<int>(kDcBrush) ? dc.dc_brush : kStock[si];
        return true;
    }
    const Obj* o = g.FindObj(dc.brush);
    if (!o || o->style == 1) return false; // BS_NULL
    *color = o->color;
    return true;
}

// The pixels a blit writes into: the selected bitmap of a memory DC; a window DC has none (the game presents through D3D).
Obj* DcBitmap(Gdi& g, const Dc& dc) { return dc.mem ? g.FindObj(dc.bitmap) : nullptr; }

// Copies / stretches `src` (a region of a memory DC, or nothing) onto `dst` with the ternary `rop`. Signed extents mirror, as
// in StretchBlt when the signs of the source and destination differ. Coordinates are device coordinates (the window origin is
// already applied). Out-of-bitmap source pixels read as black.
void StretchCore(Ctx& c, Obj& dst, const Dc& ddc, int dx, int dy, int dw, int dh, const Obj* src, const Dc* sdc, int sx, int sy,
                 int sw, int sh, uint8_t rop, bool has_pat, uint32_t pat) {
    const int adw = std::abs(dw), adh = std::abs(dh);
    if (!adw || !adh) return;
    const int left = std::min(dx, dx + dw), top = std::min(dy, dy + dh);
    const int cx0 = std::max(left, 0), cy0 = std::max(top, 0);
    const int cx1 = std::min<int64_t>(int64_t(left) + adw, dst.w), cy1 = std::min<int64_t>(int64_t(top) + adh, dst.h);
    if (cx0 >= cx1 || cy0 >= cy1) return;

    const bool uses_src = RopUsesSource(rop), uses_pat = RopUsesPattern(rop);
    if (uses_pat && !has_pat) return; // a NULL brush paints nothing
    Img simg;
    int asw = 0, ash = 0, sleft = 0, stop = 0, rx0 = 0, ry0 = 0;
    bool mirror_x = false, mirror_y = false, smono = false;
    if (uses_src) {
        asw = std::abs(sw);
        ash = std::abs(sh);
        if (!asw || !ash) return;
        sleft = std::min(sx, sx + sw);
        stop = std::min(sy, sy + sh);
        mirror_x = (dw < 0) != (sw < 0);
        mirror_y = (dh < 0) != (sh < 0);
        if (src) {
            smono = Mono(*src);
            rx0 = std::max(sleft, 0);
            ry0 = std::max(stop, 0);
            const int rx1 = std::min<int64_t>(int64_t(sleft) + asw, src->w), ry1 = std::min<int64_t>(int64_t(stop) + ash, src->h);
            if (rx0 < rx1 && ry0 < ry1) ReadRect(c.e, *src, rx0, ry0, rx1 - rx0, ry1 - ry0, simg);
        }
    }
    Img dimg;
    if (!ReadRect(c.e, dst, cx0, cy0, cx1 - cx0, cy1 - cy0, dimg)) return;
    const bool dmono = Mono(dst);
    for (int y = cy0; y < cy1; ++y) {
        int64_t sy_rel = 0;
        if (uses_src) {
            sy_rel = (int64_t(y - top) * ash) / adh;
            if (mirror_y) sy_rel = ash - 1 - sy_rel;
        }
        for (int x = cx0; x < cx1; ++x) {
            uint32_t s = 0;
            if (uses_src) {
                int64_t sx_rel = (int64_t(x - left) * asw) / adw;
                if (mirror_x) sx_rel = asw - 1 - sx_rel;
                const int64_t px = sleft + sx_rel - rx0, py = stop + sy_rel - ry0;
                if (px >= 0 && py >= 0 && px < simg.w && py < simg.h) s = simg.px[static_cast<size_t>(py) * simg.w + px];
                if (smono && !dmono) s = s ? ddc.bk_color : ddc.text_color;       // mono -> colour: 1 = background, 0 = text
                else if (!smono && dmono && sdc) s = (s == sdc->bk_color) ? 0x00FFFFFFu : 0u; // colour -> mono: the background becomes 1
            }
            uint32_t& d = dimg.px[static_cast<size_t>(y - cy0) * dimg.w + (x - cx0)];
            d = rop == 0xCC ? s : Rop3(rop, pat, s, d);
        }
    }
    WriteRect(c.e, dst, cx0, cy0, dimg);
}

// ---- fonts and text (rasterised by x64_gdi_text on CoreText) -----------------------------------------------------------------

constexpr size_t kLogFontW = 92, kLogFontA = 60;

std::vector<uint8_t> StockLogFont(int idx) {
    std::vector<uint8_t> lf(kLogFontW, 0);
    int32_t height = 16, weight = 400;
    const char* face = "System";
    uint8_t charset = 0, pitch = 0x31;
    switch (idx) {
        case 10: height = 12; face = "Terminal"; charset = 255; pitch = 0x31; break;
        case 11: height = 12; face = "Courier"; pitch = 0x31; break;
        case 12: height = 12; face = "MS Sans Serif"; pitch = 0x32; break;
        case 16: height = 15; face = "Fixedsys"; pitch = 0x31; break;
        case 17: height = -12; face = "Segoe UI"; pitch = 0x32; break;
        default: weight = 700; break; // SYSTEM_FONT, DEVICE_DEFAULT_FONT
    }
    std::memcpy(&lf[0], &height, 4);
    std::memcpy(&lf[16], &weight, 4);
    lf[23] = charset;
    lf[27] = pitch;
    for (size_t i = 0; face[i] && i < 31; ++i) lf[28 + 2 * i] = static_cast<uint8_t>(face[i]);
    return lf;
}

std::u16string ReadW(const X64HybridExecutor& e, uint64_t va, size_t n) {
    std::u16string s(std::min<size_t>(n, 1 << 16), u'\0');
    if (!va || (!s.empty() && !e.ReadMem(va, s.data(), s.size() * 2))) s.clear();
    return s;
}

// ---- screen metrics ----------------------------------------------------------------------------------------------------

void ScreenSize(int32_t* w, int32_t* h, int32_t* hz) {
    static const struct S {
        int32_t w = 1920, h = 1080, hz = 60;
        S() {
            const auto outs = dxgi::EnumerateOutputs();
            if (!outs.empty()) {
                w = outs.front().right - outs.front().left;
                h = outs.front().bottom - outs.front().top;
                if (outs.front().refresh.Denominator) hz = static_cast<int32_t>(outs.front().refresh.Numerator / outs.front().refresh.Denominator);
            }
        }
    } s;
    *w = s.w;
    *h = s.h;
    *hz = s.hz;
}

// ---- object lifetime ---------------------------------------------------------------------------------------------------

bool BitmapSelected(Gdi& g, uint64_t h) {
    for (const auto& kv : g.dcs) if (kv.second.mem && kv.second.bitmap == h) return true;
    return false;
}

void ReleaseBitmap(Ctx& c, Obj& o) {
    if (o.bits_va) c.e.HeapFree(o.bits_va);
}

// A new DDB of the given format, zero filled.
uint64_t NewBitmap(Ctx& c, int32_t w, int32_t h, int bpp, const std::vector<uint32_t>& table) {
    if (w <= 0 || h <= 0 || w > 65536 || h > 65536 || !ValidBpp(bpp) || static_cast<uint64_t>(StrideOf(w, bpp)) * h > 0x40000000ull) {
        Fail(c, kErrorInvalidParameter);
        return 0;
    }
    Obj o;
    o.type = kObjBitmap;
    o.w = w;
    o.h = h;
    o.bpp = static_cast<uint16_t>(bpp);
    o.stride = StrideOf(w, bpp);
    o.host.assign(static_cast<size_t>(o.stride) * h, 0);
    o.table = table;
    const uint64_t hd = c.g.next_bitmap;
    c.g.next_bitmap += 4;
    c.g.objs[hd] = std::move(o);
    return hd;
}

// Format of a bitmap compatible with `dc`: its selected bitmap's depth (memory DC) or the 32-bit display.
void CompatibleFormat(Gdi& g, const Dc& dc, int* bpp, std::vector<uint32_t>* table) {
    *bpp = 32;
    table->clear();
    if (!dc.mem) return;
    if (const Obj* b = g.FindObj(dc.bitmap)) { *bpp = b->bpp; *table = b->table; }
}

} // namespace

void RegisterX64Gdi32Shims(X64HybridExecutor& ex) {
    auto st = std::make_shared<Gdi>();
    using H = std::function<void(Ctx&)>;
    auto reg = [&ex, st](const char* name, H body) {
        X64HybridExecutor::ImportHandler h = [st, body](X64CpuState& cpu, X64HybridExecutor& e) {
            Ctx c{e, cpu, *st};
            for (int i = 0; i < 14; ++i) c.a[i] = e.Arg(i);
            std::lock_guard<std::mutex> lock(st->mu);
            body(c);
            return true;
        };
        ex.RegisterImport(name, h);
        ex.RegisterImport(std::string("gdi32.dll!") + name, h);
    };

    // ---- stock objects, object type, deletion -------------------------------------------------------------------------
    // HGDIOBJ GetStockObject(int i): NULL (no last error) for an index outside 0..19 and for 9.
    reg("GetStockObject", [](Ctx& c) { Ret(c, StockObjectHandle(c.U(0))); });
    // DWORD GetObjectType(HGDIOBJ): OBJ_* of an object or DC; 0 + ERROR_INVALID_HANDLE for anything else.
    reg("GetObjectType", [](Ctx& c) {
        uint32_t t = StockObjectType(c.a[0]);
        if (!t) {
            if (const Obj* o = c.g.FindObj(c.a[0])) t = o->type;
            else if (const Dc* d = c.g.FindDc(c.a[0])) t = d->mem ? kObjMemDc : kObjDc;
        }
        if (!t) SetLastError(c, kErrorInvalidHandle);
        Ret32(c, t);
    });
    // BOOL DeleteObject(HGDIOBJ): a stock object stays valid (TRUE); a bitmap selected into a DC is refused (FALSE); anything
    // else the guest created is freed (a DC still holding it goes back to the stock one) and its pixel block returned.
    reg("DeleteObject", [](Ctx& c) {
        const uint64_t h = c.a[0];
        if (StockObjectType(h)) { Ret(c, 1); return; }
        Obj* o = c.g.FindObj(h);
        if (!o) { Fail(c, kErrorInvalidHandle); return; }
        if (o->stock) { Ret(c, 1); return; }
        if (o->type == kObjBitmap && BitmapSelected(c.g, h)) { Ret(c, 0); return; }
        ReleaseBitmap(c, *o);
        for (auto& kv : c.g.dcs) {
            Dc& d = kv.second;
            if (d.brush == h) d.brush = StockObjectHandle(kWhiteBrush);
            if (d.pen == h) d.pen = StockObjectHandle(kBlackPen);
            if (d.font == h) d.font = StockObjectHandle(kSystemFont);
            if (d.palette == h) d.palette = 0;
        }
        c.g.objs.erase(h);
        Ret(c, 1);
    });

    // ---- device contexts ------------------------------------------------------------------------------------------------
    // HDC CreateCompatibleDC(HDC): a memory DC with the 1x1 monochrome bitmap selected; NULL / a screen DC are accepted.
    reg("CreateCompatibleDC", [](Ctx& c) {
        if (c.a[0] && !c.g.FindDc(c.a[0])) { Fail(c, kErrorInvalidHandle); return; }
        const uint64_t h = c.g.next_mem_dc;
        c.g.next_mem_dc += 4;
        Dc d;
        d.mem = true;
        c.g.dcs[h] = d;
        Ret(c, h);
    });
    // BOOL DeleteDC(HDC): memory DCs only (a GetDC DC is released with ReleaseDC); its bitmap survives, unselected.
    reg("DeleteDC", [](Ctx& c) {
        const auto it = c.g.dcs.find(c.a[0]);
        if (it == c.g.dcs.end() || !it->second.mem) { Fail(c, kErrorInvalidHandle); return; }
        c.g.dcs.erase(it);
        Ret(c, 1);
    });
    // HGDIOBJ SelectObject(HDC, HGDIOBJ): the previous object of the same type; NULL + ERROR_INVALID_HANDLE for a bad DC, a bad
    // handle, a palette / region, a bitmap into a window DC, or a bitmap that another DC holds.
    reg("SelectObject", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        const uint64_t h = c.a[1];
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        uint32_t t = StockObjectType(h);
        if (!t) if (const Obj* o = c.g.FindObj(h)) t = o->type;
        switch (t) {
            case kObjBrush: Ret(c, dc->brush); dc->brush = h; return;
            case kObjPen: Ret(c, dc->pen); dc->pen = h; return;
            case kObjFont: Ret(c, dc->font); dc->font = h; return;
            case kObjBitmap: {
                if (!dc->mem) break;
                Obj* o = c.g.FindObj(h);
                if (o && !o->stock) for (const auto& kv : c.g.dcs) if (kv.second.mem && kv.second.bitmap == h && &kv.second != dc) { Fail(c, kErrorInvalidHandle); return; }
                Ret(c, dc->bitmap);
                dc->bitmap = h;
                return;
            }
            default: break;
        }
        Fail(c, kErrorInvalidHandle);
    });
    // HGDIOBJ GetCurrentObject(HDC, UINT): the selected pen / brush / palette / font / bitmap (memory DCs); 0 otherwise.
    reg("GetCurrentObject", [](Ctx& c) {
        const Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        switch (c.U(1)) {
            case kObjPen: Ret(c, dc->pen); return;
            case kObjBrush: Ret(c, dc->brush); return;
            case kObjPal: Ret(c, dc->palette ? dc->palette : StockObjectHandle(15)); return;
            case kObjFont: Ret(c, dc->font); return;
            case kObjBitmap: Ret(c, dc->mem ? dc->bitmap : 0); return;
            default: Ret(c, 0);
        }
    });
    // int GetObjectW/A(HANDLE, int cb, LPVOID): bytes written (min(cb, size)); the size with a NULL buffer; 0 for a bad handle.
    auto get_object = [](bool wide) {
        return [wide](Ctx& c) {
            const uint64_t h = c.a[0];
            const int32_t cb = c.I(1);
            const uint64_t pv = c.a[2];
            std::vector<uint8_t> out;
            if (const int si = StockIndex(h); si >= 0) {
                const uint32_t t = StockObjectType(h);
                if (t == kObjBrush) {
                    static const uint32_t kCol[6] = {0xFFFFFF, 0xC0C0C0, 0x808080, 0x404040, 0, 0};
                    out.assign(16, 0);
                    const uint32_t style = si == static_cast<int>(kNullBrush) ? 1 : 0, col = si <= 5 ? kCol[si] : 0xFFFFFF;
                    std::memcpy(&out[0], &style, 4);
                    std::memcpy(&out[4], &col, 4);
                } else if (t == kObjPen) {
                    out.assign(16, 0);
                    const uint32_t style = si == static_cast<int>(kNullPen) ? 5 : 0, col = si == 6 ? 0xFFFFFF : 0, wd = 1;
                    std::memcpy(&out[0], &style, 4);
                    std::memcpy(&out[4], &wd, 4);
                    std::memcpy(&out[12], &col, 4);
                } else if (t == kObjFont) {
                    out = StockLogFont(si);
                } else {
                    out.assign(2, 0);
                    const uint16_t n = 20;
                    std::memcpy(out.data(), &n, 2);
                }
            } else if (const Obj* o = c.g.FindObj(h)) {
                if (o->type == kObjBitmap) {
                    const bool sect = o->dib;
                    if (!pv) { Ret32(c, sect ? 104 : 32); return; }
                    if (cb < 32) { Ret(c, 0); return; }
                    out.assign(cb >= 104 && sect ? 104 : 32, 0);
                    const int32_t wb = static_cast<int32_t>(sect ? o->stride : ((o->w * o->bpp + 15) / 16) * 2);
                    const uint16_t planes = 1;
                    std::memcpy(&out[4], &o->w, 4);
                    std::memcpy(&out[8], &o->h, 4);
                    std::memcpy(&out[12], &wb, 4);
                    std::memcpy(&out[16], &planes, 2);
                    std::memcpy(&out[18], &o->bpp, 2);
                    std::memcpy(&out[24], &o->bits_va, 8);
                    if (out.size() == 104) {
                        const uint32_t bih = 40, comp = o->bitfields ? kBiBitfields : kBiRgb, sz = o->stride * o->h;
                        const int32_t hh = o->topdown ? -o->h : o->h;
                        std::memcpy(&out[32], &bih, 4);
                        std::memcpy(&out[36], &o->w, 4);
                        std::memcpy(&out[40], &hh, 4);
                        std::memcpy(&out[44], &planes, 2);
                        std::memcpy(&out[46], &o->bpp, 2);
                        std::memcpy(&out[48], &comp, 4);
                        std::memcpy(&out[52], &sz, 4);
                        std::memcpy(&out[56], &o->xppm, 4);
                        std::memcpy(&out[60], &o->yppm, 4);
                        std::memcpy(&out[64], &o->clr_used, 4);
                        std::memcpy(&out[72], o->masks, 12);
                    }
                } else if (o->type == kObjBrush) {
                    out.assign(16, 0);
                    std::memcpy(&out[0], &o->style, 4);
                    std::memcpy(&out[4], &o->color, 4);
                    std::memcpy(&out[8], &o->hatch, 8);
                } else if (o->type == kObjPen) {
                    out.assign(16, 0);
                    std::memcpy(&out[0], &o->style, 4);
                    std::memcpy(&out[4], &o->pen_width, 4);
                    std::memcpy(&out[12], &o->color, 4);
                } else if (o->type == kObjFont) {
                    out = o->logfont;
                } else if (o->type == kObjPal) {
                    out.assign(2, 0);
                    const uint16_t n = static_cast<uint16_t>(o->entries.size());
                    std::memcpy(out.data(), &n, 2);
                }
            }
            if (out.empty()) { Ret(c, 0); return; }
            if (!wide && out.size() == kLogFontW) { // LOGFONTA: the same fields with a narrow face name
                std::vector<uint8_t> a(out.begin(), out.begin() + 28);
                a.resize(kLogFontA, 0);
                for (int i = 0; i < 31; ++i) {
                    const uint16_t ch = static_cast<uint16_t>(out[28 + 2 * i] | out[29 + 2 * i] << 8);
                    a[28 + i] = ch < 0x100 ? static_cast<uint8_t>(ch) : '?';
                }
                out = std::move(a);
            }
            if (!pv) { Ret32(c, static_cast<uint32_t>(out.size())); return; }
            const size_t n = std::min<size_t>(out.size(), cb > 0 ? cb : 0);
            if (n && !c.e.WriteMem(pv, out.data(), n)) { Fail(c, kErrorInvalidParameter); return; }
            Ret32(c, static_cast<uint32_t>(n));
        };
    };
    reg("GetObjectW", get_object(true));
    reg("GetObjectA", get_object(false));

    // ---- brushes, pens, fonts -----------------------------------------------------------------------------------------
    reg("CreateSolidBrush", [](Ctx& c) {
        Obj o;
        o.type = kObjBrush;
        o.color = c.U(0) & 0x00FFFFFFu;
        const uint64_t h = c.g.next_brush;
        c.g.next_brush += 4;
        c.g.objs[h] = std::move(o);
        Ret(c, h);
    });
    // HPEN CreatePen(int style, int width, COLORREF): PS_SOLID..PS_NULL (0..5) and PS_INSIDEFRAME (6).
    reg("CreatePen", [](Ctx& c) {
        const uint32_t style = c.U(0);
        if (style > 6) { Fail(c, kErrorInvalidParameter); return; }
        Obj o;
        o.type = kObjPen;
        o.style = style;
        o.pen_width = c.I(1);
        o.color = c.U(2) & 0x00FFFFFFu;
        const uint64_t h = c.g.next_pen;
        c.g.next_pen += 4;
        c.g.objs[h] = std::move(o);
        Ret(c, h);
    });
    auto new_font = [](Ctx& c, std::vector<uint8_t> lf) {
        Obj o;
        o.type = kObjFont;
        o.logfont = std::move(lf);
        const uint64_t h = c.g.next_font;
        c.g.next_font += 4;
        c.g.objs[h] = std::move(o);
        Ret(c, h);
    };
    // HFONT CreateFontIndirectW(const LOGFONTW*) / CreateFontIndirectA(const LOGFONTA*)
    reg("CreateFontIndirectW", [new_font](Ctx& c) {
        std::vector<uint8_t> lf(kLogFontW);
        if (!c.a[0] || !c.e.ReadMem(c.a[0], lf.data(), lf.size())) { Fail(c, kErrorInvalidParameter); return; }
        lf[kLogFontW - 2] = lf[kLogFontW - 1] = 0; // the face name is NUL terminated
        new_font(c, std::move(lf));
    });
    reg("CreateFontIndirectA", [new_font](Ctx& c) {
        std::vector<uint8_t> a(kLogFontA);
        if (!c.a[0] || !c.e.ReadMem(c.a[0], a.data(), a.size())) { Fail(c, kErrorInvalidParameter); return; }
        std::vector<uint8_t> lf(a.begin(), a.begin() + 28);
        lf.resize(kLogFontW, 0);
        for (int i = 0; i < 31 && a[28 + i]; ++i) lf[28 + 2 * i] = a[28 + i];
        new_font(c, std::move(lf));
    });
    // HFONT CreateFontW(h, w, esc, orient, weight, italic, underline, strikeout, charset, outprec, clipprec, quality, pitch,
    // LPCWSTR face): the 14th argument is on the stack.
    reg("CreateFontW", [new_font](Ctx& c) {
        std::vector<uint8_t> lf(kLogFontW, 0);
        const int32_t v[5] = {c.I(0), c.I(1), c.I(2), c.I(3), c.I(4)};
        std::memcpy(&lf[0], v, 20);
        lf[20] = c.a[5] & 1 ? 1 : 0;
        lf[21] = c.a[6] & 1 ? 1 : 0;
        lf[22] = c.a[7] & 1 ? 1 : 0;
        for (int i = 0; i < 5; ++i) lf[23 + i] = static_cast<uint8_t>(c.a[8 + i]);
        const std::u16string face = ReadW(c.e, c.a[13], 31);
        const size_t n = std::min<size_t>(face.find(u'\0'), 31);
        std::memcpy(&lf[28], face.data(), std::min<size_t>(n, face.size()) * 2);
        new_font(c, std::move(lf));
    });
    // HANDLE AddFontMemResourceEx(PVOID pbFont, DWORD cbFont, PVOID pdv, DWORD* pcFonts): the faces are copied and kept private
    // to the process (CoreText descriptors, never registered with macOS); NULL + ERROR_INVALID_PARAMETER for a missing argument,
    // NULL when the data is not a font.
    reg("AddFontMemResourceEx", [](Ctx& c) {
        constexpr uint32_t kMaxFont = 256u << 20;
        if (!c.a[0] || !c.U(1) || !c.a[3] || c.U(1) > kMaxFont) { Fail(c, kErrorInvalidParameter); return; }
        std::vector<uint8_t> data(c.U(1));
        if (!c.e.ReadMem(c.a[0], data.data(), data.size())) { Fail(c, kErrorInvalidParameter); return; }
        const uint64_t h = c.g.next_font_res;
        const uint32_t n = c.g.fonts.AddMemory(h, data.data(), data.size());
        c.e.WriteU32(c.a[3], n);
        if (!n) { c.g.LogOnce("AddFontMemResourceEx: data that is not a font (NULL)"); Ret(c, 0); return; }
        c.g.next_font_res += 4;
        c.g.font_resources.insert(h);
        Ret(c, h);
    });

    // ---- palettes -------------------------------------------------------------------------------------------------------
    // HPALETTE CreatePalette(const LOGPALETTE*): palVersion WORD (0x300), palNumEntries WORD, PALETTEENTRY[].
    reg("CreatePalette", [](Ctx& c) {
        uint16_t hdr[2] = {};
        if (!c.a[0] || !c.e.ReadMem(c.a[0], hdr, 4)) { Fail(c, kErrorInvalidParameter); return; }
        Obj o;
        o.type = kObjPal;
        o.entries.resize(hdr[1]);
        if (!o.entries.empty() && !c.e.ReadMem(c.a[0] + 4, o.entries.data(), o.entries.size() * 4)) { Fail(c, kErrorInvalidParameter); return; }
        const uint64_t h = c.g.next_pal;
        c.g.next_pal += 4;
        c.g.objs[h] = std::move(o);
        Ret(c, h);
    });
    // UINT GetPaletteEntries(hpal, iStart, cEntries, PALETTEENTRY*): with NULL the entry count; else the entries copied.
    reg("GetPaletteEntries", [](Ctx& c) {
        std::vector<uint32_t> entries;
        if (const Obj* o = c.g.FindObj(c.a[0]); o && o->type == kObjPal) entries = o->entries;
        else if (c.a[0] == StockObjectHandle(15)) entries.assign(20, 0); // DEFAULT_PALETTE: the 20 static colours (values not modelled)
        else { Fail(c, kErrorInvalidHandle); return; }
        const uint64_t start = c.U(1), want = c.U(2);
        if (!c.a[3]) { Ret(c, entries.size()); return; }
        const uint64_t n = start >= entries.size() ? 0 : std::min<uint64_t>(want, entries.size() - start);
        if (n && !c.e.WriteMem(c.a[3], entries.data() + start, n * 4)) { Fail(c, kErrorInvalidParameter); return; }
        Ret(c, n);
    });
    // UINT SetPaletteEntries(hpal, iStart, cEntries, const PALETTEENTRY*): the entries replaced; returns the number set.
    reg("SetPaletteEntries", [](Ctx& c) {
        Obj* o = c.g.FindObj(c.a[0]);
        if (!o || o->type != kObjPal || !c.a[3]) { Fail(c, kErrorInvalidHandle); return; }
        const uint64_t start = c.U(1), want = c.U(2);
        const uint64_t n = start >= o->entries.size() ? 0 : std::min<uint64_t>(want, o->entries.size() - start);
        if (n && !c.e.ReadMem(c.a[3], o->entries.data() + start, n * 4)) { Fail(c, kErrorInvalidParameter); return; }
        Ret(c, n);
    });
    // HPALETTE SelectPalette(hdc, hpal, bForceBkgd): the palette that was selected (DEFAULT_PALETTE at first).
    reg("SelectPalette", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        const Obj* o = c.g.FindObj(c.a[1]);
        if (!dc || (c.a[1] != StockObjectHandle(15) && (!o || o->type != kObjPal))) { Fail(c, kErrorInvalidHandle); return; }
        Ret(c, dc->palette ? dc->palette : StockObjectHandle(15));
        dc->palette = c.a[1] == StockObjectHandle(15) ? 0 : c.a[1];
    });
    // UINT RealizePalette(hdc): the display is true colour (no system palette to map into), so no entry is remapped.
    reg("RealizePalette", [](Ctx& c) { Ret(c, 0); });

    // ---- bitmaps ----------------------------------------------------------------------------------------------------------
    // HBITMAP CreateBitmap(w, h, planes, bpp, const void* bits): word-aligned top-down scan lines when `bits` is given.
    reg("CreateBitmap", [](Ctx& c) {
        const int32_t w = c.I(0), h = c.I(1);
        const uint32_t planes = c.U(2), bpp = c.U(3);
        if (planes != 1 || !ValidBpp(static_cast<int>(bpp)) || w <= 0 || h <= 0) { Fail(c, kErrorInvalidParameter); return; }
        const uint64_t hd = NewBitmap(c, w, h, static_cast<int>(bpp), {});
        if (!hd) return;
        if (c.a[4]) {
            Obj src;
            src.type = kObjBitmap;
            src.w = w;
            src.h = h;
            src.bpp = static_cast<uint16_t>(bpp);
            src.stride = static_cast<uint32_t>(((int64_t(w) * bpp + 15) / 16) * 2);
            src.bits_va = c.a[4];
            Img img;
            if (!ReadRect(c.e, src, 0, 0, w, h, img)) { c.g.objs.erase(hd); Fail(c, kErrorInvalidParameter); return; }
            WriteRect(c.e, c.g.objs[hd], 0, 0, img);
        }
        Ret(c, hd);
    });
    // HBITMAP CreateCompatibleBitmap(hdc, w, h): the depth of the DC's bitmap (memory DC) or the 32-bit display.
    reg("CreateCompatibleBitmap", [](Ctx& c) {
        const Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        int bpp;
        std::vector<uint32_t> table;
        CompatibleFormat(c.g, *dc, &bpp, &table);
        Ret(c, NewBitmap(c, c.I(1), c.I(2), bpp, table));
    });
    // HBITMAP CreateDIBitmap(hdc, const BITMAPINFOHEADER*, DWORD flags, const void* init, const BITMAPINFO*, UINT usage)
    reg("CreateDIBitmap", [](Ctx& c) {
        const Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        constexpr uint32_t kCbmInit = 4;
        // The header only gives the size; a missing one (a size query) makes a 1x1 monochrome bitmap, as Windows does.
        int32_t w = 1, h = 1;
        if (c.a[1]) {
            uint8_t b[16] = {};
            uint32_t size = 0;
            if (!c.e.ReadU32(c.a[1], size) || !c.e.ReadMem(c.a[1], b, size == 12 ? 12 : 16)) { Fail(c, kErrorInvalidParameter); return; }
            if (size == 12) { uint16_t w16, h16; std::memcpy(&w16, b + 4, 2); std::memcpy(&h16, b + 6, 2); w = w16; h = h16; }
            else { std::memcpy(&w, b + 4, 4); std::memcpy(&h, b + 8, 4); if (h < 0) h = -h; }
        }
        int bpp;
        std::vector<uint32_t> table;
        CompatibleFormat(c.g, *dc, &bpp, &table);
        const uint64_t hd = NewBitmap(c, w, h, c.a[1] ? bpp : 1, c.a[1] ? table : std::vector<uint32_t>());
        if (!hd) return;
        if ((c.U(2) & kCbmInit) && c.a[3] && c.a[4]) {
            const std::vector<uint32_t>* pal = nullptr;
            if (const Obj* po = c.g.FindObj(dc->palette); po && po->type == kObjPal) pal = &po->entries;
            Dib d;
            if (!ParseBmi(c.e, c.a[4], c.U(5), pal, d)) { c.g.objs.erase(hd); Fail(c, kErrorInvalidParameter); return; }
            Obj view = DibView(d, c.a[3], d.h);
            Img img;
            // The initial bits fill the bitmap's own area; a DIB smaller than it only covers its top-left part.
            const int cw = std::min(d.w, w), ch = std::min(d.h, h);
            if (!ReadRect(c.e, view, 0, 0, cw, ch, img)) { c.g.objs.erase(hd); Fail(c, kErrorInvalidParameter); return; }
            WriteRect(c.e, c.g.objs[hd], 0, 0, img);
        }
        Ret(c, hd);
    });
    // HBITMAP CreateDIBSection(hdc, const BITMAPINFO*, UINT usage, VOID** ppvBits, HANDLE hSection, DWORD offset): the pixels are
    // a zeroed block of the guest heap whose address goes to *ppvBits; a file-mapping section is not supported.
    reg("CreateDIBSection", [](Ctx& c) {
        const Dc* dc = c.g.FindDc(c.a[0]);
        if (c.a[0] && !dc) { Fail(c, kErrorInvalidHandle); return; }
        if (c.a[4]) { c.g.LogOnce("pending: CreateDIBSection over a file-mapping section"); Fail(c, kErrorInvalidParameter); return; }
        const std::vector<uint32_t>* pal = nullptr;
        if (dc) if (const Obj* po = c.g.FindObj(dc->palette); po && po->type == kObjPal) pal = &po->entries;
        Dib d;
        if (!ParseBmi(c.e, c.a[1], c.U(2), pal, d)) { Fail(c, kErrorInvalidParameter); return; }
        Obj o = DibView(d, 0, d.h);
        o.xppm = d.xppm;
        o.yppm = d.yppm;
        o.clr_used = d.clr_used;
        const uint64_t bytes = static_cast<uint64_t>(o.stride) * o.h;
        o.bits_va = c.e.HeapAlloc(bytes, true);
        if (!o.bits_va) { Fail(c, kErrorNotEnoughMemory); return; }
        if (c.a[3]) c.e.WriteU64(c.a[3], o.bits_va);
        const uint64_t hd = c.g.next_bitmap;
        c.g.next_bitmap += 4;
        c.g.objs[hd] = std::move(o);
        Ret(c, hd);
    });
    // int GetDIBits(hdc, hbm, start, cLines, void* bits, BITMAPINFO*, usage): with NULL bits or biBitCount 0 only the header is
    // filled (and the colour table); else `cLines` scan lines from `start` (bottom-up numbering) in the format asked for.
    reg("GetDIBits", [](Ctx& c) {
        const Dc* dc = c.g.FindDc(c.a[0]);
        Obj* bm = c.g.FindObj(c.a[1]);
        if (!dc || !bm || bm->type != kObjBitmap || !c.a[5]) { Fail(c, kErrorInvalidHandle); return; }
        uint32_t size = 0;
        uint8_t hb[40] = {};
        if (!c.e.ReadU32(c.a[5], size) || size < 40 || !c.e.ReadMem(c.a[5], hb, 40)) { Fail(c, kErrorInvalidParameter); return; }
        uint16_t req_bpp;
        std::memcpy(&req_bpp, hb + 14, 2);
        int32_t req_h;
        std::memcpy(&req_h, hb + 8, 4);
        const bool info_only = !c.a[4] || req_bpp == 0;
        Dib d;
        d.w = bm->w;
        d.h = bm->h;
        d.bpp = info_only && req_bpp == 0 ? bm->bpp : req_bpp;
        if (!ValidBpp(d.bpp)) { Fail(c, kErrorInvalidParameter); return; }
        d.topdown = req_h < 0 && !info_only;
        // The colour table of a <= 8 bpp image: the bitmap's own when the depth matches, else a grey ramp.
        if (d.bpp <= 8) {
            if (d.bpp == bm->bpp && !bm->table.empty()) d.table = bm->table;
            else for (uint32_t i = 0; i < (1u << d.bpp); ++i) d.table.push_back(d.bpp == 1 ? (i ? 0xFFFFFFu : 0u) : (d.bpp == 4 ? i * 17 : i) * 0x010101u);
        }
        const uint32_t stride = StrideOf(d.w, d.bpp), sizeimg = stride * d.h;
        const int32_t h_out = d.topdown ? -d.h : d.h;
        const uint16_t one = 1;
        const uint32_t zero = 0;
        // Fill the header (biWidth.. biClrImportant) and the table.
        std::memcpy(hb + 4, &d.w, 4);
        std::memcpy(hb + 8, &h_out, 4);
        std::memcpy(hb + 12, &one, 2);
        std::memcpy(hb + 14, &d.bpp, 2);
        std::memcpy(hb + 16, &zero, 4);
        std::memcpy(hb + 20, &sizeimg, 4);
        const uint32_t clr = d.bpp <= 8 ? static_cast<uint32_t>(d.table.size()) : 0;
        std::memcpy(hb + 32, &clr, 4);
        std::memcpy(hb + 36, &zero, 4);
        if (!c.e.WriteMem(c.a[5], hb, 40)) { Fail(c, kErrorInvalidParameter); return; }
        if (info_only || d.bpp <= 8) {
            std::vector<uint8_t> tab(d.table.size() * 4, 0);
            for (size_t i = 0; i < d.table.size(); ++i) { tab[4 * i] = d.table[i] >> 16 & 0xFF; tab[4 * i + 1] = d.table[i] >> 8 & 0xFF; tab[4 * i + 2] = d.table[i] & 0xFF; }
            if (!tab.empty()) c.e.WriteMem(c.a[5] + size, tab.data(), tab.size());
        }
        if (info_only) { Ret(c, bm->h ? 1 : 0); return; }
        const uint32_t start = c.U(2);
        if (start >= static_cast<uint32_t>(bm->h)) { Ret(c, 0); return; }
        const int32_t n = static_cast<int32_t>(std::min<uint32_t>(c.U(3), bm->h - start));
        Obj dst = DibView(d, c.a[4], n);
        Img img;
        if (!ReadRect(c.e, *bm, 0, bm->h - static_cast<int>(start) - n, bm->w, n, img) || !WriteRect(c.e, dst, 0, 0, img)) {
            Fail(c, kErrorInvalidParameter);
            return;
        }
        Ret(c, static_cast<uint32_t>(n));
    });
    // int SetDIBits(hdc, hbm, start, cLines, const void* bits, const BITMAPINFO*, usage): the inverse of GetDIBits.
    reg("SetDIBits", [](Ctx& c) {
        const Dc* dc = c.g.FindDc(c.a[0]);
        Obj* bm = c.g.FindObj(c.a[1]);
        if (c.a[0] && !dc) { Fail(c, kErrorInvalidHandle); return; }
        if (!bm || bm->type != kObjBitmap || bm->stock) { Fail(c, kErrorInvalidHandle); return; }
        if (!c.a[4] || !c.a[5]) { Fail(c, kErrorInvalidParameter); return; }
        const std::vector<uint32_t>* pal = nullptr;
        if (dc) if (const Obj* po = c.g.FindObj(dc->palette); po && po->type == kObjPal) pal = &po->entries;
        Dib d;
        if (!ParseBmi(c.e, c.a[5], c.U(6), pal, d)) { Fail(c, kErrorInvalidParameter); return; }
        const uint32_t start = c.U(2);
        if (start >= static_cast<uint32_t>(bm->h)) { Ret(c, 0); return; }
        const int32_t n = static_cast<int32_t>(std::min<uint32_t>(c.U(3), bm->h - start));
        Obj src = DibView(d, c.a[4], n);
        const int cw = std::min(d.w, bm->w);
        Img img;
        if (!ReadRect(c.e, src, 0, 0, cw, n, img)) { Fail(c, kErrorInvalidParameter); return; }
        if (!WriteRect(c.e, *bm, 0, bm->h - static_cast<int>(start) - n, img)) { Fail(c, kErrorInvalidParameter); return; }
        Ret(c, static_cast<uint32_t>(n));
    });
    // int SetDIBitsToDevice(hdc, xDest, yDest, w, h, xSrc, ySrc, StartScan, cLines, bits, bmi, usage): draws scan lines of a
    // DIB at (xDest, yDest) without scaling; (xSrc, ySrc) is the lower-left corner in DIB coordinates.
    reg("SetDIBitsToDevice", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        const std::vector<uint32_t>* pal = nullptr;
        if (const Obj* po = c.g.FindObj(dc->palette); po && po->type == kObjPal) pal = &po->entries;
        Dib d;
        if (!c.a[9] || !ParseBmi(c.e, c.a[10], c.U(11), pal, d)) { Fail(c, kErrorInvalidParameter); return; }
        const int32_t w = c.I(3), h = c.I(4), xs = c.I(5), ys = c.I(6), start = c.I(7), lines = std::min<int32_t>(c.I(8), d.h);
        if (w <= 0 || h <= 0 || lines <= 0 || start < 0) { Ret(c, 0); return; }
        Obj* dst = DcBitmap(c.g, *dc);
        if (dst) {
            Obj src = DibView(d, c.a[9], lines);
            // Destination row r (top = 0) shows DIB line ys + h - 1 - r (bottom-up); the buffer holds lines [start, start+lines).
            Img img;
            img.w = w;
            img.h = h;
            img.px.assign(static_cast<size_t>(w) * h, 0);
            Img rows;
            if (!ReadRect(c.e, src, 0, 0, std::min(d.w, std::max(xs + w, 0)) , lines, rows)) { Fail(c, kErrorInvalidParameter); return; }
            for (int r = 0; r < h; ++r) {
                const int line = ys + h - 1 - r, vis = d.topdown ? (start + lines - 1 - line) : (lines - 1 - (line - start));
                if (line < start || line >= start + lines || vis < 0 || vis >= rows.h) continue;
                for (int x = 0; x < w; ++x) {
                    const int sxp = xs + x;
                    if (sxp >= 0 && sxp < rows.w) img.px[static_cast<size_t>(r) * w + x] = rows.px[static_cast<size_t>(vis) * rows.w + sxp];
                }
            }
            const int x0 = c.I(1) - dc->org_x, y0 = c.I(2) - dc->org_y;
            // Clip to the destination bitmap.
            const int cx0 = std::max(x0, 0), cy0 = std::max(y0, 0), cx1 = std::min(x0 + w, dst->w), cy1 = std::min(y0 + h, dst->h);
            if (cx0 < cx1 && cy0 < cy1) {
                Img part;
                part.w = cx1 - cx0;
                part.h = cy1 - cy0;
                part.px.resize(static_cast<size_t>(part.w) * part.h);
                for (int y = 0; y < part.h; ++y)
                    for (int x = 0; x < part.w; ++x) part.px[static_cast<size_t>(y) * part.w + x] = img.px[static_cast<size_t>(y + cy0 - y0) * w + (x + cx0 - x0)];
                WriteRect(c.e, *dst, cx0, cy0, part);
            }
        }
        Ret(c, static_cast<uint32_t>(lines));
    });
    // int StretchDIBits(hdc, xDest, yDest, wDest, hDest, xSrc, ySrc, wSrc, hSrc, bits, bmi, usage, rop): the whole DIB is in
    // `bits`; (xSrc, ySrc) is the lower-left corner of the source rectangle in DIB coordinates.
    reg("StretchDIBits", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        const std::vector<uint32_t>* pal = nullptr;
        if (const Obj* po = c.g.FindObj(dc->palette); po && po->type == kObjPal) pal = &po->entries;
        Dib d;
        if (!c.a[9] || !ParseBmi(c.e, c.a[10], c.U(11), pal, d)) { Fail(c, kErrorInvalidParameter); return; }
        const int32_t sh = c.I(8);
        const uint8_t rop = static_cast<uint8_t>(c.U(12) >> 16);
        if (Obj* dst = DcBitmap(c.g, *dc)) {
            uint32_t pat = 0;
            const bool has_pat = PatternColor(c.g, *dc, &pat);
            Obj src = DibView(d, c.a[9], d.h);
            const int ys_top = sh >= 0 ? d.h - c.I(6) - sh : d.h - 1 - c.I(6);
            StretchCore(c, *dst, *dc, c.I(1) - dc->org_x, c.I(2) - dc->org_y, c.I(3), c.I(4), &src, dc, c.I(5), ys_top, c.I(7), sh >= 0 ? sh : -sh, rop, has_pat, pat);
        }
        Ret(c, static_cast<uint32_t>(sh < 0 ? -sh : sh));
    });

    // ---- blits ------------------------------------------------------------------------------------------------------------
    // The common path of BitBlt / StretchBlt: `stretch` says whether the source extents are the explicit arguments.
    auto blt = [](bool stretch) {
        return [stretch](Ctx& c) {
            Dc* ddc = c.g.FindDc(c.a[0]);
            if (!ddc) { Fail(c, kErrorInvalidHandle); return; }
            const int dx = c.I(1) - ddc->org_x, dy = c.I(2) - ddc->org_y, dw = c.I(3), dh = c.I(4);
            const uint8_t rop = static_cast<uint8_t>(c.U(stretch ? 10 : 8) >> 16);
            Dc* sdc = c.g.FindDc(c.a[5]);
            const bool uses_src = RopUsesSource(rop);
            if (uses_src && !sdc) { Fail(c, kErrorInvalidHandle); return; }
            Obj* dst = DcBitmap(c.g, *ddc);
            if (!dst) { Ret(c, 1); return; } // a window DC: the game presents through D3D
            uint32_t pat = 0;
            const bool has_pat = PatternColor(c.g, *ddc, &pat);
            const Obj* src = sdc ? DcBitmap(c.g, *sdc) : nullptr;
            const int sx = c.I(6) - (sdc ? sdc->org_x : 0), sy = c.I(7) - (sdc ? sdc->org_y : 0);
            const int sw = stretch ? c.I(8) : dw, sh = stretch ? c.I(9) : dh;
            if (uses_src && stretch && (!sw || !sh)) { Fail(c, kErrorInvalidParameter); return; }
            StretchCore(c, *dst, *ddc, dx, dy, dw, dh, src, sdc, sx, sy, sw, sh, rop, has_pat, pat);
            Ret(c, 1);
        };
    };
    reg("BitBlt", blt(false));
    reg("StretchBlt", blt(true));
    // BOOL PatBlt(hdc, x, y, w, h, rop): the DC's brush with a ROP that does not use a source.
    reg("PatBlt", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        const uint8_t rop = static_cast<uint8_t>(c.U(5) >> 16);
        if (RopUsesSource(rop)) { Fail(c, kErrorInvalidParameter); return; }
        if (Obj* dst = DcBitmap(c.g, *dc)) {
            uint32_t pat = 0;
            const bool has_pat = PatternColor(c.g, *dc, &pat);
            StretchCore(c, *dst, *dc, c.I(1) - dc->org_x, c.I(2) - dc->org_y, c.I(3), c.I(4), nullptr, nullptr, 0, 0, 0, 0, rop, has_pat, pat);
        }
        Ret(c, 1);
    });
    // COLORREF GetPixel(hdc, x, y): CLR_INVALID outside the bitmap; a window DC has no pixels (black).
    reg("GetPixel", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle, kClrInvalid); return; }
        const int x = c.I(1) - dc->org_x, y = c.I(2) - dc->org_y;
        if (Obj* b = DcBitmap(c.g, *dc)) {
            Img img;
            if (x < 0 || y < 0 || x >= b->w || y >= b->h || !ReadRect(c.e, *b, x, y, 1, 1, img)) { Ret32(c, kClrInvalid); return; }
            Ret32(c, img.px[0]);
            return;
        }
        Ret32(c, 0);
    });
    // COLORREF SetPixel(hdc, x, y, COLORREF): the colour that was actually set, or -1 outside the bitmap.
    reg("SetPixel", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle, kClrInvalid); return; }
        const int x = c.I(1) - dc->org_x, y = c.I(2) - dc->org_y;
        const uint32_t col = c.U(3) & 0x00FFFFFFu;
        if (Obj* b = DcBitmap(c.g, *dc)) {
            if (x < 0 || y < 0 || x >= b->w || y >= b->h) { Ret32(c, kClrInvalid); return; }
            Img img;
            img.w = img.h = 1;
            img.px = {col};
            WriteRect(c.e, *b, x, y, img);
            ReadRect(c.e, *b, x, y, 1, 1, img);
            Ret32(c, img.px[0]);
            return;
        }
        Ret32(c, col);
    });

    // ---- DC state ---------------------------------------------------------------------------------------------------------
    // int SetBkMode(hdc, mode): the previous mode (OPAQUE 2 at first); 0 for a bad DC or a mode other than TRANSPARENT / OPAQUE.
    reg("SetBkMode", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        if (c.I(1) != 1 && c.I(1) != 2) { Fail(c, kErrorInvalidParameter); return; }
        Ret32(c, static_cast<uint32_t>(dc->bk_mode));
        dc->bk_mode = c.I(1);
    });
    reg("SetBkColor", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle, kClrInvalid); return; }
        Ret32(c, dc->bk_color);
        dc->bk_color = c.U(1) & 0x00FFFFFFu;
    });
    reg("SetTextColor", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle, kClrInvalid); return; }
        Ret32(c, dc->text_color);
        dc->text_color = c.U(1) & 0x00FFFFFFu;
    });
    // int SetMapMode(hdc, mode): the previous mode (MM_TEXT 1 at first); only MM_TEXT is modelled.
    reg("SetMapMode", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        if (c.I(1) < 1 || c.I(1) > 8) { Fail(c, kErrorInvalidParameter); return; }
        if (c.I(1) != 1) c.g.LogOnce("pending: SetMapMode other than MM_TEXT does not scale coordinates");
        Ret32(c, static_cast<uint32_t>(dc->map_mode));
        dc->map_mode = c.I(1);
    });
    // BOOL SetWindowOrgEx(hdc, x, y, POINT* old)
    reg("SetWindowOrgEx", [](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        if (c.a[3]) {
            const int32_t old[2] = {dc->org_x, dc->org_y};
            c.e.WriteMem(c.a[3], old, 8);
        }
        dc->org_x = c.I(1);
        dc->org_y = c.I(2);
        Ret(c, 1);
    });
    // int GetDeviceCaps(hdc, index): a 32-bit true-colour 96 dpi display; a memory DC reports its bitmap's size and depth.
    reg("GetDeviceCaps", [](Ctx& c) {
        const Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        int32_t sw, sh, hz;
        ScreenSize(&sw, &sh, &hz);
        int32_t w = sw, h = sh, bpp = 32;
        if (const Obj* b = DcBitmap(c.g, *dc)) { w = b->w; h = b->h; bpp = b->bpp; }
        else if (dc->mem) { w = h = 1; bpp = 1; }
        int32_t v = 0;
        switch (c.I(1)) {
            case 0: v = 0x0400; break;                                   // DRIVERVERSION
            case 2: v = 1; break;                                // TECHNOLOGY: DT_RASDISPLAY
            case 4: v = static_cast<int32_t>(w * 254ll / 960); break;    // HORZSIZE (mm at 96 dpi)
            case 6: v = static_cast<int32_t>(h * 254ll / 960); break;    // VERTSIZE
            case 8: v = w; break;                                        // HORZRES
            case 10: v = h; break;                                       // VERTRES
            case 12: v = bpp; break;                                     // BITSPIXEL
            case 14: v = 1; break;                                       // PLANES
            case 16: v = -1; break;                                      // NUMBRUSHES
            case 18: v = 16777216; break;                                // NUMPENS
            case 24: v = bpp > 8 ? -1 : (1 << bpp); break;               // NUMCOLORS
            case 28: v = 0xFF; break;                                    // CURVECAPS
            case 30: v = 0x7F; break;                                    // LINECAPS
            case 32: v = 0xFF; break;                                    // POLYGONALCAPS
            case 34: v = 0x7E99; break;                                  // TEXTCAPS
            case 36: v = 1; break;                                       // CLIPCAPS
            case 38: v = bpp <= 8 ? 0x7F99 : 0x7E99; break;              // RASTERCAPS (RC_PALETTE for palettised surfaces)
            case 40: case 42: v = 36; break;                             // ASPECTX / ASPECTY
            case 44: v = 51; break;                                      // ASPECTXY
            case 88: case 90: v = 96; break;                             // LOGPIXELSX / LOGPIXELSY
            case 104: v = bpp == 8 ? 256 : 0; break;                     // SIZEPALETTE
            case 108: v = bpp >= 24 ? 24 : bpp; break;                   // COLORRES
            case 116: v = hz; break;                                     // VREFRESH
            case 117: v = h; break;                                      // DESKTOPVERTRES
            case 118: v = w; break;                                      // DESKTOPHORZRES
            default: v = 0;
        }
        Ret32(c, static_cast<uint32_t>(v));
    });

    // ---- text: the DC's font realized by x64_gdi_text (CoreText) -------------------------------------------------------
    const auto font_of = [](Ctx& c, const Dc& dc) {
        if (const int si = StockIndex(dc.font); si >= 0) return StockLogFont(si);
        if (const Obj* o = c.g.FindObj(dc.font)) return o->logfont;
        return StockLogFont(13);
    };
    const auto real_font = [font_of](Ctx& c, const Dc& dc) {
        const std::vector<uint8_t> lf = font_of(c, dc);
        auto f = c.g.fonts.Realize(gditext::LogFont::FromLogFontW(lf.data()));
        const gditext::LogFont want = gditext::LogFont::FromLogFontW(lf.data());
        if (!want.face.empty() && gditext::Utf8(f->FaceName()) != gditext::Utf8(want.face))
            c.g.LogOnce("font \"" + gditext::Utf8(want.face) + "\" mapped to \"" + gditext::Utf8(f->FaceName()) + "\"");
        return f;
    };
    // BOOL GetTextMetricsW(hdc, TEXTMETRICW*) / GetTextMetricsA(hdc, TEXTMETRICA*): 60 / 56 bytes.
    const auto text_metrics = [real_font](bool wide) {
        return [real_font, wide](Ctx& c) {
            const Dc* dc = c.g.FindDc(c.a[0]);
            if (!dc || !c.a[1]) { Fail(c, dc ? kErrorInvalidParameter : kErrorInvalidHandle); return; }
            uint8_t tm[60] = {};
            if (wide) real_font(c, *dc)->Metrics().ToTextMetricW(tm);
            else real_font(c, *dc)->Metrics().ToTextMetricA(tm);
            if (!c.e.WriteMem(c.a[1], tm, wide ? 60 : 56)) { Fail(c, kErrorInvalidParameter); return; }
            Ret(c, 1);
        };
    };
    reg("GetTextMetricsW", text_metrics(true));
    reg("GetTextMetricsA", text_metrics(false));
    // BOOL GetTextExtentPointW / GetTextExtentPoint32W(hdc, LPCWSTR, int c, SIZE*): the sum of the glyph advances x tmHeight.
    const auto text_extent = [real_font](Ctx& c) {
        const Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        if (!c.a[3] || c.I(2) < 0) { Fail(c, kErrorInvalidParameter); return; }
        const auto f = real_font(c, *dc);
        const std::u16string s = ReadW(c.e, c.a[1], static_cast<size_t>(c.I(2)));
        int32_t cx = 0;
        for (char16_t ch : s) cx += f->Advance(f->GlyphOf(ch));
        const int32_t sz[2] = {cx, c.I(2) ? f->Metrics().height : 0};
        if (!c.e.WriteMem(c.a[3], sz, 8)) { Fail(c, kErrorInvalidParameter); return; }
        Ret(c, 1);
    };
    reg("GetTextExtentPointW", text_extent);
    reg("GetTextExtentPoint32W", text_extent);
    // BOOL ExtTextOutW(hdc, x, y, options, const RECT*, LPCWSTR, UINT c, const INT* dx): ETO_OPAQUE fills the rectangle with
    // the background colour, OPAQUE background mode fills the text cells, and the glyphs are blended in the text colour into
    // a memory DC's bitmap (anti-aliased unless the font asks for NONANTIALIASED_QUALITY), clipped by ETO_CLIPPED. Text
    // alignment is the default TA_TOP | TA_LEFT (the guests in use do not import SetTextAlign). A window DC has no pixels.
    reg("ExtTextOutW", [real_font, font_of](Ctx& c) {
        Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        constexpr uint32_t kEtoOpaque = 2, kEtoClipped = 4, kEtoGlyphIndex = 0x10, kEtoPdy = 0x2000;
        const uint32_t opt = c.U(3);
        int32_t rc[4] = {};
        const bool have_rc = c.a[4] && c.e.ReadMem(c.a[4], rc, 16);
        Obj* dst = DcBitmap(c.g, *dc);
        if ((opt & kEtoOpaque) && have_rc && dst)
            StretchCore(c, *dst, *dc, rc[0] - dc->org_x, rc[1] - dc->org_y, rc[2] - rc[0], rc[3] - rc[1], nullptr, nullptr, 0, 0, 0, 0, 0xF0, true, dc->bk_color);
        const uint32_t n = c.U(6);
        if (!n || !c.a[5]) { Ret(c, 1); return; }
        const auto f = real_font(c, *dc);
        const std::vector<uint8_t> lfb = font_of(c, *dc);
        if (lfb[21] || lfb[22]) c.g.LogOnce("pending: ExtTextOutW does not draw underline / strikeout lines");
        const std::u16string s = ReadW(c.e, c.a[5], n);
        std::vector<int32_t> dx;
        if (c.a[7]) {
            dx.resize((opt & kEtoPdy) ? 2 * s.size() : s.size());
            if (!c.e.ReadMem(c.a[7], dx.data(), dx.size() * 4)) dx.clear();
        }
        std::vector<uint16_t> glyphs(s.size());
        std::vector<int32_t> pen_x(s.size()), pen_y(s.size());
        int32_t px = c.I(1) - dc->org_x, py = c.I(2) - dc->org_y, total = 0;
        for (size_t i = 0; i < s.size(); ++i) {
            glyphs[i] = (opt & kEtoGlyphIndex) ? static_cast<uint16_t>(s[i]) : f->GlyphOf(s[i]);
            pen_x[i] = px;
            pen_y[i] = py;
            const int32_t adv = dx.empty() ? f->Advance(glyphs[i]) : dx[(opt & kEtoPdy) ? 2 * i : i];
            if (!dx.empty() && (opt & kEtoPdy)) py -= dx[2 * i + 1];
            px += adv;
            total += adv;
        }
        if (!dst) { Ret(c, 1); return; }
        const gditext::TextMetrics& tm = f->Metrics();
        const int32_t x0 = c.I(1) - dc->org_x, y0 = c.I(2) - dc->org_y;
        if (dc->bk_mode == 2 && !(opt & kEtoOpaque))
            StretchCore(c, *dst, *dc, x0, y0, total, tm.height, nullptr, nullptr, 0, 0, 0, 0, 0xF0, true, dc->bk_color);
        int cl = 0, ct = 0, cr = dst->w, cb = std::abs(dst->h);
        if ((opt & kEtoClipped) && have_rc) {
            cl = std::max(cl, rc[0] - dc->org_x);
            ct = std::max(ct, rc[1] - dc->org_y);
            cr = std::min(cr, rc[2] - dc->org_x);
            cb = std::min(cb, rc[3] - dc->org_y);
        }
        const bool aa = lfb[26] != 3; // NONANTIALIASED_QUALITY
        const uint32_t tc = dc->text_color;
        for (size_t i = 0; i < glyphs.size(); ++i) {
            const gditext::Coverage g = f->Render(glyphs[i], aa);
            if (!g.w || !g.h) continue;
            // The pen is at the top of the cell (TA_TOP): the baseline is tmAscent below it.
            const int gx = pen_x[i] + g.gm.origin_x, gy = pen_y[i] + tm.ascent - g.gm.origin_y;
            const int bx0 = std::max(gx, cl), by0 = std::max(gy, ct), bx1 = std::min(gx + g.w, cr), by1 = std::min(gy + g.h, cb);
            if (bx0 >= bx1 || by0 >= by1) continue;
            Img img;
            if (!ReadRect(c.e, *dst, bx0, by0, bx1 - bx0, by1 - by0, img)) continue;
            for (int y = by0; y < by1; ++y)
                for (int x = bx0; x < bx1; ++x) {
                    const uint32_t a = g.px[static_cast<size_t>(y - gy) * g.w + (x - gx)];
                    if (!a) continue;
                    uint32_t& d = img.px[static_cast<size_t>(y - by0) * img.w + (x - bx0)];
                    uint32_t o = 0;
                    for (int sh = 0; sh < 24; sh += 8) {
                        const uint32_t dv = (d >> sh) & 0xFF, tv = (tc >> sh) & 0xFF;
                        o |= ((dv * (255 - a) + tv * a + 127) / 255) << sh;
                    }
                    d = o;
                }
            WriteRect(c.e, *dst, bx0, by0, img);
        }
        Ret(c, 1);
    });
    // DWORD GetGlyphOutlineW / A(hdc, uChar, fuFormat, GLYPHMETRICS*, cjBuffer, void*, const MAT2*): GGO_METRICS, GGO_BITMAP and
    // GGO_GRAY2/4/8_BITMAP (with GGO_GLYPH_INDEX / GGO_UNHINTED); GDI_ERROR for a NULL GLYPHMETRICS or MAT2. The A form takes a
    // character of the ANSI code page (a DBCS pair as lead << 8 | trail).
    const auto glyph_outline = [real_font](bool wide) {
        return [real_font, wide](Ctx& c) {
            const Dc* dc = c.g.FindDc(c.a[0]);
            if (!dc) { Fail(c, kErrorInvalidHandle, kGdiError); return; }
            const uint32_t format = c.U(2);
            uint8_t mat[16];
            if (!c.a[3] || !c.a[6] || !c.e.ReadMem(c.a[6], mat, 16)) { Fail(c, kErrorInvalidParameter, kGdiError); Ret32(c, kGdiError); return; }
            const uint32_t base = format & ~(gditext::kGgoGlyphIndex | gditext::kGgoUnhinted);
            if (base == gditext::kGgoNative || base == gditext::kGgoBezier) {
                c.g.LogOnce("pending: GetGlyphOutline GGO_NATIVE / GGO_BEZIER outlines (GDI_ERROR)");
                Ret32(c, kGdiError);
                return;
            }
            const auto f = real_font(c, *dc);
            uint32_t code = c.U(1);
            if (!(format & gditext::kGgoGlyphIndex) && !wide && code >= 0x80) {
                const uint8_t bytes[2] = {static_cast<uint8_t>(code >> 8), static_cast<uint8_t>(code)};
                const bool dbcs = code > 0xFF;
                const CFStringEncoding enc = CFStringConvertWindowsCodepageToEncoding(GuestUserLocale().ansi_cp);
                CFStringRef str = CFStringCreateWithBytes(nullptr, dbcs ? bytes : bytes + 1, dbcs ? 2 : 1, enc, false);
                code = str && CFStringGetLength(str) ? CFStringGetCharacterAtIndex(str, 0) : 0;
                if (str) CFRelease(str);
            }
            const uint16_t glyph = (format & gditext::kGgoGlyphIndex) ? static_cast<uint16_t>(code) : f->GlyphOf(code);
            gditext::GlyphMetrics gm;
            const uint32_t size = f->GlyphOutline(glyph, format, gditext::Mat2::FromFixed(mat), &gm, nullptr, 0);
            if (size == kGdiError) { Ret32(c, kGdiError); return; }
            uint8_t gmb[20];
            gm.ToGlyphMetrics(gmb);
            if (!c.e.WriteMem(c.a[3], gmb, 20)) { Fail(c, kErrorInvalidParameter, kGdiError); Ret32(c, kGdiError); return; }
            if (base == gditext::kGgoMetrics || !c.a[5] || !c.U(4) || !size) { Ret32(c, size); return; }
            if (c.U(4) < size) { Ret32(c, kGdiError); return; }
            std::vector<uint8_t> buf(size);
            if (f->GlyphOutline(glyph, format, gditext::Mat2::FromFixed(mat), &gm, buf.data(), size) != size ||
                !c.e.WriteMem(c.a[5], buf.data(), size)) {
                Ret32(c, kGdiError);
                return;
            }
            Ret32(c, size);
        };
    };
    reg("GetGlyphOutlineW", glyph_outline(true));
    reg("GetGlyphOutlineA", glyph_outline(false));

    // DWORD GetFontUnicodeRanges(hdc, LPGLYPHSET): Basic Latin (0x20..0x7E) + Latin-1 Supplement (0xA0..0xFF).
    reg("GetFontUnicodeRanges", [](Ctx& c) {
        if (!c.g.FindDc(c.a[0])) { Fail(c, kErrorInvalidHandle, 0); return; }
        c.g.LogOnce("pending: GetFontUnicodeRanges reports Basic Latin + Latin-1, not the font's cmap");
        struct GlyphSet2 {
            uint32_t cbThis;
            uint32_t flAccel;
            uint32_t cGlyphsSupported;
            uint32_t cRanges;
            uint16_t lo0, cnt0;
            uint16_t lo1, cnt1;
        };
        const GlyphSet2 gs{sizeof(GlyphSet2), 0, 95 + 96, 2, 0x0020, 95, 0x00A0, 96};
        if (!c.a[1]) { Ret32(c, sizeof(GlyphSet2)); return; }
        uint32_t cap = 0;
        c.e.ReadU32(c.a[1], cap);
        const size_t n = (cap == 0 || cap >= sizeof(GlyphSet2)) ? sizeof(GlyphSet2) : std::min<size_t>(cap, sizeof(GlyphSet2));
        if (!c.e.WriteMem(c.a[1], &gs, n)) { Fail(c, kErrorInvalidParameter, 0); return; }
        Ret32(c, static_cast<uint32_t>(n));
    });

    // DWORD GetFontData(hdc, dwTable, dwOffset, pvBuffer, cjBuffer): GDI_ERROR (no raw TTF table store).
    reg("GetFontData", [](Ctx& c) {
        if (!c.g.FindDc(c.a[0])) { Fail(c, kErrorInvalidHandle, kGdiError); return; }
        c.g.LogOnce("pending: GetFontData returns GDI_ERROR");
        Ret32(c, kGdiError);
    });

    // DWORD GetGlyphIndicesW / A(hdc, lpstr, c, pgi, fl): the font's glyph ids; a missing glyph is 0, or 0xFFFF with
    // GGI_MARK_NONEXISTING_GLYPHS (fl = 1).
    const auto glyph_indices = [real_font](bool wide) {
        return [real_font, wide](Ctx& c) {
            const Dc* dc = c.g.FindDc(c.a[0]);
            if (!dc) { Fail(c, kErrorInvalidHandle, kGdiError); return; }
            const int32_t n = c.I(2);
            if (n < 0 || (n > 0 && (!c.a[1] || !c.a[3]))) { Fail(c, kErrorInvalidParameter, kGdiError); return; }
            std::u16string s;
            if (wide) s = ReadW(c.e, c.a[1], static_cast<size_t>(n));
            else {
                std::vector<uint8_t> raw(static_cast<size_t>(n), 0);
                if (n > 0 && !c.e.ReadMem(c.a[1], raw.data(), raw.size())) { Fail(c, kErrorInvalidParameter, kGdiError); return; }
                for (uint8_t b : raw) s.push_back(b); // Latin-1 view of the ANSI bytes
            }
            const auto f = real_font(c, *dc);
            std::vector<uint16_t> out(static_cast<size_t>(n), 0);
            for (size_t i = 0; i < out.size() && i < s.size(); ++i) {
                const uint16_t g = f->GlyphOf(s[i]);
                out[i] = g ? g : ((c.U(4) & 1) ? 0xFFFF : 0);
            }
            if (n > 0 && !c.e.WriteMem(c.a[3], out.data(), out.size() * 2)) { Fail(c, kErrorInvalidParameter, kGdiError); return; }
            Ret32(c, static_cast<uint32_t>(n));
        };
    };
    reg("GetGlyphIndicesW", glyph_indices(true));
    reg("GetGlyphIndicesA", glyph_indices(false));

    // UINT GetOutlineTextMetricsW / A(hdc, cbData, LPOUTLINETEXTMETRICW/A): 232 / 224 bytes on x64. The TEXTMETRIC part and
    // otmEMSquare are the font's; the other OUTLINETEXTMETRIC fields stay 0 (pending).
    const auto outline_tm = [real_font](bool wide) {
        return [real_font, wide](Ctx& c) {
            const Dc* dc = c.g.FindDc(c.a[0]);
            if (!dc) { Fail(c, kErrorInvalidHandle, 0); return; }
            const uint32_t total = wide ? 232u : 224u;
            if (!c.a[2] || c.U(1) == 0) { Ret32(c, total); return; }
            c.g.LogOnce("pending: GetOutlineTextMetrics fills TEXTMETRIC and otmEMSquare only");
            const auto f = real_font(c, *dc);
            std::vector<uint8_t> buf(total, 0);
            std::memcpy(buf.data(), &total, 4);
            uint8_t tm[60] = {};
            if (wide) f->Metrics().ToTextMetricW(tm);
            else f->Metrics().ToTextMetricA(tm);
            std::memcpy(buf.data() + 4, tm, wide ? 60 : 56);
            const uint32_t em = f->UnitsPerEm();
            std::memcpy(buf.data() + (wide ? 92 : 88), &em, 4);
            const size_t n = std::min<size_t>(c.U(1), total);
            if (!c.e.WriteMem(c.a[2], buf.data(), n)) { Fail(c, kErrorInvalidParameter, 0); return; }
            Ret32(c, static_cast<uint32_t>(n));
        };
    };
    reg("GetOutlineTextMetricsW", outline_tm(true));
    reg("GetOutlineTextMetricsA", outline_tm(false));

    // BOOL GetCharABCWidths(W / A / FloatW / FloatA)(hdc, first, last, ABC*): A = gmptGlyphOrigin.x, B = gmBlackBoxX,
    // C = gmCellIncX - A - B.
    const auto char_abc = [real_font](bool flt) {
        return [real_font, flt](Ctx& c) {
            const Dc* dc = c.g.FindDc(c.a[0]);
            if (!dc) { Fail(c, kErrorInvalidHandle); return; }
            const uint32_t first = c.U(1), last = c.U(2);
            if (last < first || !c.a[3] || last - first > 0x10000) { Fail(c, kErrorInvalidParameter); return; }
            const auto f = real_font(c, *dc);
            const uint32_t count = last - first + 1;
            std::vector<int32_t> abc(static_cast<size_t>(count) * 3, 0);
            for (uint32_t i = 0; i < count; ++i) {
                const gditext::GlyphMetrics gm = f->MetricsOf(f->GlyphOf(first + i));
                abc[i * 3] = gm.origin_x;
                abc[i * 3 + 1] = static_cast<int32_t>(gm.black_box_x);
                abc[i * 3 + 2] = gm.cell_inc_x - gm.origin_x - static_cast<int32_t>(gm.black_box_x);
            }
            if (flt) {
                std::vector<float> out(abc.begin(), abc.end());
                if (!c.e.WriteMem(c.a[3], out.data(), out.size() * 4)) { Fail(c, kErrorInvalidParameter); return; }
            } else if (!c.e.WriteMem(c.a[3], abc.data(), abc.size() * 4)) {
                Fail(c, kErrorInvalidParameter);
                return;
            }
            Ret(c, 1);
        };
    };
    reg("GetCharABCWidthsW", char_abc(false));
    reg("GetCharABCWidthsA", char_abc(false));
    reg("GetCharABCWidthsFloatW", char_abc(true));
    reg("GetCharABCWidthsFloatA", char_abc(true));
    // BOOL GetCharWidth32W / A(hdc, first, last, INT*): the advance of each character.
    const auto char_w32 = [real_font](Ctx& c) {
        const Dc* dc = c.g.FindDc(c.a[0]);
        if (!dc) { Fail(c, kErrorInvalidHandle); return; }
        const uint32_t first = c.U(1), last = c.U(2);
        if (last < first || !c.a[3] || last - first > 0x10000) { Fail(c, kErrorInvalidParameter); return; }
        const auto f = real_font(c, *dc);
        const uint32_t count = last - first + 1;
        std::vector<int32_t> out(count, 0);
        for (uint32_t i = 0; i < count; ++i) out[i] = f->Advance(f->GlyphOf(first + i));
        if (!c.e.WriteMem(c.a[3], out.data(), out.size() * 4)) { Fail(c, kErrorInvalidParameter); return; }
        Ret(c, 1);
    };
    reg("GetCharWidth32W", char_w32);
    reg("GetCharWidth32A", char_w32);

    // DWORD GetKerningPairsW / A(hdc, nPairs, lpkrnpair): 0 pairs (pending: the 'kern' table is not read).
    const auto kern = [](Ctx& c) {
        if (!c.g.FindDc(c.a[0])) { Fail(c, kErrorInvalidHandle, 0); return; }
        c.g.LogOnce("pending: GetKerningPairs reports no pairs");
        Ret32(c, 0);
    };
    reg("GetKerningPairsW", kern);
    reg("GetKerningPairsA", kern);

    // int GetTextFaceW / A(hdc, c, lpName): the family of the face the font mapped to.
    const auto text_face = [real_font](bool wide) {
        return [real_font, wide](Ctx& c) {
            const Dc* dc = c.g.FindDc(c.a[0]);
            if (!dc) { Fail(c, kErrorInvalidHandle, 0); return; }
            const std::u16string face = real_font(c, *dc)->FaceName();
            const int32_t needed = static_cast<int32_t>(face.size()) + 1;
            if (!c.a[2] || c.I(1) <= 0) { Ret32(c, static_cast<uint32_t>(needed)); return; }
            const int32_t n = std::min(c.I(1), needed);
            if (wide) {
                std::vector<uint16_t> out(static_cast<size_t>(n), 0);
                for (int32_t i = 0; i < n - 1; ++i) out[i] = static_cast<uint16_t>(face[i]);
                c.e.WriteMem(c.a[2], out.data(), out.size() * 2);
            } else {
                std::string out;
                for (int32_t i = 0; i < n - 1; ++i) out.push_back(face[i] < 0x80 ? static_cast<char>(face[i]) : '?');
                out.push_back('\0');
                c.e.WriteMem(c.a[2], out.data(), out.size());
            }
            Ret32(c, static_cast<uint32_t>(n));
        };
    };
    reg("GetTextFaceW", text_face(true));
    reg("GetTextFaceA", text_face(false));

    // BOOL RemoveFontMemResourceEx(HANDLE fh): FALSE for a handle AddFontMemResourceEx did not return. Fonts already created
    // from its faces keep drawing, as on Windows.
    reg("RemoveFontMemResourceEx", [](Ctx& c) {
        if (!c.g.font_resources.erase(c.a[0])) { Fail(c, kErrorInvalidParameter); return; }
        c.g.fonts.RemoveMemory(c.a[0]);
        Ret(c, 1);
    });
}

} // namespace macky
